#pragma once

#include <filesystem>
#include <optional>
#include <set>
#include <string>
#include <string_view>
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

struct Head {
    std::int64_t seq = 0;
    std::string hash;  // "prev" of the next record
};

// The index only changes through apply(): a rebuild thus replays exactly what the commands did.
class Index {
public:
    explicit Index(const std::filesystem::path& file);

    bool exists(const TgPath& path) { return find(path).has_value(); }
    bool is_directory(const TgPath& path);
    std::optional<Entry> stat(const TgPath& path);
    std::vector<Entry> list(const TgPath& path);
    std::optional<File> file(const TgPath& path);
    std::set<BlockUid> block_uids();
    std::uint64_t total_size();  // sum of the sizes of all files
    void check();                // throws Error if the database is damaged

    Head head();
    // Applies a journal record. No effect if already applied; throws Error if the chain is broken.
    void apply(std::string_view record, bool published);
    void set_frame_hashes(const BlockUid& uid, View hashes);

    std::vector<std::string> pending();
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
    std::vector<Entry> entries(const char* column, std::int64_t ino);
    void execute(const char* sql);
    void rollback() noexcept;

    Database db_;
};

}  // namespace tgdisk
