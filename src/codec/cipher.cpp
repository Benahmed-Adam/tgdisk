#include "codec/cipher.hpp"

#include <blake3.h>
#include <openssl/core_names.h>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/kdf.h>
#include <openssl/params.h>
#include <openssl/rand.h>

#include <algorithm>
#include <format>
#include <limits>
#include <memory>

namespace tgdisk {
namespace {

// All of this is part of the stored format: changing it would make the encrypted disks unreadable.
constexpr std::string_view record_prefix = "tgdisk-key ";
constexpr std::string_view record_version = "1 ";
constexpr std::size_t salt_size = 16, tag_size = 16;
constexpr std::uint32_t argon_memory_kib = 256 << 10, argon_passes = 3, argon_lanes = 4;  // about 1.4 s
constexpr std::string_view digits = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";  // no I, L, O or U
constexpr std::size_t checksum_size = 3;  // with the key, 280 bits: 56 digits exactly
static_assert(salt_size + tag_size == Cipher::overhead);

using Context = std::unique_ptr<EVP_CIPHER_CTX, decltype(&EVP_CIPHER_CTX_free)>;

Context new_context() { return {EVP_CIPHER_CTX_new(), EVP_CIPHER_CTX_free}; }

void check(bool done) {
    if (!done) throw Error("OpenSSL: the encryption failed");
}

const unsigned char* raw(const std::byte* data) { return reinterpret_cast<const unsigned char*>(data); }
unsigned char* raw(std::byte* data) { return reinterpret_cast<unsigned char*>(data); }

int length(std::size_t size) {
    if (size > static_cast<std::size_t>(std::numeric_limits<int>::max())) throw Error("too much data to encrypt at once");
    return static_cast<int>(size);
}

// One key for each use: `salt` is a block identifier or random bytes, both of 16 bytes, which separates it from `about`.
Key derive(const Key& key, std::string_view purpose, View salt, View about) {
    blake3_hasher hasher;
    blake3_hasher_init_keyed(&hasher, reinterpret_cast<const std::uint8_t*>(key.data()));
    blake3_hasher_update(&hasher, purpose.data(), purpose.size());
    blake3_hasher_update(&hasher, "", 1);
    blake3_hasher_update(&hasher, salt.data(), salt.size());
    blake3_hasher_update(&hasher, about.data(), about.size());
    Key derived;
    blake3_hasher_finalize(&hasher, reinterpret_cast<std::uint8_t*>(derived.data()), derived.size());
    return derived;
}

Key stretch(std::string_view passphrase, View salt) {
    const std::unique_ptr<EVP_KDF, decltype(&EVP_KDF_free)> kdf(EVP_KDF_fetch(nullptr, "ARGON2ID", nullptr), EVP_KDF_free);
    check(kdf != nullptr);
    const std::unique_ptr<EVP_KDF_CTX, decltype(&EVP_KDF_CTX_free)> context(EVP_KDF_CTX_new(kdf.get()), EVP_KDF_CTX_free);
    check(context != nullptr);
    auto memory = argon_memory_kib, passes = argon_passes, lanes = argon_lanes;
    const OSSL_PARAM parameters[] = {
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_MEMCOST, &memory),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ITER, &passes),
        OSSL_PARAM_construct_uint32(OSSL_KDF_PARAM_ARGON2_LANES, &lanes),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_SALT, const_cast<std::byte*>(salt.data()), salt.size()),
        OSSL_PARAM_construct_octet_string(OSSL_KDF_PARAM_PASSWORD, const_cast<char*>(passphrase.data()), passphrase.size()),
        OSSL_PARAM_construct_end()};
    Key key;
    check(EVP_KDF_derive(context.get(), raw(key.data()), key.size(), parameters) > 0);
    return key;
}

Bytes from_hex(std::string_view text) {
    Bytes bytes;
    for (std::size_t i = 0; i + 1 < text.size(); i += 2) {
        constexpr std::string_view values = "0123456789abcdef";
        const auto high = values.find(text[i]), low = values.find(text[i + 1]);
        if (high == values.npos || low == values.npos) return {};
        bytes.push_back(static_cast<std::byte>(high << 4 | low));
    }
    return bytes;
}

struct Record {
    Bytes salt, locked, proof;  // `proof` is an empty text sealed with the key of the disk
};

Record parse_record(std::string_view text) {
    if (!is_key_record(text)) throw Error("the key of this disk is missing");
    text.remove_prefix(record_prefix.size());
    if (!text.starts_with(record_version)) throw Error("this disk was encrypted by a newer version of tgdisk");
    text.remove_prefix(record_version.size());
    const auto next = [&] {
        const auto end = std::min(text.find_first_of(" \n"), text.size());
        auto bytes = from_hex(text.substr(0, end));
        text.remove_prefix(std::min(end + 1, text.size()));
        return bytes;
    };
    Record record;
    record.salt = next();
    record.locked = next();
    record.proof = next();
    if (record.salt.size() != salt_size || record.locked.size() != sizeof(Key) + Cipher::overhead || record.proof.size() != Cipher::overhead)
        throw Error("the key of this disk is damaged on Telegram");
    return record;
}

bool proves(const Record& record, const Key& key) {
    try {
        Cipher(key).open("proof", record.proof);
        return true;
    } catch (const Error&) {
        return false;
    }
}

}  // namespace

Cipher::~Cipher() { OPENSSL_cleanse(key_.data(), key_.size()); }

void Cipher::crypt(const BlockUid& uid, std::uint64_t offset, std::span<std::byte> bytes) const {
    if (offset % 16 != 0) throw Error("encryption: position not aligned");
    const auto key = derive(key_, "frames", uid, {});
    std::array<unsigned char, 16> counter{};  // number of the 16-byte group in the block, big-endian
    for (int i = 0; i < 8; ++i) counter[15 - i] = static_cast<unsigned char>(offset / 16 >> (8 * i));
    const auto context = new_context();
    int done = 0;
    check(context && EVP_EncryptInit_ex(context.get(), EVP_aes_256_ctr(), nullptr, raw(key.data()), counter.data()) == 1);
    check(EVP_EncryptUpdate(context.get(), raw(bytes.data()), &done, raw(bytes.data()), length(bytes.size())) == 1);
}

Bytes Cipher::seal(std::string_view purpose, View text, View about) const {
    Bytes out(salt_size + text.size() + tag_size);
    check(RAND_bytes(raw(out.data()), static_cast<int>(salt_size)) == 1);
    const auto key = derive(key_, purpose, View(out).first(salt_size), about);
    constexpr unsigned char nonce[12]{};  // this key is used once
    const auto context = new_context();
    auto* const body = raw(out.data()) + salt_size;
    int done = 0;
    check(context && EVP_EncryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, raw(key.data()), nonce) == 1);
    check(EVP_EncryptUpdate(context.get(), body, &done, raw(text.data()), length(text.size())) == 1);
    check(EVP_EncryptFinal_ex(context.get(), body + done, &done) == 1);
    check(EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_GET_TAG, tag_size, body + text.size()) == 1);
    return out;
}

Bytes Cipher::open(std::string_view purpose, View sealed, View about) const {
    const auto refuse = [] { throw Error("encrypted data damaged, changed, or written with another key"); };
    if (sealed.size() < overhead) refuse();
    const auto key = derive(key_, purpose, sealed.first(salt_size), about);
    const auto body = sealed.subspan(salt_size, sealed.size() - overhead);
    auto tag = Bytes(sealed.end() - tag_size, sealed.end());
    constexpr unsigned char nonce[12]{};
    const auto context = new_context();
    Bytes out(body.size());
    int done = 0;
    check(context && EVP_DecryptInit_ex(context.get(), EVP_aes_256_gcm(), nullptr, raw(key.data()), nonce) == 1);
    check(EVP_DecryptUpdate(context.get(), raw(out.data()), &done, raw(body.data()), length(body.size())) == 1);
    check(EVP_CIPHER_CTX_ctrl(context.get(), EVP_CTRL_AEAD_SET_TAG, tag_size, raw(tag.data())) == 1);
    unsigned char rest[16];
    if (EVP_DecryptFinal_ex(context.get(), rest, &done) != 1) refuse();
    return out;
}

Key random_key() {
    Key key;
    check(RAND_priv_bytes(raw(key.data()), static_cast<int>(key.size())) == 1);
    return key;
}

namespace {

std::array<std::byte, checksum_size> checksum(const Key& key) {
    const auto hash = derive(key, "recovery code", {}, {});
    return {hash[0], hash[1], hash[2]};
}

}  // namespace

std::string recovery_code(const Key& key) {
    Bytes bytes(key.begin(), key.end());
    for (const auto byte : checksum(key)) bytes.push_back(byte);
    std::string out;
    for (std::size_t bit = 0; bit < bytes.size() * 8; bit += 5) {
        unsigned value = 0;
        for (std::size_t i = bit; i < bit + 5; ++i) value = value << 1 | (std::to_integer<unsigned>(bytes[i / 8]) >> (7 - i % 8) & 1);
        if (bit > 0 && bit % 20 == 0) out += '-';
        out += digits[value];
    }
    return out;
}

bool long_enough(std::string_view passphrase) {
    // Bytes that start a character in UTF-8.
    return std::ranges::count_if(passphrase, [](char c) { return (c & 0xC0) != 0x80; }) >= std::ptrdiff_t{shortest_passphrase};
}

std::optional<Key> parse_recovery_code(std::string_view text) {
    Bytes bytes(sizeof(Key) + checksum_size);
    std::size_t bit = 0;
    for (char c : text) {
        if (c == '-' || c == ' ') continue;
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        const auto value = digits.find(c);
        if (value == digits.npos || bit + 5 > bytes.size() * 8) return std::nullopt;
        for (int i = 4; i >= 0; --i, ++bit) bytes[bit / 8] |= static_cast<std::byte>((value >> i & 1) << (7 - bit % 8));
    }
    Key key;
    std::copy_n(bytes.begin(), key.size(), key.begin());
    if (bit != bytes.size() * 8 || !std::ranges::equal(checksum(key), View(bytes).last(checksum_size))) return std::nullopt;
    return key;
}

std::string key_record(const Key& key, std::string_view passphrase) {
    Bytes salt(salt_size);
    check(RAND_bytes(raw(salt.data()), static_cast<int>(salt.size())) == 1);
    const auto locked = Cipher(stretch(passphrase, salt)).seal("key", key);
    return std::format("{}{}{} {} {}\n", record_prefix, record_version, hex(salt), hex(locked), hex(Cipher(key).seal("proof", {})));
}

bool is_key_record(std::string_view segment) { return segment.starts_with(record_prefix); }

std::optional<Key> unlock_key(std::string_view text, std::string_view passphrase) {
    const auto record = parse_record(text);
    Key key;
    try {
        std::ranges::copy(Cipher(stretch(passphrase, record.salt)).open("key", record.locked), key.begin());
    } catch (const Error&) {
        return std::nullopt;
    }
    if (!proves(record, key)) throw Error("the key of this disk is damaged on Telegram");
    return key;
}

bool opens(std::string_view record, const Key& key) { return proves(parse_record(record), key); }

}  // namespace tgdisk
