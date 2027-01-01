#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace tgdisk {

using Bytes = std::vector<std::byte>;
using View = std::span<const std::byte>;
using Id = std::array<std::byte, 16>;  // UUID v4 : file_id, block_uid, writer
using BlockUid = Id;
using MessageId = std::int64_t;

struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

Id random_id();
std::string hex(View bytes);
std::optional<Id> parse_id(std::string_view hex);

}  // namespace tgdisk
