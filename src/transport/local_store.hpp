#pragma once

#include <functional>

#include "transport/block_store.hpp"

namespace tgfs {

// Un fichier « <message>-<uid>.bin » par bloc, pour tester sans réseau.
class LocalStore : public BlockStore {
public:
    explicit LocalStore(std::filesystem::path folder);

    Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) override;
    Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override;
    Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) override;
    Task<void> remove(std::span<const MessageId> ids) override;
    Task<std::vector<StoredBlock>> list() override;

    // Appelée avant chaque opération avec son nom, et avec « put:sent » une fois le bloc écrit. Un test y dort pour
    // simuler une lenteur, ou y lève une exception pour une erreur ou une confirmation perdue.
    std::function<void(std::string_view)> hook = [](std::string_view) {};

private:
    std::filesystem::path file(const StoredBlock& block) const;
    std::vector<StoredBlock> scan() const;
    StoredBlock locate(MessageId id) const;

    std::filesystem::path folder_;
};

// Un fichier par segment.
class LocalMetaLog : public MetaLog {
public:
    explicit LocalMetaLog(std::filesystem::path folder);

    Task<void> append(const std::string& name, const std::string& segment) override;
    Task<std::vector<std::string>> segments(std::size_t limit) override;

private:
    std::filesystem::path folder_;
};

}  // namespace tgfs
