#pragma once

#include <functional>
#include <memory>
#include <string_view>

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
    // Throws Error if the channel is not accessible.
    std::string channel_title(std::int64_t chat_id);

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

private:
    std::shared_ptr<TelegramClient> client_;
    std::int64_t chat_id_;
};

}  // namespace tgdisk
