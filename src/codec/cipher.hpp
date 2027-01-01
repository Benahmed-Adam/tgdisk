#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>

#include "core/types.hpp"

namespace tgdisk {

using Key = std::array<std::byte, 32>;

// Encryption of a disk, with its key. Everything that leaves the computer goes through here; the index, the cache and the
// staging stay readable on it. Usable from several threads.
class Cipher {
public:
    static constexpr std::size_t overhead = 32;  // bytes added by seal()

    explicit Cipher(const Key& key) : key_(key) {}
    ~Cipher();
    Cipher(const Cipher&) = delete;
    Cipher& operator=(const Cipher&) = delete;

    // Encrypts or decrypts, in place, frames of a block that start at `offset`, a multiple of 16. Nothing is added, so that
    // positions stay the same: the caller checks the result with the hash table, which is sealed.
    // The same uid always gives the same stream: never use it for a block with other contents.
    void crypt(const BlockUid& uid, std::uint64_t offset, std::span<std::byte> bytes) const;

    // Encrypts a text and protects it from any change. open() throws Error unless the key, the purpose and `about` are the same.
    Bytes seal(std::string_view purpose, View text, View about = {}) const;
    Bytes open(std::string_view purpose, View sealed, View about = {}) const;

private:
    Key key_;
};

Key random_key();

constexpr std::size_t shortest_passphrase = 12;  // characters, not bytes
bool long_enough(std::string_view passphrase);

// The key as a text to write down, with a checksum. Reading it accepts lower case, other groups, and O or I for 0 or 1.
std::string recovery_code(const Key& key);
std::optional<Key> parse_recovery_code(std::string_view text);

// First segment of the journal of an encrypted disk: its key, locked by the passphrase. Versions of tgdisk that do not know
// encryption stop on it.
std::string key_record(const Key& key, std::string_view passphrase);
bool is_key_record(std::string_view segment);
// Empty if the passphrase is wrong. Throws Error if the record is damaged or comes from a newer version.
std::optional<Key> unlock_key(std::string_view record, std::string_view passphrase);
// True if this key is the one of the record.
bool opens(std::string_view record, const Key& key);

}  // namespace tgdisk
