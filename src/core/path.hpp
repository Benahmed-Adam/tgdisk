#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace tgdisk {

struct TgPath {
    std::vector<std::string> names;  // empty for the root

    // "/films/a.mkv", leading slash optional. Throws Error for a name Windows would refuse.
    static TgPath parse(std::string_view text);
    std::string str() const;
};

// Compared form of a name: Unicode NFC, case-insensitive.
std::string name_key(std::string_view name);

}  // namespace tgdisk
