#include "cache/frame_cache.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <fstream>
#include <set>

#include "codec/block.hpp"
#include "core/frames.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

// Simultaneous downloads, so that a folder of videos for which Explorer builds thumbnails does not saturate the
// connection. Prefetching never takes all of them: a seek always finds a slot. It takes more for small blocks, which are mostly
// waiting for an answer.
constexpr int max_downloads = 6;
constexpr int max_prefetches = 2;
constexpr int max_small_prefetches = 4;
constexpr std::size_t hashes_kept = 1000;  // up to 8 KiB each; a forgotten one only costs a second download

bool is_small(const CachedBlock& block) { return frame_count(block.ref.data_size) <= largest_group; }

std::uint64_t size_of_frame(const CachedBlock& block, std::uint32_t index) {
    const auto offset = std::uint64_t{index} * FrameCodec::frame_payload;
    return std::min<std::uint64_t>(block.ref.data_size - offset, FrameCodec::frame_payload);
}

}  // namespace

FrameCache::FrameCache(BlockStore& data, CacheOptions options, Learned learned)
    : data_(data), options_(std::move(options)), learned_(std::move(learned)) {
    try {
        open();
    } catch (const Error& error) {
        spdlog::warn("unreadable cache, starting over: {}", error.what());
        db_.reset();
        fs::remove_all(options_.folder);
        open();
    }
    for (int i = 0; i < max_downloads; ++i) threads_.emplace_back([this] { work(); });
}

FrameCache::~FrameCache() {
    bool reading = false;
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        reading = !fetches_.empty();
    }
    work_.notify_all();
    // The disks share one connection: a disk that could not open reads nothing, and must leave it to the others.
    if (reading) data_.close();
    for (auto& thread : threads_) thread.join();
}

void FrameCache::open() {
    fs::create_directories(options_.folder);
    make_private(options_.folder);  // contents of the user's files
    db_ = open_database(options_.folder / "cache.db");
    execute(db_.get(), R"(
        PRAGMA synchronous = NORMAL;
        CREATE TABLE IF NOT EXISTS frames (
          uid   BLOB NOT NULL,
          frame INTEGER NOT NULL,
          size  INTEGER NOT NULL,
          small INTEGER NOT NULL,
          used  INTEGER NOT NULL,
          PRIMARY KEY (uid, frame)
        );
        CREATE INDEX IF NOT EXISTS frames_used ON frames(small, used);)");
    Statement check(db_.get(), "PRAGMA quick_check");
    if (!check.step() || check.text(0) != "ok") throw Error("damaged database");

    // A crash can leave a file without a row. The opposite is handled on read.
    used_ = 0;
    std::set<std::string> known;
    for (Statement row(db_.get(), "SELECT uid, frame, size, used FROM frames"); row.step();) {
        known.insert(utf8(file({row.id(0), static_cast<std::uint32_t>(row.integer(1))}).filename()));
        used_ += static_cast<std::uint64_t>(row.integer(2));
        clock_ = std::max(clock_, row.integer(3));
    }
    for (const auto& entry : fs::directory_iterator(options_.folder)) {
        const auto name = utf8(entry.path().filename());
        std::error_code ignored;
        if (!name.starts_with("cache.db") && !known.contains(name)) fs::remove(entry.path(), ignored);
    }
}

fs::path FrameCache::file(const Key& key) const {
    return options_.folder / std::format("{}-{}.bin", hex(key.uid), key.index);
}

bool FrameCache::contains(const Key& key) {
    return Statement(db_.get(), "SELECT 1 FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index}).step();
}

// Frame kept on the drive, or nullptr. Its hash is checked again: a crash may have truncated it. What cannot be recorded, on a
// full drive for example, is not a read error.
FrameCache::Frame FrameCache::load(const Key& key, const CachedBlock& block) {
    if (block.ref.frame_hashes.empty()) return nullptr;
    Statement row(db_.get(), "SELECT size FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index});
    if (!row.step()) return nullptr;
    const auto size = static_cast<std::uint64_t>(row.integer(0));
    if (size == size_of_frame(block, key.index)) {
        Bytes bytes(size);
        std::ifstream in(file(key), std::ios::binary);
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size));
        if (in && frames_valid(bytes, View(block.ref.frame_hashes).subspan(key.index * hash_size))) {
            try {
                Statement(db_.get(), "UPDATE frames SET used = ? WHERE uid = ? AND frame = ?", ++clock_, key.uid,
                          std::int64_t{key.index})
                    .step();
            } catch (const Error& error) {
                spdlog::debug("use of a frame not recorded: {}", error.what());
            }
            return std::make_shared<const Bytes>(std::move(bytes));
        }
    }
    try {
        drop(key, size);
    } catch (const Error& error) {
        spdlog::warn("damaged frame still in the cache: {}", error.what());
    }
    return nullptr;
}

void FrameCache::drop(const Key& key, std::uint64_t size) {
    std::error_code ignored;  // a file left behind is deleted at the next start
    fs::remove(file(key), ignored);
    Statement(db_.get(), "DELETE FROM frames WHERE uid = ? AND frame = ?", key.uid, std::int64_t{key.index}).step();
    used_ -= size;
}

// Evicts the least recent frames, those of small files last. False if that is not enough.
bool FrameCache::make_room(std::uint64_t size) {
    while (used_ + size > options_.max_bytes ||
           fs::space(options_.folder).available < options_.min_disk_free + size) {
        Key key{};
        std::uint64_t freed = 0;
        {
            Statement row(db_.get(), "SELECT uid, frame, size FROM frames ORDER BY small, used LIMIT 1");
            if (!row.step()) return false;
            key = {row.id(0), static_cast<std::uint32_t>(row.integer(1))};
            freed = static_cast<std::uint64_t>(row.integer(2));
        }
        drop(key, freed);
    }
    return true;
}

// A failure is not a read error: the frame is already in memory.
void FrameCache::store(const Fetch& fetch) {
    const View bytes = *fetch.frame;
    try {
        if (contains(fetch.key)) return;  // kept before a rebuild, which made its hash unknown
        storing_ = make_room(bytes.size());
        if (!storing_) return;
        write_file(file(fetch.key), {reinterpret_cast<const char*>(bytes.data()), bytes.size()}, false);
        Statement(db_.get(), "INSERT INTO frames (uid, frame, size, small, used) VALUES (?, ?, ?, ?, ?)", fetch.key.uid,
                  std::int64_t{fetch.key.index}, static_cast<std::int64_t>(bytes.size()),
                  std::int64_t{fetch.block->small}, ++clock_)
            .step();
        used_ += bytes.size();
    } catch (const std::exception& error) {
        storing_ = false;
        spdlog::warn("frame not kept in the cache: {}", error.what());
    }
}

FrameCache::Frame FrameCache::read(const Block& block, std::uint32_t index) {
    const auto deadline = std::chrono::steady_clock::now() + options_.timeout;
    const Key key{block->ref.uid, index};
    std::unique_lock lock(mutex_);
    if (const auto known = hashes_.find(key.uid); block->ref.frame_hashes.empty() && known != hashes_.end())
        block->ref.frame_hashes = known->second;
    auto found = fetches_.find(key);
    if (found == fetches_.end()) {
        if (auto frame = load(key, *block)) return frame;
        found = fetches_.emplace(key, std::make_shared<Fetch>(Fetch{key, block, Priority::interactive, ++order_})).first;
        work_.notify_one();
    } else if (!found->second->running && found->second->priority != Priority::interactive) {
        found->second->priority = Priority::interactive;
        found->second->order = ++order_;
        work_.notify_one();
    }
    const auto fetch = found->second;
    ++fetch->waiters;
    const bool done = done_.wait_until(lock, deadline, [&] { return fetch->done; });
    --fetch->waiters;
    if (!done) {
        if (!fetch->running && fetch->waiters == 0) fetches_.erase(key);
        throw Error("Telegram does not answer: content missing from the cache");
    }
    if (fetch->error) std::rethrow_exception(fetch->error);
    return fetch->frame;
}

void FrameCache::prefetch(const std::vector<std::pair<Block, std::uint32_t>>& frames, std::uint64_t reader) {
    const std::lock_guard lock(mutex_);
    if (!storing_) return;  // with no room to keep them, these frames would be downloaded twice
    for (const auto& [block, index] : frames) {
        const Key key{block->ref.uid, index};
        if (fetches_.contains(key) || contains(key)) continue;
        fetches_.emplace(key, std::make_shared<Fetch>(Fetch{key, block, Priority::prefetch, ++order_, reader}));
    }
    work_.notify_all();
}

void FrameCache::cancel(std::uint64_t reader) {
    const std::lock_guard lock(mutex_);
    std::erase_if(fetches_, [&](const auto& entry) {
        const auto& fetch = *entry.second;
        return fetch.priority == Priority::prefetch && fetch.reader == reader && !fetch.running;
    });
}

void FrameCache::add(const Block& block, std::uint32_t index, Bytes bytes) {
    Fetch fetch{{block->ref.uid, index}, block, Priority::prefetch, 0};
    fetch.frame = std::make_shared<const Bytes>(std::move(bytes));
    const std::lock_guard lock(mutex_);
    store(fetch);
}

std::uint64_t FrameCache::used() {
    const std::lock_guard lock(mutex_);
    return used_;
}

// Next frames to download in one request. If an application is waiting for the first one: the others too in a small block, whose
// file is most often read whole, or else that one alone. Otherwise, those of the same block requested after it.
FrameCache::Group FrameCache::next() {
    std::shared_ptr<Fetch> first;
    for (const auto& [key, fetch] : fetches_) {
        if (fetch->running || (fetch->priority == Priority::prefetch &&
                               prefetching_ >= (is_small(*fetch->block) ? max_small_prefetches : max_prefetches)))
            continue;
        if (!first || fetch->priority > first->priority ||
            (fetch->priority == first->priority && fetch->order < first->order))
            first = fetch;
    }
    if (!first) return {};
    Group group{first};
    const auto count = frame_count(first->block->ref.data_size);
    const bool urgent = first->priority != Priority::prefetch;
    const bool whole = urgent && storing_ && !first->alone && is_small(*first->block);
    while ((whole || !urgent) && group.size() < group_size_) {
        const Key key{first->key.uid, first->key.index + static_cast<std::uint32_t>(group.size())};
        auto found = fetches_.find(key);
        if (found == fetches_.end() && whole && key.index < count && !contains(key))
            found = fetches_.emplace(key, std::make_shared<Fetch>(Fetch{key, first->block, Priority::prefetch, ++order_})).first;
        if (found == fetches_.end() || found->second->running || found->second->alone ||
            (!urgent && found->second->priority != Priority::prefetch))
            break;
        group.push_back(found->second);
    }
    for (const auto& fetch : group) fetch->running = true;
    return group;
}

void FrameCache::work() {
    std::unique_lock lock(mutex_);
    for (;;) {
        Group group;
        work_.wait(lock, [&] { return stopping_ || !(group = next()).empty(); });
        if (stopping_) return;
        const auto block = group.front()->block;
        const auto priority = group.front()->priority;
        auto ref = block->ref;
        if (priority == Priority::prefetch) ++prefetching_;
        lock.unlock();

        const auto start = std::chrono::steady_clock::now();
        Bytes bytes;
        std::exception_ptr error;
        try {
            const auto first = group.front()->key.index, count = static_cast<std::uint32_t>(group.size());
            const bool unknown = ref.frame_hashes.empty();
            if (unknown && first + count == frame_count(ref.data_size)) {
                bytes = read_to_end(data_, ref, block->file_id, block->index, first, priority);
            } else {
                if (unknown) ref.frame_hashes = read_hashes(data_, ref, block->file_id, block->index, priority);
                bytes = read_frames(data_, ref, first, count, priority);
            }
            if (unknown) learned_(ref.uid, ref.frame_hashes);
        } catch (...) {
            error = std::current_exception();
        }

        const auto taken = std::chrono::steady_clock::now() - start;

        lock.lock();
        // An application gives up after `timeout`: what it waits for must arrive well before.
        if (!error && taken > options_.timeout / 3) group_size_ = std::max(1u, static_cast<std::uint32_t>(group.size()) / 2);
        else if (!error && taken < options_.timeout / 10) group_size_ = std::min(largest_group, group_size_ * 2);
        if (block->ref.frame_hashes.empty() && !ref.frame_hashes.empty()) {
            if (hashes_.size() == hashes_kept) hashes_.clear();
            hashes_[ref.uid] = ref.frame_hashes;
            block->ref.frame_hashes = std::move(ref.frame_hashes);
        }
        if (priority == Priority::prefetch) --prefetching_;
        for (std::size_t i = 0; i < group.size(); ++i) {
            auto& fetch = *group[i];
            if (error && group.size() > 1 && fetch.waiters > 0) {
                // The fault may come from another frame of the group: this one goes again alone.
                fetch.running = false;
                fetch.alone = true;
                fetch.priority = Priority::interactive;
                continue;
            }
            if (!error) {
                const auto begin = bytes.begin() + static_cast<std::ptrdiff_t>(i * FrameCodec::frame_payload);
                const auto size = static_cast<std::ptrdiff_t>(size_of_frame(*block, fetch.key.index));
                fetch.frame = std::make_shared<const Bytes>(begin, begin + size);
                store(fetch);
            }
            fetch.error = error;
            fetch.done = true;
            fetches_.erase(fetch.key);
        }
        done_.notify_all();
        work_.notify_all();
    }
}

CachedFile::CachedFile(File file) {
    std::uint64_t size = 0;
    for (const auto& block : file.blocks) ends_.push_back(size += block.data_size);
    for (auto& block : file.blocks)
        blocks_.push_back(std::make_shared<CachedBlock>(CachedBlock{
            std::move(block), file.file_id, static_cast<std::uint32_t>(blocks_.size()), size <= FrameCodec::frame_payload}));
}

CachedFile::Position CachedFile::locate(std::uint64_t offset) const {
    const auto i = static_cast<std::size_t>(std::ranges::upper_bound(ends_, offset) - ends_.begin());
    const auto start = i == 0 ? 0 : ends_[i - 1];
    const auto frame_index = (offset - start) / FrameCodec::frame_payload;
    const auto first = start + frame_index * FrameCodec::frame_payload;
    return {&blocks_[i], static_cast<std::uint32_t>(frame_index), first, std::min(first + FrameCodec::frame_payload, ends_[i])};
}

void CachedFile::read(FrameCache& cache, std::uint64_t offset, std::span<std::byte> out) const {
    while (!out.empty()) {
        const auto position = locate(offset);
        const auto content = cache.read(*position.block, position.frame);
        const auto piece = View(*content).subspan(static_cast<std::size_t>(offset - position.begin));
        const auto count = std::min(piece.size(), out.size());
        std::ranges::copy(piece.first(count), out.begin());
        out = out.subspan(count);
        offset += count;
    }
}

File CachedFile::file() const {
    File file;
    for (const auto& block : blocks_) {
        file.file_id = block->file_id;
        file.blocks.push_back({block->ref.uid, block->ref.message_id, block->ref.data_size, {}});
    }
    return file;
}

}  // namespace tgdisk
