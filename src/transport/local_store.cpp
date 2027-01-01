#include "transport/local_store.hpp"

#include <algorithm>
#include <charconv>
#include <format>
#include <fstream>

#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {

LocalStore::LocalStore(fs::path folder) : folder_(std::move(folder)) { fs::create_directories(folder_); }

fs::path LocalStore::file(const StoredBlock& block) const {
    return folder_ / std::format("{:012}-{}.bin", block.id, hex(block.uid));
}

std::vector<StoredBlock> LocalStore::scan() const {
    std::vector<StoredBlock> blocks;
    for (const auto& entry : fs::directory_iterator(folder_)) {
        const auto name = utf8(entry.path().stem());
        const auto dash = std::min(name.find('-'), name.size());
        MessageId id = 0;
        std::from_chars(name.data(), name.data() + dash, id);
        const auto uid = parse_id(std::string_view(name).substr(std::min(dash + 1, name.size())));
        if (uid && id > 0) blocks.push_back({*uid, id, mtime_ns(entry.path()) / 1'000'000'000});
    }
    std::ranges::sort(blocks, {}, &StoredBlock::id);
    return blocks;
}

StoredBlock LocalStore::locate(MessageId id) const {
    for (const auto& block : scan())
        if (block.id == id) return block;
    throw Error(std::format("message {} not found", id));
}

Task<MessageId> LocalStore::put(BlockUid uid, const fs::path& block) {
    return defer([=, this] {
        hook("put");
        const auto existing = scan();
        const StoredBlock stored{uid, existing.empty() ? 1 : existing.back().id + 1};
        // As on Telegram, a block that was cut off while being sent does not exist.
        auto part = file(stored);
        part += ".part";
        fs::copy_file(block, part, fs::copy_options::overwrite_existing);
        fs::rename(part, file(stored));
        hook("put:sent");
        return stored.id;
    });
}

Task<Bytes> LocalStore::read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority) {
    return defer([=, this] {
        hook("read");
        std::ifstream in(file(locate(id)), std::ios::binary);
        Bytes bytes(size);
        in.seekg(static_cast<std::streamoff>(offset));
        in.read(reinterpret_cast<char*>(bytes.data()), size);
        if (!in) throw Error(std::format("message {}: read past the end", id));
        return bytes;
    });
}

Task<std::optional<MessageId>> LocalStore::find(BlockUid uid, MessageId after) {
    return defer([=, this]() -> std::optional<MessageId> {
        hook("find");
        for (const auto& block : scan())
            if (block.uid == uid && block.id > after) return block.id;
        return std::nullopt;
    });
}

Task<void> LocalStore::remove(std::span<const MessageId> ids) {
    return defer([this, ids = std::vector(ids.begin(), ids.end())] {
        hook("remove");
        for (const auto& block : scan())
            if (std::ranges::find(ids, block.id) != ids.end()) fs::remove(file(block));
    });
}

Task<std::vector<StoredBlock>> LocalStore::list() {
    return defer([this] {
        hook("list");
        return scan();
    });
}

LocalMetaLog::LocalMetaLog(fs::path folder) : folder_(std::move(folder)) { fs::create_directories(folder_); }

Task<void> LocalMetaLog::append(const std::string& name, const std::string& segment) {
    return defer([=, this] {
        hook("append");
        write_file(folder_ / name, segment);
        hook("append:sent");
    });
}

std::vector<fs::path> LocalMetaLog::files(std::string_view suffix) const {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(folder_))
        if (entry.path().extension() == suffix) files.push_back(entry.path());
    std::ranges::sort(files);
    return files;
}

Task<std::string> LocalMetaLog::first() {
    return defer([this] {
        const auto files = this->files();
        return files.empty() ? std::string() : read_file(files.front());
    });
}

Task<void> LocalMetaLog::replace_first(const std::string&, const std::string& segment) {
    return defer([=, this] {
        const auto files = this->files();
        if (files.empty()) throw Error("the journal is empty");
        write_file(files.front(), segment);
    });
}

Task<std::vector<std::string>> LocalMetaLog::segments(std::size_t limit) {
    return defer([=, this] {
        const auto files = this->files();
        std::vector<std::string> segments;
        for (std::size_t i = files.size() - std::min(limit, files.size()); i < files.size(); ++i)
            segments.push_back(read_file(files[i]));
        return segments;
    });
}

Task<std::string> LocalMetaLog::checkpoint() {
    return defer([this] {
        const auto files = this->files(checkpoint_suffix);
        return files.empty() ? std::string() : read_file(files.back());
    });
}

Task<std::size_t> LocalMetaLog::since_checkpoint() {
    return defer([this] {
        const auto segments = files(), checkpoints = files(checkpoint_suffix);
        // The names sort in publication order, a checkpoint just after the last segment it repeats.
        const auto first = checkpoints.empty() ? segments.begin() : std::ranges::upper_bound(segments, checkpoints.back());
        return static_cast<std::size_t>(segments.end() - first);
    });
}

std::vector<DiskConfig> local_disks(const fs::path& store) {
    std::vector<DiskConfig> disks;
    if (!fs::exists(store)) return disks;
    for (const auto& entry : fs::directory_iterator(store))
        if (fs::exists(entry.path() / "size"))
            disks.push_back({.name = utf8(entry.path().filename()), .size = parse_size(read_file(entry.path() / "size"))});
    return disks;
}

void describe_local_disk(const fs::path& store, const DiskConfig& disk) {
    write_file(store / fs::path(disk.name) / "size", exact_size(disk.size));
}

}  // namespace tgdisk
