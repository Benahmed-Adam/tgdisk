#pragma once

#include <filesystem>

#include "core/types.hpp"

// Temporary folder, deleted at the end of the test.
struct Folder {
    std::filesystem::path path = std::filesystem::temp_directory_path() / ("tgdisk-" + tgdisk::hex(tgdisk::random_id()));

    Folder() { std::filesystem::create_directories(path); }
    ~Folder() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
    Folder(const Folder&) = delete;
    Folder& operator=(const Folder&) = delete;
};
