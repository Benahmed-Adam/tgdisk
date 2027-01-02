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

// Longest name Windows accepts, in UTF-16 units.
inline constexpr std::size_t longest_name = 255;

// Beginning of a name, in `units` UTF-16 units at most, without cutting a character.
std::string shorten(std::string_view name, std::size_t units);

// Compared form of a name: Unicode NFC, case-insensitive.
std::string name_key(std::string_view name);

}  // namespace tgdisk
