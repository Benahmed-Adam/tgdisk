#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

std::int64_t now_ns();

// Adds an operation to the journal and applies it, within the caller's transaction. `fields` is JSON starting with a comma.
void record(Index& index, std::string_view op, const TgPath& path, std::string_view fields, const Id& writer);
// Same, for the new contents of a file and its missing folders.
void record_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer);
// Same, in its own transaction.
void commit_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer);

// Throws WriteRefused if another machine was the last to write: it may still be writing.
void check_writer(Index& index, const Id& writer);
// Makes this machine the one that writes.
void take_over(Index& index, BlockStore& data, MetaLog& meta, const Id& writer);

// Publishes the pending records to META. Throws WriteRefused if META has moved on without this index: publishing on top would
// create two competing continuations of the journal, and no rebuild would be possible any more. `mutex` guards the index and
// stays free during exchanges with META.
void sync(Index& index, std::mutex& mutex, MetaLog& meta);
void sync(Index& index, MetaLog& meta);

// Applies to the index what META has published since, without publishing anything. Returns the number of operations added,
// and throws WriteRefused if the two have diverged. `mutex` guards the index and stays free during exchanges with META.
// `limit`: how many segments to read at first, more if they do not reach back to what the index knows.
std::int64_t catch_up(Index& index, std::mutex& mutex, MetaLog& meta, std::size_t limit = 1);

// Repeats on META, in a single message, all that was published: a rebuild then reads it instead of each segment. Nothing is
// removed, and a rebuild does without it if it is damaged.
void add_checkpoint(Index& index, std::mutex& mutex, MetaLog& meta);

// To call before adding anything to an index. If it knows nothing, the one that gave their names to the files waiting in
// `staging` was lost: they are put aside, otherwise the next mount would delete them as leftovers.
void set_aside_nameless(Index& index, const std::filesystem::path& staging);

// Replaces the index with the one META describes, and reports the blocks missing or orphaned on DATA. Files not sent yet, in
// the "staging" folder next to the index, are kept.
void rebuild(const std::filesystem::path& index_file, MetaLog& meta, BlockStore& data);

}  // namespace tgdisk
