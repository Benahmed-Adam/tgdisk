#pragma once

#include <memory>

#include "codec/cipher.hpp"
#include "transport/block_store.hpp"

namespace tgdisk {

// DATA channel of an encrypted disk. put() encrypts; read() gives back what is stored, which only read_frames() and
// read_hashes() decrypt, with cipher(). A stored block is its frames, encrypted in place, then its sealed hash table and footer.
class EncryptedStore : public BlockStore {
public:
    EncryptedStore(std::unique_ptr<BlockStore> inner, std::shared_ptr<const Cipher> cipher)
        : inner_(std::move(inner)), cipher_(std::move(cipher)) {}

    Task<MessageId> put(BlockUid uid, const std::filesystem::path& block) override;
    Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override {
        return inner_->read(id, offset, size, priority);
    }
    Task<std::optional<MessageId>> find(BlockUid uid, MessageId after) override { return inner_->find(uid, after); }
    Task<void> remove(std::span<const MessageId> ids) override { return inner_->remove(ids); }
    Task<std::vector<StoredBlock>> list() override { return inner_->list(); }
    void close() override { inner_->close(); }
    const Cipher* cipher() const override { return cipher_.get(); }

private:
    std::unique_ptr<BlockStore> inner_;
    std::shared_ptr<const Cipher> cipher_;
};

// META channel of an encrypted disk: each segment is sealed, after the key record.
class EncryptedMetaLog : public MetaLog {
public:
    EncryptedMetaLog(std::unique_ptr<MetaLog> inner, std::shared_ptr<const Cipher> cipher)
        : inner_(std::move(inner)), cipher_(std::move(cipher)) {}

    Task<void> append(const std::string& name, const std::string& segment) override;
    Task<std::vector<std::string>> segments(std::size_t limit) override;
    Task<std::string> checkpoint() override;
    Task<std::size_t> since_checkpoint() override { return inner_->since_checkpoint(); }
    Task<std::string> first() override { return inner_->first(); }
    Task<void> replace_first(const std::string& name, const std::string& segment) override { return inner_->replace_first(name, segment); }

private:
    std::unique_ptr<MetaLog> inner_;
    std::shared_ptr<const Cipher> cipher_;
};

// The key of a disk, in its folder on this computer. Windows protects it: only this user can read it, here.
void save_key(const std::filesystem::path& folder, const Key& key);
std::optional<Key> saved_key(const std::filesystem::path& folder);

// Puts the encryption of a disk in front of its channels. Throws Error if its key is not on this computer.
void encrypt(std::unique_ptr<BlockStore>& data, std::unique_ptr<MetaLog>& meta, const std::filesystem::path& folder);

}  // namespace tgdisk
