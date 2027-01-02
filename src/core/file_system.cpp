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
constexpr int files_before_prefetch = 3;
constexpr std::int64_t files_ahead = 8;
// Explorer reads the beginning of each video of a folder for its thumbnail: the next ones must not come for nothing.
constexpr std::uint64_t largest_file_ahead = largest_group * FrameCodec::frame_payload;
constexpr std::size_t known_walks = 8;  // several programs, or several folders, at once
constexpr std::uint64_t copied_at_once = 1 << 20;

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

// Ends the name of the staged files that Windows would have deleted, which recover() therefore does not keep.
constexpr std::string_view temporary_suffix = ".tmp";

// Whether a file has another version than the one being written.
bool has_older(Index& index, std::int64_t ino) { return index.sent(ino) || index.staged(ino).size() > 1; }

}  // namespace

// What the handles of a file share. `parts` tells which bytes are in `local`, and which in `sent`.
struct FileSystemCore::Node {
    // Guarded by index_mutex_.
    std::int64_t ino = 0;  // 0 once deleted
    int handles = 0;
    int writers = 0;
    bool temporary = false;
    std::uint64_t replaced = 0;  // while `writing`, size the index still counts for this file
    std::uint64_t room = 0;      // while `writing`, bytes counted in the staging

    // Written with both mutexes held, except `mtime_ns`.
    std::atomic<std::uint64_t> size = 0;
    std::atomic<bool> writing = false;  // `local` is not complete yet
    std::atomic<std::int64_t> mtime_ns = 0;

    std::shared_mutex mutex;  // guards what follows
    LocalFile local;          // closed if the whole file is in `sent`, or if it cannot be opened
    StagedFile parts;         // what goes to the index, except the size and the date, which are above
    std::uint64_t written = 0;  // where what programs wrote ends: the size may have been announced before the contents

    CachedFile sent;  // never changes
};

struct FileSystemCore::OpenFile {
    Handle handle;
    std::shared_ptr<Node> node;
    bool write;
    std::atomic<bool> begun = false;  // its beginning was read
    std::atomic<bool> dated = false;  // the program chose the date: what it writes next through this handle keeps it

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
          try {
              index_.set_frame_hashes(uid, hashes);
          } catch (const Error& error) {
              // They will only be downloaded again at the next opening.
              spdlog::warn("hashes of a block not kept: {}", error.what());
          }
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
    for (const auto& [ino, node] : nodes_)
        if (node->writing) guard([&] { return finish_at_unmount(*node); });
}

// Last chance for the files closed while the drive was full or failing, and for the new ones that programs still have open:
// nothing else holds what they wrote. If there is an older version, recover() brings it back next to the one being written.
Status FileSystemCore::finish_at_unmount(Node& node) {
    if (node.writers > 0) {
        const Lock lock(index_mutex_);
        if (node.temporary || node.written == 0 || has_older(index_, node.ino)) return std::nullopt;
        if (node.written < node.size) {
            // Explorer announces the size before copying: this copy is not finished, and must not look like it is.
            const auto path = index_.path(node.ino).value(), kept = index_.free_path(path, true);
            index_.transaction([&] { index_.move_unsent(node.ino, kept); });
            node.size = node.written;
            spdlog::warn("the copy of {} was not finished: kept as {}", path.str(), kept.str());
        }
    }
    finish(node);
    return std::nullopt;
}

// After a stop, sudden or not. What programs wrote is never deleted, whether they closed the file or not.
void FileSystemCore::recover() {
    const auto staging = write_->staging();
    set_aside_nameless(index_, staging);
    fs::remove_all(write_->folder / "upload");
    fs::create_directories(write_->folder / "upload");
    fs::create_directories(staging);
    index_.unstage_published();  // their files are deleted below
    make_private(staging);  // contents of the user's files
    make_private(write_->folder / "upload");

    const auto rows = index_.staged();
    for (const auto& row : rows) {
        const auto file = staging / row.file;
        const auto path = index_.path(row.ino).value();
        const auto size = fs::exists(file) ? fs::file_size(file) : 0;
        if (row.complete && fs::exists(file)) {
            write_->limit->used += row.staged_bytes(0, row.size);
            continue;
        }
        std::optional<std::uint64_t> written;
        try {
            written = LocalFile(file, false).written();
        } catch (const std::system_error&) {
            // Missing, or held by another program.
        }
        auto copy = row;
        copy.complete = true;
        copy.base_size = std::min(row.base_size, size);
        copy.size = std::max(copy.base_size, written.value_or(size));
        copy.ready_ns = 0;
        const auto room = copy.staged_bytes(0, copy.size);  // nothing if no program had the time to write
        index_.transaction([&] {
            const bool older = has_older(index_, row.ino);
            if (!row.complete && room > 0 && (older || !row.file.ends_with(temporary_suffix))) {
                auto kept = path;
                if (older) {
                    // The previous version comes back, next to what was being written.
                    kept = index_.free_path(path, true);
                    copy.ino = index_.add_unsent(kept, random_id(), row.mtime_ns);
                } else if (written != size) {
                    // A copy that was not finished must not look like it is, as in finish_at_unmount().
                    kept = index_.free_path(path, true);
                    index_.move_unsent(row.ino, kept);
                }
                index_.update_staged(copy);
                write_->limit->used += room;
                spdlog::warn("{} was being written during the stop: kept as {}", path.str(), kept.str());
                return;
            }
            index_.unstage(row.file);
            if (!older) index_.remove_unsent(row.ino);
            if (row.complete) {
                spdlog::error("{}: its contents are missing from {}", path.str(), utf8(staging));
            } else {
                spdlog::warn("{} was open during the stop, with nothing to keep", path.str());
            }
        });
        std::error_code ignored;
        fs::resize_file(file, copy.size, ignored);  // gives back the room that was only announced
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
    uploader_.emplace(index_, index_mutex_, cache_, data_, meta, write_.value(),
                      Uploader::Events{[this, &meta] {
                                           const auto added = catch_up(index_, index_mutex_, meta);
                                           spdlog::info("{} operations received from META", added);
                                           const Lock lock(index_mutex_);
                                           total_.reset();
                                           // What is open may have been replaced, and its inode given to another file. Handles
                                           // keep what they opened, and the next openings read the index.
                                           for (auto next = nodes_.begin(); added > 0 && next != nodes_.end();) {
                                               const auto [ino, node] = *next++;
                                               if (node->parts.file.empty()) detach(ino);
                                           }
                                           check_writer(index_, write_->writer);
                                       },
                                       [this](const std::string& reason) { refuse(reason); }});
}

// The index has changed: the work of the uploader too, and the free space if the files concerned went from `before` bytes to
// `after`.
void FileSystemCore::changed(std::uint64_t before, std::uint64_t after) {
    if (total_) *total_ += after - before;
    if (uploader_) uploader_->wake();
}

std::uint64_t FileSystemCore::used() {
    if (!total_) total_ = index_.total_size();
    auto sum = *total_;
    for (const auto& [ino, node] : nodes_)
        if (node->writing) sum += node->size - node->replaced;
    return sum;
}

// Bytes that contents take in the staging. The index only knows it once they are complete.
std::uint64_t FileSystemCore::room(const StagedFile& staged) {
    return staged.complete ? staged.staged_bytes(0, staged.size) : nodes_.at(staged.ino)->room;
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
        try {
            node->local = LocalFile(write_->staging() / staged.file, false);
        } catch (const std::system_error& error) {
            // Deleting or renaming it, or saving it again, does not need its contents. Anything else fails.
            spdlog::warn("{} cannot be read: {}", entry.name, error.what());
        }
        node->parts = staged;
        node->sent = CachedFile(index_.staged_base(staged.file));
        if (node->sent.size() < staged.base_size) throw Error(entry.name + ": inconsistent size");
        return node;
    }
    auto content = index_.file(entry.ino);
    if (!content) throw Error(entry.name + ": version missing from the index");
    node->parts.base_size = content->size;
    node->sent = CachedFile(std::move(*content));
    if (node->sent.size() != node->parts.base_size) throw Error(entry.name + ": inconsistent size");
    return node;
}

Result<Handle> FileSystemCore::open(const TgPath& path, OpenMode mode, bool contents) {
    return guard([&]() -> Result<Handle> {
        const Lock lock(index_mutex_);
        const auto entry = index_.stat(path);
        if (!entry) return Errc::not_found;
        if (entry->directory) return Errc::is_directory;
        if (mode == OpenMode::write && !writable_) return Errc::read_only;
        const auto found = nodes_.find(entry->ino);
        const auto node = found != nodes_.end() ? found->second : load(*entry);
        if (contents && !node->local && !node->parts.file.empty()) return Errc::io;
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

Result<Handle> FileSystemCore::create(const TgPath& path, bool temporary) {
    return guard([&]() -> Result<Handle> {
        const Lock lock(index_mutex_);
        if (const auto error = check_parent(path)) return *error;
        if (index_.exists(path)) return Errc::exists;
        const auto node = std::make_shared<Node>();
        node->parts.file = hex(random_id()).append(temporary ? temporary_suffix : ".bin");
        const auto file = write_->staging() / node->parts.file;
        node->local = LocalFile(file, true);
        node->mtime_ns = now_ns();
        node->writing = true;
        node->temporary = temporary;
        try {
            index_.transaction([&] {
                node->ino = index_.add_unsent(path, random_id(), node->mtime_ns);
                index_.stage({node->parts.file, node->ino, false, 0, node->mtime_ns, 0});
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
        if (offset == 0 && !file->begun.exchange(true)) follow(node);
        std::size_t done = 0;
        while (done < out.size()) {
            StagedFile::Part part{};
            std::uint64_t needed = 0;
            {
                const std::shared_lock lock(node.mutex);
                if (offset >= node.size) break;
                part = node.parts.part(offset, offset + std::min<std::uint64_t>(out.size() - done, node.size - offset));
                needed = node.parts.base_size;
                if (part.staged) {
                    const auto count = node.local.read(offset, out.subspan(done, static_cast<std::size_t>(part.end - offset)));
                    if (count == 0) break;
                    done += count;
                    offset += count;
                    continue;
                }
            }
            // The download does not hold the lock: what was sent does not change.
            const auto position = node.sent.locate(offset);
            const auto content = frame(*file, position, needed);
            const auto count = static_cast<std::size_t>(std::min(part.end, position.end) - offset);
            std::copy_n(content->begin() + static_cast<std::ptrdiff_t>(offset - position.begin), count,
                        out.begin() + static_cast<std::ptrdiff_t>(done));
            done += count;
            offset += count;
        }
        return done;
    });
}

// Makes `local` a copy that may be written to, with the first `kept` bytes of the file. Those already sent stay where they
// are, and nothing is downloaded. The mutex of the node is held. What was there before stays untouched: it comes back after a
// sudden stop, and may be on its way to Telegram.
// shortcut: a file closed then written to again is copied each time; keep the same copy until it starts being sent if
// programs that append to large files are too slow.
Status FileSystemCore::prepare(Node& node, std::uint64_t kept) {
    std::uint64_t room = 0;
    {
        const Lock lock(index_mutex_);
        if (!writable_) return Errc::read_only;
        if (node.ino == 0) return Errc::not_found;
        if (node.writing) return std::nullopt;
        room = node.parts.staged_bytes(0, kept);
        auto& limit = *write_->limit;
        if (limit.used + room > limit.max_bytes || fs::space(write_->staging()).available < limit.min_disk_free + room)
            return Errc::no_space;
        limit.used += room;
    }
    auto parts = node.parts;
    parts.file = hex(random_id()) + ".bin";
    parts.complete = false;
    parts.size = kept;
    parts.ready_ns = 0;
    parts.seq = 0;
    parts.base_size = std::min(parts.base_size, kept);
    const auto path = write_->staging() / parts.file;
    try {
        LocalFile fresh(path, true);
        if (parts.base_size > 0) fresh.make_sparse();
        fresh.resize(kept);
        Bytes buffer;
        for (std::uint64_t offset = 0; offset < kept;) {
            const auto part = parts.part(offset, std::min(kept, offset + copied_at_once));
            if (part.staged) {
                buffer.resize(static_cast<std::size_t>(part.end - offset));
                if (node.local.read(offset, buffer) != buffer.size()) throw Error("staged file shortened");
                fresh.write(offset, buffer);
            }
            offset = part.end;
        }
        const Lock lock(index_mutex_);
        if (node.ino == 0) throw Error("file deleted in the meantime");
        parts.ino = node.ino;
        parts.mtime_ns = node.mtime_ns;
        index_.transaction([&] { index_.stage(parts, parts.base_size > 0 ? node.sent.file() : File{}); });
        node.replaced = node.size;
        node.room = room;
        node.size = kept;
        node.writing = true;
        node.local = std::move(fresh);
        node.parts = std::move(parts);
    } catch (...) {
        write_->limit->used -= room;
        std::error_code ignored;
        fs::remove(path, ignored);
        throw;
    }
    return std::nullopt;
}

// Reserves the room for a larger size, and for `taken` bytes that so far are only in `sent`. The mutex of the node is held.
bool FileSystemCore::grow(Node& node, std::uint64_t size, std::uint64_t taken) {
    const Lock lock(index_mutex_);
    const auto more = size - node.size;
    auto& limit = *write_->limit;
    if (size < node.size || node.ino == 0) return false;
    const auto total = used();
    if (total > capacity_ || more > capacity_ - total || limit.used + more + taken > limit.max_bytes) return false;
    if (fs::space(write_->staging()).available < limit.min_disk_free + more + taken) return false;
    limit.used += more + taken;
    node.room += more + taken;
    node.size = size;
    return true;
}

// Gives back what `parts` does not use with this size.
void FileSystemCore::shrink(Node& node, std::uint64_t size) {
    const Lock lock(index_mutex_);
    if (node.ino == 0) return;  // deleted in the meantime, its room is already given back
    const auto room = node.parts.staged_bytes(0, size);
    write_->limit->used -= node.room - room;
    node.room = room;
    node.size = size;
}

// Brings to `local` the bytes of this range that are only in `sent`. Until `parts` says so, nobody reads them there.
void FileSystemCore::complete(Node& node, std::uint64_t begin, std::uint64_t end) {
    Bytes buffer;
    while (begin < end) {
        const auto part = node.parts.part(begin, end);
        if (!part.staged) {
            buffer.resize(static_cast<std::size_t>(part.end - begin));
            node.sent.read(cache_, begin, buffer);
            node.local.write(begin, buffer);
        }
        begin = part.end;
    }
}

// Changes `parts`, in the index first: after a sudden stop, it must still tell what was written.
void FileSystemCore::keep_parts(Node& node, StagedFile parts) {
    const Lock lock(index_mutex_);
    parts.ino = node.ino;  // it may have replaced another file
    if (node.ino != 0) index_.update_staged(parts);
    node.parts = std::move(parts);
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
        const auto end = start + bytes.size();
        // Frames of the version already sent that this changes: from now on they are in `local`.
        constexpr std::uint64_t payload = FrameCodec::frame_payload;
        const auto last = std::min(node.parts.base_size, (end + payload - 1) / payload * payload);
        const auto first = std::min(last, start / payload * payload);
        const auto taken = start < last ? last - first - node.parts.staged_bytes(first, last) : 0;
        if ((end > before || taken > 0) && !grow(node, std::max(before, end), taken)) return Errc::no_space;
        try {
            if (taken > 0) {
                complete(node, first, start);
                complete(node, end, last);
            }
            node.local.write(start, bytes);
            if (taken > 0) {
                auto parts = node.parts;
                parts.add_frames(first, last);
                keep_parts(node, std::move(parts));
            }
        } catch (...) {
            shrink(node, before);
            throw;
        }
        node.written = std::max(node.written, end);
        if (!file->dated) node.mtime_ns = now_ns();
        return bytes.size();
    });
}

Status FileSystemCore::make_writable(Handle handle) {
    return guard([&]() -> Status {
        const auto file = find(handle);
        if (!file) return Errc::bad_handle;
        const Lock lock(index_mutex_);
        if (!writable_) return Errc::read_only;
        file->node->writers += !file->write;
        file->write = true;
        return std::nullopt;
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
        if (size > before && !grow(node, size, 0)) return Errc::no_space;
        try {
            node.local.resize(size);
        } catch (...) {
            shrink(node, std::min(before, size));
            throw;
        }
        if (size < node.parts.base_size) {
            // What is beyond must not come back if the file grows again.
            auto parts = node.parts;
            parts.base_size = size;
            keep_parts(node, std::move(parts));
        }
        if (size < before) shrink(node, size);
        node.written = std::min(node.written, size);
        if (!file->dated) node.mtime_ns = now_ns();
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
    if (node.handles != 0 || node.writing) return;
    // Another close may have removed it already, and the file may be open again with a new node, which must stay.
    if (const auto found = nodes_.find(node.ino); found != nodes_.end() && found->second == file->node) nodes_.erase(found);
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
            auto done = node.parts;
            done.ino = node.ino;
            done.complete = true;
            done.size = node.size;
            done.mtime_ns = node.mtime_ns;
            done.ready_ns = ready;
            index_.transaction([&] { index_.complete_staged(done); });
            changed(node.replaced, node.size);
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
        write_->limit->used -= file.staged_bytes(0, file.size);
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
                    staged.size = room(staged);  // all that is needed below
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
                    // The file keeps its identity, but takes the new name, whose case may differ.
                    if (target->name != to.names.back())
                        record(index_, "rename", to, std::format(R"(,"to":"{}")", to.str()), write_->writer);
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
            changed(source->size + (target ? target->size : 0), index_.stat(to)->size);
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
                staged.size = room(staged);  // all that is needed below
                dropped.push_back(std::move(staged));
            }
            index_.transaction([&] {
                if (!entry.directory && !index_.sent(entry.ino)) index_.remove_unsent(entry.ino);
                else record(index_, "delete", path, "", write_->writer);
            });
            detach(entry.ino);
            changed(entry.size, 0);
        }
        for (const auto& file : dropped) {
            std::error_code ignored;
            fs::remove(write_->staging() / file.file, ignored);
            write_->limit->used -= file.size;
        }
        return std::nullopt;
    });
}

Status FileSystemCore::set_mtime(std::int64_t ino, std::int64_t mtime_ns, Handle handle) {
    return guard([&]() -> Status {
        const auto file = find(handle);
        const Lock lock(index_mutex_);
        if (!writable_) return Errc::read_only;
        const auto entry = index_.stat(ino);
        if (!entry) return Errc::not_found;
        if (file) file->dated = true;
        const auto node = nodes_.find(ino);
        if (node != nodes_.end()) node->second->mtime_ns = mtime_ns;
        if (node != nodes_.end() && node->second->writing) return std::nullopt;
        if (entry->mtime_ns != mtime_ns && ino != 1) {
            index_.transaction([&] {
                index_.set_staged_mtime(ino, mtime_ns);  // contents not sent yet will be published with this date
                if (std::ranges::all_of(index_.staged(ino), [](const StagedFile& file) { return file.seq != 0; }))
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
            waiting.bytes += file.complete ? room(file) : 0;
        }
        waiting.operations = index_.pending_count();
        waiting.problem = refusal_;
    } catch (const std::exception& error) {
        waiting.problem = error.what();
    }
    if (waiting.problem.empty() && uploader_) waiting.problem = uploader_->error();
    return waiting;
}

// A program begins to read this file. If it is going through the folder, requests the next files: for small ones, most of the time
// goes in waiting for the answer of Telegram, which several files can do together.
void FileSystemCore::follow(const Node& node) try {
    std::vector<std::pair<FrameCache::Block, std::uint32_t>> frames;
    {
        const Lock lock(index_mutex_);
        const auto ino = node.ino;
        if (ino == 0 || std::ranges::find(walks_, ino, &Walk::last) != walks_.end()) return;
        Walk walk{ino, 0, 1};
        if (const auto known = std::ranges::find(walks_, ino, &Walk::next); known != walks_.end()) {
            walk.run = known->run + 1;
            walks_.erase(known);
        }
        const auto files = index_.files_after(ino, walk.run < files_before_prefetch ? 1 : files_ahead);
        if (files.empty()) return;
        walk.next = files.front();
        walks_.push_back(walk);
        if (walks_.size() > known_walks) walks_.pop_front();
        if (walk.run < files_before_prefetch) return;
        for (const auto next : files) {
            if (frames.size() >= prefetch_frames_) break;
            if (!index_.staged(next).empty()) continue;  // it is on this computer
            auto contents = index_.file(next);
            if (!contents) continue;
            const CachedFile sent(std::move(*contents));
            if (sent.size() > largest_file_ahead) continue;
            for (std::uint64_t offset = 0; offset < sent.size() && frames.size() < prefetch_frames_;) {
                const auto position = sent.locate(offset);
                frames.emplace_back(*position.block, position.frame);
                offset = position.end;
            }
        }
    }
    cache_.prefetch(frames, 0);  // on behalf of no handle: this one closes before the next file is read
} catch (const std::exception& error) {
    spdlog::warn("next files of the folder not read ahead: {}", error.what());  // the file itself is fine
}

// Returns a frame, and requests the next ones if the read is sequential. Those from `needed` are of no use any more.
FrameCache::Frame FileSystemCore::frame(OpenFile& file, const CachedFile::Position& position, std::uint64_t needed) {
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
        for (auto next = position.end; frames.size() < ahead && next < needed;) {
            const auto following = file.node->sent.locate(next);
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
