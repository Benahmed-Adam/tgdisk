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

}  // namespace tgdisk
