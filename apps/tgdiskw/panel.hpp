#pragma once

#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace tgdisk {

// What the window shows, read from the answer of the daemon to "status".
struct DiskStatus {
    bool mounted = false;
    bool read_only = false;
    std::string used;
    std::string waiting;  // what is not on Telegram yet
    std::string problem;
    bool other_writer = false;  // read-only because another computer was the last to write
};

struct Status {
    std::string connection;
    std::string cache;  // such as "1.0 GB of 20.0 GB"
    std::map<std::string, DiskStatus> disks;  // by letter, such as "T:"
    std::string others;                       // disks of the account missing on this computer
};

Status parse_status(const std::string& text);

// The messages of tgdisk name its commands: names the buttons of the window instead, for the commands that have one.
std::string name_buttons(std::string text);

// The last lines of a text, in `limit` bytes at most. A longer last line loses its start, but no character is cut.
std::string last_lines(std::string text, std::size_t limit);

// A command of tgdisk.exe that ended, with everything it printed.
struct Outcome {
    bool done = false;
    std::string output;
};
using Run = std::function<Outcome(const std::vector<std::string>& arguments, const std::string& input)>;

enum class Remount {
    as_before,  // only if the disks were mounted
    always,
    unless_done,  // as before, but not if the command succeeds: it deletes the last disk
};

// Runs a command that is refused while the disks are mounted: unmounts them first, and mounts them again even if it fails.
Outcome run_unmounted(const Run& run, const std::vector<std::string>& arguments, const std::string& input, Remount remount);

// Printed once by "tgdisk create", for an encrypted disk.
struct Recovery {
    std::string title;  // names the disk
    std::string code;
};

// Takes it out of `output`, with the questions that come before: an error message must not show it.
std::optional<Recovery> take_recovery(std::string& output);

}  // namespace tgdisk
