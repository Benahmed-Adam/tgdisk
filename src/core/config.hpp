#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace tgdisk {

struct Config {
    std::filesystem::path data_dir;
    std::filesystem::path cache_dir;
    std::int64_t data_chat_id = 0;  // 0 until "tgdisk init" has chosen the channels
    std::int64_t meta_chat_id = 0;
    std::uint32_t frames_per_block = 256;
    std::string mount_point;  // "T:" or a folder
    std::string volume_label = "tgdisk";
    std::uint64_t cache_max_bytes = 20ull << 30;
    std::uint64_t min_disk_free = 5ull << 30;
    std::uint32_t prefetch_frames = 32;
    std::string log_level = "info";
};

// A missing file gives the default values.
Config load_config(const std::filesystem::path& file);

// Adds both channels to the [telegram] section, leaving the rest of the file alone.
void save_channels(const std::filesystem::path& file, std::int64_t data_chat_id, std::int64_t meta_chat_id);

}  // namespace tgdisk
