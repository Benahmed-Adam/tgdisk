#include "core/transfer.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <set>

#include "codec/block.hpp"
#include "index/schema.hpp"
#include "machine.hpp"

using namespace tgdisk;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::MessageMatches;
namespace fs = std::filesystem;

TEST_CASE("a file read back is identical, before and after a rebuild") {
    const Folder channels;
    Machine machine(channels);
    const auto size = GENERATE(as<std::size_t>(), 0, 1, frame - 1, frame, frame + 1, 2 * frame - 1, 2 * frame, 2 * frame + 1,
                               5 * frame + 123);
    const auto content = random_content(size);
    machine.put(content, "/a.bin");
    CHECK(machine.sent() == (size + 2 * frame - 1) / (2 * frame));
    CHECK((machine.get("/a.bin") == content));
    machine.rebuild();
    CHECK((machine.get("/a.bin") == content));
}

TEST_CASE("around 256 MiB, with the real block size", "[256mib]") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 256;
    const auto size = 256 * frame + GENERATE(-1, 0, 1);
    const auto content = random_content(size);
    machine.put(content, "/big.bin");
    CHECK(machine.sent() == (size > 256 * frame ? 2 : 1));
    machine.rebuild();
    CHECK((machine.get("/big.bin") == content));
    if (size == 256 * frame)
        CHECK(fs::file_size(*fs::directory_iterator(channels.path / "data")) == 268'435'456 + 8'288);
}

TEST_CASE("bench reads the whole file then seeks into all its blocks, uploading nothing", "[256mib]") {
    // Records the blocks where a frame was read alone.
    struct Recorder : LocalStore {
        using LocalStore::LocalStore;
        Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override {
            if (size == frame) jumped.insert(id);
            return LocalStore::read(id, offset, size, priority);
        }
        std::set<MessageId> jumped;
    };
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 40;  // more than one 32-frame read per block
    machine.put(random_content(100'000'000), "/big.bin");
    machine.put("small", "/small.txt");
    machine.rebuild();
    const auto sent = machine.sent();
    Index index(machine.index_file);
    Recorder data(channels.path / "data");
    const auto result = bench_file(index, data, TgPath::parse("/big.bin"));
    CHECK(data.jumped.size() == 3);
    CHECK(result.bytes == 100'000'000);
    CHECK(result.seconds > 0);
    CHECK(result.seeks.size() == 100);
    CHECK(std::ranges::is_sorted(result.seeks));
    CHECK(result.busy_seeks.size() == 100);
    CHECK(std::ranges::is_sorted(result.busy_seeks));
    CHECK(machine.sent() == sent);
    CHECK_THROWS_AS(bench_file(index, machine.data, TgPath::parse("/small.txt")), Error);
    CHECK_THROWS_AS(bench_file(index, machine.data, TgPath::parse("/missing.bin")), Error);
}

TEST_CASE("only the modified blocks are uploaded again") {
    const Folder channels;
    Machine machine(channels);
    constexpr auto block = 2 * frame;
    auto content = random_content(3 * block + 10);
    machine.put(content, "/a.bin");
    for (int round = 0; round < 12; ++round) {
        const auto before = content;
        const auto position = generator() % content.size();
        switch (round % 3) {
            case 0: content.replace(position, 100, random_content(100)); break;
            case 1: content.resize(std::max<std::size_t>(position, 1)); break;
            case 2: content += random_content(generator() % (2 * block)); break;
        }
        std::size_t changed = 0;
        for (std::size_t i = 0; i < content.size(); i += block)
            changed += i >= before.size() || before.compare(i, block, content, i, block) != 0;
        const auto sent = machine.sent();
        machine.put(content, "/a.bin");
        INFO("round " << round);
        CHECK(machine.sent() - sent == changed);
        REQUIRE((machine.get("/a.bin") == content));
    }
    machine.rebuild();
    CHECK((machine.get("/a.bin") == content));
}

TEST_CASE("a byte damaged on DATA is detected") {
    const Folder channels;
    Machine machine(channels);
    machine.put(random_content(frame + 5), "/a.bin");
    const fs::path block = *fs::directory_iterator(channels.path / "data");
    // First frame, second frame, hash table, footer.
    flip_byte(block, GENERATE(as<std::size_t>(), 0, frame + 2, frame + 10, frame + 5 + 64 + 20));
    machine.rebuild();
    CHECK_THROWS_AS(machine.get("/a.bin"), Error);
    CHECK(fs::is_empty(machine.folder.path / "upload"));
    CHECK_FALSE(fs::exists(machine.folder.path / "copy.tgdisk-part"));
}

TEST_CASE("a tree goes from one machine to another") {
    const Folder channels;
    Machine first(channels);
    first.put("one", "/Café/Noël.txt");
    first.put("two", "/Café/subfolder/b.txt");
    first.put("three", "/root.txt");
    first.put("replaced", "/CAFÉ/noe\u0308l.TXT");
    CHECK(first.tree() == "/Café 0\n/Café/subfolder 0\n/Café/subfolder/b.txt 3\n/Café/Noël.txt 8\n/root.txt 5\n");

    Machine second(channels);
    second.rebuild();
    CHECK(second.tree() == first.tree());
    CHECK(second.get("/café/noël.txt") == "replaced");
}

TEST_CASE("two machines never create two competing journals") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    first.put("1", "/a.txt");
    const auto behind = MessageMatches(ContainsSubstring("rebuild"));
    CHECK_THROWS_MATCHES(second.put("2", "/b.txt"), Error, behind);
    CHECK(second.sent() == 1);
    second.rebuild();
    const auto other = MessageMatches(ContainsSubstring("takeover"));
    CHECK_THROWS_MATCHES(second.put("2", "/b.txt"), WriteRefused, other);
    second.take_over();
    second.put("2", "/b.txt");
    CHECK_THROWS_MATCHES(first.put("3", "/c.txt"), Error, behind);
    first.rebuild();
    first.take_over();
    first.put("3", "/c.txt");
    CHECK(first.tree() == "/a.txt 1\n/b.txt 1\n/c.txt 1\n");
}

TEST_CASE("an index lagging behind catches up with META, and a divergence is reported") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    std::mutex mutex;
    const auto catch_up = [&] {
        Index index(second.index_file);
        return tgdisk::catch_up(index, mutex, second.meta);
    };
    CHECK(catch_up() == 0);
    for (int i = 0; i < 12; ++i) first.put(std::to_string(i), "/" + std::to_string(i) + ".txt");
    CHECK(catch_up() == 12);
    first.put("new", "/folder/0.txt");
    first.put("replaced", "/0.txt");
    CHECK(catch_up() == 3);
    CHECK(catch_up() == 0);
    CHECK(second.tree() == first.tree());
    CHECK(second.get("/0.txt") == "replaced");

    first.rebuild();
    const auto segment = channels.path / "meta" / "000000000015-000000000015.jsonl";
    auto record = read_file(segment);
    write_file(segment, record.replace(record.find("/0.txt"), 6, "/1.txt"));
    CHECK_THROWS_AS(catch_up(), Error);
}

TEST_CASE("a rebuild starts from the last checkpoint") {
    struct Counting : LocalMetaLog {
        using LocalMetaLog::LocalMetaLog;
        Task<std::vector<std::string>> segments(std::size_t limit) override {
            most = std::max(most, limit);
            return LocalMetaLog::segments(limit);
        }
        std::size_t most = 0;
    };
    const Folder channels;
    const auto meta_folder = channels.path / "meta";
    Machine first(channels);
    const auto checkpoint = [&] {
        Index index(first.index_file);
        std::mutex mutex;
        add_checkpoint(index, mutex, first.meta);
    };
    CHECK(first.meta.checkpoint().get().empty());
    for (int i = 0; i < 20; ++i) first.put(std::to_string(i), "/" + std::to_string(i) + ".txt");
    CHECK(first.meta.since_checkpoint().get() == 20);
    checkpoint();
    CHECK(first.meta.since_checkpoint().get() == 0);
    checkpoint();  // nothing new: the same one again
    first.put("after", "/after.txt");
    first.put("replaced", "/0.txt");
    CHECK(first.meta.since_checkpoint().get() == 2);

    Machine second(channels);
    Counting meta(meta_folder);
    const auto rebuild = [&] { tgdisk::rebuild(second.index_file, meta, second.data); };
    const auto same = [&] {
        CHECK(second.tree() == first.tree());
        CHECK(second.get("/0.txt") == "replaced");
        CHECK(Index(second.index_file).head().hash == Index(first.index_file).head().hash);
    };
    const auto file = meta_folder / "000000000020.checkpoint";
    REQUIRE(fs::exists(file));
    SECTION("only the newer segments are read") {
        rebuild();
        same();
        CHECK(meta.most == 3);
        // Nothing of the journal is needed before the last segment the checkpoint repeats.
        fs::remove(meta_folder / "000000000005-000000000005.jsonl");
        rebuild();
        same();
    }
    SECTION("segments published while the checkpoint was sent") {
        // Its name sorts after theirs, as if it had arrived later.
        fs::rename(file, meta_folder / "000000000099.checkpoint");
        rebuild();
        same();
    }
    SECTION("damaged, truncated or forged: the whole journal is read") {
        SECTION("damaged") { write_file(file, "not a journal"); }
        SECTION("cut in the middle of a record") { write_file(file, read_file(file).substr(0, 1000)); }
        SECTION("one record changed") {
            auto records = read_file(file);
            write_file(file, records.replace(records.find("/7.txt"), 6, "/z.txt"));
        }
        SECTION("last record changed") {
            auto records = read_file(file);
            write_file(file, records.replace(records.find("/19.txt"), 7, "/zz.txt"));
        }
        rebuild();
        same();
        CHECK(meta.most > 1000);
    }
    second.take_over();
    second.put("more", "/more.txt");
}

TEST_CASE("a damaged META journal is refused and the index stays in place") {
    const Folder channels;
    Machine machine(channels);
    for (const auto* name : {"/a.txt", "/b.txt", "/c.txt"}) machine.put("content", name);
    const auto segment = channels.path / "meta" / "000000000002-000000000002.jsonl";
    REQUIRE(fs::exists(segment));
    SECTION("missing segment") { fs::remove(segment); }
    SECTION("modified segment") {
        auto record = read_file(segment);
        record.replace(record.find("/b.txt"), 6, "/z.txt");
        write_file(segment, record);
    }
    SECTION("truncated segment") { write_file(segment, read_file(segment).substr(0, 40)); }
    CHECK_THROWS_AS(machine.rebuild(), Error);
    CHECK(machine.get("/b.txt") == "content");
}

TEST_CASE("a segment published twice has no effect") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    machine.put("2", "/b.txt");
    fs::copy_file(channels.path / "meta" / "000000000001-000000000001.jsonl", channels.path / "meta" / "9.jsonl");
    machine.rebuild();
    CHECK(machine.tree() == "/a.txt 1\n/b.txt 1\n");
}

TEST_CASE("segment published but confirmation lost") {
    struct Lossy : LocalMetaLog {
        using LocalMetaLog::LocalMetaLog;
        Task<void> append(const std::string& name, const std::string& segment) override {
            LocalMetaLog::append(name, segment).get();
            throw Error("cut");
        }
    };
    const Folder channels;
    Machine machine(channels);
    const auto file = machine.folder.path / "source";
    write_file(file, "content");
    {
        Lossy meta(channels.path / "meta");
        Index index(machine.index_file);
        CHECK_THROWS_AS(put_file(index, machine.data, meta, file, TgPath::parse("/a.txt"),
                                 {machine.folder.path / "upload", 2, machine.writer}),
                        Error);
        CHECK(index.pending().size() == 1);
    }
    machine.put("after", "/b.txt");
    CHECK(machine.meta.segments(10).get().size() == 2);
    CHECK(Index(machine.index_file).pending().empty());
    machine.rebuild();
    CHECK(machine.tree() == "/a.txt 7\n/b.txt 5\n");
}

TEST_CASE("a failed upload leaves nothing in the index") {
    const Folder channels;
    Machine machine(channels);
    const std::string when = GENERATE("put", "put:sent");
    machine.data.hook = [&](std::string_view operation) {
        if (operation == when) throw Error("cut");
    };
    CHECK_THROWS_AS(machine.put("content", "/folder/a.txt"), Error);
    machine.data.hook = [](std::string_view) {};
    CHECK(machine.tree().empty());
    if (when == "put:sent") {
        const auto orphan = machine.data.list().get().at(0);
        CHECK(machine.data.find(orphan.uid, 0).get() == orphan.id);
        CHECK_FALSE(machine.data.find(orphan.uid, orphan.id).get());
        machine.data.remove(std::vector{orphan.id}).get();
        CHECK(machine.sent() == 0);
    }
    machine.put("content", "/folder/a.txt");
    CHECK(machine.get("/folder/a.txt") == "content");
}

TEST_CASE("a disk refuses what does not fit its size") {
    const Folder channels;
    Machine machine(channels);
    machine.capacity = 10;
    machine.put("123456", "/a.txt");
    CHECK_THROWS_MATCHES(machine.put("12345", "/b.txt"), Error, MessageMatches(ContainsSubstring("4 bytes free")));
    CHECK_THROWS_AS(machine.put("12345678901", "/a.txt"), Error);
    CHECK(machine.sent() == 1);
    machine.put("1234567890", "/a.txt");  // replaces the 6 bytes
    machine.put("", "/empty.txt");
    machine.capacity = 5;  // smaller than its contents, after a rebuild for example
    CHECK_THROWS_AS(machine.put("1", "/c.txt"), Error);
    CHECK(machine.tree() == "/a.txt 10\n/empty.txt 0\n");
}

TEST_CASE("name conflicts and existing local files") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    machine.put("2", "/folder/b.txt");
    CHECK_THROWS_AS(machine.put("3", "/a.txt/c.txt"), Error);
    CHECK_THROWS_AS(machine.put("3", "/folder"), Error);
    CHECK(machine.sent() == 2);
    CHECK_THROWS_AS(machine.get("/missing.txt"), Error);
    CHECK_THROWS_AS(machine.get("/folder"), Error);

    const auto local = machine.folder.path / "precious.txt";
    write_file(local, "to keep");
    Index index(machine.index_file);
    CHECK_THROWS_AS(get_file(index, machine.data, TgPath::parse("/a.txt"), local), Error);
    CHECK(read_file(local) == "to keep");
}

TEST_CASE("a file created during a download is not replaced") {
    const Folder channels;
    Machine machine(channels);
    machine.put("sent", "/a.txt");
    machine.data.hook = [&](std::string_view operation) {
        if (operation == "read") write_file(machine.folder.path / "copy", "created meanwhile");
    };
    CHECK_THROWS_AS(machine.get("/a.txt"), Error);
    CHECK(read_file(machine.folder.path / "copy") == "created meanwhile");
    CHECK(read_file(machine.folder.path / "copy.tgdisk-part") == "sent");
}

TEST_CASE("an index written by version 1 is updated with its contents") {
    const Folder folder;
    const auto file = folder.path / "index.db";
    {
        const auto db = open_database(file);
        execute(db.get(), migrations[0]);
        execute(db.get(), R"(
            PRAGMA user_version = 1;
            INSERT INTO inodes VALUES (2, 1, 'a.txt', 'a.txt', 2, 0, 5, 6, x'00112233445566778899aabbccddeeff', 2);
            INSERT INTO generations VALUES (x'00112233445566778899aabbccddeeff', 1, 3, 'OBSOLETE', 5);
            INSERT INTO generations VALUES (x'00112233445566778899aabbccddeeff', 2, 4, 'PUBLISHED', 6);
            INSERT INTO blocks VALUES (x'10112233445566778899aabbccddeeff', 1, 3, x'');
            INSERT INTO generation_blocks VALUES (x'00112233445566778899aabbccddeeff', 1, 0, x'10112233445566778899aabbccddeeff');)");
    }
    Index index(file);
    CHECK(index.stat(TgPath::parse("/a.txt"))->size == 4);
    CHECK(index.staged().empty());
    CHECK(index.expired_blocks(now_ns() - 60'000'000'000).empty());  // kept for some days from now
    CHECK(index.expired_blocks(now_ns() + 60'000'000'000).size() == 1);
}

TEST_CASE("an index written by version 2 keeps what was waiting to be sent") {
    const Folder folder;
    const auto file = folder.path / "index.db";
    {
        const auto db = open_database(file);
        execute(db.get(), migrations[0]);
        execute(db.get(), migrations[1]);
        execute(db.get(), R"(
            PRAGMA user_version = 2;
            INSERT INTO inodes VALUES (2, 1, 'a.txt', 'a.txt', 2, 0, 5, 6, x'00112233445566778899aabbccddeeff', NULL);
            INSERT INTO staged VALUES ('x.bin', 2, 1, 3000000, 7, 8);)");
    }
    Index index(file);
    const auto staged = index.staged().at(0);
    CHECK(staged.staged_bytes(0, staged.size) == 3'000'000);  // all of it is in the staging
    CHECK(index.staged_base("x.bin").blocks.empty());
}

TEST_CASE("an index written by a newer version is refused") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    // "PRAGMA user_version" is a big-endian integer at byte 60 of the SQLite file.
    auto content = read_file(machine.index_file);
    content[63] = 99;
    write_file(machine.index_file, content);
    CHECK_THROWS_MATCHES(Index(machine.index_file), Error, MessageMatches(ContainsSubstring("newer")));
}
