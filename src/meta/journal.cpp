#include "meta/journal.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <format>

namespace fs = std::filesystem;

namespace tgfs {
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

// Les fichiers -wal et -shm suivent la base : SQLite appliquerait sinon l'ancien journal à la nouvelle.
void rename_database(const fs::path& from, const fs::path& to) {
    for (const auto* suffix : {"", "-wal", "-shm"}) {
        auto source = from, target = to;
        source += suffix;
        target += suffix;
        fs::remove(target);
        if (fs::exists(source)) fs::rename(source, target);
    }
}

}  // namespace

void commit_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer) {
    const auto now =
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const auto record = [&](std::string_view op, const TgPath& target, std::string_view fields) {
        const auto head = index.head();
        // Rien à échapper : TgPath refuse guillemets, antislashs et caractères de contrôle.
        index.apply(std::format(R"({{"seq":{},"prev":"{}","writer":"{}","op":"{}","path":"{}","time_ns":{}{}}})",
                                head.seq + 1, head.hash, hex(writer), op, target.str(), now, fields),
                    false);
    };
    index.transaction([&] {
        TgPath folder;
        for (std::size_t i = 0; i + 1 < path.names.size(); ++i) {
            folder.names.push_back(path.names[i]);
            if (!index.exists(folder)) record("mkdir", folder, "");
        }
        std::string blocks;
        for (const auto& block : file.blocks)
            blocks += std::format(R"({}{{"uid":"{}","msg":{},"size":{}}})", blocks.empty() ? "" : ",", hex(block.uid),
                                  block.message_id, block.data_size);
        record("publish", path,
               std::format(R"(,"mtime_ns":{},"file_id":"{}","gen":{},"size":{},"blocks":[{}])", mtime_ns,
                           hex(file.file_id), file.gen, file.size, blocks));
        for (const auto& block : file.blocks) index.set_frame_hashes(block.uid, block.frame_hashes);
    });
}

void sync(Index& index, MetaLog& meta) {
    const auto last = meta.segments(1).get();
    const auto records = last.empty() ? std::vector<std::string>() : lines(last.back());
    // META peut contenir des enregistrements encore en attente ici, si la confirmation de leur envoi s'est perdue.
    const auto remote = records.empty() ? 0 : index.seq_of(records.back()).value_or(-1);
    if (remote < index.published_seq())
        throw Error("l'index local ne correspond plus à META : lancez « tgfs rebuild »");
    index.mark_published(remote);

    const auto pending = index.pending();
    if (pending.empty()) return;
    std::string segment;
    for (const auto& record : pending) segment += record + '\n';
    const auto end = remote + static_cast<std::int64_t>(pending.size());
    meta.append(std::format("{:012}-{:012}.jsonl", remote + 1, end), segment).get();
    index.mark_published(end);
}

std::int64_t catch_up(Index& index, std::mutex& mutex, MetaLog& meta) {
    for (std::size_t limit = 1;; limit *= 8) {
        const auto segments = meta.segments(limit).get();
        std::vector<std::string> records;
        for (const auto& segment : segments)
            for (auto& record : lines(segment)) records.push_back(std::move(record));
        const std::lock_guard lock(mutex);
        // Remonter jusqu'à un enregistrement connu, pour que la suite s'enchaîne.
        if (segments.size() == limit && !records.empty() && !index.seq_of(records.front())) continue;
        const auto before = index.head().seq;
        index.transaction([&] {
            for (const auto& record : records) index.apply(record, true);
        });
        return index.head().seq - before;
    }
}

// shortcut: relit tout META, sans checkpoint ; à ajouter avant que le journal atteigne quelques milliers de segments.
void rebuild(const fs::path& index_file, MetaLog& meta, BlockStore& data) {
    if (fs::exists(index_file)) {
        try {
            Index old(index_file);
            try {
                sync(old, meta);
            } catch (const Error&) {
                // Attendu : l'index est en retard sur META, c'est pour cela qu'on le reconstruit.
            }
            for (const auto& record : old.pending())
                spdlog::warn("opération jamais publiée, à refaire : {}", record);
        } catch (const Error& error) {
            spdlog::warn("ancien index illisible : {}", error.what());
        }
    }

    auto fresh = index_file, previous = index_file;
    fresh += ".new";
    previous += ".old";
    for (const auto* suffix : {"", "-wal", "-shm"}) fs::remove(fs::path(fresh) += suffix);
    std::set<BlockUid> missing;
    {
        Index index(fresh);
        index.transaction([&] {
            for (const auto& segment : meta.segments().get())
                for (const auto& record : lines(segment)) index.apply(record, true);
        });
        missing = index.block_uids();
        spdlog::info("{} opérations rejouées", index.head().seq);
    }
    rename_database(index_file, previous);
    rename_database(fresh, index_file);

    std::size_t orphans = 0;
    for (const auto& block : data.list().get()) orphans += 1 - missing.erase(block.uid);
    for (const auto& uid : missing) spdlog::error("bloc {} absent de DATA : son fichier est incomplet", hex(uid));
    if (orphans > 0) spdlog::warn("{} blocs de DATA n'appartiennent à aucun fichier", orphans);
}

}  // namespace tgfs
