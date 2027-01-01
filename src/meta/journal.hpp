#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Adds the file to the tree and the journal, with the missing folders, in a single transaction.
void commit_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer);

// Publishes the pending records to META. Throws Error if META has moved on without this index: publishing on top would
// create two competing continuations of the journal, and no rebuild would be possible any more.
void sync(Index& index, MetaLog& meta);

// Applies to the index what META has published since, without publishing anything. Returns the number of operations added,
// and throws Error if the two have diverged. `mutex` guards the index and stays free during exchanges with META.
std::int64_t catch_up(Index& index, std::mutex& mutex, MetaLog& meta);

// Replaces the index with the one META describes, and reports the blocks missing or orphaned on DATA.
void rebuild(const std::filesystem::path& index_file, MetaLog& meta, BlockStore& data);

}  // namespace tgdisk
