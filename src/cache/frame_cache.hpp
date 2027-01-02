#pragma once

#include <chrono>
#include <compare>
#include <condition_variable>
#include <exception>
#include <functional>
#include <map>
#include <mutex>
#include <thread>

#include "core/frames.hpp"
#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

struct CacheOptions {
    std::filesystem::path folder;  // reserved for the cache: any other file in it is deleted
    std::uint64_t max_bytes = 20ull << 30;
    std::uint64_t min_disk_free = 5ull << 30;
    std::chrono::milliseconds timeout{30'000};  // longest wait for a missing frame
};

// Block of an open file. The hash table of `ref` may be empty: the cache fills it on the first read.
struct CachedBlock {
    BlockRef ref;
    Id file_id;
    std::uint32_t index;
    bool small;  // single-frame file, evicted last
};

// Frames already read, kept on the local drive, and download of the others. Usable from several threads.
class FrameCache {
public:
    using Block = std::shared_ptr<CachedBlock>;
    using Frame = std::shared_ptr<const Bytes>;
    using Learned = std::function<void(const BlockUid&, View hashes)>;

    // `learned` receives the hash tables the index did not know, from a cache thread.
    FrameCache(BlockStore& data, CacheOptions options, Learned learned);
    // Closes `data`, so as not to wait for a missing network. No read may still be running.
    ~FrameCache();
    FrameCache(const FrameCache&) = delete;
    FrameCache& operator=(const FrameCache&) = delete;

    // Throws Error if the frame stays missing, damaged or unanswered.
    Frame read(const Block& block, std::uint32_t index);
    // Requests frames at low priority on behalf of `reader`, and returns at once. Passing them together lets them be
    // downloaded in groups.
    void prefetch(const std::vector<std::pair<Block, std::uint32_t>>& frames, std::uint64_t reader);
    // Forgets the frames prefetched for `reader` that are not on their way yet.
    void cancel(std::uint64_t reader);
    // Keeps a frame that did not come from a download.
    void add(const Block& block, std::uint32_t index, Bytes bytes);
    std::uint64_t used();

private:
    struct Key {
        BlockUid uid;
        std::uint32_t index;
        auto operator<=>(const Key&) const = default;
    };
    struct Fetch {
        Key key;
        Block block;
        Priority priority;
        std::uint64_t order;
        std::uint64_t reader = 0;
        int waiters = 0;
        bool running = false;
        bool alone = false;  // requested with others, which failed
        bool done = false;
        Frame frame = nullptr;
        std::exception_ptr error = nullptr;
    };
    using Group = std::vector<std::shared_ptr<Fetch>>;

    void open();
    std::filesystem::path file(const Key& key) const;
    bool contains(const Key& key);
    Frame load(const Key& key, const CachedBlock& block);
    void store(const Fetch& fetch);
    void drop(const Key& key, std::uint64_t size);
    bool make_room(std::uint64_t size);

    Group next();
    void work();

    BlockStore& data_;
    const CacheOptions options_;
    const Learned learned_;

    // shortcut: a single lock, also held while a frame is read from the drive; move the files out of it if several
    // simultaneous readers are slowed down by the cache rather than by the network.
    std::mutex mutex_;
    std::condition_variable work_;
    std::condition_variable done_;
    Database db_;
    std::uint64_t used_ = 0;    // cached bytes
    std::int64_t clock_ = 0;    // grows with each read, to find the least recent frame
    std::uint64_t order_ = 0;
    bool storing_ = true;       // false when the drive is too full to keep a frame
    bool stopping_ = false;
    int prefetching_ = 0;
    std::uint32_t group_size_ = largest_group;  // smaller when the network is slow
    std::map<Key, std::shared_ptr<Fetch>> fetches_;  // frames awaited or on their way
    // Hash tables learned lately, for the files opened before they were.
    std::map<BlockUid, Bytes> hashes_;
    std::vector<std::thread> threads_;
};

// Blocks of a file already sent, seen as one run of bytes.
class CachedFile {
public:
    // Frame holding a given byte. `begin` and `end` are counted from the start of the file.
    struct Position {
        const FrameCache::Block* block;
        std::uint32_t frame;
        std::uint64_t begin;
        std::uint64_t end;
    };

    CachedFile() = default;
    explicit CachedFile(File file);

    std::uint64_t size() const { return ends_.empty() ? 0 : ends_.back(); }
    Position locate(std::uint64_t offset) const;
    void read(FrameCache& cache, std::uint64_t offset, std::span<std::byte> out) const;
    // Its identifier and its blocks, without their hash tables: the index knows them.
    File file() const;

private:
    std::vector<FrameCache::Block> blocks_;
    std::vector<std::uint64_t> ends_;  // end of each block within the file
};

}  // namespace tgdisk
