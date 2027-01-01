#include "core/uploader.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <random>

#include "codec/block.hpp"
#include "core/transfer.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace tgdisk {
namespace {

constexpr std::int64_t largest_segment = 100;  // operations gathered at most before META is written

// 1 s, 2 s, 4 s... up to 5 minutes, plus a random share so that several disks do not come back together.
std::chrono::milliseconds delay(int failures) {
    static thread_local std::mt19937 random(std::random_device{}());
    const auto base = std::min<std::chrono::milliseconds>(1s * (1 << std::min(failures, 10)), 5min);
    return base + std::chrono::milliseconds(random() % (base.count() / 4));
}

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

Uploader::Uploader(Index& index, std::mutex& mutex, BlockStore& data, MetaLog& meta, WriteOptions options, Events events)
    : index_(index), index_mutex_(mutex), data_(data), meta_(meta), options_(std::move(options)), events_(std::move(events)) {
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
    return error_;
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
    {
        const std::lock_guard lock(index_mutex_);
        next = index_.next_staged(now_ns(), std::chrono::nanoseconds(options_.quiet).count());
    }
    if (const auto* staged = std::get_if<StagedFile>(&next)) {
        send(*staged);
        return Clock::now();
    }
    auto until = flush_at_.value_or(Clock::time_point::max());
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
    flush_at_.reset();
}

// False if the file was deleted, replaced or written to again. `index_mutex_` is held.
bool Uploader::current(const StagedFile& staged) {
    const auto row = index_.staged(staged.file);
    return row && row->ino == staged.ino;
}

void Uploader::send(const StagedFile& staged) {
    const auto local = options_.staging() / staged.file;
    std::optional<LocalFile> source;
    File previous;
    File file;
    std::map<std::uint32_t, BlockRef> known;
    MessageId last_message = 0;
    std::string name;
    {
        const std::lock_guard lock(index_mutex_);
        if (!current(staged)) return;
        source.emplace(local, false);
        previous = index_.file(staged.ino).value_or(File{index_.file_id(staged.ino), 0, 0, {}});
        known = index_.staged_blocks(staged.ino);
        last_message = index_.last_message();
        name = index_.path(staged.ino).value().str();
    }
    file = {previous.file_id, previous.gen + 1, staged.size, {}};
    const auto same = [](const BlockRef& a, const BlockRef& b) { return a.data_size == b.data_size && a.frame_hashes == b.frame_hashes; };

    const auto block_payload = std::uint64_t{options_.frames_per_block} * FrameCodec::frame_payload;
    const auto block_count = static_cast<std::uint32_t>((file.size + block_payload - 1) / block_payload);
    std::uint64_t offset = 0;
    const auto next = [&](std::span<std::byte> frame) {
        if (source->read(offset, frame) != frame.size()) throw Error(std::format("{}: staged file shortened", name));
        offset += frame.size();
    };
    for (std::uint32_t i = 0; i < block_count; ++i) {
        {
            const std::lock_guard lock(mutex_);
            if (stopping_) return;
        }
        flush();
        BlockRef block{random_id(), 0, std::min(file.size - i * block_payload, block_payload), {}};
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
            spdlog::info("{}: block {}/{} sent", name, i + 1, block_count);
        }
        file.blocks.push_back(std::move(block));
    }

    {
        const std::lock_guard lock(index_mutex_);
        if (!current(staged)) return;
        index_.transaction([&] {
            // The name and the date may have changed during the upload.
            record_file(index_, index_.path(staged.ino).value(), file, index_.staged(staged.file)->mtime_ns, options_.writer);
            index_.forget_staged_blocks(staged.ino);
            index_.unstage(staged.file);
        });
    }
    std::error_code ignored;  // a file left behind is deleted at the next start
    fs::remove(local, ignored);
    options_.limit->used -= staged.size;
}

}  // namespace tgdisk
