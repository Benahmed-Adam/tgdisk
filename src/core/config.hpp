#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace tgfs {

struct Config {
    std::filesystem::path data_dir;
    std::filesystem::path cache_dir;
    std::int64_t data_chat_id = 0;  // 0 tant que « tgfs init » n'a pas choisi les canaux
    std::int64_t meta_chat_id = 0;
    std::uint32_t frames_per_block = 256;
    std::string mount_point;  // « T: » ou un dossier
    std::string volume_label = "TgFS";
    std::uint64_t cache_max_bytes = 20ull << 30;
    std::uint64_t min_disk_free = 5ull << 30;
    std::uint32_t prefetch_frames = 32;
    std::string log_level = "info";
};

// Un fichier absent donne les valeurs par défaut.
Config load_config(const std::filesystem::path& file);

// Ajoute les deux canaux à la section [telegram], sans toucher au reste du fichier.
void save_channels(const std::filesystem::path& file, std::int64_t data_chat_id, std::int64_t meta_chat_id);

}  // namespace tgfs
