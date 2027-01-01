#include "index/index.hpp"

#include <sqlite3.h>

#include <format>
#include <iterator>

#include "codec/block.hpp"
#include "index/schema.hpp"
#include "platform/platform.hpp"

namespace tgfs {

Index::Index(const std::filesystem::path& file) : db_(open_database(file)) {
    execute("PRAGMA synchronous = FULL; PRAGMA foreign_keys = ON;");

    Statement version(db_.get(), "PRAGMA user_version");
    version.step();
    const auto known = static_cast<std::int64_t>(std::size(migrations));
    if (version.integer(0) > known) throw Error("index écrit par une version plus récente de TgFS");
    for (auto next = version.integer(0); next < known; ++next)
        transaction([&] {
            execute(migrations[next]);
            execute(std::format("PRAGMA user_version = {}", next + 1).c_str());
        });
}

void Index::execute(const char* sql) { tgfs::execute(db_.get(), sql); }

// SQLite peut déjà avoir annulé la transaction de lui-même : l'échec est alors normal.
void Index::rollback() noexcept { sqlite3_exec(db_.get(), "ROLLBACK", nullptr, nullptr, nullptr); }

std::optional<Index::Inode> Index::find(const TgPath& path) {
    Inode inode{1, true};
    for (const auto& name : path.names) {
        Statement row(db_.get(), "SELECT ino, kind = 1 FROM inodes WHERE parent = ? AND name_key = ?", inode.ino,
                      name_key(name));
        if (!row.step()) return std::nullopt;
        inode = {row.integer(0), row.integer(1) != 0};
    }
    return inode;
}

bool Index::is_directory(const TgPath& path) {
    const auto inode = find(path);
    return inode && inode->directory;
}

std::vector<Entry> Index::entries(const char* column, std::int64_t ino) {
    const auto sql = std::format(R"(
        SELECT i.ino, i.name, i.kind = 1, coalesce(g.size, 0), i.ctime_ns, i.mtime_ns
        FROM inodes i LEFT JOIN generations g ON g.file_id = i.file_id AND g.gen = i.current_gen
        WHERE i.{} = ? ORDER BY i.kind, i.name_key)",
                                 column);
    Statement row(db_.get(), sql.c_str(), ino);
    std::vector<Entry> entries;
    while (row.step())
        entries.push_back({row.integer(0), row.text(1), row.integer(2) != 0, static_cast<std::uint64_t>(row.integer(3)),
                           row.integer(4), row.integer(5)});
    return entries;
}

std::optional<Entry> Index::stat(const TgPath& path) {
    const auto inode = find(path);
    if (!inode) return std::nullopt;
    return entries("ino", inode->ino).at(0);
}

std::vector<Entry> Index::list(const TgPath& path) {
    const auto inode = find(path);
    if (!inode) throw Error(std::format("{} : introuvable", path.str()));
    return entries(inode->directory ? "parent" : "ino", inode->ino);
}

std::optional<File> Index::file(const TgPath& path) {
    const auto inode = find(path);
    if (!inode || inode->directory) return std::nullopt;
    Statement row(db_.get(), R"(
        SELECT i.file_id, g.gen, g.size
        FROM inodes i JOIN generations g ON g.file_id = i.file_id AND g.gen = i.current_gen WHERE i.ino = ?)",
                  inode->ino);
    if (!row.step()) return std::nullopt;
    File file{row.id(0), row.integer(1), static_cast<std::uint64_t>(row.integer(2)), {}};
    Statement block(db_.get(), R"(
        SELECT block_uid, message_id, data_size, frame_hashes FROM generation_blocks JOIN blocks USING (block_uid)
        WHERE file_id = ? AND gen = ? ORDER BY block_index)",
                    file.file_id, file.gen);
    while (block.step())
        file.blocks.push_back(
            {block.id(0), block.integer(1), static_cast<std::uint64_t>(block.integer(2)), block.blob(3)});
    return file;
}

std::set<BlockUid> Index::block_uids() {
    std::set<BlockUid> uids;
    for (Statement row(db_.get(), "SELECT block_uid FROM blocks"); row.step();) uids.insert(row.id(0));
    return uids;
}

std::uint64_t Index::total_size() {
    Statement row(db_.get(), R"(
        SELECT coalesce(sum(g.size), 0) FROM inodes i JOIN generations g ON g.file_id = i.file_id AND g.gen = i.current_gen)");
    row.step();
    return static_cast<std::uint64_t>(row.integer(0));
}

void Index::check() {
    Statement row(db_.get(), "PRAGMA quick_check");
    if (!row.step() || row.text(0) != "ok") throw Error("index abîmé : lancez « tgfs rebuild »");
}

Head Index::head() {
    Statement row(db_.get(), "SELECT seq, record FROM journal ORDER BY seq DESC LIMIT 1");
    if (!row.step()) return {};
    return {row.integer(0), hex(blake3({row.blob(1)}))};
}

void Index::apply(std::string_view record, bool published) {
    Statement fields(db_.get(), "SELECT ?1->>'seq', ?1->>'prev', ?1->>'op', ?1->>'path'", record);
    fields.step();
    const auto seq = fields.integer(0);
    const auto last = head();
    if (seq <= last.seq) {
        if (seq_of(record) != seq) throw Error(std::format("journal : deux enregistrements n° {} différents", seq));
        return;
    }
    if (seq != last.seq + 1 || fields.text(1) != last.hash)
        throw Error(std::format("journal : chaîne rompue après l'enregistrement n° {}", last.seq));

    const auto path = TgPath::parse(fields.text(3));
    if (path.names.empty()) throw Error(std::format("journal : enregistrement n° {} sans chemin", seq));
    const auto& name = path.names.back();
    const TgPath folder{{path.names.begin(), path.names.end() - 1}};
    const auto parent = find(folder);
    if (!parent || !parent->directory) throw Error(std::format("{} n'est pas un dossier", folder.str()));

    const auto op = fields.text(2);
    if (op == "mkdir") {
        Statement(db_.get(), R"(
            INSERT INTO inodes (parent, name, name_key, kind, attributes, ctime_ns, mtime_ns)
            VALUES (?2, ?3, ?4, 1, 0, ?1->>'time_ns', ?1->>'time_ns'))",
                  record, parent->ino, name, name_key(name))
            .step();
    } else if (op == "publish") {
        Statement(db_.get(), R"(
            INSERT INTO inodes (parent, name, name_key, kind, attributes, ctime_ns, mtime_ns, file_id, current_gen)
            VALUES (?2, ?3, ?4, 2, 0, ?1->>'time_ns', ?1->>'mtime_ns', unhex(?1->>'file_id'), ?1->>'gen')
            ON CONFLICT (parent, name_key) DO UPDATE SET mtime_ns = excluded.mtime_ns, current_gen = excluded.current_gen
            WHERE kind = 2 AND file_id = excluded.file_id)",
                  record, parent->ino, name, name_key(name))
            .step();
        if (sqlite3_changes(db_.get()) != 1) throw Error(std::format("{} existe déjà", path.str()));
        Statement(db_.get(), "UPDATE generations SET state = 'OBSOLETE' WHERE file_id = unhex(?1->>'file_id')", record).step();
        Statement(db_.get(), R"(
            INSERT INTO generations (file_id, gen, size, state, created_ns)
            VALUES (unhex(?1->>'file_id'), ?1->>'gen', ?1->>'size', iif(?2, 'PUBLISHED', 'UPLOADING'), ?1->>'time_ns'))",
                  record, published)
            .step();
        Statement(db_.get(), R"(
            INSERT INTO blocks (block_uid, message_id, data_size, frame_hashes)
            SELECT unhex(value->>'uid'), value->>'msg', value->>'size', x'' FROM json_each(?1, '$.blocks') WHERE true
            ON CONFLICT (block_uid) DO NOTHING)",
                  record)
            .step();
        Statement(db_.get(), R"(
            INSERT INTO generation_blocks (file_id, gen, block_index, block_uid)
            SELECT unhex(?1->>'file_id'), ?1->>'gen', key, unhex(value->>'uid') FROM json_each(?1, '$.blocks'))",
                  record)
            .step();
    } else {
        throw Error(std::format("journal : opération « {} » inconnue, mettez TgFS à jour", op));
    }
    Statement(db_.get(), "INSERT INTO journal (seq, record, published) VALUES (?, CAST(? AS BLOB), ?)", seq, record, published)
        .step();
}

void Index::set_frame_hashes(const BlockUid& uid, View hashes) {
    Statement(db_.get(), "UPDATE blocks SET frame_hashes = ? WHERE block_uid = ?", hashes, uid).step();
}

std::vector<std::string> Index::pending() {
    std::vector<std::string> records;
    for (Statement row(db_.get(), "SELECT CAST(record AS TEXT) FROM journal WHERE published = 0 ORDER BY seq"); row.step();)
        records.push_back(row.text(0));
    return records;
}

std::int64_t Index::published_seq() {
    Statement row(db_.get(), "SELECT coalesce(max(seq), 0) FROM journal WHERE published = 1");
    row.step();
    return row.integer(0);
}

std::optional<std::int64_t> Index::seq_of(std::string_view record) {
    Statement row(db_.get(), "SELECT seq FROM journal WHERE seq = ?1->>'seq' AND record = CAST(?1 AS BLOB)", record);
    if (!row.step()) return std::nullopt;
    return row.integer(0);
}

void Index::mark_published(std::int64_t seq) {
    transaction([&] {
        Statement(db_.get(), R"(
            UPDATE generations SET state = 'PUBLISHED' WHERE state = 'UPLOADING' AND (file_id, gen) IN (
                SELECT unhex(record->>'file_id'), record->>'gen'
                FROM (SELECT CAST(record AS TEXT) AS record FROM journal WHERE published = 0 AND seq <= ?)
                WHERE record->>'op' = 'publish'))",
                  seq)
            .step();
        Statement(db_.get(), "UPDATE journal SET published = 1 WHERE published = 0 AND seq <= ?", seq).step();
    });
}

}  // namespace tgfs
