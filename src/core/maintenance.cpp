#include "core/maintenance.hpp"

#include <spdlog/spdlog.h>

#include <format>

#include "codec/block.hpp"
#include "core/config.hpp"
#include "core/frames.hpp"
#include "meta/journal.hpp"

namespace tgdisk {
namespace {

constexpr std::uint32_t frames_per_read = 32;
constexpr std::int64_t day_ns = 86'400'000'000'000;

void check_contents(BlockStore& data, const File& file) {
    for (std::uint32_t i = 0; i < file.blocks.size(); ++i) {
        auto block = file.blocks[i];
        // The table on DATA must be right too: a rebuild relies on it.
        const auto hashes = read_hashes(data, block, file.file_id, i, Priority::interactive);
        if (!block.frame_hashes.empty() && block.frame_hashes != hashes)
            throw Error(std::format("block {}: its hash table has changed", hex(block.uid)));
        block.frame_hashes = hashes;
        for (std::uint32_t first = 0; first < frame_count(block.data_size); first += frames_per_read)
            read_frames(data, block, first, frames_per_read, Priority::interactive);
    }
}

bool inside(const TgPath& path, const TgPath& folder) {
    return path.names.size() > folder.names.size() &&
           std::equal(folder.names.begin(), folder.names.end(), path.names.begin(),
                      [](const auto& a, const auto& b) { return name_key(a) == name_key(b); });
}

// Where a file can come back: missing folders are created, but a file may have taken the place of one of them.
TgPath place_for(Index& index, const TgPath& wanted) {
    bool taken = index.exists(wanted);
    for (auto folder = wanted; !folder.names.empty();) {
        folder.names.pop_back();
        taken |= index.exists(folder) && !index.is_directory(folder);
    }
    return taken ? index.free_path(wanted, false) : wanted;
}

}  // namespace

std::size_t verify(Index& index, BlockStore& data, bool deep) {
    std::map<BlockUid, MessageId> present;
    for (const auto& block : data.list().get()) present.emplace(block.uid, block.id);
    std::size_t damaged = 0;
    for (const auto& [ino, file] : index.files()) {
        const auto path = index.path(ino).value().str();
        try {
            for (const auto& block : file.blocks)
                if (!present.contains(block.uid)) throw Error(std::format("block {} is missing from DATA", hex(block.uid)));
            if (deep) check_contents(data, file);
            spdlog::info("{}: good", path);
        } catch (const Error& error) {
            ++damaged;
            spdlog::error("{}: {}", path, error.what());
        }
    }
    return damaged;
}

Garbage collect_garbage(Index& index, BlockStore& data, MetaLog& meta, const Id& writer, std::uint32_t days, bool dry_run) {
    sync(index, meta);
    check_writer(index, writer);
    if (!index.writer()) return {};  // nothing was ever published: these blocks may be the first ones of another computer
    const auto limit = now_ns() - days * day_ns;
    const auto expired = index.expired_blocks(limit);
    const auto known = index.block_uids();
    const auto staged = index.staged_block_uids();

    Garbage garbage{expired.size(), 0};
    std::vector<MessageId> messages;
    for (const auto& block : data.list().get()) {
        const bool orphan = !known.contains(block.uid) && !staged.contains(block.uid) && block.time < limit / 1'000'000'000;
        garbage.orphans += orphan;
        if (orphan || expired.contains(block.uid)) messages.push_back(block.id);
    }
    if (dry_run) return garbage;

    if (!expired.empty()) {
        std::string uids;
        for (const auto& [uid, message] : expired) uids += std::format("{}\"{}\"", uids.empty() ? "" : ",", hex(uid));
        index.transaction([&] { record(index, "purge", {}, std::format(R"(,"blocks":[{}])", uids), writer); });
        // First META: a journal must never mention as usable a block already erased.
        sync(index, meta);
    }
    // Telegram takes at most 100 messages at a time.
    for (std::size_t i = 0; i < messages.size(); i += 100)
        data.remove(std::span(messages).subspan(i, std::min<std::size_t>(100, messages.size() - i))).get();
    return garbage;
}

std::size_t restore(Index& index, MetaLog& meta, const std::vector<TgPath>& paths, const Id& writer, std::uint64_t capacity) {
    sync(index, meta);
    check_writer(index, writer);
    const auto deleted = index.deleted();
    std::map<Id, const DeletedFile*> chosen;  // once each, even if the paths overlap
    std::uint64_t size = 0;
    for (const auto& path : paths) {
        bool found = false;
        for (const auto& file : deleted) {
            const bool itself = name_key(file.path.str()) == name_key(path.str());
            if (!itself && (!inside(file.path, path) || index.exists(file.path))) continue;
            found = true;
            if (chosen.emplace(file.file_id, &file).second) size += file.size;
        }
        if (!found) throw Error(std::format("{}: no deleted file to restore. \"tgdisk restore\" alone lists them", path.str()));
    }
    const auto used = index.total_size();
    if (size > capacity || used > capacity - size)
        throw Error(std::format("not enough room: {} needed, {} free. \"tgdisk set\" makes the disk larger", size_text(size),
                                size_text(capacity - std::min(used, capacity))));

    index.transaction([&] {
        for (const auto& [id, file] : chosen) {
            auto contents = index.generation(file->file_id, file->gen);
            ++contents.gen;
            const auto place = place_for(index, file->path);
            record_file(index, place, contents, file->mtime_ns, writer);
            spdlog::info("{} restored{}", file->path.str(), place.names == file->path.names ? "" : " as " + place.str());
        }
    });
    sync(index, meta);
    return chosen.size();
}

}  // namespace tgdisk
