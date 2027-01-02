#include "core/transfer.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <fstream>
#include <random>

#include "codec/block.hpp"
#include "core/config.hpp"
#include "core/frames.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

constexpr std::uint32_t frames_per_read = 32;

void check(const std::ofstream& out, const fs::path& file) {
    if (!out) throw Error(std::format("cannot write to {}, is the drive full?", utf8(file)));
}

void write(std::ofstream& out, View bytes, const fs::path& file) {
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    check(out, file);
}

void load_hashes(Index& index, BlockStore& data, File& file, std::uint32_t block_index) {
    auto& block = file.blocks[block_index];
    if (!block.frame_hashes.empty()) return;
    block.frame_hashes = read_hashes(data, block, file.file_id, block_index, Priority::interactive);
    index.set_frame_hashes(block.uid, block.frame_hashes);
}

void check_staged(Index& index, const TgPath& path) {
    const auto entry = index.stat(path);
    if (entry && !index.staged(entry->ino).empty())
        throw Error(std::format("{} is still waiting to be sent: mount the disk and try again once it is done", path.str()));
}

}  // namespace

Bytes write_block(const std::function<void(std::span<std::byte>)>& next, const fs::path& block, const BlockFooter& footer) {
    std::ofstream out(block, std::ios::binary | std::ios::trunc);
    Bytes hashes;
    Bytes frame;
    for (auto left = footer.data_size; left > 0; left -= frame.size()) {
        frame.resize(std::min<std::uint64_t>(left, FrameCodec::frame_payload));
        next(frame);
        const auto hash = blake3({frame});
        hashes.insert(hashes.end(), hash.begin(), hash.end());
        write(out, frame, block);
    }
    write(out, make_trailer(footer, hashes), block);
    out.close();
    check(out, block);
    return hashes;
}

// shortcut: an interrupted upload starts again from the first block; copy into the mounted disk to resume it.
void put_file(Index& index, BlockStore& data, MetaLog& meta, const fs::path& local, const TgPath& remote,
              const PutOptions& options) {
    if (!fs::is_regular_file(local)) throw Error(std::format("{} is not a file", utf8(local)));
    if (index.is_directory(remote)) throw Error(std::format("{} is a folder", remote.str()));
    for (auto folder = remote; !folder.names.empty();) {
        folder.names.pop_back();
        if (index.exists(folder) && !index.is_directory(folder))
            throw Error(std::format("{} is not a folder", folder.str()));
    }
    check_staged(index, remote);
    sync(index, meta);
    check_writer(index, options.writer);

    fs::remove_all(options.temporary);
    fs::create_directories(options.temporary);
    std::ifstream source(local, std::ios::binary);
    if (!source) throw Error(std::format("cannot read {}", utf8(local)));
    const auto mtime = mtime_ns(local);
    const auto previous = index.file(remote).value_or(File{random_id(), 0, 0, {}});
    File file{previous.file_id, previous.gen + 1, fs::file_size(local), {}};
    const auto used = index.total_size() - previous.size;
    if (file.size > options.capacity || used > options.capacity - file.size)
        throw Error(std::format("not enough room: {} needed, {} free. \"tgdisk set\" makes the disk larger", size_text(file.size),
                                size_text(options.capacity - std::min(used, options.capacity))));

    const auto next = [&](std::span<std::byte> frame) {
        source.read(reinterpret_cast<char*>(frame.data()), static_cast<std::streamsize>(frame.size()));
        if (!source) throw Error("local file unreadable or shortened during the upload");
    };
    const auto block_payload = std::uint64_t{options.frames_per_block} * FrameCodec::frame_payload;
    const auto block_count = static_cast<std::uint32_t>((file.size + block_payload - 1) / block_payload);
    for (std::uint32_t i = 0; i < block_count; ++i) {
        BlockRef block{random_id(), 0, std::min(file.size - i * block_payload, block_payload), {}};
        const auto staged = options.temporary / (hex(block.uid) + ".bin");
        block.frame_hashes =
            write_block(next, staged, {file.file_id, static_cast<std::uint64_t>(file.gen), i, block_count, block.data_size});
        if (i < previous.blocks.size() && previous.blocks[i].frame_hashes == block.frame_hashes &&
            previous.blocks[i].data_size == block.data_size) {
            block = previous.blocks[i];
            spdlog::info("block {}/{} unchanged", i + 1, block_count);
        } else {
            block.message_id = data.put(block.uid, staged).get();
            spdlog::info("block {}/{} uploaded", i + 1, block_count);
        }
        fs::remove(staged);
        file.blocks.push_back(std::move(block));
    }
    if (fs::file_size(local) != file.size || mtime_ns(local) != mtime)
        throw Error(std::format("{} was modified during the upload, try again", utf8(local)));

    commit_file(index, remote, file, mtime, options.writer);
    sync(index, meta);
}

void get_file(Index& index, BlockStore& data, const TgPath& remote, const fs::path& local) {
    check_staged(index, remote);
    auto file = index.file(remote);
    if (!file) throw Error(std::format("{}: no such file", remote.str()));
    if (fs::exists(local)) throw Error(std::format("{} already exists", utf8(local)));

    auto partial = local;
    partial += ".tgdisk-part";
    try {
        std::ofstream out(partial, std::ios::binary | std::ios::trunc);
        check(out, partial);
        std::uint64_t written = 0;
        for (std::uint32_t i = 0; i < file->blocks.size(); ++i) {
            load_hashes(index, data, *file, i);
            const auto& block = file->blocks[i];
            for (std::uint32_t first = 0; first < frame_count(block.data_size); first += frames_per_read) {
                const auto bytes = read_frames(data, block, first, frames_per_read, Priority::interactive);
                write(out, bytes, partial);
                written += bytes.size();
            }
            spdlog::info("block {}/{} downloaded", i + 1, file->blocks.size());
        }
        out.close();
        check(out, partial);
        if (written != file->size) throw Error(std::format("{}: inconsistent size", remote.str()));
    } catch (...) {
        std::error_code ignored;
        fs::remove(partial, ignored);
        throw;
    }
    // Once complete, the download is kept: it may have taken hours.
    if (!rename_if_free(partial, local))
        throw Error(std::format("{} was created during the download, which is kept as {}", utf8(local), utf8(partial)));
}

BenchResult bench_file(Index& index, BlockStore& data, const TgPath& remote) {
    using Clock = std::chrono::steady_clock;
    const auto since = [](Clock::time_point start) {
        return std::chrono::duration<double>(Clock::now() - start).count();
    };
    auto file = index.file(remote);
    if (!file) throw Error(std::format("{}: no such file", remote.str()));
    if (file->size < 100'000'000) throw Error("file too small to measure a throughput: it must be at least 100 MB");
    for (std::uint32_t i = 0; i < file->blocks.size(); ++i) load_hashes(index, data, *file, i);

    BenchResult result;
    spdlog::info("Sequential read, one minute at most");
    const auto start = Clock::now();
    for (const auto& block : file->blocks)
        for (std::uint32_t first = 0; first < frame_count(block.data_size); first += frames_per_read)
            if (since(start) < 60) result.bytes += read_frames(data, block, first, frames_per_read, Priority::interactive).size();
    result.seconds = since(start);

    std::mt19937_64 random(std::random_device{}());
    std::uniform_int_distribution<std::uint64_t> position(0, file->size - 1);
    const auto jump = [&] {
        std::vector<double> seeks;
        for (int i = 0; i < 100; ++i) {
            auto offset = position(random);
            auto block = file->blocks.begin();
            while (offset >= block->data_size) offset -= (block++)->data_size;
            const auto seek = Clock::now();
            read_frames(data, *block, static_cast<std::uint32_t>(offset / FrameCodec::frame_payload), 1, Priority::interactive);
            seeks.push_back(since(seek));
        }
        std::ranges::sort(seeks);
        return seeks;
    };
    spdlog::info("100 random seeks");
    result.seeks = jump();

    spdlog::info("100 random seeks during a sequential read");
    std::atomic<bool> stop = false;
    auto ahead = std::async(std::launch::async, [&] {
        while (!stop)
            for (const auto& block : file->blocks)
                for (std::uint32_t first = 0; first < frame_count(block.data_size) && !stop; first += prefetch_group)
                    read_frames(data, block, first, prefetch_group, Priority::prefetch);
    });
    try {
        result.busy_seeks = jump();
    } catch (...) {
        stop = true;  // otherwise the destructor of `ahead` would wait forever
        throw;
    }
    stop = true;
    ahead.get();
    return result;
}

}  // namespace tgdisk
