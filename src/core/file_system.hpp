#pragma once

#include <span>
#include <unordered_map>
#include <variant>

#include "cache/frame_cache.hpp"

namespace tgdisk {

// Errors of the core. The disk adapter converts them to NTSTATUS.
enum class Errc { not_found, not_directory, is_directory, read_only, bad_handle, io };

template <class T>
class Result {
public:
    Result(T value) : content_(std::move(value)) {}
    Result(Errc error) : content_(error) {}

    explicit operator bool() const { return content_.index() == 0; }
    const T& operator*() const { return std::get<0>(content_); }
    const T* operator->() const { return &std::get<0>(content_); }
    Errc error() const { return std::get<1>(content_); }

private:
    std::variant<T, Errc> content_;
};

enum class OpenMode { read, write };
using Handle = std::uint64_t;

// What the disk adapter shows, read-only. Unless stated otherwise, no method throws. All of them accept several threads
// at once. As long as this object exists, it alone uses `index` and `data`.
class FileSystemCore {
public:
    // `prefetch_frames`: largest number of frames read ahead.
    FileSystemCore(Index& index, BlockStore& data, CacheOptions cache, std::uint32_t prefetch_frames = 32);

    Result<Entry> stat(const TgPath& path);
    Result<std::vector<Entry>> list(const TgPath& folder);
    // An open file keeps its generation, even if it is replaced in the meantime.
    Result<Handle> open(const TgPath& path, OpenMode mode);
    // Number of bytes read, less than `out.size()` only at the end of the file.
    Result<std::size_t> read(Handle handle, std::uint64_t offset, std::span<std::byte> out);
    void close(Handle handle);

    // Total bytes stored, and bytes present in the cache.
    Result<std::uint64_t> stored();
    std::uint64_t cached() { return cache_.used(); }
    // Adds what META has published since the last call. Throws Error.
    std::int64_t catch_up(MetaLog& meta);

private:
    struct OpenFile;
    struct Position;

    FrameCache::Frame frame(OpenFile& file, const Position& position);

    Index& index_;
    std::mutex index_mutex_;  // never held together with the cache's
    const std::uint32_t prefetch_frames_;
    std::mutex files_mutex_;
    std::unordered_map<Handle, std::shared_ptr<OpenFile>> files_;
    Handle last_handle_ = 0;
    FrameCache cache_;  // destroyed first: its threads write to the index
};

}  // namespace tgdisk
