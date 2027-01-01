#pragma once

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Checks that every block of every file is on DATA, and with `deep` downloads them to check their contents. Logs what is
// wrong, and returns the number of damaged files.
std::size_t verify(Index& index, BlockStore& data, bool deep);

struct Garbage {
    std::size_t expired = 0;  // blocks of files deleted or replaced
    std::size_t orphans = 0;  // blocks that belong to no file, after an interrupted upload
};

// Erases from DATA what nothing has needed for `days` days. With `dry_run`, only counts.
Garbage collect_garbage(Index& index, BlockStore& data, MetaLog& meta, const Id& writer, std::uint32_t days, bool dry_run);

// Brings back the files deleted at these paths, or inside them, without sending anything: their blocks are still on DATA. In a
// folder, files that exist again are left alone. A file named itself comes back next to the one that took its place. Returns
// how many came back; throws Error, without bringing back any, if a path has none or if they do not fit in `capacity`.
std::size_t restore(Index& index, MetaLog& meta, const std::vector<TgPath>& paths, const Id& writer, std::uint64_t capacity);

}  // namespace tgdisk
