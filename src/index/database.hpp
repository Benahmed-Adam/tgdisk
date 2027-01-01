#pragma once

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

#include "core/types.hpp"

struct sqlite3;
struct sqlite3_stmt;

namespace tgdisk {

struct CloseDatabase {
    void operator()(sqlite3* db) const;
};
using Database = std::unique_ptr<sqlite3, CloseDatabase>;

// Opens or creates an SQLite database in WAL mode.
Database open_database(const std::filesystem::path& file);
void execute(sqlite3* db, const char* sql);

class Statement {
public:
    template <class... Values>
    Statement(sqlite3* db, const char* sql, const Values&... values) : Statement(db, sql, Prepared{}) {
        int position = 0;
        (bind(++position, values), ...);
    }

    // True if there is a row to read.
    bool step();
    std::int64_t integer(int column);
    std::string text(int column);
    Bytes blob(int column);
    Id id(int column);

private:
    struct Prepared {};
    struct Finalize {
        void operator()(sqlite3_stmt* statement) const;
    };

    Statement(sqlite3* db, const char* sql, Prepared);
    void bind(int position, std::int64_t value);
    void bind(int position, std::string_view value);
    void bind(int position, View value);
    void check(int result);

    sqlite3* db_;
    std::unique_ptr<sqlite3_stmt, Finalize> statement_;
};

}  // namespace tgdisk
