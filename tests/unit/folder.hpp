#pragma once

#include <filesystem>

#include "core/types.hpp"

// Dossier temporaire, effacé à la fin du test.
struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() / ("tgfs-" + tgfs::hex(tgfs::random_id()));

    Folder() { std::filesystem::create_directories(path); }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};
