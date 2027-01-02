#include "index/index.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <format>
#include <iterator>

#include "codec/block.hpp"
#include "index/schema.hpp"
#include "platform/platform.hpp"

namespace tgdisk {

StagedFile::Part StagedFile::part(std::uint64_t offset, std::uint64_t end) const {
    constexpr std::uint64_t payload = FrameCodec::frame_payload;
    const auto staged = [&](std::uint64_t position) {
        const auto bit = position / payload;
        return position >= base_size || (bit / 8 < frames.size() && std::to_integer<int>(frames[bit / 8] >> (bit % 8)) % 2 == 1);
    };
    const bool here = staged(offset);
    while (offset < end && staged(offset) == here)
        offset = offset >= base_size ? end : std::min({end, base_size, (offset / payload + 1) * payload});
    return {here, offset};
}

std::uint64_t StagedFile::staged_bytes(std::uint64_t begin, std::uint64_t end) const {
    std::uint64_t sum = 0;
    while (begin < end) {
        const auto next = part(begin, end);
        if (next.staged) sum += next.end - begin;
        begin = next.end;
    }
    return sum;
}

void StagedFile::add_frames(std::uint64_t begin, std::uint64_t end) {
    for (auto bit = begin / FrameCodec::frame_payload; bit * FrameCodec::frame_payload < end; ++bit) {
        if (bit / 8 >= frames.size()) frames.resize(bit / 8 + 1);
        frames[bit / 8] |= std::byte{1} << (bit % 8);
    }
}

Index::Index(const std::filesystem::path& file) : db_(open_database(file)) {
    execute("PRAGMA synchronous = FULL; PRAGMA foreign_keys = ON;");

    const auto version = [&] {
        Statement row(db_.get(), "PRAGMA user_version");
        row.step();
        return row.integer(0);
    }();  // closed here: a running statement would prevent the migrations from dropping a table
    const auto known = static_cast<std::int64_t>(std::size(migrations));
    if (version > known) throw Error("index written by a newer version of tgdisk");
    for (auto next = version; next < known; ++next)
        transaction([&] {
            execute(migrations[next]);
            execute(std::format("PRAGMA user_version = {}", next + 1).c_str());
        });
}

void Index::execute(const char* sql) { tgdisk::execute(db_.get(), sql); }

// SQLite may already have rolled back on its own: failing is then normal.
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
        SELECT i.ino, i.name, i.kind = 1, coalesce(s.size, g.size, 0), i.ctime_ns, coalesce(s.mtime_ns, i.mtime_ns)
        FROM inodes i LEFT JOIN staged s ON s.ino = i.ino AND s.complete = 1
        LEFT JOIN generations g ON g.file_id = i.file_id AND g.gen = i.current_gen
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

std::optional<Entry> Index::stat(std::int64_t ino) {
    auto found = entries("ino", ino);
    if (found.empty()) return std::nullopt;
    return std::move(found.front());
}

std::vector<Entry> Index::list(std::int64_t folder) { return entries("parent", folder); }

std::vector<std::int64_t> Index::files_after(std::int64_t ino, std::int64_t limit) {
    Statement row(db_.get(), R"(
        SELECT next.ino FROM inodes this JOIN inodes next ON next.parent = this.parent AND next.name_key > this.name_key
        WHERE this.ino = ? AND next.kind = 2 ORDER BY next.name_key LIMIT ?)",
                  ino, limit);
    std::vector<std::int64_t> files;
    while (row.step()) files.push_back(row.integer(0));
    return files;
}

std::vector<Entry> Index::list(const TgPath& path) {
    const auto inode = find(path);
    if (!inode) throw Error(std::format("{}: not found", path.str()));
    return entries(inode->directory ? "parent" : "ino", inode->ino);
}

std::optional<File> Index::file(const TgPath& path) {
    const auto inode = find(path);
    if (!inode) return std::nullopt;
    return file(inode->ino);
}

std::optional<File> Index::file(std::int64_t ino) {
    Statement row(db_.get(), "SELECT file_id, current_gen FROM inodes WHERE ino = ? AND current_gen IS NOT NULL", ino);
    if (!row.step()) return std::nullopt;
    return generation(row.id(0), row.integer(1));
}

File Index::generation(const Id& file_id, std::int64_t gen) {
    Statement row(db_.get(), "SELECT size FROM generations WHERE file_id = ? AND gen = ?", file_id, gen);
    if (!row.step()) throw Error("version missing from the index");
    File file{file_id, gen, static_cast<std::uint64_t>(row.integer(0)), {}};
    Statement block(db_.get(), R"(
        SELECT block_uid, message_id, data_size, frame_hashes FROM generation_blocks JOIN blocks USING (block_uid)
        WHERE file_id = ? AND gen = ? ORDER BY block_index)",
                    file.file_id, file.gen);
    while (block.step())
        file.blocks.push_back(
            {block.id(0), block.integer(1), static_cast<std::uint64_t>(block.integer(2)), block.blob(3)});
    return file;
}

std::vector<std::pair<std::int64_t, File>> Index::files() {
    std::vector<std::pair<std::int64_t, File>> all;
    for (Statement row(db_.get(), "SELECT ino FROM inodes WHERE current_gen IS NOT NULL ORDER BY ino"); row.step();)
        all.emplace_back(row.integer(0), file(row.integer(0)).value());
    return all;
}

std::vector<DeletedFile> Index::deleted() {
    // The tree forgets the name of a deleted file: it comes from the operation of the journal that removed it, found by its time.
    Statement row(db_.get(), R"(
        WITH records AS MATERIALIZED (SELECT CAST(record AS TEXT) AS r FROM journal),
        removals AS MATERIALIZED (
            SELECT r->>'time_ns' AS time_ns, iif(r->>'op' = 'delete', r->>'path', r->>'to') AS path
            FROM records WHERE r->>'op' IN ('delete', 'rename')),
        contents AS MATERIALIZED (
            SELECT unhex(r->>'file_id') AS file_id, r->>'gen' AS gen, r->>'mtime_ns' AS mtime_ns
            FROM records WHERE r->>'op' = 'publish')
        SELECT path, obsolete_ns, mtime_ns, g.file_id, g.gen, size
        FROM generations g JOIN removals ON time_ns = obsolete_ns JOIN contents USING (file_id, gen)
        WHERE state = 'OBSOLETE' AND size > 0 AND gen = (SELECT max(gen) FROM generations WHERE file_id = g.file_id)
          AND NOT EXISTS (SELECT 1 FROM inodes WHERE file_id = g.file_id)
        ORDER BY obsolete_ns DESC)");
    std::vector<DeletedFile> files;
    std::set<std::string> known;
    while (row.step()) {
        auto path = TgPath::parse(row.text(0));
        if (known.insert(name_key(path.str())).second)
            files.push_back({std::move(path), row.integer(1), row.integer(2), row.id(3), row.integer(4),
                             static_cast<std::uint64_t>(row.integer(5))});
    }
    return files;
}

std::optional<TgPath> Index::path(std::int64_t ino) {
    TgPath path;
    while (ino != 1) {
        Statement row(db_.get(), "SELECT name, parent FROM inodes WHERE ino = ?", ino);
        if (!row.step()) return std::nullopt;
        path.names.insert(path.names.begin(), row.text(0));
        ino = row.integer(1);
    }
    return path;
}

Index::Inode Index::parent(const TgPath& path) {
    const TgPath folder{{path.names.begin(), path.names.end() - 1}};
    const auto inode = find(folder);
    if (!inode || !inode->directory) throw Error(std::format("{} is not a folder", folder.str()));
    return *inode;
}

std::int64_t Index::add_unsent(const TgPath& path, const Id& file_id, std::int64_t time_ns) {
    Statement(db_.get(), R"(
        INSERT INTO inodes (parent, name, name_key, kind, attributes, ctime_ns, mtime_ns, file_id)
        VALUES (?, ?, ?, 2, 0, ?, ?, ?))",
              parent(path).ino, path.names.back(), name_key(path.names.back()), time_ns, time_ns, file_id)
        .step();
    return sqlite3_last_insert_rowid(db_.get());
}

void Index::move_unsent(std::int64_t ino, const TgPath& path) {
    Statement(db_.get(), "UPDATE inodes SET parent = ?, name = ?, name_key = ? WHERE ino = ?", parent(path).ino,
              path.names.back(), name_key(path.names.back()), ino)
        .step();
}

void Index::remove_unsent(std::int64_t ino) {
    Statement(db_.get(), "DELETE FROM inodes WHERE ino = ? AND current_gen IS NULL AND kind = 2", ino).step();
}

Id Index::file_id(std::int64_t ino) {
    Statement row(db_.get(), "SELECT file_id FROM inodes WHERE ino = ?", ino);
    if (!row.step()) throw Error("file missing from the index");
    return row.id(0);
}

TgPath Index::free_path(TgPath wanted, bool always) {
    TgPath folder{{wanted.names.begin(), wanted.names.end() - 1}};
    if (!is_directory(folder)) {
        always = true;
        folder = {};
    }
    const auto name = wanted.names.back();
    auto dot = std::min(name.rfind('.') == 0 ? name.size() : name.rfind('.'), name.size());
    if (name.size() - dot > 100) dot = name.size();  // not an extension, and it would leave no room for the rest
    for (int i = always ? 1 : 0;; ++i) {
        auto path = folder;
        const auto mark = i == 0 ? "" : i == 1 ? " (recovered)" : std::format(" (recovered {})", i);
        const auto room = longest_name - mark.size() - (name.size() - dot);
        path.names.push_back((i == 0 ? name.substr(0, dot) : shorten(name.substr(0, dot), room)) + mark + name.substr(dot));
        if (!exists(path)) return path;
    }
}

bool Index::sent(std::int64_t ino) {
    return Statement(db_.get(), "SELECT 1 FROM inodes WHERE ino = ? AND current_gen IS NOT NULL", ino).step();
}

#define STAGED_COLUMNS "SELECT file, ino, complete, size, mtime_ns, ready_ns, base_size, frames, seq FROM staged s "

std::vector<StagedFile> Index::read_staged(Statement row) {
    std::vector<StagedFile> files;
    while (row.step())
        files.push_back({row.text(0), row.integer(1), row.integer(2) != 0, static_cast<std::uint64_t>(row.integer(3)),
                         row.integer(4), row.integer(5), static_cast<std::uint64_t>(row.integer(6)), row.blob(7), row.integer(8)});
    return files;
}

std::vector<StagedFile> Index::staged() { return read_staged(Statement(db_.get(), STAGED_COLUMNS "ORDER BY rowid")); }

std::vector<StagedFile> Index::staged(std::int64_t ino) {
    return read_staged(Statement(db_.get(), STAGED_COLUMNS "WHERE ino = ?", ino));
}

std::optional<StagedFile> Index::staged(const std::string& file) {
    auto found = read_staged(Statement(db_.get(), STAGED_COLUMNS "WHERE file = ?", file));
    if (found.empty()) return std::nullopt;
    return std::move(found.front());
}

std::variant<StagedFile, std::int64_t> Index::next_staged(std::int64_t now_ns, std::int64_t quiet_ns,
                                                          const std::set<std::string>& skipped) {
    std::string names;  // random hexadecimal ones: nothing to escape
    for (const auto& name : skipped) names += std::format("{}\"{}\"", names.empty() ? "" : ",", name);
    names = '[' + names + ']';
    // A time too far ahead comes from a clock that was set back since.
    auto ready = read_staged(Statement(db_.get(), STAGED_COLUMNS R"(
        WHERE complete = 1 AND seq = 0 AND ready_ns NOT BETWEEN ?1 + 1 AND ?1 + ?2
          AND NOT EXISTS (SELECT 1 FROM staged WHERE ino = s.ino AND complete = 0)
          AND file NOT IN (SELECT value FROM json_each(?3)) ORDER BY rowid LIMIT 1)",
                                       now_ns, quiet_ns, names));
    if (!ready.empty()) return std::move(ready.front());
    Statement next(db_.get(), R"(
        SELECT coalesce(min(ready_ns), 0) FROM staged s
        WHERE complete = 1 AND seq = 0 AND NOT EXISTS (SELECT 1 FROM staged WHERE ino = s.ino AND complete = 0)
          AND file NOT IN (SELECT value FROM json_each(?)))",
                   names);
    next.step();
    return next.integer(0);
}

void Index::stage(const StagedFile& file, const File& base) {
    Statement(db_.get(), R"(
        INSERT INTO staged (file, ino, complete, size, mtime_ns, ready_ns, base_size, frames, seq)
        VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?))",
              file.file, file.ino, std::int64_t{file.complete}, static_cast<std::int64_t>(file.size), file.mtime_ns,
              file.ready_ns, static_cast<std::int64_t>(file.base_size), file.frames, file.seq)
        .step();
    for (std::size_t i = 0; i < base.blocks.size(); ++i)
        Statement(db_.get(), R"(
            INSERT INTO staged_base (file, block_index, file_id, block_uid, message_id, data_size, frame_hashes)
            VALUES (?, ?, ?, ?, ?, ?, ?))",
                  file.file, static_cast<std::int64_t>(i), base.file_id, base.blocks[i].uid, base.blocks[i].message_id,
                  static_cast<std::int64_t>(base.blocks[i].data_size), base.blocks[i].frame_hashes)
            .step();
}

File Index::staged_base(const std::string& file) {
    File base;
    Statement row(db_.get(), R"(
        SELECT s.file_id, block_uid, s.message_id, s.data_size, coalesce(nullif(b.frame_hashes, x''), s.frame_hashes)
        FROM staged_base s LEFT JOIN blocks b USING (block_uid) WHERE file = ? ORDER BY block_index)",
                  file);
    while (row.step()) {
        base.file_id = row.id(0);
        base.blocks.push_back({row.id(1), row.integer(2), static_cast<std::uint64_t>(row.integer(3)), row.blob(4)});
    }
    return base;
}

void Index::update_staged(const StagedFile& file) {
    Statement(db_.get(), R"(
        UPDATE staged SET ino = ?, complete = ?, size = ?, mtime_ns = ?, ready_ns = ?, base_size = ?, frames = ?, seq = ?
        WHERE file = ?)",
              file.ino, std::int64_t{file.complete}, static_cast<std::int64_t>(file.size), file.mtime_ns, file.ready_ns,
              static_cast<std::int64_t>(file.base_size), file.frames, file.seq, file.file)
        .step();
}

void Index::complete_staged(const StagedFile& file) {
    Statement(db_.get(), "DELETE FROM staged WHERE ino = ? AND file <> ?", file.ino, file.file).step();
    update_staged(file);
}

void Index::unstage(const std::string& file) { Statement(db_.get(), "DELETE FROM staged WHERE file = ?", file).step(); }

std::vector<StagedFile> Index::unstage_published() {
    auto files = read_staged(Statement(db_.get(), STAGED_COLUMNS "WHERE seq BETWEEN 1 AND ?", published_seq()));
    transaction([&] {
        for (const auto& file : files) unstage(file.file);
    });
    return files;
}

void Index::move_staged(std::int64_t from, std::int64_t to) {
    Statement(db_.get(), "DELETE FROM staged WHERE ino = ?", to).step();
    Statement(db_.get(), "UPDATE staged SET ino = ? WHERE ino = ?", to, from).step();
}

void Index::set_staged_mtime(std::int64_t ino, std::int64_t mtime_ns) {
    Statement(db_.get(), "UPDATE staged SET mtime_ns = ? WHERE ino = ?", mtime_ns, ino).step();
}

std::map<std::uint32_t, BlockRef> Index::staged_blocks(std::int64_t ino) {
    std::map<std::uint32_t, BlockRef> blocks;
    Statement row(db_.get(), "SELECT block_index, block_uid, message_id, data_size, frame_hashes FROM staged_blocks WHERE ino = ?",
                  ino);
    while (row.step())
        blocks.emplace(static_cast<std::uint32_t>(row.integer(0)),
                       BlockRef{row.id(1), row.integer(2), static_cast<std::uint64_t>(row.integer(3)), row.blob(4)});
    return blocks;
}

void Index::stage_block(std::int64_t ino, std::uint32_t block_index, const BlockRef& block) {
    Statement(db_.get(), R"(
        INSERT OR REPLACE INTO staged_blocks (ino, block_index, block_uid, message_id, data_size, frame_hashes)
        VALUES (?, ?, ?, ?, ?, ?))",
              ino, std::int64_t{block_index}, block.uid, block.message_id, static_cast<std::int64_t>(block.data_size),
              block.frame_hashes)
        .step();
}

std::set<BlockUid> Index::staged_block_uids() {
    std::set<BlockUid> uids;
    for (Statement row(db_.get(), "SELECT block_uid FROM staged_blocks UNION SELECT block_uid FROM staged_base"); row.step();)
        uids.insert(row.id(0));
    return uids;
}

void Index::forget_staged_blocks(std::int64_t ino) {
    Statement(db_.get(), "DELETE FROM staged_blocks WHERE ino = ?", ino).step();
}

MessageId Index::last_message() {
    Statement row(db_.get(), R"(
        SELECT max(coalesce((SELECT max(message_id) FROM blocks), 0), coalesce((SELECT max(message_id) FROM staged_blocks), 0)))");
    row.step();
    return row.integer(0);
}

std::map<BlockUid, MessageId> Index::expired_blocks(std::int64_t time_ns) {
    std::map<BlockUid, MessageId> blocks;
    Statement row(db_.get(), R"(
        SELECT block_uid, message_id FROM blocks b WHERE NOT EXISTS (
            SELECT 1 FROM generation_blocks JOIN generations g USING (file_id, gen)
            WHERE block_uid = b.block_uid AND (g.state <> 'OBSOLETE' OR coalesce(g.obsolete_ns, ?1) >= ?1))
        AND block_uid NOT IN (SELECT block_uid FROM staged_base))",
                  time_ns);
    while (row.step()) blocks.emplace(row.id(0), row.integer(1));
    return blocks;
}

std::set<BlockUid> Index::block_uids() {
    std::set<BlockUid> uids;
    for (Statement row(db_.get(), "SELECT block_uid FROM blocks"); row.step();) uids.insert(row.id(0));
    return uids;
}

bool Index::has_block(const BlockUid& uid) {
    return Statement(db_.get(), "SELECT 1 FROM blocks WHERE block_uid = ?", uid).step();
}

std::uint64_t Index::total_size() {
    Statement row(db_.get(), R"(
        SELECT coalesce(sum(coalesce(s.size, g.size)), 0) FROM inodes i LEFT JOIN staged s ON s.ino = i.ino AND s.complete = 1
        LEFT JOIN generations g ON g.file_id = i.file_id AND g.gen = i.current_gen)");
    row.step();
    return static_cast<std::uint64_t>(row.integer(0));
}

void Index::check() {
    Statement row(db_.get(), "PRAGMA quick_check");
    if (!row.step() || row.text(0) != "ok") throw Error("damaged index: run \"tgdisk rebuild\"");
}

Head Index::head() {
    Statement row(db_.get(), "SELECT seq, record FROM journal ORDER BY seq DESC LIMIT 1");
    if (!row.step()) return {};
    return {row.integer(0), hex(blake3({row.blob(1)}))};
}

std::optional<Id> Index::writer() {
    Statement row(db_.get(), "SELECT CAST(record AS TEXT)->>'writer' FROM journal ORDER BY seq DESC LIMIT 1");
    if (!row.step()) return std::nullopt;
    return parse_id(row.text(0));
}

// A file leaves the tree: its generations stay until they are purged.
void Index::remove_inode(std::int64_t ino, std::int64_t time_ns) {
    Statement(db_.get(), R"(
        UPDATE generations SET state = 'OBSOLETE', obsolete_ns = ?
        WHERE state <> 'OBSOLETE' AND file_id = (SELECT file_id FROM inodes WHERE ino = ?))",
              time_ns, ino)
        .step();
    Statement(db_.get(), "DELETE FROM inodes WHERE ino = ?", ino).step();
}

// Forgets the blocks, and the old generations that needed them.
void Index::apply_purge(std::string_view record) {
    Statement used(db_.get(), R"(
        SELECT 1 FROM json_each(?1, '$.blocks') JOIN generation_blocks ON block_uid = unhex(value)
        JOIN generations USING (file_id, gen) WHERE state <> 'OBSOLETE')",
                   record);
    if (used.step()) throw Error("journal: purge of a block still in use");
    execute("CREATE TEMP TABLE IF NOT EXISTS purged (file_id, gen); DELETE FROM purged;");
    Statement(db_.get(), R"(
        INSERT INTO purged SELECT DISTINCT file_id, gen
        FROM json_each(?1, '$.blocks') JOIN generation_blocks ON block_uid = unhex(value))",
              record)
        .step();
    execute("DELETE FROM generation_blocks WHERE (file_id, gen) IN (SELECT file_id, gen FROM purged)");
    execute("DELETE FROM generations WHERE (file_id, gen) IN (SELECT file_id, gen FROM purged)");
    Statement(db_.get(), "DELETE FROM blocks WHERE block_uid IN (SELECT unhex(value) FROM json_each(?1, '$.blocks'))", record)
        .step();
}

void Index::apply(std::string_view record, bool published) {
    Statement fields(db_.get(), "SELECT ?1->>'seq', ?1->>'prev', ?1->>'op', ?1->>'path', ?1->>'to', ?1->>'time_ns'", record);
    fields.step();
    const auto seq = fields.integer(0);
    const auto last = head();
    if (seq <= last.seq) {
        if (seq_of(record) != seq) throw Error(std::format("journal: two different records numbered {}", seq));
        return;
    }
    if (seq != last.seq + 1 || fields.text(1) != last.hash)
        throw Error(std::format("journal: chain broken after record {}", last.seq));

    const auto done = [&] {
        Statement(db_.get(), "INSERT INTO journal (seq, record, published) VALUES (?, CAST(? AS BLOB), ?)", seq, record, published)
            .step();
    };
    const auto op = fields.text(2);
    if (op == "takeover") return done();
    if (op == "purge") {
        apply_purge(record);
        return done();
    }

    const auto path = TgPath::parse(fields.text(3));
    if (path.names.empty()) throw Error(std::format("journal: record {} has no path", seq));
    const auto& name = path.names.back();
    const auto folder = parent(path).ino;
    const auto time_ns = fields.integer(5);
    const auto existing = [&] {
        const auto inode = find(path);
        if (!inode) throw Error(std::format("{}: not found", path.str()));
        return *inode;
    };
    // Another computer replaces or deletes a file changed here: a rebuild will keep both.
    const auto keep = [&](const std::optional<Inode>& inode) {
        if (published && inode && !staged(inode->ino).empty())
            throw Error(std::format("{} has changes that were not sent", this->path(inode->ino).value().str()));
    };

    if (op == "mkdir") {
        Statement(db_.get(), R"(
            INSERT INTO inodes (parent, name, name_key, kind, attributes, ctime_ns, mtime_ns)
            VALUES (?2, ?3, ?4, 1, 0, ?1->>'time_ns', ?1->>'time_ns'))",
                  record, folder, name, name_key(name))
            .step();
    } else if (op == "publish") {
        keep(find(path));
        Statement(db_.get(), R"(
            INSERT INTO inodes (parent, name, name_key, kind, attributes, ctime_ns, mtime_ns, file_id, current_gen)
            VALUES (?2, ?3, ?4, 2, 0, ?1->>'time_ns', ?1->>'mtime_ns', unhex(?1->>'file_id'), ?1->>'gen')
            ON CONFLICT (parent, name_key) DO UPDATE SET mtime_ns = excluded.mtime_ns, current_gen = excluded.current_gen
            WHERE kind = 2 AND file_id = excluded.file_id)",
                  record, folder, name, name_key(name))
            .step();
        if (sqlite3_changes(db_.get()) != 1) throw Error(std::format("{} already exists", path.str()));
        Statement(db_.get(), R"(
            UPDATE generations SET state = 'OBSOLETE', obsolete_ns = ?1->>'time_ns'
            WHERE state <> 'OBSOLETE' AND file_id = unhex(?1->>'file_id'))",
                  record)
            .step();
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
    } else if (op == "rename") {
        const auto to = TgPath::parse(fields.text(4));
        const auto source = existing();
        if (to.names.empty()) throw Error(std::format("journal: record {} has no destination", seq));
        for (auto above = parent(to).ino; above != 1;) {
            if (above == source.ino) throw Error(std::format("{} cannot go inside itself", path.str()));
            Statement row(db_.get(), "SELECT parent FROM inodes WHERE ino = ?", above);
            row.step();
            above = row.integer(0);
        }
        if (const auto target = find(to); target && target->ino != source.ino) {
            if (target->directory || source.directory) throw Error(std::format("{} already exists", to.str()));
            keep(target);
            remove_inode(target->ino, time_ns);
        }
        move_unsent(source.ino, to);
    } else if (op == "delete") {
        const auto inode = existing();
        if (!entries("parent", inode.ino).empty()) throw Error(std::format("{} is not empty", path.str()));
        keep(inode);
        remove_inode(inode.ino, time_ns);
    } else if (op == "setattr") {
        Statement(db_.get(), "UPDATE inodes SET mtime_ns = ?1->>'mtime_ns' WHERE ino = ?2", record, existing().ino).step();
    } else {
        throw Error(std::format("journal: unknown operation \"{}\", update tgdisk", op));
    }
    done();
}

void Index::set_frame_hashes(const BlockUid& uid, View hashes) {
    Statement(db_.get(), "UPDATE blocks SET frame_hashes = ? WHERE block_uid = ?", hashes, uid).step();
}

std::vector<std::string> Index::pending() { return records(false); }
std::vector<std::string> Index::published() { return records(true); }

std::vector<std::string> Index::records(bool published) {
    std::vector<std::string> records;
    for (Statement row(db_.get(), published ? "SELECT CAST(record AS TEXT) FROM journal WHERE published = 1 ORDER BY seq"
                                            : "SELECT CAST(record AS TEXT) FROM journal WHERE published = 0 ORDER BY seq");
         row.step();)
        records.push_back(row.text(0));
    return records;
}

std::int64_t Index::pending_count() {
    Statement row(db_.get(), "SELECT count(*) FROM journal WHERE published = 0");
    row.step();
    return row.integer(0);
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

}  // namespace tgdisk
