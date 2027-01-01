#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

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

// Reserves a folder, and what it contains, for the current user.
void make_private(const std::filesystem::path& folder);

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

std::string read_file(const std::filesystem::path& file);
// Goes through a renamed temporary file: a crash never leaves a truncated file.
void write_file(const std::filesystem::path& file, std::string_view content);

}  // namespace tgdisk
