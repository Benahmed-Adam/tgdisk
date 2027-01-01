#pragma once

#include <functional>
#include <memory>
#include <string_view>

#include "transport/block_store.hpp"

namespace tgfs {

// Pose une question à l'utilisateur ; `secret` demande de ne pas afficher la réponse.
using Ask = std::function<std::string(std::string_view question, bool secret)>;

// Session TDLib, partagée par les deux canaux. Utilisable depuis plusieurs threads.
class TelegramClient {
public:
    TelegramClient(const std::filesystem::path& session, const std::filesystem::path& cache);
    ~TelegramClient();

    // Ouvre la session enregistrée, et attend le réseau s'il manque. S'il faut se connecter, utilise `ask` ou lève Error
    // à défaut. Les lectures demandées entre-temps attendent la fin de cet appel.
    void connect(const Ask& ask = {});
    // Abandonne tout ce qui est en cours, connect() compris, et refuse la suite.
    void close();
    // Vrai tant que les serveurs de Telegram sont joignables.
    bool online();

    // Canal créé par ce compte sous ce titre, existant ou nouveau.
    std::int64_t find_or_create_channel(const std::string& title);
    // Lève Error si le canal n'est pas accessible.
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
    void close() override;  // ferme toute la session, META compris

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

}  // namespace tgfs
