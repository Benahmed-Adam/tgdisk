// Encrypted disks: what leaves the computer says nothing, and any change to it is refused.
#include "codec/cipher.hpp"

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include "core/frames.hpp"
#include "core/maintenance.hpp"
#include "machine.hpp"
#include "transport/encrypted_store.hpp"

using Catch::Matchers::ContainsSubstring;

namespace {

View view(std::string_view text) { return std::as_bytes(std::span(text)); }

Key test_key() {
    Key key;
    for (std::size_t i = 0; i < key.size(); ++i) key[i] = static_cast<std::byte>(i);
    return key;
}

constexpr std::string_view passphrase = "correct horse bätterie";

// A computer that has the key of an encrypted disk.
struct Computer {
    explicit Computer(const Folder& channels, const Key& key = test_key()) {
        data = std::make_unique<LocalStore>(channels.path / "data");
        meta = std::make_unique<LocalMetaLog>(channels.path / "meta");
        save_key(folder.path, key);
        encrypt(data, meta, folder.path);
    }
    void put(const std::string& content, std::string_view remote) {
        write_file(folder.path / "source", content);
        Index index(folder.path / "index.db");
        put_file(index, *data, *meta, folder.path / "source", TgPath::parse(remote), {folder.path / "upload", 2, writer});
    }
    std::string get(std::string_view remote) {
        fs::remove(folder.path / "copy");
        Index index(folder.path / "index.db");
        get_file(index, *data, TgPath::parse(remote), folder.path / "copy");
        return read_file(folder.path / "copy");
    }
    void rebuild() { tgdisk::rebuild(folder.path / "index.db", *meta, *data); }

    Folder folder;
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
    Id writer = random_id();
};

// A disk just created, with its key record.
void create(const Folder& channels) {
    LocalMetaLog(channels.path / "meta").append("000000000000-key.jsonl", key_record(test_key(), passphrase)).get();
}

std::vector<fs::path> files(const fs::path& folder) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(folder)) files.push_back(entry.path());
    std::ranges::sort(files);
    return files;
}

}  // namespace

TEST_CASE("the encrypted format does not change") {
    // Produced by an implementation independent of the code under test. A difference means that existing encrypted disks can no longer be read.
    const Cipher cipher(test_key());
    const auto uid = parse_id("000102030405060708090a0b0c0d0e0f").value();
    Bytes frames(40, std::byte{0});
    cipher.crypt(uid, 0, frames);
    CHECK(hex(frames) == "b59a56f9c3c542ea225becfa50da2e05e87df1104e455dfa6d3b0b30a8cbdf0d717686c13df1ad3b");
    Bytes later(8, std::byte{0});
    cipher.crypt(uid, 32, later);
    CHECK(std::ranges::equal(later, View(frames).subspan(32)));
    Bytes far(16, std::byte{0});
    cipher.crypt(uid, 255ull << 20, far);
    CHECK(hex(far) == "7f05cfd218110129cab9793aac6aa091");

    const auto fixture = read_file(TGDISK_FIXTURES "/key_v1.txt");
    CHECK(unlock_key(fixture, passphrase) == test_key());
    const auto sealed = read_file(TGDISK_FIXTURES "/segment_v1.bin");
    CHECK(std::ranges::equal(cipher.open("journal", view(sealed)), view("{\"seq\":1}\n")));
}

TEST_CASE("a sealed text only opens whole, with its key and for its purpose") {
    const Cipher cipher(test_key());
    const auto sealed = cipher.seal("journal", view("secret"), view("about"));
    CHECK(sealed.size() == 6 + Cipher::overhead);
    CHECK(cipher.seal("journal", view("secret"), view("about")) != sealed);
    CHECK(std::ranges::equal(cipher.open("journal", sealed, view("about")), view("secret")));
    CHECK(cipher.open("journal", cipher.seal("journal", {})).empty());
    for (std::size_t i = 0; i < sealed.size(); ++i) {
        auto changed = sealed;
        changed[i] ^= std::byte{1};
        CHECK_THROWS_AS(cipher.open("journal", changed, view("about")), Error);
        CHECK_THROWS_AS(cipher.open("journal", View(sealed).first(i), view("about")), Error);
    }
    CHECK_THROWS_AS(cipher.open("trailer", sealed, view("about")), Error);
    CHECK_THROWS_AS(cipher.open("journal", sealed, view("other")), Error);
    CHECK_THROWS_AS(Cipher(random_key()).open("journal", sealed, view("about")), Error);
}

TEST_CASE("passphrase and recovery code") {
    const auto key = random_key();
    const auto record = key_record(key, passphrase);
    CHECK(is_key_record(record));
    CHECK(unlock_key(record, passphrase) == key);
    CHECK_FALSE(unlock_key(record, "correct horse batterie"));
    CHECK(opens(record, key));
    CHECK_FALSE(opens(record, test_key()));
    CHECK_THROWS_WITH(unlock_key("tgdisk-key 2 00 00 00\n", passphrase), ContainsSubstring("newer version"));
    CHECK_THROWS_WITH(unlock_key(record.substr(0, record.size() - 5), passphrase), ContainsSubstring("damaged"));
    CHECK_THROWS_AS(unlock_key("{\"seq\":1}", passphrase), Error);

    const auto code = recovery_code(key);
    CHECK(code.size() == 56 + 13);
    CHECK(parse_recovery_code(code) == key);
    auto typed = code;
    std::ranges::replace(typed, '-', ' ');
    std::ranges::replace(typed, '0', 'o');
    std::ranges::replace(typed, '1', 'l');
    std::ranges::transform(typed, typed.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c + 32) : c; });
    CHECK(parse_recovery_code(typed) == key);
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (code[i] == '-') continue;
        auto wrong = code;
        wrong[i] = code[i] == '7' ? '8' : '7';
        CHECK_FALSE(parse_recovery_code(wrong));
    }
    CHECK_FALSE(parse_recovery_code(code.substr(0, code.size() - 1)));
    CHECK_FALSE(parse_recovery_code(code + "0"));
    CHECK_FALSE(parse_recovery_code(""));
    CHECK_FALSE(parse_recovery_code(passphrase));
}

TEST_CASE("the key kept by Windows") {
    const Folder folder;
    CHECK_FALSE(saved_key(folder.path));
    const auto key = random_key();
    save_key(folder.path, key);
    CHECK(saved_key(folder.path) == key);
    const auto stored = read_file(folder.path / "key");
    CHECK(stored.find(std::string(reinterpret_cast<const char*>(key.data()), key.size())) == std::string::npos);
    flip_byte(folder.path / "key", stored.size() / 2);
    CHECK_FALSE(saved_key(folder.path));
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
    CHECK_THROWS_WITH(encrypt(data, meta, folder.path), ContainsSubstring("tgdisk unlock"));
}

TEST_CASE("an encrypted disk gives back its files, and shows nothing of them") {
    const Folder channels;
    create(channels);
    Computer first(channels);
    const auto size = GENERATE(as<std::size_t>(), 0, 1, frame - 1, frame, frame + 1, 2 * frame, 5 * frame + 123);
    std::string content(size, 'A');  // would show through a weak encryption
    first.put(content, "/Holidays/secret name.txt");
    first.put("other", "/other.txt");
    CHECK((first.get("/Holidays/secret name.txt") == content));

    std::set<std::string> groups;
    std::size_t count = 0;
    for (const auto& folder : {channels.path / "data", channels.path / "meta"})
        for (const auto& file : files(folder)) {
            const auto stored = read_file(file);
            for (const auto* text : {"AAAAAAAA", "secret name", "other", "publish"}) CHECK(stored.find(text) == std::string::npos);
            // Ends a readable block. Anywhere else, chance alone puts these 4 bytes there once in a while.
            CHECK(stored.find("TGFB", stored.size() - std::min<std::size_t>(stored.size(), 200)) == std::string::npos);
            if (folder.filename() != "data") continue;
            CHECK(utf8(file.filename()).ends_with(".bin"));
            for (std::size_t i = 0; i + 16 <= stored.size(); i += 16, ++count) groups.insert(stored.substr(i, 16));
        }
    CHECK(groups.size() == count);  // never twice the same 16 bytes, even in two blocks with the same contents

    Computer second(channels);  // only has the key
    second.rebuild();
    CHECK((second.get("/Holidays/secret name.txt") == content));
    Index index(second.folder.path / "index.db");
    CHECK(verify(index, *second.data, true) == 0);
    CHECK(fs::is_empty(first.folder.path / "upload" / "encrypted"));
}

TEST_CASE("the checkpoint of an encrypted disk shows nothing, and only opens with its key") {
    const Folder channels;
    create(channels);
    Computer first(channels);
    first.put("content", "/secret name.txt");
    {
        Index index(first.folder.path / "index.db");
        std::mutex mutex;
        add_checkpoint(index, mutex, *first.meta);
    }
    first.put("after", "/after.txt");
    const auto file = channels.path / "meta" / "000000000001.checkpoint";
    const auto stored = read_file(file);
    for (const auto* text : {"secret name", "publish"}) CHECK(stored.find(text) == std::string::npos);

    Computer second(channels);
    CHECK(second.meta->checkpoint().get().find("secret name") != std::string::npos);
    second.rebuild();
    CHECK(second.get("/secret name.txt") == "content");
    CHECK(second.get("/after.txt") == "after");
    flip_byte(file, stored.size() / 2);
    CHECK_THROWS_AS(second.meta->checkpoint().get(), Error);
    second.rebuild();
    CHECK(second.get("/after.txt") == "after");
}

TEST_CASE("a block sent again after an interruption shows nothing more") {
    const Folder channels;
    Computer computer(channels);
    const auto uid = random_id();
    const auto content = random_content(frame + 100);
    std::vector<std::string> stored;
    for (const std::uint32_t block_count : {1, 2}) {  // the file has grown in the meantime: the footer differs
        const auto path = computer.folder.path / "block.bin";
        std::size_t at = 0;
        const auto next = [&](std::span<std::byte> bytes) {
            std::ranges::copy(view(content).subspan(at, bytes.size()), bytes.begin());
            at += bytes.size();
        };
        BlockRef block{uid, 0, content.size(), {}};
        const auto hashes = write_block(next, path, {.block_count = block_count, .data_size = content.size()});
        block.message_id = computer.data->put(uid, path).get();
        block.frame_hashes = read_hashes(*computer.data, block, {}, 0, Priority::interactive);
        CHECK(block.frame_hashes == hashes);
        for (const std::uint32_t first : {0, 1}) {
            block.frame_hashes.clear();
            CHECK(std::ranges::equal(read_to_end(*computer.data, block, {}, 0, first, Priority::interactive),
                                     view(content).subspan(first * frame)));
            CHECK(block.frame_hashes == hashes);
        }
        CHECK(std::ranges::equal(read_frames(*computer.data, block, 0, 2, Priority::interactive), view(content)));
        CHECK(std::ranges::equal(read_frames(*computer.data, block, 1, 1, Priority::interactive), view(content).subspan(frame)));
        stored.push_back(read_file(files(channels.path / "data").back()));
    }
    // The same key stream on the same frames, and another one for the end.
    CHECK((stored[0].substr(0, content.size()) == stored[1].substr(0, content.size())));
    CHECK(stored[0].substr(content.size(), 16) != stored[1].substr(content.size(), 16));
}

TEST_CASE("every change made on the channels of an encrypted disk is noticed") {
    const Folder channels;
    create(channels);
    Computer writer(channels);
    writer.put(random_content(frame + 100), "/a.bin");
    writer.put(random_content(frame + 100), "/b.bin");
    const auto blocks = files(channels.path / "data");
    REQUIRE(blocks.size() == 2);
    const auto damaged = [&] {
        Computer reader(channels);
        reader.rebuild();
        Index index(reader.folder.path / "index.db");
        return verify(index, *reader.data, true);
    };
    CHECK(damaged() == 0);

    SECTION("one byte anywhere in a block") {
        const auto size = fs::file_size(blocks[0]);
        for (const auto position : {std::uintmax_t{0}, std::uintmax_t{frame}, size - 200, size - 20, size - 1}) {
            flip_byte(blocks[0], static_cast<std::size_t>(position));
            CHECK(damaged() == 1);
            flip_byte(blocks[0], static_cast<std::size_t>(position));
        }
        CHECK(damaged() == 0);
    }
    SECTION("two blocks swapped") {
        const auto a = read_file(blocks[0]), b = read_file(blocks[1]);
        write_file(blocks[0], b);
        write_file(blocks[1], a);
        CHECK(damaged() == 2);
    }
    SECTION("a journal segment changed, or readable") {
        const auto segments = files(channels.path / "meta");
        REQUIRE(segments.size() == 3);
        flip_byte(segments[1], 30);
        CHECK_THROWS_AS(damaged(), Error);
        write_file(segments[1], "{\"seq\":1}\n");
        CHECK_THROWS_AS(damaged(), Error);
    }
    SECTION("another key") {
        Computer stranger(channels, random_key());
        CHECK_THROWS_AS(stranger.rebuild(), Error);
    }
    SECTION("a computer that does not know that the disk is encrypted") {
        Machine plain(channels);
        CHECK_THROWS_AS(plain.rebuild(), Error);
        CHECK_THROWS_AS(plain.put("readable", "/c.txt"), Error);
        CHECK(files(channels.path / "data").size() == 2);
        CHECK(files(channels.path / "meta").size() == 3);
    }
}

TEST_CASE("nothing readable is sent to an encrypted disk that is still empty") {
    const Folder channels;
    create(channels);
    Machine plain(channels);
    CHECK_THROWS_AS(plain.put("readable", "/c.txt"), Error);
    CHECK(files(channels.path / "data").empty());
    CHECK(files(channels.path / "meta").size() == 1);
}

TEST_CASE("size of the frames in a block") {
    for (const std::uint64_t size : {0ull, 1ull, frame - 1ull, frame + 0ull, frame + 1ull, 256ull * frame})
        CHECK(frames_size(size + make_trailer({.data_size = size}, Bytes(frame_count(size) * hash_size)).size()) == size);
    CHECK_THROWS_AS(frames_size(95), Error);
    CHECK_THROWS_AS(frames_size(96 + 20), Error);
}
