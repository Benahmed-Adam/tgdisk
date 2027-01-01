#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace tgdisk {

struct DiskConfig {
    std::string name;    // also the volume label and the name of its folders
    std::string letter;  // "T:"
    std::uint64_t size = 0;
    std::int64_t data_chat_id = 0;  // 0 with --local-store
    std::int64_t meta_chat_id = 0;
    bool encrypted = false;
};

struct Config {
    std::filesystem::path data_dir;
    std::filesystem::path cache_dir;
    std::vector<DiskConfig> disks;
    std::uint32_t frames_per_block = 256;
    std::uint64_t cache_max_bytes = 20ull << 30;  // shared equally between the disks
    std::uint64_t staging_max_bytes = 50ull << 30;  // files waiting to be sent, all disks together
    std::uint64_t min_disk_free = 5ull << 30;
    std::uint32_t quiet_seconds = 5;     // between the closing of a file and its upload
    std::uint32_t retention_days = 7;  // before "tgdisk gc" erases deleted files
    std::uint32_t prefetch_frames = 32;
    std::string log_level = "info";
};

// "20GB" or "20GiB": an integer followed by a unit, both binary like in Explorer. Throws Error.
std::uint64_t parse_size(std::string_view text);
// "100GiB", which parse_size() reads back exactly.
std::string exact_size(std::uint64_t bytes);
// "1.5 GB", as Explorer shows it.
std::string size_text(std::uint64_t bytes);

// A missing file gives the default values.
Config load_config(const std::filesystem::path& file);

// Text of the configuration file with one more disk, one less, or a new size or letter for an existing one. Throws Error if the
// result would be refused. Comments and other settings are kept, and nothing is written.
std::string add_disk(const std::filesystem::path& file, const DiskConfig& disk);
std::string change_disk(const std::filesystem::path& file, const std::string& name, std::optional<std::uint64_t> size,
                        const std::optional<std::string>& letter);
std::string remove_disk(const std::filesystem::path& file, const std::string& name);
void save_config(const std::filesystem::path& file, const std::string& text);

}  // namespace tgdisk
