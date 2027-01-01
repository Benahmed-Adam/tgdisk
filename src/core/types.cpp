#include "core/types.hpp"

#include <charconv>
#include <format>
#include <random>

namespace tgdisk {

Id random_id() {
    std::random_device random;
    Id id;
    for (auto& byte : id) byte = static_cast<std::byte>(random());
    id[6] = (id[6] & std::byte{0x0f}) | std::byte{0x40};
    id[8] = (id[8] & std::byte{0x3f}) | std::byte{0x80};
    return id;
}

std::string hex(View bytes) {
    std::string out;
    for (const auto byte : bytes) out += std::format("{:02x}", std::to_integer<unsigned>(byte));
    return out;
}

std::optional<Id> parse_id(std::string_view hex) {
    Id id;
    if (hex.size() != 2 * id.size()) return std::nullopt;
    for (std::size_t i = 0; i < id.size(); ++i) {
        unsigned char value = 0;
        const char* digits = hex.data() + 2 * i;
        const auto [end, error] = std::from_chars(digits, digits + 2, value, 16);
        if (error != std::errc{} || end != digits + 2) return std::nullopt;
        id[i] = std::byte{value};
    }
    return id;
}

}  // namespace tgdisk
