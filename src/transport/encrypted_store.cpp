#include "transport/encrypted_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>
#include <fstream>

#include "codec/block.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

constexpr std::string_view journal = "journal";

View view(const std::string& text) { return std::as_bytes(std::span(text)); }
std::string text(View bytes) { return {reinterpret_cast<const char*>(bytes.data()), bytes.size()}; }

// `block` with its frames encrypted and its end sealed.
void encrypt_block(const Cipher& cipher, const BlockUid& uid, const fs::path& block, const fs::path& encrypted) {
    std::ifstream in(block, std::ios::binary);
    std::ofstream out(encrypted, std::ios::binary | std::ios::trunc);
    const auto copy = [&](std::uint64_t size, auto change) {
        Bytes bytes(static_cast<std::size_t>(size));
        in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!in) throw Error(std::format("cannot read {}", utf8(block)));
        bytes = change(std::move(bytes));
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        if (!out) throw Error(std::format("cannot write to {}, is the drive full?", utf8(encrypted)));
    };
    const auto size = fs::file_size(block), frames = frames_size(size);
    for (std::uint64_t at = 0; at < frames; at += frame_size)
        copy(std::min<std::uint64_t>(frames - at, frame_size), [&](Bytes bytes) {
            cipher.crypt(uid, at, bytes);
            return bytes;
        });
    copy(size - frames, [&](Bytes bytes) { return cipher.seal(sealed_trailer, bytes, uid); });
    out.close();
    if (!out) throw Error(std::format("cannot write to {}, is the drive full?", utf8(encrypted)));
}

}  // namespace

Task<MessageId> EncryptedStore::put(BlockUid uid, const fs::path& block) {
    return defer([=, this] {
        // Same name, which the document takes on Telegram. A copy: the caller still needs the readable block.
        struct Temporary {
            fs::path path;
            ~Temporary() {
                std::error_code ignored;
                fs::remove(path, ignored);
            }
        } const encrypted{block.parent_path() / "encrypted" / block.filename()};
        fs::create_directories(encrypted.path.parent_path());
        encrypt_block(*cipher_, uid, block, encrypted.path);
        return inner_->put(uid, encrypted.path).get();
    });
}

Task<void> EncryptedMetaLog::append(const std::string& name, const std::string& segment) {
    return defer([=, this] { inner_->append(name, text(cipher_->seal(journal, view(segment)))).get(); });
}

Task<std::vector<std::string>> EncryptedMetaLog::segments(std::size_t limit) {
    return defer([=, this] {
        std::vector<std::string> segments;
        for (const auto& segment : inner_->segments(limit).get())
            if (!is_key_record(segment)) segments.push_back(text(cipher_->open(journal, view(segment))));
        return segments;
    });
}

Task<std::string> EncryptedMetaLog::checkpoint() {
    return defer([this] {
        const auto sealed = inner_->checkpoint().get();
        return sealed.empty() ? sealed : text(cipher_->open(journal, view(sealed)));
    });
}

void save_key(const fs::path& folder, const Key& key) { write_file(folder / "key", text(protect(key))); }

std::optional<Key> saved_key(const fs::path& folder) {
    if (!fs::exists(folder / "key")) return std::nullopt;
    try {
        const auto bytes = unprotect(view(read_file(folder / "key")));
        Key key;
        if (bytes.size() != key.size()) return std::nullopt;
        std::ranges::copy(bytes, key.begin());
        return key;
    } catch (const std::exception& error) {
        spdlog::warn("{}: {}", utf8(folder / "key"), error.what());  // another user or computer, or a damaged file
        return std::nullopt;
    }
}

void encrypt(std::unique_ptr<BlockStore>& data, std::unique_ptr<MetaLog>& meta, const fs::path& folder) {
    const auto key = saved_key(folder);
    if (!key) throw Error("its key is not on this computer: run \"tgdisk unlock\" and type its passphrase");
    const auto cipher = std::make_shared<const Cipher>(*key);
    data = std::make_unique<EncryptedStore>(std::move(data), cipher);
    meta = std::make_unique<EncryptedMetaLog>(std::move(meta), cipher);
}

}  // namespace tgdisk
