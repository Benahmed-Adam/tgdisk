#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "core/types.hpp"

namespace tgdisk {

struct Folders {
    std::filesystem::path config;
    std::filesystem::path data;  // index, session, staging
    std::filesystem::path cache;
};

Folders default_folders();

// One process at a time on a data folder. The system releases the lock if the process dies.
class ProcessLock {
public:
    explicit ProcessLock(const std::filesystem::path& file);
    ~ProcessLock();
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;

private:
    std::intptr_t handle_;
};

// Random access to a file, by several threads at once. It can be deleted or read by others in the meantime. Throws
// std::system_error.
class LocalFile {
public:
    LocalFile() = default;
    LocalFile(const std::filesystem::path& file, bool create);  // `create` refuses an existing file
    LocalFile(LocalFile&& other) noexcept : handle_(std::exchange(other.handle_, -1)) {}
    LocalFile& operator=(LocalFile&& other) noexcept {
        std::swap(handle_, other.handle_);
        return *this;
    }
    ~LocalFile();

    explicit operator bool() const { return handle_ != -1; }
    // Number of bytes read, less than `out.size()` only at the end of the file.
    std::size_t read(std::uint64_t offset, std::span<std::byte> out) const;
    void write(std::uint64_t offset, View bytes);
    void resize(std::uint64_t size);
    void make_sparse();  // parts never written then take no room, if the drive allows it
    void flush();  // the contents then survive a power cut
    std::uint64_t size() const;
    // Where the contents written so far end: the size may have been announced before them. Nothing if the drive does not tell.
    std::optional<std::uint64_t> written() const;

private:
    std::intptr_t handle_ = -1;  // INVALID_HANDLE_VALUE
};

// Identifier of this machine in the journals, created on first use. Outside the indexes, to survive a rebuild.
Id machine_id(const std::filesystem::path& data_dir);

// Reserves a file, or a folder and what it contains, for the current user.
void make_private(const std::filesystem::path& folder);

// Encrypts a secret so that only this Windows user can read it, on this computer. Both throw std::system_error.
Bytes protect(View secret);
Bytes unprotect(View protected_secret);

// True if a drive already has this letter.
bool letter_in_use(char letter);

// True if the program runs as administrator.
bool is_elevated();

// Folder of the running program.
std::filesystem::path program_folder();

// Starts a program that will outlive this one, and waits for `ready` to be true. Returns false if it stops first.
bool start_background(const std::filesystem::path& program, const std::vector<std::string>& arguments,
                      const std::filesystem::path& folder, const std::function<bool()>& ready);

// Reads a line from the keyboard, without echo if `secret`.
std::string read_line(bool secret);

std::string utf8(const std::filesystem::path& path);
std::int64_t mtime_ns(const std::filesystem::path& file);
// Nanoseconds since 1970, from a Windows date: tenths of a microsecond since 1601. They only reach the years 1678 to 2262, and
// a date outside becomes the nearest one.
std::int64_t from_filetime(std::int64_t time);
// "2027-01-31 18:05", in the time zone of this computer.
std::string local_time(std::int64_t time_ns);

std::string read_file(const std::filesystem::path& file);
// Goes through a renamed temporary file: a crash never leaves a truncated file, and a power cut neither if `durable`, which is
// slower.
void write_file(const std::filesystem::path& file, std::string_view content, bool durable = true);
// Returns false if the new name is taken, whereas std::filesystem::rename replaces that file.
bool rename_if_free(const std::filesystem::path& from, const std::filesystem::path& to);

}  // namespace tgdisk
