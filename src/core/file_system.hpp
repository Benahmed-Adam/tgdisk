#pragma once

#include <deque>
#include <map>
#include <span>
#include <unordered_map>
#include <variant>

#include "cache/frame_cache.hpp"
#include "core/uploader.hpp"

namespace tgdisk {

// Errors of the core. The disk adapter converts them to NTSTATUS.
enum class Errc {
    not_found,
    not_directory,
    is_directory,
    exists,
    not_empty,
    no_space,
    not_supported,
    read_only,
    bad_handle,
    io
};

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

using Status = std::optional<Errc>;  // empty: success

enum class OpenMode { read, write };
using Handle = std::uint64_t;

// What the disk adapter shows. Writes go to the staging folder, and leave for Telegram later. Unless stated otherwise, no
// method throws. All of them accept several threads at once. As long as this object exists, it alone uses `index` and `data`.
class FileSystemCore {
public:
    // `prefetch_frames`: largest number of frames read ahead. Without `write`, the disk is read-only.
    FileSystemCore(Index& index, BlockStore& data, CacheOptions cache, std::uint32_t prefetch_frames = 32,
                   std::optional<WriteOptions> write = {});
    ~FileSystemCore();

    Result<Entry> stat(const TgPath& path);
    Result<Entry> stat(std::int64_t ino);
    Result<TgPath> path(std::int64_t ino);  // with the case of the stored names
    Result<std::vector<Entry>> list(const TgPath& folder);

    // All the handles of a file see the same contents. One opened for reading only keeps the generation it found, even if the
    // file is replaced or deleted in the meantime.
    // Without `contents`, the program will not read them: it may open a file whose copy on this computer has disappeared.
    Result<Handle> open(const TgPath& path, OpenMode mode, bool contents = true);
    // New file, open for writing. `temporary`: Windows deletes it once closed, so it does not survive an unmount.
    Result<Handle> create(const TgPath& path, bool temporary = false);
    Result<std::int64_t> inode(Handle handle);  // changes when the file replaces another one
    // Number of bytes read, less than `out.size()` only at the end of the file.
    Result<std::size_t> read(Handle handle, std::uint64_t offset, std::span<std::byte> out);
    // Without `offset`, writes at the end. Without `extend`, leaves out what goes past the end.
    Result<std::size_t> write(Handle handle, std::optional<std::uint64_t> offset, View bytes, bool extend = true);
    Status make_writable(Handle handle);  // one opened for reading, before anything else uses it
    Status resize(Handle handle, std::uint64_t size);
    Status sync(Handle handle);  // what is written then survives a power cut
    void close(Handle handle);

    Status make_folder(const TgPath& path);
    Status rename(const TgPath& from, const TgPath& to, bool replace);
    Status can_remove(const TgPath& path);
    Status remove(const TgPath& path);
    // What is written next through `handle`, if given, keeps this date, as on NTFS.
    Status set_mtime(std::int64_t ino, std::int64_t mtime_ns, Handle handle = 0);

    // To be called once, when META can be reached: receives what it has published, then sends what is waiting, in the
    // background.
    void start(MetaLog& meta);

    bool writable() const { return writable_; }
    std::uint64_t capacity() const { return capacity_; }
    void set_capacity(std::uint64_t size) { capacity_ = size; }
    Result<std::uint64_t> stored();  // total size of the files
    std::uint64_t cached() { return cache_.used(); }
    // What is waiting to be sent, and what prevents it or makes the disk read-only.
    struct Waiting {
        std::size_t files = 0;
        std::uint64_t bytes = 0;
        std::int64_t operations = 0;  // changes of the tree
        std::string problem;
    };
    Waiting waiting();

private:
    struct Node;
    struct OpenFile;
    using Lock = std::unique_lock<std::mutex>;

    void recover();
    void refuse(const std::string& reason);

    std::shared_ptr<OpenFile> find(Handle handle);
    Handle add(std::shared_ptr<Node> node, bool write);
    std::shared_ptr<Node> load(const Entry& entry);
    void follow(const Node& node);
    FrameCache::Frame frame(OpenFile& file, const CachedFile::Position& position, std::uint64_t needed);

    Status prepare(Node& node, std::uint64_t kept);
    bool grow(Node& node, std::uint64_t size, std::uint64_t taken);
    void shrink(Node& node, std::uint64_t size);
    void complete(Node& node, std::uint64_t begin, std::uint64_t end);
    void keep_parts(Node& node, StagedFile parts);
    void finish(Node& node);
    Status finish_at_unmount(Node& node);
    void detach(std::int64_t ino);

    // `index_mutex_` is held.
    std::uint64_t used();
    std::uint64_t room(const StagedFile& staged);
    Entry current(Entry entry);
    Status check_parent(const TgPath& path);
    Status check_removal(const TgPath& path);
    void changed(std::uint64_t before = 0, std::uint64_t after = 0);

    Index& index_;
    const std::optional<WriteOptions> write_;
    std::atomic<std::uint64_t> capacity_ = 0;
    std::atomic<bool> writable_ = false;

    // Guards the index and what follows. Taken after the mutex of a node, never before; never held with the cache's.
    std::mutex index_mutex_;
    std::map<std::int64_t, std::shared_ptr<Node>> nodes_;  // open files, by inode
    std::optional<std::uint64_t> total_;                   // Index::total_size(), slow with many files: read once, then adjusted
    // A program that reads the files of a folder one after the other, as a copy does.
    struct Walk {
        std::int64_t last, next;  // inodes of the file it reads, and of the one expected after it
        int run;                  // files read in order
    };
    std::deque<Walk> walks_;  // the latest last
    std::string refusal_;                                  // why the disk became read-only

    const std::uint32_t prefetch_frames_;
    std::mutex files_mutex_;
    std::unordered_map<Handle, std::shared_ptr<OpenFile>> files_;
    Handle last_handle_ = 0;
    FrameCache cache_;  // its threads write to the index
    BlockStore& data_;
    std::optional<Uploader> uploader_;  // destroyed first
};

}  // namespace tgdisk
