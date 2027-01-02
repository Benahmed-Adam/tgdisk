#pragma once

#include <algorithm>
#include <random>

#include "codec/block.hpp"
#include "core/transfer.hpp"
#include "folder.hpp"
#include "meta/journal.hpp"
#include "platform/platform.hpp"
#include "transport/local_store.hpp"

namespace fs = std::filesystem;
using namespace tgdisk;

inline constexpr std::size_t frame = frame_size;
inline std::mt19937_64 generator(2026);

inline std::string random_content(std::size_t size) {
    std::string content((size + 7) / 8 * 8, '\0');
    for (std::size_t i = 0; i < content.size(); i += 8) {
        const auto word = generator();
        std::copy_n(reinterpret_cast<const char*>(&word), 8, content.data() + i);
    }
    content.resize(size);
    return content;
}

// A machine with its own index. The channels are a folder several machines can share.
struct Machine {
    explicit Machine(const Folder& channels) : data(channels.path / "data"), meta(channels.path / "meta") {}

    void put(const std::string& content, std::string_view remote) {
        const auto file = folder.path / "source";
        write_file(file, content);
        Index index(index_file);
        put_file(index, data, meta, file, TgPath::parse(remote), {folder.path / "upload", frames_per_block, writer, capacity});
    }

    std::string get(std::string_view remote) {
        const auto file = folder.path / "copy";
        fs::remove(file);
        Index index(index_file);
        get_file(index, data, TgPath::parse(remote), file);
        return read_file(file);
    }

    void take_over() {
        Index index(index_file);
        tgdisk::take_over(index, data, meta, writer);
    }

    void rebuild() { tgdisk::rebuild(index_file, meta, data); }

    // Paths and sizes of the whole tree.
    std::string tree(const TgPath& path = {}) {
        std::string out;
        for (const auto& entry : Index(index_file).list(path)) {
            auto child = path;
            child.names.push_back(entry.name);
            out += child.str() + ' ' + std::to_string(entry.size) + '\n';
            if (entry.directory) out += tree(child);
        }
        return out;
    }

    std::size_t sent() { return data.list().get().size(); }

    Folder folder;
    LocalStore data;
    LocalMetaLog meta;
    Id writer = random_id();
    fs::path index_file = folder.path / "index.db";
    std::uint32_t frames_per_block = 2;
    std::uint64_t capacity = 1ull << 40;
};

inline void flip_byte(const fs::path& file, std::size_t position) {
    auto content = read_file(file);
    content.at(position) ^= 1;
    write_file(file, content);
}
