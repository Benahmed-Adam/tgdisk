#include "meta/journal.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <map>
#include <optional>
#include <set>

#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

std::vector<std::string> lines(std::string_view segment) {
    std::vector<std::string> out;
    while (!segment.empty()) {
        const auto end = std::min(segment.find('\n'), segment.size());
        if (end > 0) out.emplace_back(segment.substr(0, end));
        segment.remove_prefix(std::min(end + 1, segment.size()));
    }
    return out;
}

// The -wal and -shm files follow the database: otherwise SQLite would apply the old journal to the new one.
void rename_database(const fs::path& from, const fs::path& to) {
    for (const auto* suffix : {"", "-wal", "-shm"}) {
        auto source = from, target = to;
        source += suffix;
        target += suffix;
        fs::remove(target);
        if (fs::exists(source)) fs::rename(source, target);
    }
}

// The "tgdisk gc" of another computer erases those META does not know, even if this one counts on them.
std::set<BlockUid> blocks_present(BlockStore& data) {
    std::set<BlockUid> uids;
    for (const auto& block : data.list().get()) uids.insert(block.uid);
    return uids;
}

}  // namespace

std::int64_t now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

void record(Index& index, std::string_view op, const TgPath& path, std::string_view fields, const Id& writer) {
    const auto head = index.head();
    // Nothing to escape: TgPath refuses quotes, backslashes and control characters.
    index.apply(std::format(R"({{"seq":{},"prev":"{}","writer":"{}","op":"{}","path":"{}","time_ns":{}{}}})", head.seq + 1,
                            head.hash, hex(writer), op, path.str(), now_ns(), fields),
                false);
}

void record_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer) {
    TgPath folder;
    for (std::size_t i = 0; i + 1 < path.names.size(); ++i) {
        folder.names.push_back(path.names[i]);
        if (!index.exists(folder)) record(index, "mkdir", folder, "", writer);
    }
    std::string blocks;
    for (const auto& block : file.blocks)
        blocks += std::format(R"({}{{"uid":"{}","msg":{},"size":{}}})", blocks.empty() ? "" : ",", hex(block.uid),
                              block.message_id, block.data_size);
    record(index, "publish", path,
           std::format(R"(,"mtime_ns":{},"file_id":"{}","gen":{},"size":{},"blocks":[{}])", mtime_ns, hex(file.file_id),
                       file.gen, file.size, blocks),
           writer);
    for (const auto& block : file.blocks)
        if (!block.frame_hashes.empty()) index.set_frame_hashes(block.uid, block.frame_hashes);
}

void commit_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer) {
    index.transaction([&] { record_file(index, path, file, mtime_ns, writer); });
}

void check_writer(Index& index, const Id& writer) {
    if (index.writer().value_or(writer) != writer)
        throw WriteRefused("another computer was the last to write to this disk: if it has finished, run \"tgdisk takeover\" here");
}

void take_over(Index& index, BlockStore& data, MetaLog& meta, const Id& writer) {
    std::mutex mutex;
    catch_up(index, mutex, meta);
    if (index.writer().value_or(writer) != writer) {
        const auto staged = index.staged();
        const auto present = staged.empty() ? std::set<BlockUid>() : blocks_present(data);
        index.transaction([&] {
            record(index, "takeover", {}, "", writer);
            for (const auto& file : staged)
                for (auto [i, block] : index.staged_blocks(file.ino)) {
                    if (present.contains(block.uid)) continue;
                    block.message_id = 0;  // to be sent again
                    index.stage_block(file.ino, i, block);
                }
        });
    }
    sync(index, meta);
}

void sync(Index& index, std::mutex& mutex, MetaLog& meta) {
    const auto last = meta.segments(1).get();
    const auto records = last.empty() ? std::vector<std::string>() : lines(last.back());
    std::unique_lock lock(mutex);
    // META may hold records still pending here, if the confirmation of their upload was lost.
    const auto remote = records.empty() ? 0 : index.seq_of(records.back()).value_or(-1);
    if (remote < index.published_seq())
        throw WriteRefused("the local index no longer matches META: run \"tgdisk rebuild\"");
    index.mark_published(remote);

    const auto pending = index.pending();
    if (pending.empty()) return;
    std::string segment;
    for (const auto& record : pending) segment += record + '\n';
    const auto end = remote + static_cast<std::int64_t>(pending.size());
    lock.unlock();
    meta.append(std::format("{:012}-{:012}.jsonl", remote + 1, end), segment).get();
    lock.lock();
    index.mark_published(end);
}

void sync(Index& index, MetaLog& meta) {
    std::mutex mutex;
    sync(index, mutex, meta);
}

std::int64_t catch_up(Index& index, std::mutex& mutex, MetaLog& meta, std::size_t limit) {
    for (;; limit *= 8) {
        const auto segments = meta.segments(limit).get();
        std::vector<std::string> records;
        for (const auto& segment : segments)
            for (auto& record : lines(segment)) records.push_back(std::move(record));
        const std::lock_guard lock(mutex);
        // Go back to a known record, so that what follows chains on to it.
        if (segments.size() == limit && !records.empty() && !index.seq_of(records.front())) continue;
        const auto before = index.head().seq;
        try {
            index.transaction([&] {
                for (const auto& record : records) index.apply(record, true);
            });
        } catch (const Error& error) {
            throw WriteRefused(std::format("{}. Another computer has written at the same time: run \"tgdisk rebuild\"", error.what()));
        }
        return index.head().seq - before;
    }
}

void add_checkpoint(Index& index, std::mutex& mutex, MetaLog& meta) {
    std::string name, records;
    {
        const std::lock_guard lock(mutex);
        name = std::format("{:012}{}", index.published_seq(), checkpoint_suffix);
        for (const auto& record : index.published()) records += record + '\n';
    }
    meta.append(name, records).get();
}

namespace {

// Brings to the fresh index what only the old one knows: files sent whose publication on META never happened, and files waiting
// to be sent, in `staging`. `present`: the blocks of DATA.
void keep_unsent(Index& old, Index& fresh, const fs::path& staging, const std::set<BlockUid>& present) {
    std::vector<std::string> lost, others;  // operations META does not have, and those this computer did not know
    for (auto& record : old.pending())
        if (!fresh.seq_of(record)) lost.push_back(std::move(record));
    if (!lost.empty())
        for (auto& record : fresh.published())
            if (!old.seq_of(record)) others.push_back(std::move(record));
    std::map<std::int64_t, std::int64_t> inodes;  // from the old index to the fresh one
    const auto published = fresh.files();
    for (const auto& [ino, file] : old.files()) {
        const auto concerns = [key = std::format(R"("file_id":"{}")", hex(file.file_id))](const std::string& record) {
            return record.find(key) != std::string::npos;
        };
        if (std::erase_if(lost, concerns) == 0) continue;
        const auto path = old.path(ino).value();
        const auto mtime_ns = old.stat(ino).value().mtime_ns;
        const auto older = std::ranges::find_if(published, [&](const auto& other) { return other.second.file_id == file.file_id; });
        const bool elsewhere = std::ranges::any_of(others, concerns);
        if (std::ranges::any_of(old.staged(ino), &StagedFile::complete)) {
            // Its contents are still here: they are sent again, except the blocks that take_over() finds on DATA. These bear the
            // identifier of the file, which must stay the same: that of an older version, or its own if no other computer saw it.
            const bool next_generation = older != published.end() && !elsewhere;
            const bool same_id = next_generation || file.gen == 1;
            fresh.transaction([&] {
                inodes[ino] = next_generation ? older->first
                                              : fresh.add_unsent(fresh.free_path(path, elsewhere),
                                                                 same_id ? file.file_id : random_id(), mtime_ns);
                for (std::uint32_t i = 0; same_id && i < file.blocks.size(); ++i) fresh.stage_block(inodes[ino], i, file.blocks[i]);
            });
            continue;
        }
        if (!std::ranges::all_of(file.blocks, [&](const BlockRef& block) { return present.contains(block.uid); })) {
            spdlog::error("{}: its last version is lost, another computer erased it before it was published", path.str());
            continue;
        }
        TgPath kept;
        if (!elsewhere) {
            kept = older != published.end() ? fresh.path(older->first).value() : fresh.free_path(path, false);
            commit_file(fresh, kept, file, mtime_ns, old.writer().value());
        } else {
            // Changed elsewhere too: both are kept. A block belongs to one file, so this version is sent again, as another one.
            StagedFile copy{.file = hex(random_id()) + ".bin", .complete = true, .size = file.size, .mtime_ns = mtime_ns,
                            .base_size = file.size};
            kept = fresh.free_path(path, true);
            fs::create_directories(staging);  // missing if the disk was never mounted here
            write_file(staging / copy.file, "");
            fresh.transaction([&] {
                copy.ino = fresh.add_unsent(kept, random_id(), mtime_ns);
                fresh.stage(copy, file);
            });
        }
        spdlog::info("{} was sent but not published, kept as {}", path.str(), kept.str());
    }
    for (const auto& record : lost) spdlog::warn("operation never published, to be done again: {}", record);

    const auto files = fresh.files();
    fresh.transaction([&] {
        for (auto staged : old.staged()) {
            if (staged.seq != 0 && !inodes.contains(staged.ino)) continue;  // META knows this version
            staged.seq = 0;
            const auto path = old.path(staged.ino).value();
            if (!inodes.contains(staged.ino)) {
                const auto base = old.file(staged.ino);
                const auto same = std::ranges::find_if(files, [&](const auto& file) {
                    return base && file.second.file_id == base->file_id && file.second.gen == base->gen &&
                           std::ranges::equal(file.second.blocks, base->blocks, {}, &BlockRef::uid, &BlockRef::uid);
                });
                // Changed elsewhere in the meantime: both versions are kept.
                inodes[staged.ino] = same != files.end()
                                         ? same->first
                                         : fresh.add_unsent(fresh.free_path(path, base.has_value()), random_id(), staged.mtime_ns);
            }
            staged.ino = inodes[staged.ino];
            fresh.stage(staged, old.staged_base(staged.file));
            spdlog::info("{} is still waiting to be sent, as {}", path.str(), fresh.path(staged.ino).value().str());
        }
    });
}

// Created again after it was lost, or never used.
bool knows_nothing(Index& index) { return index.head().seq == 0 && index.staged().empty(); }

// Without an index, the files waiting to be sent have lost their names: they are put aside, never deleted.
void set_aside(const fs::path& staging) {
    if (!fs::exists(staging) || fs::is_empty(staging)) return;
    const auto aside = staging.parent_path() / std::format("staging-lost-{}", now_ns() / 1'000'000'000);
    fs::rename(staging, aside);
    spdlog::warn("files never sent are in {}: their names are lost with the old index", utf8(aside));
}

}  // namespace

void set_aside_nameless(Index& index, const fs::path& staging) {
    if (knows_nothing(index)) set_aside(staging);
}

void rebuild(const fs::path& index_file, MetaLog& meta, BlockStore& data) {
    std::optional<Index> old;
    if (fs::exists(index_file)) {
        try {
            old.emplace(index_file);
            old->check();
        } catch (const Error& error) {
            spdlog::warn("unreadable old index: {}", error.what());
            old.reset();
        }
    }
    try {
        // A network error ends the rebuild here: the old index is good, and only it knows the files not sent yet.
        if (old) sync(*old, meta);
    } catch (const WriteRefused&) {
        // Expected: the index lags behind META, which is why it is being rebuilt.
    }

    auto fresh = index_file, previous = index_file;
    fresh += ".new";
    previous += ".old";
    std::optional<Index> index;
    const auto start = [&] {
        index.reset();
        for (const auto* suffix : {"", "-wal", "-shm"}) fs::remove(fs::path(fresh) += suffix);
        index.emplace(fresh);
    };
    const auto replay = [&](const std::vector<std::string>& segments) {
        index->transaction([&] {
            for (const auto& segment : segments)
                for (const auto& record : lines(segment)) index->apply(record, true);
        });
    };
    start();
    try {
        if (const auto checkpoint = meta.checkpoint().get(); !checkpoint.empty()) {
            replay({checkpoint});
            // One segment more than needed: the last one the checkpoint repeats must be the same on both sides.
            std::mutex mutex;
            catch_up(*index, mutex, meta, meta.since_checkpoint().get() + 1);
        }
    } catch (const std::exception& error) {
        spdlog::warn("checkpoint ignored, the whole journal is read: {}", error.what());
        start();
    }
    if (index->head().seq == 0) replay(meta.segments().get());
    auto missing = index->block_uids();
    spdlog::info("{} operations replayed", index->head().seq);
    const auto staging = index_file.parent_path() / "staging";
    const auto present = blocks_present(data);
    if (old && !knows_nothing(*old)) keep_unsent(*old, *index, staging, present);
    else set_aside(staging);
    index.reset();
    old.reset();
    rename_database(index_file, previous);
    rename_database(fresh, index_file);

    std::size_t orphans = 0;
    for (const auto& uid : present) orphans += 1 - missing.erase(uid);
    for (const auto& uid : missing) spdlog::error("block {} missing from DATA: its file is incomplete", hex(uid));
    if (orphans > 0) spdlog::warn("{} blocks of DATA belong to no file", orphans);
}

}  // namespace tgdisk
