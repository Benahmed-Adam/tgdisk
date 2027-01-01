#pragma once

#include <filesystem>
#include <functional>
#include <limits>
#include <vector>

#include "codec/block.hpp"
#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Writes a whole block to `out`, asking `next` for its frames in order, and returns their hash table.
Bytes write_block(const std::function<void(std::span<std::byte>)>& next, const std::filesystem::path& out, const BlockFooter& footer);

struct PutOptions {
    std::filesystem::path temporary;  // folder emptied at each upload
    std::uint32_t frames_per_block;
    Id writer;
    std::uint64_t capacity = std::numeric_limits<std::uint64_t>::max();  // size chosen for the disk
};

// Uploads a local file, reusing the unchanged blocks of the previous version.
void put_file(Index& index, BlockStore& data, MetaLog& meta, const std::filesystem::path& local, const TgPath& remote,
              const PutOptions& options);

// Downloads a file, checking every frame. Never overwrites `local`.
void get_file(Index& index, BlockStore& data, const TgPath& remote, const std::filesystem::path& local);

struct BenchResult {
    std::uint64_t bytes = 0;         // read in a row, in `seconds`
    double seconds = 0;
    std::vector<double> seeks;       // durations of the 100 seeks in seconds, sorted
    std::vector<double> busy_seeks;  // same, during a sequential read at low priority
};

// Reads a file sequentially for at most a minute, then 100 random frames twice. Uploads nothing.
BenchResult bench_file(Index& index, BlockStore& data, const TgPath& remote);

}  // namespace tgdisk
