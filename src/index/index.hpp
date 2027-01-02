#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "core/path.hpp"
#include "core/types.hpp"
#include "index/database.hpp"

namespace tgdisk {

struct BlockRef {
    BlockUid uid{};
    MessageId message_id = 0;
    std::uint64_t data_size = 0;
    Bytes frame_hashes;  // empty after a rebuild, until the block is first read
};

struct File {
    Id file_id{};
    std::int64_t gen = 0;
    std::uint64_t size = 0;
    std::vector<BlockRef> blocks;
};

struct Entry {
    std::int64_t ino;
    std::string name;
    bool directory;
    std::uint64_t size;
    std::int64_t ctime_ns;
    std::int64_t mtime_ns;
};

// Contents in the staging folder. Once complete, they replace the current generation and never change again: writing to the
// file starts another copy.
struct StagedFile {
    std::string file;  // name in the staging folder
    std::int64_t ino = 0;
    bool complete = false;
    std::uint64_t size = 0;
    std::int64_t mtime_ns = 0;
    std::int64_t ready_ns = 0;  // when it may be sent

    // After a change to part of a file already sent, the first `base_size` bytes still come from the blocks of that version
    // (Index::staged_base), except the frames whose bit is set in `frames`.
    std::uint64_t base_size = 0;
    Bytes frames;

    // Once they are sent, the operation that publishes them: this copy stays until META knows it, because the "tgdisk gc" of
    // another computer erases the blocks that META does not know. 0 before.
    std::int64_t seq = 0;

    struct Part {
        bool staged;  // in the staging folder
        std::uint64_t end;
    };
    // Where the bytes from `offset` are, up to `end` at most.
    Part part(std::uint64_t offset, std::uint64_t end) const;
    // How many bytes of this range are in the staging folder.
    std::uint64_t staged_bytes(std::uint64_t begin, std::uint64_t end) const;
    void add_frames(std::uint64_t begin, std::uint64_t end);
};

// File out of the tree, whose contents are still on DATA.
struct DeletedFile {
    TgPath path;
    std::int64_t time_ns = 0;  // when it was deleted
    std::int64_t mtime_ns = 0;
    Id file_id{};
    std::int64_t gen = 0;
    std::uint64_t size = 0;
};

struct Head {
    std::int64_t seq = 0;
    std::string hash;  // "prev" of the next record
};

// What META knows only changes through apply(): a rebuild thus replays exactly what was done. Staged contents, and files that
// have never been sent, exist only here.
class Index {
public:
    explicit Index(const std::filesystem::path& file);

    bool exists(const TgPath& path) { return find(path).has_value(); }
    bool is_directory(const TgPath& path);
    std::optional<Entry> stat(const TgPath& path);
    std::optional<Entry> stat(std::int64_t ino);
    std::vector<Entry> list(const TgPath& path);
    std::vector<Entry> list(std::int64_t folder);
    // The next files of the same folder, in the order of list().
    std::vector<std::int64_t> files_after(std::int64_t ino, std::int64_t limit);
    // Current generation, or nullopt if the file has never been sent.
    std::optional<File> file(const TgPath& path);
    std::optional<File> file(std::int64_t ino);
    std::vector<std::pair<std::int64_t, File>> files();  // by ino, sent files only
    File generation(const Id& file_id, std::int64_t gen);
    // Most recent first, and only the last one deleted at each path. Empty files are left out: nothing of them is kept.
    std::vector<DeletedFile> deleted();
    std::optional<TgPath> path(std::int64_t ino);
    std::set<BlockUid> block_uids();
    bool has_block(const BlockUid& uid);
    std::uint64_t total_size();  // sum of the sizes of all files
    void check();                // throws Error if the database is damaged

    Head head();
    // Applies a journal record. No effect if already applied; throws Error if the chain is broken.
    void apply(std::string_view record, bool published);
    void set_frame_hashes(const BlockUid& uid, View hashes);

    bool sent(std::int64_t ino);  // false for a file META does not know yet
    Id file_id(std::int64_t ino);
    // `wanted`, or a name such as "a (recovered).txt" if it is taken or its folder is gone. `always` adds "(recovered)" anyway.
    TgPath free_path(TgPath wanted, bool always);

    // Files META does not know yet. What follows goes in a transaction.
    std::int64_t add_unsent(const TgPath& path, const Id& file_id, std::int64_t time_ns);
    void move_unsent(std::int64_t ino, const TgPath& path);
    void remove_unsent(std::int64_t ino);  // no effect on a file already sent

    std::vector<StagedFile> staged();
    std::vector<StagedFile> staged(std::int64_t ino);
    std::optional<StagedFile> staged(const std::string& file);
    // First complete contents to send, or when the next ones will be (0: none). Files being written are left out, like those
    // of `skipped`, named as in the staging folder.
    std::variant<StagedFile, std::int64_t> next_staged(std::int64_t now_ns, std::int64_t quiet_ns,
                                                       const std::set<std::string>& skipped = {});
    void stage(const StagedFile& file, const File& base = {});
    File staged_base(const std::string& file);     // its identifier and its blocks only
    void update_staged(const StagedFile& file);
    void complete_staged(const StagedFile& file);  // replaces the previous complete contents
    void unstage(const std::string& file);
    std::vector<StagedFile> unstage_published();  // those META now knows
    void move_staged(std::int64_t from, std::int64_t to);  // replaces those of `to`
    void set_staged_mtime(std::int64_t ino, std::int64_t mtime_ns);
    std::map<std::uint32_t, BlockRef> staged_blocks(std::int64_t ino);  // message_id 0: upload not confirmed
    std::set<BlockUid> staged_block_uids();  // those, and the ones of older versions still needed
    void stage_block(std::int64_t ino, std::uint32_t block_index, const BlockRef& block);
    void forget_staged_blocks(std::int64_t ino);
    MessageId last_message();  // most recent message known on DATA

    // Blocks used only by contents replaced or deleted before `time_ns`.
    std::map<BlockUid, MessageId> expired_blocks(std::int64_t time_ns);

    std::optional<Id> writer();  // machine that wrote the last record
    std::vector<std::string> pending();
    std::vector<std::string> published();
    std::int64_t pending_count();
    std::int64_t published_seq();
    std::optional<std::int64_t> seq_of(std::string_view record);
    void mark_published(std::int64_t seq);

    template <class Work>
    void transaction(Work work) {
        execute("BEGIN IMMEDIATE");
        try {
            work();
            execute("COMMIT");
        } catch (...) {
            rollback();
            throw;
        }
    }

private:
    struct Inode {
        std::int64_t ino;
        bool directory;
    };

    std::optional<Inode> find(const TgPath& path);
    Inode parent(const TgPath& path);
    std::vector<StagedFile> read_staged(Statement row);
    void apply_purge(std::string_view record);
    void remove_inode(std::int64_t ino, std::int64_t time_ns);
    std::vector<Entry> entries(const char* column, std::int64_t ino);
    std::vector<std::string> records(bool published);
    void execute(const char* sql);
    void rollback() noexcept;

    Database db_;
};

}  // namespace tgdisk
