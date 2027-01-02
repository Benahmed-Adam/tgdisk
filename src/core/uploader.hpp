#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "cache/frame_cache.hpp"
#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Room for the files waiting to be sent, shared by all the disks.
struct StagingLimit {
    std::uint64_t max_bytes = 50ull << 30;
    std::uint64_t min_disk_free = 5ull << 30;
    std::atomic<std::uint64_t> used = 0;
};

struct WriteOptions {
    std::filesystem::path folder;  // gets a "staging" folder, which must never be lost, and an "upload" one
    Id writer{};
    std::uint64_t capacity = 0;  // size chosen for the disk
    std::uint32_t frames_per_block = 256;
    std::chrono::milliseconds quiet{5'000};  // time between the closing of a file and its upload
    std::chrono::milliseconds flush{2'000};  // time for several operations to gather in one META segment
    std::shared_ptr<StagingLimit> limit = std::make_shared<StagingLimit>();

    std::filesystem::path staging() const { return folder / "staging"; }
};

// Sends the staged files of a disk to DATA, then the journal to META, from its own thread. Everything it has to do is in the
// index: a sudden stop loses nothing.
class Uploader {
public:
    struct Events {
        std::function<void()> connected;                     // runs first, until it succeeds
        std::function<void(const std::string&)> refused;  // this computer must stop writing: the thread ends
    };

    // `mutex` guards the index. `cache` gives the parts of a file that were not changed.
    Uploader(Index& index, std::mutex& mutex, FrameCache& cache, BlockStore& data, MetaLog& meta, WriteOptions options, Events events);
    // Closes `data`, so as not to wait for a missing network.
    ~Uploader();
    Uploader(const Uploader&) = delete;
    Uploader& operator=(const Uploader&) = delete;

    // To be called when the index has something new to send.
    void wake();
    // Why the last attempt failed, or why a file cannot leave. Empty if all is well.
    std::string error();

private:
    using Clock = std::chrono::steady_clock;

    void run();
    Clock::time_point work();
    void flush();
    void checkpoint();
    void send(const StagedFile& staged);
    bool current(const StagedFile& staged);

    Index& index_;
    std::mutex& index_mutex_;
    FrameCache& cache_;
    BlockStore& data_;
    MetaLog& meta_;
    const WriteOptions options_;
    const Events events_;
    // Only used by the thread.
    // At first, what waits is published before anything is sent: it may be a takeover.
    std::optional<Clock::time_point> flush_at_ = Clock::now();
    std::optional<std::size_t> since_checkpoint_;  // segments, unknown until the first count
    struct Postponed {
        int failures = 0;
        Clock::time_point until;
        std::string reason;
    };
    std::map<std::string, Postponed> postponed_;  // staged files whose contents could not be read

    std::mutex mutex_;  // guards what follows. Taken after index_mutex_
    std::condition_variable changed_;
    bool stopping_ = false;
    bool woken_ = false;
    std::string error_;
    std::string unreadable_;  // the reason of a postponed file
    std::thread thread_;
};

}  // namespace tgdisk
