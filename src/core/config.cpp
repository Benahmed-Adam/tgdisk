#include "core/config.hpp"

#include <spdlog/common.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <toml++/toml.hpp>

#include "codec/block.hpp"
#include "core/types.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

toml::table parse(const std::string& text, const fs::path& file) {
    try {
        return toml::parse(text);
    } catch (const toml::parse_error& error) {
        throw Error(std::format("{}, line {}: {}", utf8(file), error.source().begin.line, error.description()));
    }
}

template <class T>
T value(const toml::table& table, std::string_view key, T fallback) {
    const auto node = table.at_path(key);
    if (!node) return fallback;
    const auto found = node.value_exact<T>();
    if (!found) throw Error(std::format("configuration: \"{}\" has the wrong type", key));
    return *found;
}

// "20GiB": an integer followed by MiB, GiB or TiB.
std::uint64_t size(const toml::table& table, std::string_view key, std::uint64_t fallback) {
    const auto text = value(table, key, std::string());
    if (text.empty()) return fallback;
    std::uint64_t number = 0;
    const auto* end = text.data() + text.size();
    const auto [rest, error] = std::from_chars(text.data(), end, number);
    const std::string_view unit(rest, end);
    const int shift = unit == "MiB" ? 20 : unit == "GiB" ? 30 : unit == "TiB" ? 40 : 0;
    if (error != std::errc() || shift == 0 || number > (1ull << 20))
        throw Error(std::format("configuration: \"{}\" must be a size such as \"20GiB\"", key));
    return number << shift;
}

}  // namespace

Config load_config(const fs::path& file) {
    const auto table = fs::exists(file) ? parse(read_file(file), file) : toml::table{};
    const auto folders = default_folders();
    Config config;
    config.data_dir = value(table, "data_dir", utf8(folders.data));
    config.cache_dir = value(table, "cache_dir", utf8(folders.cache));
    config.data_chat_id = value(table, "telegram.data_chat_id", config.data_chat_id);
    config.meta_chat_id = value(table, "telegram.meta_chat_id", config.meta_chat_id);
    config.mount_point = value(table, "mount_point", utf8(folders.mount));
    config.volume_label = value(table, "volume_label", config.volume_label);
    config.cache_max_bytes = size(table, "cache.max_bytes", config.cache_max_bytes);
    config.min_disk_free = size(table, "staging.min_disk_free", config.min_disk_free);
    const auto prefetch = value(table, "cache.prefetch_frames", std::int64_t{config.prefetch_frames});
    if (prefetch < 0 || prefetch > 256) throw Error("configuration: cache.prefetch_frames must be between 0 and 256");
    config.prefetch_frames = static_cast<std::uint32_t>(prefetch);
    // Below this, prefetching would evict from the cache what it has just put there.
    if (config.cache_max_bytes < (std::uint64_t{config.prefetch_frames} + 32) << 20)
        throw Error(std::format("configuration: cache.max_bytes must be at least {}MiB", config.prefetch_frames + 32));
    config.log_level = value(table, "log.level", config.log_level);
    // spdlog turns an unknown level into "off", which would hide even errors.
    if (spdlog::level::from_str(config.log_level) > spdlog::level::err)
        throw Error("configuration: log.level must be trace, debug, info, warn or error");

    const auto frames = value(table, "blocks.frames_per_block", std::int64_t{config.frames_per_block});
    if (frames < 1 || frames > max_frames_per_block)
        throw Error(std::format("configuration: blocks.frames_per_block must be between 1 and {}", max_frames_per_block));
    config.frames_per_block = static_cast<std::uint32_t>(frames);
    return config;
}

void save_channels(const fs::path& file, std::int64_t data_chat_id, std::int64_t meta_chat_id) {
    auto text = fs::exists(file) ? read_file(file) : std::string();
    const auto table = parse(text, file);
    auto ids = std::format("data_chat_id = {}\nmeta_chat_id = {}\n", data_chat_id, meta_chat_id);
    std::size_t position = text.size();
    if (const auto* telegram = table["telegram"].as_table()) {
        position = 0;
        for (auto line = telegram->source().begin.line; line > 0 && position < text.size(); --line)
            position = std::min(text.find('\n', position), text.size() - 1) + 1;
    } else {
        ids = "[telegram]\n" + ids;
    }
    if (position > 0 && text[position - 1] != '\n') ids = '\n' + ids;
    text.insert(position, ids);
    parse(text, file);  // never an unreadable configuration on the drive
    fs::create_directories(file.parent_path());
    write_file(file, text);
}

}  // namespace tgdisk
