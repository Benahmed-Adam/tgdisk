#pragma once

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Frames per prefetch request. Enough for throughput, few enough for an application waiting for a frame already on its
// way not to wait more than 2 seconds.
inline constexpr std::uint32_t prefetch_group = 8;

// True if `frames`, one or more consecutive frames, has the expected hashes.
bool frames_valid(View frames, View hashes);

// Hash table of block `block_index` of a file, read from its footer: after a rebuild, the index no longer knows it.
Bytes read_hashes(BlockStore& data, const BlockRef& block, const Id& file_id, std::uint32_t block_index, Priority priority);

// Reads and checks `count` frames from `first`, or fewer at the end of the block.
Bytes read_frames(BlockStore& data, const BlockRef& block, std::uint32_t first, std::uint32_t count, Priority priority);

}  // namespace tgdisk
