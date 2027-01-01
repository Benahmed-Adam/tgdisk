#include "core/config.hpp"

#include <spdlog/common.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <format>
#include <set>
#include <toml++/toml.hpp>

#include "codec/block.hpp"
#include "core/path.hpp"
#include "core/types.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

constexpr std::array<std::string_view, 3> units{"MiB", "GiB", "TiB"};  // from 2^20, by steps of 2^10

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

std::uint64_t size(const toml::table& table, std::string_view key, std::uint64_t fallback) {
    const auto text = value(table, key, std::string());
    return text.empty() ? fallback : parse_size(text);
}

DiskConfig read_disk(const toml::table& table) {
    DiskConfig disk;
    disk.name = value(table, "name", std::string());
    const auto path = TgPath::parse(disk.name);
    if (path.names.size() != 1 || path.names.front() != disk.name || fs::path(disk.name).wstring().size() > 32)
        throw Error(std::format("disk name \"{}\" refused: it takes 1 to 32 characters allowed in a file name", disk.name));
    disk.letter = value(table, "letter", std::string());
    if (disk.letter.size() != 2 || disk.letter[1] != ':' || (disk.letter[0] & ~0x20) < 'A' || (disk.letter[0] & ~0x20) > 'Z')
        throw Error(std::format("disk \"{}\": letter must be a drive letter such as \"T:\"", disk.name));
    disk.letter[0] &= ~0x20;
    disk.size = size(table, "size", 0);
    if (disk.size == 0) throw Error(std::format("disk \"{}\": its size is missing", disk.name));
    disk.data_chat_id = value(table, "data_chat_id", disk.data_chat_id);
    disk.meta_chat_id = value(table, "meta_chat_id", disk.meta_chat_id);
    disk.encrypted = value(table, "encrypted", disk.encrypted);
    return disk;
}

Config read_config(const std::string& text, const fs::path& file) {
    const auto table = parse(text, file);
    const auto folders = default_folders();
    Config config;
    config.data_dir = value(table, "data_dir", utf8(folders.data));
    config.cache_dir = value(table, "cache_dir", utf8(folders.cache));

    if (const auto* node = table.get("disks")) {
        const auto* disks = node->as_array();
        if (!disks) throw Error("configuration: every disk needs its own [[disks]] section");
        std::set<std::string> names, letters;
        for (const auto& item : *disks) {
            if (!item.is_table()) throw Error("configuration: every disk needs its own [[disks]] section");
            auto disk = read_disk(*item.as_table());
            if (!names.insert(name_key(disk.name)).second) throw Error(std::format("there is already a disk named \"{}\"", disk.name));
            if (!letters.insert(disk.letter).second) throw Error(std::format("{} is already the letter of another disk", disk.letter));
            config.disks.push_back(std::move(disk));
        }
    }

    config.cache_max_bytes = size(table, "cache.max_bytes", config.cache_max_bytes);
    config.staging_max_bytes = size(table, "staging.max_bytes", config.staging_max_bytes);
    const auto count = [&](std::string_view key, std::uint32_t& number, std::int64_t largest) {
        const auto read = value(table, key, std::int64_t{number});
        if (read < 0 || read > largest) throw Error(std::format("configuration: {} must be between 0 and {}", key, largest));
        number = static_cast<std::uint32_t>(read);
    };
    count("staging.quiet_seconds", config.quiet_seconds, 3600);
    count("gc.retention_days", config.retention_days, 3650);
    count("cache.prefetch_frames", config.prefetch_frames, 256);
    config.min_disk_free = size(table, "staging.min_disk_free", config.min_disk_free);
    // Below this, prefetching would evict from the cache what it has just put there.
    const auto smallest_cache = (config.prefetch_frames + 32) * std::max<std::size_t>(config.disks.size(), 1);
    if (config.cache_max_bytes < std::uint64_t{smallest_cache} << 20)
        throw Error(std::format("configuration: cache.max_bytes must be at least {}MiB", smallest_cache));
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

std::string read_text(const fs::path& file) { return fs::exists(file) ? read_file(file) : std::string(); }

}  // namespace

std::uint64_t parse_size(std::string_view text) {
    std::uint64_t number = 0;
    const auto* end = text.data() + text.size();
    const auto [rest, error] = std::from_chars(text.data(), end, number);
    const std::string_view unit(rest, end);
    for (std::size_t i = 0; i < units.size(); ++i)
        if (error == std::errc() && number <= (1ull << 20) && (unit == units[i] || (unit.size() == 2 && unit[0] == units[i][0] && unit[1] == 'B')))
            return number << (20 + 10 * i);
    throw Error(std::format("\"{}\" is not a size: write for example 500MB, 100GB or 2TB", text));
}

std::string exact_size(std::uint64_t bytes) {
    std::size_t unit = 0;
    for (bytes >>= 20; unit + 1 < units.size() && bytes % 1024 == 0; bytes /= 1024) ++unit;
    return std::format("{}{}", bytes, units[unit]);
}

std::string size_text(std::uint64_t bytes) {
    constexpr std::array names{"bytes", "KB", "MB", "GB", "TB"};
    auto amount = static_cast<double>(bytes);
    std::size_t unit = 0;
    for (; amount >= 1024 && unit + 1 < names.size(); amount /= 1024) ++unit;
    return std::format("{:.{}f} {}", amount, unit == 0 || amount >= 100 ? 0 : 1, names[unit]);
}

Config load_config(const fs::path& file) { return read_config(read_text(file), file); }

std::string add_disk(const fs::path& file, const DiskConfig& disk) {
    auto text = read_text(file);
    if (!text.empty()) text += text.ends_with('\n') ? "\n" : "\n\n";
    // Nothing to escape: the names accepted have no quote, backslash or control character.
    text += std::format("[[disks]]\nname = \"{}\"\nletter = \"{}\"\nsize = \"{}\"\n", disk.name, disk.letter, exact_size(disk.size));
    if (disk.data_chat_id != 0)
        text += std::format("data_chat_id = {}\nmeta_chat_id = {}\n", disk.data_chat_id, disk.meta_chat_id);
    if (disk.encrypted) text += "encrypted = true\n";
    if (read_config(text, file).disks.back().name != disk.name) throw Error("disk name refused");
    return text;
}

std::string change_disk(const fs::path& file, const std::string& name, std::optional<std::uint64_t> size,
                        const std::optional<std::string>& letter) {
    auto text = read_text(file);
    const auto replace = [&](std::string_view key, const std::string& fresh) {
        const auto table = parse(text, file);
        for (const auto& item : *table["disks"].as_array()) {
            const auto& disk = *item.as_table();
            if (name_key(disk["name"].value_or("")) != name_key(name)) continue;
            std::size_t start = 0;
            for (auto line = disk.get(key)->source().begin.line; line > 1; --line) start = text.find('\n', start) + 1;
            const auto old = std::format("\"{}\"", disk[key].value_or(""));
            const auto position = text.find(old, start);
            if (position >= text.find('\n', start)) throw Error(std::format("{}: change \"{}\" by hand", utf8(file), key));
            text.replace(position, old.size(), '"' + fresh + '"');
            return;
        }
        throw Error(std::format("no disk named \"{}\"", name));
    };
    // Once read without error, every disk has a name, a letter and a size.
    if (read_config(text, file).disks.empty()) throw Error(std::format("no disk named \"{}\"", name));
    if (size) replace("size", exact_size(*size));
    if (letter) replace("letter", *letter);
    read_config(text, file);
    return text;
}

std::string remove_disk(const fs::path& file, const std::string& name) {
    auto text = read_text(file);
    const auto before = read_config(text, file).disks.size();
    const auto table = parse(text, file);
    for (std::size_t i = 0; i < before; ++i) {
        const auto& disk = *table["disks"][i].as_table();
        if (name_key(disk["name"].value_or("")) != name_key(name)) continue;
        const auto first = disk.source().begin.line;
        auto last = first;
        for (const auto& [key, setting] : disk) last = std::max(last, setting.source().end.line);
        const auto start_of = [&](auto line) {
            std::size_t start = 0;
            for (; line > 1 && start < text.size(); --line) start = std::min(text.find('\n', start), text.size() - 1) + 1;
            return start;
        };
        // The blank line that separated it from the next section goes too.
        const auto start = start_of(first), end = std::min(text.find_first_not_of("\r\n", start_of(last + 1)), text.size());
        text.erase(start, end - start);
        try {
            const auto left = read_config(text, file).disks;
            const auto same = [&](const DiskConfig& other) { return name_key(other.name) == name_key(name); };
            if (left.size() == before - 1 && std::ranges::none_of(left, same)) return text;
        } catch (const Error&) {
            // Written another way than by tgdisk.
        }
        throw Error(std::format("{}: remove the disk \"{}\" by hand", utf8(file), name));
    }
    throw Error(std::format("no disk named \"{}\"", name));
}

void save_config(const fs::path& file, const std::string& text) {
    fs::create_directories(fs::absolute(file).parent_path());
    write_file(file, text);
}

}  // namespace tgdisk
