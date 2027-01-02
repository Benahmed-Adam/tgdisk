#include "core/uploader.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <random>
#include <set>

#include "codec/block.hpp"
#include "core/transfer.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace tgdisk {
namespace {

constexpr std::int64_t largest_segment = 100;  // operations gathered at most before META is written

constexpr std::size_t checkpoint_segments = 100;  // a new computer reads the newer ones one at a time

// 1 s, 2 s, 4 s... up to 5 minutes, plus a random share so that several disks do not come back together.
std::chrono::milliseconds delay(int failures) {
    static thread_local std::mt19937 random(std::random_device{}());
    const auto base = std::min<std::chrono::milliseconds>(1s * (1 << std::min(failures, 10)), 5min);
    return base + std::chrono::milliseconds(random() % (base.count() / 4));
}

// The contents of one file cannot be read: the others can still leave.
struct Unreadable : Error {
    using Error::Error;
};

// Block being sent, deleted whatever happens.
struct TemporaryFile {
    explicit TemporaryFile(const fs::path& folder) : path(folder / (hex(random_id()) + ".tmp")) {}
    ~TemporaryFile() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;

    void rename(const std::string& name) {
        auto target = path;
        target.replace_filename(name);
        fs::rename(path, target);
        path = target;
    }

    fs::path path;
};

}  // namespace

Uploader::Uploader(Index& index, std::mutex& mutex, FrameCache& cache, BlockStore& data, MetaLog& meta, WriteOptions options,
                   Events events)
    : index_(index), index_mutex_(mutex), cache_(cache), data_(data), meta_(meta), options_(std::move(options)), events_(std::move(events)) {
    thread_ = std::thread([this] { run(); });
}

Uploader::~Uploader() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
    }
    changed_.notify_all();
    data_.close();
    thread_.join();
}

void Uploader::wake() {
    const std::lock_guard lock(mutex_);
    woken_ = true;
    changed_.notify_all();
}

std::string Uploader::error() {
    const std::lock_guard lock(mutex_);
    return error_.empty() ? unreadable_ : error_;
}

void Uploader::run() {
    bool connected = false;
    for (int failures = 0;;) {
        auto next = Clock::time_point::max();
        std::string error;
        try {
            if (!connected) events_.connected();
            connected = true;
            next = work();
            failures = 0;
        } catch (const WriteRefused& refused) {
            events_.refused(refused.what());
            return;
        } catch (const std::exception& failure) {
            error = failure.what();
            next = Clock::now() + delay(failures++);
        }
        std::unique_lock lock(mutex_);
        if (stopping_) return;
        if (!error.empty()) spdlog::warn("upload postponed: {}", error);
        error_ = error;
        unreadable_ = postponed_.empty() ? "" : postponed_.begin()->second.reason;
        // After a failure, a new file does not shorten the delay.
        const auto ready = [&] { return stopping_ || (woken_ && error_.empty()); };
        // The longest time_point overflows once converted by wait_until.
        if (next == Clock::time_point::max()) changed_.wait(lock, ready);
        else changed_.wait_until(lock, next, ready);
        if (stopping_) return;
        woken_ = false;
    }
}

// Does one thing, and returns when to come back.
Uploader::Clock::time_point Uploader::work() {
    flush();
    std::variant<StagedFile, std::int64_t> next;
    auto retry = Clock::time_point::max();
    {
        const std::lock_guard lock(index_mutex_);
        std::erase_if(postponed_, [&](const auto& file) { return !index_.staged(file.first); });
        std::set<std::string> skipped;
        for (const auto& [file, postponed] : postponed_) {
            if (postponed.until <= Clock::now()) continue;
            skipped.insert(file);
            retry = std::min(retry, postponed.until);
        }
        next = index_.next_staged(now_ns(), std::chrono::nanoseconds(options_.quiet).count(), skipped);
    }
    if (const auto* staged = std::get_if<StagedFile>(&next)) {
        try {
            send(*staged);
        } catch (const Unreadable& error) {
            if (const std::lock_guard lock(mutex_); stopping_) return Clock::now();  // the unmount cut the read
            spdlog::warn("{}", error.what());
            auto& postponed = postponed_[staged->file];
            postponed.until = Clock::now() + delay(postponed.failures++);
            postponed.reason = error.what();
        }
        return Clock::now();
    }
    checkpoint();
    auto until = std::min(retry, flush_at_.value_or(Clock::time_point::max()));
    if (const auto ready = std::get<std::int64_t>(next); ready != 0)
        until = std::min(until, Clock::now() + std::chrono::ceil<std::chrono::milliseconds>(std::chrono::nanoseconds(ready - now_ns())));
    return until;
}

// Publishes the journal if it has waited long enough.
void Uploader::flush() {
    std::int64_t count = 0;
    {
        const std::lock_guard lock(index_mutex_);
        count = index_.pending_count();
    }
    if (count == 0) {
        flush_at_.reset();
        return;
    }
    if (!flush_at_) flush_at_ = Clock::now() + options_.flush;
    if (count < largest_segment && Clock::now() < *flush_at_) return;
    sync(index_, index_mutex_, meta_);
    if (since_checkpoint_) ++*since_checkpoint_;
    flush_at_.reset();

    const std::lock_guard lock(index_mutex_);
    for (const auto& staged : index_.unstage_published()) {
        std::error_code ignored;  // a file left behind is deleted at the next start
        fs::remove(options_.staging() / staged.file, ignored);
        options_.limit->used -= staged.staged_bytes(0, staged.size);
    }
}

// Called when no file is ready to leave. Only speeds up the rebuilds: a failure is not worth delaying the next file.
void Uploader::checkpoint() {
    try {
        if (!since_checkpoint_) since_checkpoint_ = meta_.since_checkpoint().get();
        if (*since_checkpoint_ < checkpoint_segments) return;
        {
            // shortcut: each checkpoint repeats the whole journal and the old ones stay, so they are spaced out as it grows;
            // let "tgdisk gc" erase the old ones if disks reach 100,000 operations.
            const std::lock_guard lock(index_mutex_);
            if (*since_checkpoint_ < static_cast<std::size_t>(index_.published_seq()) / 50) return;
        }
        add_checkpoint(index_, index_mutex_, meta_);
        spdlog::info("checkpoint added to META");
    } catch (const std::exception& error) {
        spdlog::warn("checkpoint postponed: {}", error.what());
    }
    since_checkpoint_ = 0;
}

// False if the file was deleted, replaced or written to again. `index_mutex_` is held.
bool Uploader::current(const StagedFile& staged) {
    const auto row = index_.staged(staged.file);
    return row && row->ino == staged.ino;
}

void Uploader::send(const StagedFile& staged) {
    std::optional<LocalFile> source;
    File base;
    File previous;
    File file;
    std::map<std::uint32_t, BlockRef> known;
    MessageId last_message = 0;
    std::string name;
    const auto unreadable = [&](const std::exception& error) {
        return Unreadable(std::format("{} cannot be read, and waits: {}", name, error.what()));
    };
    {
        const std::lock_guard lock(index_mutex_);
        if (!current(staged)) return;
        name = index_.path(staged.ino).value().str();
        try {
            source.emplace(options_.staging() / staged.file, false);
        } catch (const std::exception& error) {
            throw unreadable(error);
        }
        base = index_.staged_base(staged.file);
        previous = index_.file(staged.ino).value_or(File{index_.file_id(staged.ino), 0, 0, {}});
        known = index_.staged_blocks(staged.ino);
        last_message = index_.last_message();
    }
    file = {previous.file_id, previous.gen + 1, staged.size, {}};
    const CachedFile sent(base);
    const auto same = [](const BlockRef& a, const BlockRef& b) { return a.data_size == b.data_size && a.frame_hashes == b.frame_hashes; };

    const auto block_payload = std::uint64_t{options_.frames_per_block} * FrameCodec::frame_payload;
    const auto block_count = static_cast<std::uint32_t>((file.size + block_payload - 1) / block_payload);
    std::uint64_t offset = 0;
    const auto next = [&](std::span<std::byte> frame) {
        try {
            while (!frame.empty()) {
                const auto part = staged.part(offset, offset + frame.size());
                const auto piece = frame.first(static_cast<std::size_t>(part.end - offset));
                if (!part.staged) sent.read(cache_, offset, piece);
                else if (source->read(offset, piece) != piece.size()) throw Error("staged file shortened");
                frame = frame.subspan(piece.size());
                offset = part.end;
            }
        } catch (const std::exception& error) {
            throw unreadable(error);
        }
    };
    // A block no program has touched is neither downloaded nor sent: this version uses the one already there. Its footer says
    // which file it belongs to, and its position.
    const auto untouched = [&](std::uint32_t i, std::uint64_t size) {
        const auto begin = i * block_payload;
        if (base.file_id != file.file_id || begin + size > staged.base_size || staged.staged_bytes(begin, begin + size) > 0) return false;
        const auto position = sent.locate(begin);
        if ((*position.block)->index != i || position.begin != begin || base.blocks[i].data_size != size) return false;
        const std::lock_guard lock(index_mutex_);
        return index_.has_block(base.blocks[i].uid);  // otherwise it may have been erased
    };
    // Requests together the frames missing from a block.
    const auto prefetch = [&](std::uint64_t begin, std::uint64_t end) {
        std::vector<std::pair<FrameCache::Block, std::uint32_t>> frames;
        while (begin < end) {
            const auto part = staged.part(begin, end);
            while (!part.staged && begin < part.end) {
                const auto position = sent.locate(begin);
                frames.emplace_back(*position.block, position.frame);
                begin = position.end;
            }
            begin = std::max(begin, part.end);
        }
        cache_.prefetch(frames, 0);
    };
    for (std::uint32_t i = 0; i < block_count; ++i) {
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) return;
        }
        flush();
        BlockRef block{random_id(), 0, std::min(file.size - i * block_payload, block_payload), {}};
        if (untouched(i, block.data_size)) {
            file.blocks.push_back(base.blocks[i]);
            continue;
        }
        offset = i * block_payload;
        prefetch(offset, offset + block.data_size);
        TemporaryFile temporary(options_.folder / "upload");
        block.frame_hashes = write_block(next, temporary.path,
                                         {file.file_id, static_cast<std::uint64_t>(file.gen), i, block_count, block.data_size});
        if (const auto found = known.find(i); found != known.end() && same(found->second, block)) {
            block = found->second;
            // Sent just before a cut or a sudden stop: look for it rather than sending it twice.
            if (block.message_id == 0) block.message_id = data_.find(block.uid, last_message).get().value_or(0);
        } else if (i < previous.blocks.size() && same(previous.blocks[i], block)) {
            block = previous.blocks[i];
        }
        const auto remember = [&] {
            const std::lock_guard lock(index_mutex_);
            if (!current(staged)) return false;
            index_.stage_block(staged.ino, i, block);
            return true;
        };
        if (!remember()) return;
        if (block.message_id == 0) {
            // TDLib recognizes files by their path, and gives this name to the document.
            temporary.rename(hex(block.uid) + ".bin");
            block.message_id = data_.put(block.uid, temporary.path).get();
            last_message = std::max(last_message, block.message_id);
            if (!remember()) return;
            // What was just saved must open without a network. A large file copied here would push everything else out.
            if (block_count == 1 || staged.base_size > 0) {
                const auto cached = std::make_shared<CachedBlock>(block, file.file_id, i, file.size <= FrameCodec::frame_payload);
                const LocalFile contents(temporary.path, false);
                for (std::uint32_t f = 0; f < frame_count(block.data_size); ++f) {
                    const auto at = std::uint64_t{f} * FrameCodec::frame_payload;
                    Bytes bytes(static_cast<std::size_t>(std::min<std::uint64_t>(block.data_size - at, FrameCodec::frame_payload)));
                    if (contents.read(at, bytes) == bytes.size()) cache_.add(cached, f, std::move(bytes));
                }
            }
            spdlog::info("{}: block {}/{} sent", name, i + 1, block_count);
        }
        file.blocks.push_back(std::move(block));
    }

    const std::lock_guard lock(index_mutex_);
    if (!current(staged)) return;
    index_.transaction([&] {
        // The name and the date may have changed during the upload.
        auto done = index_.staged(staged.file).value();
        record_file(index_, index_.path(staged.ino).value(), file, done.mtime_ns, options_.writer);
        index_.forget_staged_blocks(staged.ino);
        done.seq = index_.head().seq;
        index_.update_staged(done);
    });
}

}  // namespace tgdisk
