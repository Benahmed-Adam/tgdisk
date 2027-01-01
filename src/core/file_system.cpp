#include "core/file_system.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <limits>
#include <shared_mutex>
#include <system_error>

#include <windows.h>

#include "codec/block.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

constexpr int frames_before_prefetch = 3;
constexpr std::uint32_t first_window = 4;
constexpr std::uint64_t copied_at_once = 1 << 20;

// shortcut: the first change to a file already sent downloads all of it, while the program waits. Milestone 5 will only
// fetch the blocks touched, and lift this limit.
constexpr std::uint64_t largest_download = 256ull << 20;

// No exception may cross the disk driver.
template <class Work>
auto guard(Work work) -> decltype(work()) {
    try {
        return work();
    } catch (const std::system_error& error) {
        if (error.code().value() == ERROR_DISK_FULL) return Errc::no_space;
        spdlog::error("{}", error.what());
        return Errc::io;
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return Errc::io;
    }
}

}  // namespace

// Frame holding a given byte. `begin` and `end` are counted from the start of the file.
struct FileSystemCore::Position {
    const FrameCache::Block* block;
    std::uint32_t frame;
    std::uint64_t begin;
    std::uint64_t end;
};

// What the handles of a file share. Its contents are `local` if it is open, the blocks otherwise.
struct FileSystemCore::Node {
    // Guarded by index_mutex_.
    std::int64_t ino = 0;  // 0 once deleted
    int handles = 0;
    int writers = 0;
    std::uint64_t replaced = 0;  // while `writing`, size the index still counts for this file

    // Written with both mutexes held, except `mtime_ns`.
    std::atomic<std::uint64_t> size = 0;
    std::atomic<bool> writing = false;  // `local` is not complete yet
    std::atomic<std::int64_t> mtime_ns = 0;

    std::shared_mutex mutex;  // guards `local`
    LocalFile local;
    std::string local_name;

    std::vector<FrameCache::Block> blocks;
    std::vector<std::uint64_t> ends;  // end of each block within the file

    std::uint64_t sent_size() const { return ends.empty() ? 0 : ends.back(); }

    Position locate(std::uint64_t offset) const {
        const auto i = static_cast<std::size_t>(std::ranges::upper_bound(ends, offset) - ends.begin());
        const auto start = i == 0 ? 0 : ends[i - 1];
        const auto frame_index = (offset - start) / FrameCodec::frame_payload;
        const auto first = start + frame_index * FrameCodec::frame_payload;
        return {&blocks[i], static_cast<std::uint32_t>(frame_index), first,
                std::min(first + FrameCodec::frame_payload, ends[i])};
    }
};

struct FileSystemCore::OpenFile {
    Handle handle;
    std::shared_ptr<Node> node;
    bool write;

    std::mutex mutex;  // guards what follows
    std::uint64_t begin = std::numeric_limits<std::uint64_t>::max();  // last frame read
    std::uint64_t end = 0;
    FrameCache::Frame frame;  // its contents: applications often read in small pieces
    int run = 0;              // frames read in order
    std::uint32_t window = 0;  // frames requested ahead
};

FileSystemCore::FileSystemCore(Index& index, BlockStore& data, CacheOptions cache, std::uint32_t prefetch_frames,
                               std::optional<WriteOptions> write)
    : index_(index),
      write_(std::move(write)),
      prefetch_frames_(prefetch_frames),
      cache_(data, std::move(cache), [this](const BlockUid& uid, View hashes) {
          const std::lock_guard lock(index_mutex_);
          index_.set_frame_hashes(uid, hashes);
      }),
      data_(data) {
    if (!write_) return;
    capacity_ = write_->capacity;
    recover();
    try {
        check_writer(index_, write_->writer);
        writable_ = true;
    } catch (const WriteRefused& refused) {
        refuse(refused.what());
    }
}

FileSystemCore::~FileSystemCore() {
    uploader_.reset();
    // Files closed while the drive was full or failing: last chance.
    for (const auto& [ino, node] : nodes_)
        if (node->writing && node->writers == 0) finish(*node);
}

// After a stop, sudden or not. Nothing complete is ever deleted.
void FileSystemCore::recover() {
    const auto staging = write_->staging();
    fs::remove_all(write_->folder / "upload");
    fs::create_directories(write_->folder / "upload");
    fs::create_directories(staging);
    make_private(staging);  // contents of the user's files
    make_private(write_->folder / "upload");

    const auto rows = index_.staged();
    for (const auto& row : rows) {
        const auto file = staging / row.file;
        const auto path = index_.path(row.ino).value();
        const auto size = fs::exists(file) ? fs::file_size(file) : 0;
        if (row.complete && fs::exists(file)) {
            write_->limit->used += size;
            continue;
        }
        index_.transaction([&] {
            index_.unstage(row.file);
            const bool older = index_.sent(row.ino) || !index_.staged(row.ino).empty();
            if (!older) index_.remove_unsent(row.ino);
            if (row.complete) {
                spdlog::error("{}: its contents are missing from {}", path.str(), utf8(staging));
            } else if (older && size > 0) {
                // The previous version comes back, next to what was being written.
                const auto copy = index_.free_path(path, true);
                index_.stage({row.file, index_.add_unsent(copy, random_id(), row.mtime_ns), true, size, row.mtime_ns, 0});
                write_->limit->used += size;
                spdlog::warn("{} was being written during the stop: kept as {}", path.str(), copy.str());
            } else {
                spdlog::warn("{}: interrupted copy deleted", path.str());
            }
        });
    }
    std::set<std::string> known;
    for (const auto& row : index_.staged()) known.insert(row.file);
    for (const auto& entry : fs::directory_iterator(staging)) {
        std::error_code ignored;
        if (!known.contains(utf8(entry.path().filename()))) fs::remove(entry.path(), ignored);
    }
}

void FileSystemCore::refuse(const std::string& reason) {
    spdlog::error("the disk is now read-only: {}", reason);
    const Lock lock(index_mutex_);
    writable_ = false;
    refusal_ = reason;
}

void FileSystemCore::start(MetaLog& meta) {
    uploader_.emplace(index_, index_mutex_, data_, meta, write_.value(),
                      Uploader::Events{[this, &meta] {
                                           const auto added = catch_up(index_, index_mutex_, meta);
                                           spdlog::info("{} operations received from META", added);
                                           const Lock lock(index_mutex_);
                                           total_.reset();
                                           check_writer(index_, write_->writer);
                                       },
                                       [this](const std::string& reason) { refuse(reason); }});
}

// The index has changed: the free space and the work of the uploader too.
void FileSystemCore::changed() {
    total_.reset();
    if (uploader_) uploader_->wake();
}

std::uint64_t FileSystemCore::used() {
    if (!total_) total_ = index_.total_size();
    auto sum = *total_;
    for (const auto& [ino, node] : nodes_)
        if (node->writing) sum += node->size - node->replaced;
    return sum;
}

// An entry of the index, with what is being written.
Entry FileSystemCore::current(Entry entry) {
    const auto found = nodes_.find(entry.ino);
    if (found != nodes_.end() && found->second->writing) {
        entry.size = found->second->size;
        entry.mtime_ns = found->second->mtime_ns;
    }
    return entry;
}

Result<Entry> FileSystemCore::stat(const TgPath& path) {
    return guard([&]() -> Result<Entry> {
        const Lock lock(index_mutex_);
        auto entry = index_.stat(path);
        if (!entry) return Errc::not_found;
        return current(std::move(*entry));
    });
}

Result<Entry> FileSystemCore::stat(std::int64_t ino) {
    return guard([&]() -> Result<Entry> {
        const Lock lock(index_mutex_);
        auto entry = index_.stat(ino);
        if (!entry) return Errc::not_found;
        return current(std::move(*entry));
    });
}

Result<TgPath> FileSystemCore::path(std::int64_t ino) {
    return guard([&]() -> Result<TgPath> {
        const Lock lock(index_mutex_);
        auto path = index_.path(ino);
        if (!path) return Errc::not_found;
        return std::move(*path);
    });
}

Result<std::vector<Entry>> FileSystemCore::list(const TgPath& folder) {
    return guard([&]() -> Result<std::vector<Entry>> {
        const Lock lock(index_mutex_);
        const auto entry = index_.stat(folder);
        if (!entry) return Errc::not_found;
        if (!entry->directory) return Errc::not_directory;
        auto entries = index_.list(entry->ino);
        for (auto& child : entries) child = current(std::move(child));
        return entries;
    });
}

std::shared_ptr<FileSystemCore::OpenFile> FileSystemCore::find(Handle handle) {
    const std::lock_guard lock(files_mutex_);
    const auto found = files_.find(handle);
    return found == files_.end() ? nullptr : found->second;
}

// `index_mutex_` is held.
Handle FileSystemCore::add(std::shared_ptr<Node> node, bool write) {
    const auto file = std::make_shared<OpenFile>();
    file->node = std::move(node);
    file->write = write;
    const std::lock_guard lock(files_mutex_);
    file->handle = last_handle_ + 1;
    files_.emplace(file->handle, file);
    ++file->node->handles;
    file->node->writers += write;
    return ++last_handle_;
}

std::shared_ptr<FileSystemCore::Node> FileSystemCore::load(const Entry& entry) {
    const auto node = std::make_shared<Node>();
    node->ino = entry.ino;
    node->size = entry.size;
    node->mtime_ns = entry.mtime_ns;
    for (const auto& staged : index_.staged(entry.ino)) {
        if (!staged.complete || !write_) continue;
        node->local = LocalFile(write_->staging() / staged.file, false);
        node->local_name = staged.file;
        return node;
    }
    auto content = index_.file(entry.ino);
    if (!content) throw Error(entry.name + ": version missing from the index");
    std::uint64_t size = 0;
    for (auto& block : content->blocks) {
        size += block.data_size;
        node->ends.push_back(size);
        node->blocks.push_back(std::make_shared<CachedBlock>(
            CachedBlock{std::move(block), content->file_id, static_cast<std::uint32_t>(node->blocks.size()),
                        content->size <= FrameCodec::frame_payload}));
    }
    if (size != content->size) throw Error(entry.name + ": inconsistent size");
    return node;
}

Result<Handle> FileSystemCore::open(const TgPath& path, OpenMode mode) {
    return guard([&]() -> Result<Handle> {
        const Lock lock(index_mutex_);
        const auto entry = index_.stat(path);
        if (!entry) return Errc::not_found;
        if (entry->directory) return Errc::is_directory;
        if (mode == OpenMode::write && !writable_) return Errc::read_only;
        const auto found = nodes_.find(entry->ino);
        const auto node = found != nodes_.end() ? found->second : load(*entry);
        nodes_[entry->ino] = node;
        return add(node, mode == OpenMode::write);
    });
}

Status FileSystemCore::check_parent(const TgPath& path) {
    if (!writable_) return Errc::read_only;
    if (path.names.empty()) return Errc::exists;
    const auto parent = index_.stat(TgPath{{path.names.begin(), path.names.end() - 1}});
    if (!parent) return Errc::not_found;
    if (!parent->directory) return Errc::not_directory;
    return std::nullopt;
}

Result<Handle> FileSystemCore::create(const TgPath& path) {
    return guard([&]() -> Result<Handle> {
        const Lock lock(index_mutex_);
        if (const auto error = check_parent(path)) return *error;
        if (index_.exists(path)) return Errc::exists;
        const auto node = std::make_shared<Node>();
        node->local_name = hex(random_id()) + ".bin";
        const auto file = write_->staging() / node->local_name;
        node->local = LocalFile(file, true);
        node->mtime_ns = now_ns();
        node->writing = true;
        try {
            index_.transaction([&] {
                node->ino = index_.add_unsent(path, random_id(), node->mtime_ns);
                index_.stage({node->local_name, node->ino, false, 0, node->mtime_ns, 0});
            });
        } catch (...) {
            std::error_code ignored;
            fs::remove(file, ignored);
            throw;
        }
        nodes_[node->ino] = node;
        return add(node, true);
    });
}

Result<std::int64_t> FileSystemCore::inode(Handle handle) {
    const auto file = find(handle);
    if (!file) return Errc::bad_handle;
    const Lock lock(index_mutex_);
    return file->node->ino;
}

Result<std::size_t> FileSystemCore::read(Handle handle, std::uint64_t offset, std::span<std::byte> out) {
    return guard([&]() -> Result<std::size_t> {
        const auto file = find(handle);
        if (!file) return Errc::bad_handle;
        auto& node = *file->node;
        {
            const std::shared_lock lock(node.mutex);
            if (node.local) {
                const auto left = node.size - std::min<std::uint64_t>(offset, node.size);
                return node.local.read(offset, out.first(static_cast<std::size_t>(std::min<std::uint64_t>(out.size(), left))));
            }
        }
        std::size_t done = 0;
        while (done < out.size() && offset < node.sent_size()) {
            const auto position = node.locate(offset);
            const auto content = frame(*file, position);
            const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(out.size() - done, position.end - offset));
            std::copy_n(content->begin() + static_cast<std::ptrdiff_t>(offset - position.begin), count,
                        out.begin() + static_cast<std::ptrdiff_t>(done));
            done += count;
            offset += count;
        }
        return done;
    });
}

// Makes `local` a copy that may be written to, with the first `kept` bytes of the file. The mutex of the node is held. What
// was there before stays untouched: it comes back after a sudden stop, and may be on its way to Telegram.
// shortcut: a file closed then written to again is copied each time; keep the same copy until it starts being sent if
// programs that append to large files are too slow.
Status FileSystemCore::prepare(Node& node, std::uint64_t kept) {
    {
        const Lock lock(index_mutex_);
        if (!writable_) return Errc::read_only;
        if (node.ino == 0) return Errc::not_found;
        if (node.writing) return std::nullopt;
        if (!node.local && kept > largest_download) {
            spdlog::error("{}: changing part of a file of more than {} MiB is not possible yet",
                          index_.path(node.ino).value().str(), largest_download >> 20);
            return Errc::not_supported;
        }
        auto& limit = *write_->limit;
        if (limit.used + kept > limit.max_bytes || fs::space(write_->staging()).available < limit.min_disk_free + kept)
            return Errc::no_space;
        limit.used += kept;
    }
    const auto name = hex(random_id()) + ".bin";
    const auto path = write_->staging() / name;
    try {
        LocalFile fresh(path, true);
        if (node.local) {
            Bytes buffer(static_cast<std::size_t>(std::min(kept, copied_at_once)));
            for (std::uint64_t offset = 0; offset < kept; offset += buffer.size()) {
                buffer.resize(static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), kept - offset)));
                if (node.local.read(offset, buffer) != buffer.size()) throw Error("staged file shortened");
                fresh.write(offset, buffer);
            }
        } else {
            std::vector<std::pair<FrameCache::Block, std::uint32_t>> frames;
            for (std::uint64_t offset = 0; offset < kept; offset = node.locate(offset).end)
                frames.emplace_back(*node.locate(offset).block, node.locate(offset).frame);
            cache_.prefetch(frames, 0);
            for (std::uint64_t offset = 0; offset < kept;) {
                const auto position = node.locate(offset);
                const auto content = cache_.read(*position.block, position.frame);
                fresh.write(offset, View(*content).first(static_cast<std::size_t>(std::min(position.end, kept) - offset)));
                offset = position.end;
            }
        }
        const Lock lock(index_mutex_);
        if (node.ino == 0) throw Error("file deleted in the meantime");
        index_.transaction([&] { index_.stage({name, node.ino, false, kept, node.mtime_ns, 0}); });
        node.replaced = node.size;
        node.size = kept;
        node.writing = true;
        node.local = std::move(fresh);
        node.local_name = name;
    } catch (...) {
        write_->limit->used -= kept;
        std::error_code ignored;
        fs::remove(path, ignored);
        throw;
    }
    return std::nullopt;
}

// Reserves the room for a larger size. The mutex of the node is held.
bool FileSystemCore::grow(Node& node, std::uint64_t size) {
    const Lock lock(index_mutex_);
    const auto more = size - node.size;
    auto& limit = *write_->limit;
    if (size < node.size || node.ino == 0) return false;
    const auto total = used();
    if (total > capacity_ || more > capacity_ - total || limit.used + more > limit.max_bytes) return false;
    if (fs::space(write_->staging()).available < limit.min_disk_free + more) return false;
    limit.used += more;
    node.size = size;
    return true;
}

void FileSystemCore::shrink(Node& node, std::uint64_t size) {
    const Lock lock(index_mutex_);
    if (node.ino == 0) return;  // deleted in the meantime, its room is already given back
    write_->limit->used -= node.size - size;
    node.size = size;
}

Result<std::size_t> FileSystemCore::write(Handle handle, std::optional<std::uint64_t> offset, View bytes, bool extend) {
    return guard([&]() -> Result<std::size_t> {
        const auto file = find(handle);
        if (!file || !file->write) return Errc::bad_handle;
        auto& node = *file->node;
        const std::unique_lock lock(node.mutex);
        const auto start = offset.value_or(node.size);
        if (!extend) bytes = bytes.first(static_cast<std::size_t>(std::min<std::uint64_t>(
                         bytes.size(), node.size - std::min<std::uint64_t>(start, node.size))));
        if (bytes.empty()) return std::size_t{0};
        if (const auto error = prepare(node, node.size)) return *error;
        const std::uint64_t before = node.size;
        if (start > std::numeric_limits<std::int64_t>::max() - bytes.size()) return Errc::no_space;
        if (start + bytes.size() > before && !grow(node, start + bytes.size())) return Errc::no_space;
        try {
            node.local.write(start, bytes);
        } catch (...) {
            shrink(node, before);
            throw;
        }
        node.mtime_ns = now_ns();
        return bytes.size();
    });
}

Status FileSystemCore::resize(Handle handle, std::uint64_t size) {
    return guard([&]() -> Status {
        const auto file = find(handle);
        if (!file || !file->write) return Errc::bad_handle;
        auto& node = *file->node;
        const std::unique_lock lock(node.mutex);
        if (size == node.size) return std::nullopt;
        if (const auto error = prepare(node, std::min<std::uint64_t>(size, node.size))) return error;
        const std::uint64_t before = node.size;
        if (size > before && !grow(node, size)) return Errc::no_space;
        try {
            node.local.resize(size);
        } catch (...) {
            shrink(node, std::min(before, size));
            throw;
        }
        if (size < before) shrink(node, size);
        node.mtime_ns = now_ns();
        return std::nullopt;
    });
}

Status FileSystemCore::sync(Handle handle) {
    return guard([&]() -> Status {
        const auto file = find(handle);
        if (!file) return Errc::bad_handle;
        const std::shared_lock lock(file->node->mutex);
        if (file->node->writing) file->node->local.flush();
        return std::nullopt;
    });
}

void FileSystemCore::close(Handle handle) {
    std::shared_ptr<OpenFile> file;
    {
        const std::lock_guard lock(files_mutex_);
        const auto found = files_.find(handle);
        if (found == files_.end()) return;
        file = std::move(found->second);
        files_.erase(found);
    }
    cache_.cancel(handle);
    auto& node = *file->node;
    bool last_writer = false;
    {
        const Lock lock(index_mutex_);
        --node.handles;
        node.writers -= file->write;
        last_writer = node.writers == 0;
    }
    if (last_writer && node.writing) finish(node);
    const Lock lock(index_mutex_);
    // If it could not be finished, the node stays: its contents are still there, and the next close tries again.
    if (node.handles == 0 && !node.writing && node.ino != 0) nodes_.erase(node.ino);
}

// No program writes to the file any more: its contents become the ones to send.
void FileSystemCore::finish(Node& node) {
    std::vector<StagedFile> previous;
    try {
        const std::unique_lock lock(node.mutex);
        if (!node.writing) return;
        node.local.resize(node.size);  // a failed write may have left more
        node.local.flush();
        const Lock index_lock(index_mutex_);
        if (node.ino != 0) {
            previous = index_.staged(node.ino);
            const auto ready = now_ns() + std::chrono::nanoseconds(write_->quiet).count();
            index_.transaction([&] { index_.complete_staged({node.local_name, node.ino, true, node.size, node.mtime_ns, ready}); });
            changed();
        }
        node.writing = false;
    } catch (const std::exception& error) {
        spdlog::error("closing a file: {}. It will be tried again", error.what());
        return;
    }
    for (const auto& file : previous) {
        if (!file.complete) continue;
        std::error_code ignored;  // a file left behind is deleted at the next start
        fs::remove(write_->staging() / file.file, ignored);
        write_->limit->used -= file.size;
    }
}

// Forgets a file that left the tree. Its open handles keep reading. `index_mutex_` is held.
void FileSystemCore::detach(std::int64_t ino) {
    const auto found = nodes_.find(ino);
    if (found == nodes_.end()) return;
    found->second->ino = 0;
    found->second->writing = false;
    nodes_.erase(found);
}

Status FileSystemCore::make_folder(const TgPath& path) {
    return guard([&]() -> Status {
        const Lock lock(index_mutex_);
        if (const auto error = check_parent(path)) return error;
        if (index_.exists(path)) return Errc::exists;
        index_.transaction([&] { record(index_, "mkdir", path, "", write_->writer); });
        changed();
        return std::nullopt;
    });
}

Status FileSystemCore::rename(const TgPath& from, const TgPath& to, bool replace) {
    return guard([&]() -> Status {
        std::vector<StagedFile> dropped;
        {
            const Lock lock(index_mutex_);
            if (const auto error = check_parent(to)) return error;
            if (from.names.empty()) return Errc::not_supported;
            const auto source = index_.stat(from);
            if (!source) return Errc::not_found;
            for (auto above = to; !above.names.empty();) {
                above.names.pop_back();
                if (index_.stat(above)->ino == source->ino) return Errc::not_supported;  // a folder inside itself
            }
            auto target = index_.stat(to);
            if (target && target->ino == source->ino) target.reset();
            if (target && (!replace || target->directory || source->directory)) return Errc::exists;

            if (target) {
                for (auto& staged : index_.staged(target->ino)) {
                    // Nothing else knows the size of contents being written.
                    if (!staged.complete) staged.size = nodes_.at(target->ino)->size;
                    dropped.push_back(std::move(staged));
                }
                detach(target->ino);
            }
            const bool unsent = !source->directory && !index_.sent(source->ino);
            // The file already sent stays on META until the new contents are there too: they become its next generation.
            const bool next_generation = unsent && target && index_.sent(target->ino);
            index_.transaction([&] {
                if (next_generation) {
                    index_.move_staged(source->ino, target->ino);
                    index_.remove_unsent(source->ino);
                } else if (unsent) {
                    if (target) index_.remove_unsent(target->ino);
                    index_.move_unsent(source->ino, to);
                } else {
                    record(index_, "rename", from, std::format(R"(,"to":"{}")", to.str()), write_->writer);
                }
            });
            if (const auto node = nodes_.find(source->ino); next_generation && node != nodes_.end()) {
                node->second->ino = target->ino;
                node->second->replaced = index_.stat(target->ino)->size;
                nodes_[target->ino] = std::move(node->second);
                nodes_.erase(node);
            }
            changed();
        }
        for (const auto& file : dropped) {
            std::error_code ignored;
            fs::remove(write_->staging() / file.file, ignored);
            write_->limit->used -= file.size;
        }
        return std::nullopt;
    });
}

Status FileSystemCore::check_removal(const TgPath& path) {
    if (!writable_) return Errc::read_only;
    if (path.names.empty()) return Errc::not_supported;
    const auto entry = index_.stat(path);
    if (!entry) return Errc::not_found;
    if (entry->directory && !index_.list(entry->ino).empty()) return Errc::not_empty;
    return std::nullopt;
}

Status FileSystemCore::can_remove(const TgPath& path) {
    return guard([&]() -> Status {
        const Lock lock(index_mutex_);
        return check_removal(path);
    });
}

Status FileSystemCore::remove(const TgPath& path) {
    return guard([&]() -> Status {
        std::vector<StagedFile> dropped;
        {
            const Lock lock(index_mutex_);
            if (const auto error = check_removal(path)) return error;
            const auto entry = index_.stat(path).value();
            for (auto& staged : index_.staged(entry.ino)) {
                if (!staged.complete) staged.size = nodes_.at(entry.ino)->size;
                dropped.push_back(std::move(staged));
            }
            index_.transaction([&] {
                if (!entry.directory && !index_.sent(entry.ino)) index_.remove_unsent(entry.ino);
                else record(index_, "delete", path, "", write_->writer);
            });
            detach(entry.ino);
            changed();
        }
        for (const auto& file : dropped) {
            std::error_code ignored;
            fs::remove(write_->staging() / file.file, ignored);
            write_->limit->used -= file.size;
        }
        return std::nullopt;
    });
}

Status FileSystemCore::set_mtime(std::int64_t ino, std::int64_t mtime_ns) {
    return guard([&]() -> Status {
        const Lock lock(index_mutex_);
        if (!writable_) return Errc::read_only;
        const auto entry = index_.stat(ino);
        if (!entry) return Errc::not_found;
        if (const auto node = nodes_.find(ino); node != nodes_.end() && node->second->writing) {
            node->second->mtime_ns = mtime_ns;
        } else if (!index_.staged(ino).empty()) {
            index_.set_staged_mtime(ino, mtime_ns);
        } else if (entry->mtime_ns != mtime_ns && ino != 1) {
            index_.transaction([&] {
                record(index_, "setattr", index_.path(ino).value(), std::format(R"(,"mtime_ns":{})", mtime_ns), write_->writer);
            });
            changed();
        }
        return std::nullopt;
    });
}

Result<std::uint64_t> FileSystemCore::stored() {
    return guard([&]() -> Result<std::uint64_t> {
        const Lock lock(index_mutex_);
        return used();
    });
}

FileSystemCore::Waiting FileSystemCore::waiting() {
    Waiting waiting;
    try {
        const Lock lock(index_mutex_);
        for (const auto& file : index_.staged()) {
            ++waiting.files;
            waiting.bytes += file.complete ? file.size : 0;
        }
        waiting.operations = index_.pending_count();
        waiting.problem = refusal_;
    } catch (const std::exception& error) {
        waiting.problem = error.what();
    }
    if (waiting.problem.empty() && uploader_) waiting.problem = uploader_->error();
    return waiting;
}

// Returns a frame, and requests the next ones if the read is sequential.
FrameCache::Frame FileSystemCore::frame(OpenFile& file, const Position& position) {
    std::uint32_t ahead = 0;
    bool jumped = false;
    {
        const std::lock_guard lock(file.mutex);
        if (position.begin == file.begin) {
            if (file.frame) return file.frame;
        } else {
            jumped = position.begin != file.end;
            file.run = jumped ? 1 : file.run + 1;
            if (jumped) file.window = 0;
            if (file.run >= frames_before_prefetch)
                file.window = std::min(file.window == 0 ? first_window : file.window * 2, prefetch_frames_);
            ahead = file.window;
            file.begin = position.begin;
            file.end = position.end;
            file.frame = nullptr;
        }
    }
    if (jumped) cache_.cancel(file.handle);
    if (ahead > 0) {
        std::vector<std::pair<FrameCache::Block, std::uint32_t>> frames;
        for (auto next = position.end; frames.size() < ahead && next < file.node->sent_size();) {
            const auto following = file.node->locate(next);
            frames.emplace_back(*following.block, following.frame);
            next = following.end;
        }
        cache_.prefetch(frames, file.handle);
    }
    auto content = cache_.read(*position.block, position.frame);
    const std::lock_guard lock(file.mutex);
    if (file.begin == position.begin) file.frame = content;
    return content;
}

}  // namespace tgdisk
