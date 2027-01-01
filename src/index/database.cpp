#include "index/database.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <format>

#include "platform/platform.hpp"

namespace tgdisk {
namespace {

[[noreturn]] void fail(sqlite3* db) { throw Error(std::format("SQLite: {}", sqlite3_errmsg(db))); }

}  // namespace

void CloseDatabase::operator()(sqlite3* db) const { sqlite3_close(db); }

Database open_database(const std::filesystem::path& file) {
    sqlite3* opened = nullptr;
    const int result = sqlite3_open_v2(utf8(file).c_str(), &opened, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    Database db(opened);
    if (result != SQLITE_OK) fail(opened);
    sqlite3_busy_timeout(opened, 5000);
    execute(opened, "PRAGMA journal_mode = WAL");
    return db;
}

void execute(sqlite3* db, const char* sql) {
    if (sqlite3_exec(db, sql, nullptr, nullptr, nullptr) != SQLITE_OK) fail(db);
}

void Statement::Finalize::operator()(sqlite3_stmt* statement) const { sqlite3_finalize(statement); }

Statement::Statement(sqlite3* db, const char* sql, Prepared) : db_(db) {
    sqlite3_stmt* statement = nullptr;
    const int result = sqlite3_prepare_v2(db_, sql, -1, &statement, nullptr);
    statement_.reset(statement);
    check(result);
}

bool Statement::step() {
    const int result = sqlite3_step(statement_.get());
    if (result != SQLITE_ROW && result != SQLITE_DONE) fail(db_);
    return result == SQLITE_ROW;
}

std::int64_t Statement::integer(int column) { return sqlite3_column_int64(statement_.get(), column); }

std::string Statement::text(int column) {
    const auto* data = reinterpret_cast<const char*>(sqlite3_column_text(statement_.get(), column));
    return data ? std::string(data, sqlite3_column_bytes(statement_.get(), column)) : std::string();
}

Bytes Statement::blob(int column) {
    const auto* data = static_cast<const std::byte*>(sqlite3_column_blob(statement_.get(), column));
    return data ? Bytes(data, data + sqlite3_column_bytes(statement_.get(), column)) : Bytes();
}

Id Statement::id(int column) {
    const auto bytes = blob(column);
    Id id{};
    if (bytes.size() != id.size()) throw Error("SQLite: identifier of the wrong size");
    std::ranges::copy(bytes, id.begin());
    return id;
}

void Statement::bind(int position, std::int64_t value) { check(sqlite3_bind_int64(statement_.get(), position, value)); }

void Statement::bind(int position, std::string_view value) {
    check(sqlite3_bind_text(statement_.get(), position, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT));
}

void Statement::bind(int position, View value) {
    // Without an address, SQLite would bind NULL.
    check(value.empty() ? sqlite3_bind_zeroblob(statement_.get(), position, 0)
                        : sqlite3_bind_blob(statement_.get(), position, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT));
}

void Statement::check(int result) {
    if (result != SQLITE_OK) fail(db_);
}

}  // namespace tgdisk
