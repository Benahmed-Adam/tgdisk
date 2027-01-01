#include "core/file_system.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <limits>

#include "codec/block.hpp"
#include "meta/journal.hpp"

namespace tgfs {
namespace {

constexpr int frames_before_prefetch = 3;
constexpr std::uint32_t first_window = 4;

// Aucune exception ne doit traverser le pilote du disque.
template <class Work>
auto guard(Work work) -> decltype(work()) {
    try {
        return work();
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return Errc::io;
    }
}

}  // namespace

// Trame qui contient un octet donné. `begin` et `end` sont comptés depuis le début du fichier.
struct FileSystemCore::Position {
    const FrameCache::Block* block;
    std::uint32_t frame;
    std::uint64_t begin;
    std::uint64_t end;
};

struct FileSystemCore::OpenFile {
    Handle handle;
    std::uint64_t size = 0;
    std::vector<FrameCache::Block> blocks;
    std::vector<std::uint64_t> ends;  // fin de chaque bloc dans le fichier

    std::mutex mutex;  // protège ce qui suit
    std::uint64_t begin = std::numeric_limits<std::uint64_t>::max();  // dernière trame lue
    std::uint64_t end = 0;
    FrameCache::Frame frame;  // son contenu : une application lit souvent par petits morceaux
    int run = 0;              // trames lues dans l'ordre
    std::uint32_t window = 0;  // trames demandées d'avance

    Position locate(std::uint64_t offset) const {
        const auto i = static_cast<std::size_t>(std::ranges::upper_bound(ends, offset) - ends.begin());
        const auto start = i == 0 ? 0 : ends[i - 1];
        const auto frame_index = (offset - start) / FrameCodec::frame_payload;
        const auto first = start + frame_index * FrameCodec::frame_payload;
        return {&blocks[i], static_cast<std::uint32_t>(frame_index), first,
                std::min(first + FrameCodec::frame_payload, ends[i])};
    }
};

FileSystemCore::FileSystemCore(Index& index, BlockStore& data, CacheOptions cache, std::uint32_t prefetch_frames)
    : index_(index), prefetch_frames_(prefetch_frames), cache_(data, std::move(cache), [this](const BlockUid& uid, View hashes) {
          const std::lock_guard lock(index_mutex_);
          index_.set_frame_hashes(uid, hashes);
      }) {}

Result<Entry> FileSystemCore::stat(const TgPath& path) {
    return guard([&]() -> Result<Entry> {
        const std::lock_guard lock(index_mutex_);
        auto entry = index_.stat(path);
        if (!entry) return Errc::not_found;
        return std::move(*entry);
    });
}

Result<std::vector<Entry>> FileSystemCore::list(const TgPath& folder) {
    return guard([&]() -> Result<std::vector<Entry>> {
        const std::lock_guard lock(index_mutex_);
        const auto entry = index_.stat(folder);
        if (!entry) return Errc::not_found;
        if (!entry->directory) return Errc::not_directory;
        return index_.list(folder);
    });
}

Result<Handle> FileSystemCore::open(const TgPath& path, OpenMode mode) {
    return guard([&]() -> Result<Handle> {
        std::optional<File> content;
        {
            const std::lock_guard lock(index_mutex_);
            const auto entry = index_.stat(path);
            if (!entry) return Errc::not_found;
            if (entry->directory) return Errc::is_directory;
            if (mode == OpenMode::write) return Errc::read_only;
            content = index_.file(path);
        }
        if (!content) throw Error(path.str() + " : version absente de l'index");
        const auto file = std::make_shared<OpenFile>();
        for (auto& block : content->blocks) {
            file->size += block.data_size;
            file->ends.push_back(file->size);
            file->blocks.push_back(std::make_shared<CachedBlock>(
                CachedBlock{std::move(block), content->file_id, static_cast<std::uint32_t>(file->blocks.size()),
                            content->size <= FrameCodec::frame_payload}));
        }
        if (file->size != content->size) throw Error(path.str() + " : taille incohérente");
        const std::lock_guard lock(files_mutex_);
        file->handle = ++last_handle_;
        files_.emplace(file->handle, file);
        return file->handle;
    });
}

Result<std::size_t> FileSystemCore::read(Handle handle, std::uint64_t offset, std::span<std::byte> out) {
    return guard([&]() -> Result<std::size_t> {
        std::shared_ptr<OpenFile> file;
        {
            const std::lock_guard lock(files_mutex_);
            const auto found = files_.find(handle);
            if (found == files_.end()) return Errc::bad_handle;
            file = found->second;
        }
        std::size_t done = 0;
        while (done < out.size() && offset < file->size) {
            const auto position = file->locate(offset);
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

void FileSystemCore::close(Handle handle) {
    {
        const std::lock_guard lock(files_mutex_);
        files_.erase(handle);
    }
    cache_.cancel(handle);
}

Result<std::uint64_t> FileSystemCore::stored() {
    return guard([&]() -> Result<std::uint64_t> {
        const std::lock_guard lock(index_mutex_);
        return index_.total_size();
    });
}

std::int64_t FileSystemCore::catch_up(MetaLog& meta) { return tgfs::catch_up(index_, index_mutex_, meta); }

// Renvoie une trame, et demande les suivantes si la lecture est suivie.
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
        for (auto next = position.end; frames.size() < ahead && next < file.size;) {
            const auto following = file.locate(next);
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

}  // namespace tgfs
