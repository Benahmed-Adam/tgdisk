#pragma once

#include <functional>

#include "core/config.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// One "<message>-<uid>.bin" file per block, to test without a network.
class LocalStore : public BlockStore {
public:
    explicit LocalStore(std::filesystem::path folder);

    Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) override;
    Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override;
    Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) override;
    Task<void> remove(std::span<const MessageId> ids) override;
    Task<std::vector<StoredBlock>> list() override;

    // Called before each operation with its name, and with "put:sent" once the block is written. A test sleeps in it to
    // simulate slowness, or throws from it for an error or a lost confirmation.
    std::function<void(std::string_view)> hook = [](std::string_view) {};

private:
    std::filesystem::path file(const StoredBlock& block) const;
    std::vector<StoredBlock> scan() const;
    StoredBlock locate(MessageId id) const;

    std::filesystem::path folder_;
};

// One file per segment.
class LocalMetaLog : public MetaLog {
public:
    explicit LocalMetaLog(std::filesystem::path folder);

    Task<void> append(const std::string& name, const std::string& segment) override;
    Task<std::vector<std::string>> segments(std::size_t limit) override;
    Task<std::string> checkpoint() override;
    Task<std::size_t> since_checkpoint() override;
    Task<std::string> first() override;
    Task<void> replace_first(const std::string& name, const std::string& segment) override;

    // Same as for LocalStore, with "append" and "append:sent".
    std::function<void(std::string_view)> hook = [](std::string_view) {};

private:
    std::vector<std::filesystem::path> files(std::string_view suffix = segment_suffix) const;  // oldest first

    std::filesystem::path folder_;
};

// Like TelegramClient::disks() and describe_disk(): each disk is a subfolder of `store`, with its size in a file.
std::vector<DiskConfig> local_disks(const std::filesystem::path& store);
void describe_local_disk(const std::filesystem::path& store, const DiskConfig& disk);

}  // namespace tgdisk
