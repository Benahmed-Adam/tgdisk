#pragma once

#include <functional>
#include <memory>
#include <string_view>

#include "core/config.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// Asks the user a question; `secret` requests that the answer not be displayed.
using Ask = std::function<std::string(std::string_view question, bool secret)>;

// TDLib session, shared by all channels. Usable from several threads.
class TelegramClient {
public:
    TelegramClient(const std::filesystem::path& session, const std::filesystem::path& cache);
    ~TelegramClient();

    // Opens the saved session, and waits for the network if it is missing. If a login is needed, uses `ask`, or throws
    // Error without it. Reads requested in the meantime wait for this call to end.
    void connect(const Ask& ask = {});
    // Abandons everything in progress, connect() included, and refuses what follows.
    void close();
    // True as long as the Telegram servers can be reached.
    bool online();

    // Channel created by this account under this title, existing or new.
    std::int64_t find_or_create_channel(const std::string& title);
    // Disks of this account, without a letter: their name is in the title of their channels, their size in the description.
    // A zero size could not be read.
    std::vector<DiskConfig> disks();
    // Writes the name and the size of a disk to its channels, for the other computers.
    void describe_disk(const DiskConfig& disk);
    // Deletes the channels of a disk, with all its files, for every computer. Returns how many were still there. Throws
    // Error, before deleting anything, if one of them does not have the title of this disk.
    int delete_disk(const DiskConfig& disk);

private:
    friend class TelegramStore;
    friend class TelegramMetaLog;
    struct Session;

    void open(const Ask& ask);

    std::filesystem::path folder_;
    std::unique_ptr<Session> session_;
};

class TelegramStore : public BlockStore {
public:
    TelegramStore(std::shared_ptr<TelegramClient> client, std::int64_t chat_id);

    Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) override;
    Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override;
    Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) override;
    Task<void> remove(std::span<const MessageId> ids) override;
    Task<std::vector<StoredBlock>> list() override;
    void close() override;  // closes the whole session, META included

private:
    std::shared_ptr<TelegramClient> client_;
    std::int64_t chat_id_;
};

class TelegramMetaLog : public MetaLog {
public:
    TelegramMetaLog(std::shared_ptr<TelegramClient> client, std::int64_t chat_id);

    Task<void> append(const std::string& name, const std::string& segment) override;
    Task<std::vector<std::string>> segments(std::size_t limit) override;
    Task<std::string> checkpoint() override;
    Task<std::size_t> since_checkpoint() override;
    Task<std::string> first() override;
    Task<void> replace_first(const std::string& name, const std::string& segment) override;

private:
    std::vector<MessageId> messages(std::size_t limit);  // most recent first
    std::pair<MessageId, std::size_t> last_checkpoint();       // 0 if there is none, and the number of segments after it
    std::string segment(MessageId id);

    std::shared_ptr<TelegramClient> client_;
    std::int64_t chat_id_;
};

}  // namespace tgdisk
