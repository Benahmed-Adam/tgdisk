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

namespace tgfs {
namespace {

toml::table parse(const std::string& text, const fs::path& file) {
    try {
        return toml::parse(text);
    } catch (const toml::parse_error& error) {
        throw Error(std::format("{}, ligne {} : {}", utf8(file), error.source().begin.line, error.description()));
    }
}

template <class T>
T value(const toml::table& table, std::string_view key, T fallback) {
    const auto node = table.at_path(key);
    if (!node) return fallback;
    const auto found = node.value_exact<T>();
    if (!found) throw Error(std::format("configuration : « {} » n'a pas le bon type", key));
    return *found;
}

// « 20GiB » : un entier suivi de MiB, GiB ou TiB.
std::uint64_t size(const toml::table& table, std::string_view key, std::uint64_t fallback) {
    const auto text = value(table, key, std::string());
    if (text.empty()) return fallback;
    std::uint64_t number = 0;
    const auto* end = text.data() + text.size();
    const auto [rest, error] = std::from_chars(text.data(), end, number);
    const std::string_view unit(rest, end);
    const int shift = unit == "MiB" ? 20 : unit == "GiB" ? 30 : unit == "TiB" ? 40 : 0;
    if (error != std::errc() || shift == 0 || number > (1ull << 20))
        throw Error(std::format("configuration : « {} » doit être une taille comme \"20GiB\"", key));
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
    if (prefetch < 0 || prefetch > 256) throw Error("configuration : cache.prefetch_frames doit être entre 0 et 256");
    config.prefetch_frames = static_cast<std::uint32_t>(prefetch);
    // En dessous, la lecture anticipée chasserait du cache ce qu'elle vient d'y mettre.
    if (config.cache_max_bytes < (std::uint64_t{config.prefetch_frames} + 32) << 20)
        throw Error(std::format("configuration : cache.max_bytes doit être d'au moins {}MiB", config.prefetch_frames + 32));
    config.log_level = value(table, "log.level", config.log_level);
    // spdlog traduit un niveau inconnu par « off », qui cacherait même les erreurs.
    if (spdlog::level::from_str(config.log_level) > spdlog::level::err)
        throw Error("configuration : log.level doit être trace, debug, info, warn ou error");

    const auto frames = value(table, "blocks.frames_per_block", std::int64_t{config.frames_per_block});
    if (frames < 1 || frames > max_frames_per_block)
        throw Error(std::format("configuration : blocks.frames_per_block doit être entre 1 et {}", max_frames_per_block));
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
    parse(text, file);  // jamais de configuration illisible sur le disque
    fs::create_directories(file.parent_path());
    write_file(file, text);
}

}  // namespace tgfs
