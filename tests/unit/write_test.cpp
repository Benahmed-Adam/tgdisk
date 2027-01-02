// Writing into a disk, without driver or network: staging, uploads, and recovery after a sudden stop.
#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <future>
#include <set>
#include <thread>

#include "core/file_system.hpp"
#include "core/maintenance.hpp"
#include "machine.hpp"

#include <windows.h>

#include <winioctl.h>

using namespace std::chrono_literals;
using Catch::Matchers::ContainsSubstring;

namespace {

constexpr auto block = 2 * frame;

// A session of the disk, as the daemon opens it.
struct Disk {
    explicit Disk(Machine& machine, const Folder& channels, std::chrono::milliseconds quiet = 0ms, std::uint64_t staging = 1ull << 30,
                  bool online = true)
        : index(std::in_place, machine.index_file), data(channels.path / "data"), meta(channels.path / "meta"), limit(std::make_shared<StagingLimit>()) {
        limit->max_bytes = staging;
        limit->min_disk_free = 0;
        core.emplace(*index, data, CacheOptions{machine.folder.path / "frames", 1ull << 30, 0, 5s}, 32,
                     WriteOptions{machine.folder.path, machine.writer, machine.capacity, machine.frames_per_block, quiet, 0ms, limit});
        if (online) core->start(meta);
    }

    static TgPath path(std::string_view text) { return TgPath::parse(text); }

    Handle create(std::string_view name) {
        const auto handle = core->create(path(name));
        REQUIRE(handle);
        return *handle;
    }

    Handle open(std::string_view name, OpenMode mode = OpenMode::write) {
        const auto handle = core->open(path(name), mode);
        REQUIRE(handle);
        return *handle;
    }

    bool write(Handle handle, std::optional<std::uint64_t> offset, std::string_view text) {
        const auto count = core->write(handle, offset, std::as_bytes(std::span(text)));
        return count && *count == text.size();
    }

    // Like a program that saves a file whole.
    void save(std::string_view name, std::string_view content) {
        const auto handle = core->stat(path(name)) ? open(name) : create(name);
        REQUIRE_FALSE(core->resize(handle, 0));
        REQUIRE((content.empty() || write(handle, 0, content)));
        core->close(handle);
    }

    std::string read(Handle handle) {
        std::string out(64 * frame, '\0');
        const auto count = core->read(handle, 0, std::as_writable_bytes(std::span(out)));
        if (!count) return "error";
        out.resize(*count);
        return out;
    }

    std::string read(std::string_view name) {
        const auto handle = open(name, OpenMode::read);
        auto content = read(handle);
        core->close(handle);
        return content;
    }

    std::size_t staged_files(const Machine& machine) const {
        return static_cast<std::size_t>(std::distance(fs::directory_iterator(machine.folder.path / "staging"), {}));
    }

    void end() {
        core.reset();
        index.reset();
    }

    // Waits until META knows everything.
    void settle() {
        for (int i = 0; i < 1000; ++i, std::this_thread::sleep_for(10ms)) {
            const auto waiting = core->waiting();
            if (waiting.files == 0 && waiting.operations == 0) return;
        }
        FAIL("still waiting: " << core->waiting().problem);
    }

    std::optional<Index> index;
    LocalStore data;
    LocalMetaLog meta;
    std::shared_ptr<StagingLimit> limit;
    std::optional<FileSystemCore> core;
};

View bytes(std::string_view text) { return std::as_bytes(std::span(text)); }

// Blocks sent by `work`.
template <class Work>
std::size_t sent_by(Disk& disk, Work work) {
    disk.settle();
    const auto before = disk.data.list().get().size();
    work();
    disk.settle();
    return disk.data.list().get().size() - before;
}

}  // namespace

TEST_CASE("write: random changes give the same file as in memory, and only the blocks touched are sent") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels);
    std::string expected;
    auto handle = disk.create("/a.bin");
    for (int round = 0; round < 120; ++round) {
        INFO("round " << round);
        const auto offset = generator() % (expected.size() + 1000);
        const auto text = random_content(1 + generator() % (round % 7 == 0 ? 3 * frame : 5000));
        switch (generator() % 5) {
            case 0:
                expected.resize(generator() % (4 * frame));
                REQUIRE_FALSE(disk.core->resize(handle, expected.size()));
                break;
            case 1:
                REQUIRE(disk.write(handle, {}, text));
                expected += text;
                break;
            default:
                REQUIRE(disk.write(handle, offset, text));
                expected.resize(std::max(expected.size(), offset + text.size()));
                expected.replace(offset, text.size(), text);
        }
        CHECK(disk.core->stat(Disk::path("/a.bin"))->size == expected.size());
        if (round % 5 != 4) continue;
        REQUIRE((disk.read(handle) == expected));
        disk.core->close(handle);
        // Sometimes opened again while it is being sent, sometimes once it is only on DATA.
        if (round % 10 == 4) disk.settle();
        REQUIRE((disk.read("/a.bin") == expected));
        handle = disk.open("/a.bin");
    }
    disk.core->close(handle);

    disk.save("/a.bin", expected = random_content(3 * block + 10));
    CHECK(sent_by(disk, [&] {
              const auto again = disk.open("/a.bin");
              CHECK(disk.write(again, block + 5, "changed"));
              disk.core->close(again);
          }) == 1);
    expected.replace(block + 5, 7, "changed");
    CHECK(sent_by(disk, [&] { disk.core->close(disk.open("/a.bin")); }) == 0);  // opened for nothing
    CHECK((disk.read("/a.bin") == expected));
    CHECK(disk.staged_files(machine) == 0);
    CHECK(disk.limit->used == 0);
    disk.end();
    machine.rebuild();
    CHECK((machine.get("/a.bin") == expected));
    Index index(machine.index_file);
    CHECK(verify(index, machine.data, true) == 0);
}

TEST_CASE("write: a change only downloads, keeps and sends the parts touched") {
    const Folder channels;
    Machine machine(channels);
    auto expected = random_content(5 * block + 10);
    machine.put(expected, "/a.bin");
    Disk disk(machine, channels, 1h);
    std::atomic<int> reads = 0;
    disk.data.hook = [&](std::string_view operation) { reads += operation == "read"; };
    const auto change = [&](Handle handle, std::uint64_t offset, std::string_view text) {
        CHECK(disk.write(handle, offset, text));
        expected.resize(std::max(expected.size(), offset + text.size()));
        expected.replace(offset, text.size(), text);
    };

    auto handle = disk.open("/a.bin");
    change(handle, expected.size(), "end");  // what follows the version sent needs nothing from it
    CHECK(reads == 0);
    change(handle, 2 * block, random_content(frame));  // nor does a whole frame
    CHECK(reads == 0);
    change(handle, block + 5, "changed");
    change(handle, block + 50, "again");
    CHECK(reads == 1);
    CHECK(disk.limit->used == 2 * frame + 3);
    CHECK((disk.read(handle) == expected));
    disk.core->close(handle);
    CHECK(disk.limit->used == 2 * frame + 3);
    // Written to again before it is sent: still without the rest.
    handle = disk.open("/a.bin");
    change(handle, block + 500, "later");
    CHECK(disk.limit->used == 4 * frame + 6);
    disk.core->close(handle);
    CHECK(disk.limit->used == 2 * frame + 3);
    CHECK((disk.read("/a.bin") == expected));
    disk.end();

    const auto before = machine.sent();
    fs::remove_all(machine.folder.path / "frames");
    Disk next(machine, channels);
    next.settle();
    CHECK(machine.sent() == before + 3);
    next.end();
    machine.rebuild();
    CHECK((machine.get("/a.bin") == expected));
    Index index(machine.index_file);
    CHECK(verify(index, machine.data, true) == 0);
}

TEST_CASE("write: without a network, a file in the cache can be changed, and the others stay as they were") {
    const Folder channels;
    Machine machine(channels);
    auto expected = random_content(2 * block);
    machine.put(expected, "/cached.bin");
    machine.put(random_content(2 * block), "/far.bin");
    {
        Disk disk(machine, channels);
        disk.read("/cached.bin");
    }
    {
        Disk disk(machine, channels, 0ms, 1ull << 30, false);
        disk.data.hook = [](std::string_view) { throw Error("no network"); };
        const auto cached = disk.open("/cached.bin");
        CHECK(disk.write(cached, 7, "offline"));
        expected.replace(7, 7, "offline");
        disk.core->close(cached);
        const auto missing = disk.open("/far.bin");
        CHECK(disk.core->write(missing, 7, bytes("x")).error() == Errc::io);
        disk.core->close(missing);
        CHECK(disk.limit->used == frame);
    }
    Disk disk(machine, channels, 0ms, 1ull << 30, false);
    CHECK((disk.read("/cached.bin") == expected));
    disk.core->start(disk.meta);
    disk.save("/new.txt", "new");
    disk.settle();
    // Once sent, what was changed here still opens without a network.
    disk.data.hook = [](std::string_view) { throw Error("no network"); };
    CHECK((disk.read("/cached.bin") == expected));
    CHECK(disk.read("/new.txt") == "new");
    disk.end();
    CHECK((machine.get("/cached.bin") == expected));
    CHECK(machine.get("/far.bin").size() == 2 * block);
}

TEST_CASE("write: a file changed in part keeps the blocks it needs, whatever happens to its older version") {
    const Folder channels;
    Machine machine(channels);
    auto expected = random_content(3 * block);
    machine.put(expected, "/a.bin");
    const auto change = [&](Disk& disk, std::uint64_t offset, std::string_view text) {
        const auto handle = disk.open("/a.bin");
        CHECK(disk.write(handle, offset, text));
        disk.core->close(handle);
        expected.replace(offset, text.size(), text);
    };
    {
        Disk disk(machine, channels);
        const auto reader = disk.open("/a.bin", OpenMode::read);  // the next change still starts from the first version
        change(disk, 5, "one");
        disk.settle();
        disk.data.hook = [](std::string_view operation) {
            if (operation == "put") throw Error("cut");
        };
        change(disk, block + 5, "two");
        disk.core->close(reader);
    }
    SECTION("erased by gc") {
        std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
        Index index(machine.index_file);
        collect_garbage(index, machine.data, machine.meta, machine.writer, 0, false);
    }
    SECTION("unknown to a fresh index") { machine.rebuild(); }
    std::string name = "/a.bin";
    SECTION("replaced by another computer") {
        Machine other(channels);
        other.rebuild();
        other.take_over();
        other.put("theirs", "/a.bin");
        machine.rebuild();
        machine.take_over();
        name = "/a (recovered).bin";
    }
    Disk disk(machine, channels);
    disk.settle();
    disk.end();
    CHECK((machine.get(name) == expected));
    if (name != "/a.bin") CHECK(machine.get("/a.bin") == "theirs");
    machine.rebuild();
    Index index(machine.index_file);
    CHECK(verify(index, machine.data, true) == 0);
}

TEST_CASE("write: what programs wrote to the files they still have open at unmount is kept") {
    const Folder channels;
    Machine machine(channels);
    machine.put("before", "/old.txt");
    const auto content = random_content(2 * frame);
    {
        Disk disk(machine, channels, 1h);
        REQUIRE(disk.write(disk.create("/recording.mkv"), 0, content));
        // Like Explorer, which asks for the whole size first: this copy is not finished, and must not look like it is.
        const auto copy = disk.create("/copy.bin");
        REQUIRE_FALSE(disk.core->resize(copy, 5 * frame));
        REQUIRE(disk.write(copy, 0, content));
        REQUIRE_FALSE(disk.core->resize(disk.create("/announced.bin"), frame));  // nothing written yet
        REQUIRE(disk.write(*disk.core->create(Disk::path("/~$old.txt"), true), 0, "name of the user"));
        REQUIRE(disk.write(disk.open("/old.txt"), 0, "AFTER!"));
    }
    {
        Disk disk(machine, channels);
        CHECK((disk.read("/recording.mkv") == content));
        CHECK((disk.read("/copy (recovered).bin") == content));
        CHECK(disk.read("/old.txt") == "before");
        CHECK(disk.read("/old (recovered).txt") == "AFTER!");
        disk.settle();
    }
    machine.rebuild();
    CHECK(machine.tree() == "/copy (recovered).bin 2097152\n/old (recovered).txt 6\n/old.txt 6\n/recording.mkv 2097152\n");
}

TEST_CASE("write: a file closed while the index cannot be written is kept") {
    const Folder channels;
    Machine machine(channels);
    const auto sql = [&](const char* text) { execute(open_database(machine.index_file).get(), text); };
    {
        Disk disk(machine, channels, 1h);
        const auto handle = disk.create("/letter.txt");
        REQUIRE(disk.write(handle, 0, "Dear"));
        sql("CREATE TRIGGER full BEFORE UPDATE ON staged BEGIN SELECT RAISE(ABORT, 'the drive is full'); END");
        disk.core->close(handle);
    }
    sql("DROP TRIGGER full");
    Disk disk(machine, channels);
    CHECK(disk.read("/letter.txt") == "Dear");
}

TEST_CASE("write: folders, renames, replacements and deletions survive a rebuild") {
    const Folder channels;
    Machine machine(channels);
    machine.put("published", "/old/doc.txt");
    Disk disk(machine, channels, 50ms);
    auto& core = *disk.core;
    const auto path = [](std::string_view text) { return TgPath::parse(text); };
    const auto file_id = disk.index->file(path("/old/doc.txt"))->file_id;

    CHECK_FALSE(core.make_folder(path("/new")));
    CHECK(core.make_folder(path("/NEW")) == Errc::exists);
    CHECK(core.make_folder(path("/missing/a")) == Errc::not_found);
    CHECK(core.create(path("/new")).error() == Errc::exists);
    CHECK(core.create(path("/old/doc.txt/a")).error() == Errc::not_directory);

    // Like Word: the new version is written next to the old one, then takes its place.
    disk.save("/old/~temp.tmp", "version 2");
    CHECK(core.rename(path("/old/~temp.tmp"), path("/old/doc.txt"), false) == Errc::exists);
    CHECK_FALSE(core.rename(path("/old/~temp.tmp"), path("/old/doc.txt"), true));
    CHECK(disk.read("/old/doc.txt") == "version 2");
    // Same thing for a program that renames before closing.
    const auto handle = disk.create("/late.tmp");
    CHECK(disk.write(handle, 0, "vers"));
    CHECK_FALSE(core.rename(path("/late.tmp"), path("/old/doc.txt"), true));
    CHECK(disk.write(handle, 4, "ion 3"));
    CHECK(core.stat(path("/old/doc.txt"))->size == 9);
    core.close(handle);
    CHECK(disk.read("/old/doc.txt") == "version 3");
    disk.settle();
    CHECK(disk.index->file(path("/old/doc.txt"))->file_id == file_id);  // a generation of the same file
    CHECK(disk.index->file(path("/old/doc.txt"))->gen >= 2);  // 3 on a slow machine, which also sends version 2

    disk.save("/one.txt", "1");
    disk.save("/two.txt", "2");
    disk.settle();
    const auto reader = disk.open("/two.txt", OpenMode::read);
    CHECK_FALSE(core.rename(path("/one.txt"), path("/two.txt"), true));
    CHECK(disk.read("/two.txt") == "1");
    CHECK(disk.read(reader) == "2");  // opened before
    core.close(reader);
    disk.save("/new/three.txt", "3");
    CHECK_FALSE(core.rename(path("/new"), path("/old/Moved"), false));
    CHECK(core.rename(path("/old"), path("/old/Moved/old"), false) == Errc::not_supported);
    CHECK(core.rename(path("/old"), path("/two.txt"), true) == Errc::exists);
    CHECK_FALSE(core.rename(path("/two.txt"), path("/TWO.txt"), false));  // only the case
    CHECK(core.remove(path("/old/Moved")) == Errc::not_empty);
    disk.save("/never.txt", "sent or not");
    CHECK_FALSE(core.remove(path("/never.txt")));
    CHECK_FALSE(core.set_mtime(core.stat(path("/TWO.txt"))->ino, 1'600'000'000'000'000'000));
    disk.save("/gone.txt", "x");
    disk.settle();
    CHECK_FALSE(core.remove(path("/gone.txt")));
    disk.settle();
    CHECK(disk.limit->used == 0);
    CHECK(disk.staged_files(machine) == 0);
    disk.end();

    const auto tree = machine.tree();
    CHECK(tree == "/old 0\n/old/Moved 0\n/old/Moved/three.txt 1\n/old/doc.txt 9\n/TWO.txt 1\n");
    machine.rebuild();
    CHECK(machine.tree() == tree);
    CHECK(Index(machine.index_file).stat(path("/two.txt"))->mtime_ns == 1'600'000'000'000'000'000);
    CHECK(machine.get("/old/doc.txt") == "version 3");
}

TEST_CASE("write: the space used stays right after any change") {
    const Folder channels;
    Machine machine(channels);
    machine.put(std::string(700, 'x'), "/sent.txt");
    const auto quiet = GENERATE(0ms, 1h);  // sent at once, or never
    Disk disk(machine, channels, quiet);
    auto& core = *disk.core;
    std::mt19937 random(1);
    const std::vector<std::string> names{"/a", "/b", "/folder/c", "/folder/d", "/sent.txt"};
    REQUIRE_FALSE(core.make_folder(Disk::path("/folder")));
    std::vector<Handle> open;
    for (int i = 0; i < 400; ++i) {
        const auto &name = names[random() % names.size()], &other = names[random() % names.size()];
        const auto what = random() % 10;
        if (what < 3) disk.save(name, std::string(random() % 1000, 's'));
        else if (what < 5) core.rename(Disk::path(name), Disk::path(other), what == 3);
        else if (what < 6) core.remove(Disk::path(name));
        else if (what < 7) core.rename(Disk::path("/folder"), Disk::path("/FOLDER"), false);
        else if (const auto handle = core.open(Disk::path(name), OpenMode::write)) open.push_back(*handle);
        for (const auto handle : open) disk.write(handle, std::nullopt, std::string(random() % 100, 'w'));
        if (open.size() < 3) continue;
        for (const auto handle : open) core.close(handle);
        open.clear();
        INFO("change " << i);
        REQUIRE(*core.stored() == Index(machine.index_file).total_size());
    }
    for (const auto handle : open) core.close(handle);
}

TEST_CASE("write: an upload gives way to what happens to its file") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels);
    std::promise<void> started, go;
    std::atomic<bool> first = true;
    disk.data.hook = [&](std::string_view operation) {
        if (operation != "put" || !first.exchange(false)) return;
        started.set_value();
        go.get_future().wait();
    };
    disk.save("/a.txt", "first");
    REQUIRE(started.get_future().wait_for(5s) == std::future_status::ready);
    const int what = GENERATE(0, 1, 2);
    std::string expected;
    if (what == 0) disk.save("/a.txt", expected = "second");
    if (what == 1) REQUIRE_FALSE(disk.core->remove(Disk::path("/a.txt")));
    if (what == 2) {
        REQUIRE_FALSE(disk.core->rename(Disk::path("/a.txt"), Disk::path("/b.txt"), false));
        expected = "first";
    }
    go.set_value();
    disk.settle();
    disk.end();
    machine.rebuild();
    CHECK(machine.tree() == (what == 0 ? "/a.txt 6\n" : what == 1 ? "" : "/b.txt 5\n"));
    if (what != 1) CHECK(machine.get(what == 0 ? "/a.txt" : "/b.txt") == expected);
}

TEST_CASE("write: a version sent but not published survives a rebuild, whatever another computer did") {
    const Folder channels;
    Machine first(channels), second(channels);
    first.put("version 1", "/a.txt");
    std::string expected, step_cut = "append", again;
    std::size_t sent = 4;
    std::function<void(Disk&)> elsewhere = [](Disk& disk) { disk.save("/b.txt", "other"); };
    SECTION("nothing on this file") {
        expected = "/a.txt: version 2\n/b.txt: other\n";
        sent = 3;  // version 2 only once
    }
    SECTION("nothing on this file, changed again here") {
        again = "version 3";
        expected = "/a.txt: version 3\n/b.txt: other\n";
    }
    SECTION("moved it") {
        elsewhere = [](Disk& disk) { REQUIRE_FALSE(disk.core->rename(Disk::path("/a.txt"), Disk::path("/b.txt"), false)); };
        expected = "/b.txt: version 2\n";
        sent = 2;
    }
    SECTION("changed it") {
        elsewhere = [](Disk& disk) { disk.save("/a.txt", "other"); };
        expected = "/a (recovered).txt: version 2\n/a.txt: other\n";
    }
    SECTION("changed it, then deleted it") {
        elsewhere = [](Disk& disk) {
            disk.save("/a.txt", "other");
            disk.settle();
            REQUIRE_FALSE(disk.core->remove(Disk::path("/a.txt")));
        };
        expected = "/a (recovered).txt: version 2\n";
    }
    SECTION("changed it after the publication, whose confirmation was lost") {
        step_cut = "append:sent";
        elsewhere = [](Disk& disk) { disk.save("/a.txt", "other"); };
        expected = "/a.txt: other\n";
        sent = 3;
    }
    {
        Disk disk(first, channels);
        disk.settle();
        std::atomic<bool> cut = false;
        disk.meta.hook = [&](std::string_view step) {
            if (step != step_cut) return;
            cut = true;
            throw Error("cut");
        };
        disk.save("/a.txt", "version 2");
        for (int i = 0; i < 1000 && !cut; ++i) std::this_thread::sleep_for(1ms);
        REQUIRE(cut);
        REQUIRE(disk.staged_files(first) == 1);  // kept until META knows it
        if (!again.empty()) disk.save("/a.txt", again);
        disk.end();
    }
    second.rebuild();
    second.take_over();
    {
        Disk disk(second, channels);
        elsewhere(disk);
        disk.settle();
    }
    first.rebuild();
    first.take_over();
    const auto contents = [&](Disk& disk) {
        const auto entries = disk.core->list({});
        REQUIRE(entries);
        std::string all;
        for (const auto& entry : *entries) all += '/' + entry.name + ": " + disk.read('/' + entry.name) + '\n';
        return all;
    };
    {
        Disk disk(first, channels);
        CHECK(contents(disk) == expected);
        disk.settle();
        CHECK(contents(disk) == expected);
    }
    CHECK(first.sent() == sent);
    second.rebuild();
    Disk disk(second, channels);
    CHECK(contents(disk) == expected);
}

TEST_CASE("write: what was not published yet survives the gc of another computer") {
    const Folder channels;
    Machine first(channels), second(channels);
    first.put("other", "/b.txt");
    auto expected = random_content(3 * block);
    const auto change = [&](Disk& disk, std::uint64_t offset, std::string_view text) {
        const auto handle = disk.open("/a.bin");
        CHECK(disk.write(handle, offset, text));
        disk.core->close(handle);
        expected.replace(offset, text.size(), text);
    };
    std::uint32_t days = 0;
    std::int64_t mtime_ns = 0;
    std::size_t orphans = 3, sent = 4;
    bool behind = true;  // META will have moved on without what waits to be published
    std::atomic<bool> cut = false;
    const auto stop = [&] {
        cut = true;
        throw Error("cut");
    };
    const auto wait = [&] {
        for (int i = 0; i < 1000 && !cut; ++i) std::this_thread::sleep_for(1ms);
        REQUIRE(cut);
    };
    {
        Disk disk(first, channels);
        disk.settle();
        const auto refuse_journal = [&] {
            disk.meta.hook = [&](std::string_view step) {
                if (step == "append") stop();
            };
        };
        SECTION("sent, not published") {
            refuse_journal();
            disk.save("/a.bin", expected);
            wait();
            SECTION("as is") {}
            SECTION("as is, except the date, and not old enough to be erased") {
                REQUIRE_FALSE(disk.core->set_mtime(disk.core->stat(Disk::path("/a.bin"))->ino, mtime_ns = 123));
                CHECK(disk.core->stat(Disk::path("/a.bin"))->mtime_ns == mtime_ns);
                days = 7;
                orphans = 0;
            }
            SECTION("then changed in part") { change(disk, block + 5, "changed"); }
        }
        SECTION("changed in part, sent, not published") {
            disk.save("/a.bin", expected);
            disk.settle();
            refuse_journal();
            change(disk, block + 5, "changed");
            wait();
            orphans = 1;
            sent = 5;
        }
        SECTION("sent in part") {
            disk.data.hook = [&, puts = 0](std::string_view step) mutable {
                if (step == "put" && ++puts > 2) stop();
            };
            disk.save("/a.bin", expected);
            wait();
            orphans = 2;
            behind = false;
        }
    }
    second.rebuild();
    second.take_over();
    std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
    {
        Index index(second.index_file);
        CHECK(collect_garbage(index, second.data, second.meta, second.writer, days, false).orphans == orphans);
    }
    if (behind) first.rebuild();
    first.take_over();
    {
        Disk disk(first, channels);
        CHECK((disk.read("/a.bin") == expected));
        disk.settle();
        CHECK(disk.staged_files(first) == 0);
        CHECK(disk.limit->used == 0);
        CHECK((disk.read("/a.bin") == expected));
    }
    CHECK(first.sent() == sent);
    second.rebuild();
    CHECK((second.get("/a.bin") == expected));
    Index index(second.index_file);
    CHECK(verify(index, second.data, true) == 0);
    if (mtime_ns != 0) CHECK(index.stat(Disk::path("/a.bin"))->mtime_ns == mtime_ns);
}

TEST_CASE("write: a file sent keeps its copy until it is published, by the disk or by a command") {
    const Folder channels;
    Machine machine(channels);
    auto expected = random_content(block + 10);
    std::atomic<bool> refuse = true, refused = false;
    {
        Disk disk(machine, channels);
        disk.settle();
        disk.meta.hook = [&](std::string_view step) {
            if (step != "append" || !refuse) return;
            refused = true;
            throw Error("cut");
        };
        disk.save("/a.bin", expected);
        for (int i = 0; i < 1000 && !refused; ++i) std::this_thread::sleep_for(1ms);
        CHECK(disk.staged_files(machine) == 1);
        SECTION("by the disk, and changed in the meantime") {
            const auto handle = disk.open("/a.bin");
            CHECK(disk.write(handle, 5, "changed"));
            disk.core->close(handle);
            expected.replace(5, 7, "changed");
            refuse = false;
            disk.settle();
            CHECK(disk.staged_files(machine) == 0);
            CHECK(disk.limit->used == 0);
        }
        SECTION("by a command") {}
    }
    machine.put("other", "/b.txt");  // publishes all that waits
    Disk disk(machine, channels);
    CHECK(disk.staged_files(machine) == 0);
    CHECK(disk.core->waiting().files == 0);
    CHECK((disk.read("/a.bin") == expected));
}

TEST_CASE("write: a file opened again while another program closes it stays the same for everyone") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels, 1h);
    disk.save("/a.txt", "first");
    const auto first = fs::directory_iterator(machine.folder.path / "staging")->path();
    const auto reader = disk.open("/a.txt", OpenMode::read);
    const auto writer = disk.open("/a.txt");
    REQUIRE(disk.write(writer, 0, "second"));

    // Windows makes whoever deletes the first version wait for the end of this lock: the closing stops halfway.
    std::future<void> closing;
    OVERLAPPED waiting{};
    DWORD unused = 0;
    std::unique_ptr<void, decltype(&CloseHandle)> lock(
        CreateFileW(first.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr),
        CloseHandle);
    REQUIRE((!DeviceIoControl(lock.get(), FSCTL_REQUEST_BATCH_OPLOCK, nullptr, 0, nullptr, 0, nullptr, &waiting) &&
             GetLastError() == ERROR_IO_PENDING));
    closing = std::async(std::launch::async, [&] { disk.core->close(writer); });
    REQUIRE(GetOverlappedResultEx(lock.get(), &waiting, &unused, 5'000, FALSE));

    // In the meantime, the last program that had the file leaves it, and another one opens it.
    disk.core->close(reader);
    const auto next = disk.open("/a.txt");
    lock.reset();
    closing.get();
    REQUIRE(disk.write(next, std::nullopt, " third"));
    CHECK(disk.core->stat(Disk::path("/a.txt"))->size == 12);
    CHECK(disk.read("/a.txt") == "second third");
    disk.core->close(next);
}

TEST_CASE("write: a file that replaces another gives it the case of its name") {
    const Folder channels;
    Machine machine(channels);
    machine.put("old", "/LETTER.txt");
    machine.put("old", "/Same.txt");
    {
        Disk disk(machine, channels, 300ms);  // the new contents are not sent yet when they replace the old ones
        for (const auto* name : {"/letter.txt", "/Same.txt"}) {
            disk.save("/new.tmp", "new");
            REQUIRE_FALSE(disk.core->rename(Disk::path("/new.tmp"), Disk::path(name), true));
        }
        CHECK(disk.core->list({})->front().name == "letter.txt");
        disk.settle();
    }
    CHECK(machine.tree() == "/letter.txt 3\n/Same.txt 3\n");
    machine.rebuild();
    CHECK(machine.tree() == "/letter.txt 3\n/Same.txt 3\n");
    CHECK(machine.get("/letter.txt") == "new");
    const auto records = Index(machine.index_file).published();
    CHECK(std::ranges::count_if(records, [](const auto& record) { return record.find("rename") != record.npos; }) == 1);
}

TEST_CASE("write: cuts are tried again, without sending a block twice") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels);
    std::atomic<int> cuts = 0;
    const std::string when = GENERATE("put", "put:sent");
    disk.data.hook = [&](std::string_view operation) {
        if (operation == when && cuts++ == 0) throw Error("cut");
    };
    disk.save("/a.txt", "content");
    disk.settle();
    CHECK(cuts > 0);
    CHECK(machine.sent() == 1);
    CHECK(disk.read("/a.txt") == "content");
}

TEST_CASE("write: a file whose contents cannot be read does not hold back the others") {
    // What is missing: its copy on this computer, or the rest of a file changed in part, on Telegram.
    const bool local = GENERATE(true, false), repaired = GENERATE(true, false);
    INFO("local: " << local << ", repaired: " << repaired);
    const Folder channels;
    Machine machine(channels);
    const auto big = random_content(block);
    machine.put(big, "/broken.bin");
    machine.put("sent", "/sent.txt");
    Disk disk(machine, channels, 1s);  // enough to take the contents away first
    const auto handle = disk.open("/broken.bin");
    REQUIRE(disk.write(handle, 0, big.substr(0, local ? block : frame)));
    disk.core->close(handle);
    const auto missing = fs::directory_iterator(local ? machine.folder.path / "staging" : channels.path / "data")->path();
    const auto away = machine.folder.path / "away";
    fs::rename(missing, away);

    const auto wait = [&](std::size_t files) {
        for (int i = 0; i < 1000 && disk.core->waiting().files != files; ++i) std::this_thread::sleep_for(10ms);
        return disk.core->waiting().files == files;
    };
    for (const auto* name : {"/1.txt", "/2.txt", "/3.txt"}) disk.save(name, "good");
    CHECK(wait(1));
    for (const auto* name : {"/1.txt", "/2.txt", "/3.txt"}) CHECK(Index(machine.index_file).file(Disk::path(name)));
    CHECK_THAT(disk.core->waiting().problem, ContainsSubstring("/broken.bin"));
    if (repaired) fs::rename(away, missing);
    else CHECK_FALSE(disk.core->remove(Disk::path("/broken.bin")));
    CHECK(wait(0));
    disk.settle();
    for (int i = 0; i < 100 && !disk.core->waiting().problem.empty(); ++i) std::this_thread::sleep_for(10ms);
    CHECK(disk.core->waiting().problem.empty());
    if (repaired) CHECK((machine.get("/broken.bin") == big));
}

TEST_CASE("write: the sizes of the disk and of the staging are enforced") {
    const Folder channels;
    Machine machine(channels);
    machine.capacity = 100;
    Disk disk(machine, channels, 1h, 60);
    auto& core = *disk.core;
    const auto a = disk.create("/a");
    CHECK(disk.write(a, 0, std::string(50, 'a')));
    CHECK(core.write(a, 50, bytes(std::string(11, 'a'))).error() == Errc::no_space);
    CHECK(core.resize(a, 61) == Errc::no_space);
    CHECK(core.stat(Disk::path("/a"))->size == 50);
    CHECK(*core.write(a, 45, bytes(std::string(20, 'b')), false) == 5);
    core.close(a);
    CHECK(disk.limit->used == 50);
    disk.limit->max_bytes = 1000;
    CHECK(*core.stored() == 50);
    const auto b = disk.create("/b");
    CHECK(disk.write(b, 0, std::string(50, 'b')));
    CHECK(*core.stored() == 100);
    CHECK(core.write(b, {}, bytes("c")).error() == Errc::no_space);
    CHECK_FALSE(core.resize(b, 10));
    CHECK(*core.stored() == 60);
    core.close(b);
    CHECK_FALSE(core.remove(Disk::path("/a")));
    CHECK(*core.stored() == 10);
    CHECK(disk.limit->used == 10);
}

TEST_CASE("write: refused when another computer writes, until takeover") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    first.put("1", "/a.txt");
    second.rebuild();
    {
        Disk disk(second, channels);
        CHECK_FALSE(disk.core->writable());
        CHECK(disk.core->create(Disk::path("/b")).error() == Errc::read_only);
        CHECK(disk.core->open(Disk::path("/a.txt"), OpenMode::write).error() == Errc::read_only);
        CHECK(disk.core->remove(Disk::path("/a.txt")) == Errc::read_only);
        CHECK(disk.core->rename(Disk::path("/a.txt"), Disk::path("/b"), true) == Errc::read_only);
        CHECK_THAT(disk.core->waiting().problem, ContainsSubstring("takeover"));
        CHECK(disk.read("/a.txt") == "1");
    }
    second.take_over();
    {
        // `first` has not heard of it, and changes the same file offline.
        Disk offline(first, channels, 0ms, 1ull << 30, false);
        offline.save("/a.txt", "from the first");
        offline.save("/new.txt", "new");
        Disk disk(second, channels);
        disk.save("/a.txt", "from the second");
        disk.settle();
        offline.core->start(offline.meta);
        for (int i = 0; i < 500 && offline.core->writable(); ++i) std::this_thread::sleep_for(10ms);
        CHECK_FALSE(offline.core->writable());
        CHECK(offline.read("/a.txt") == "from the first");
    }
    // Nothing is lost on either side.
    first.rebuild();
    first.take_over();
    Disk disk(first, channels);
    disk.settle();
    CHECK(disk.read("/a.txt") == "from the second");
    CHECK(disk.read("/a (recovered).txt") == "from the first");
    CHECK(disk.read("/new.txt") == "new");
}

TEST_CASE("write: a file left open shows what another computer wrote once it is opened again") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    first.put("1", "/a.txt");
    first.put("2", "/last.txt");
    second.rebuild();
    second.take_over();

    Disk offline(first, channels, 0ms, 1ull << 30, false);
    const auto a = offline.open("/a.txt", OpenMode::read), last = offline.open("/last.txt", OpenMode::read);
    CHECK(offline.read("/a.txt") == "1");
    {
        Disk disk(second, channels);
        disk.save("/a.txt", "changed");
        disk.settle();
        REQUIRE_FALSE(disk.core->remove(Disk::path("/last.txt")));
        disk.save("/new.txt", "in the place of the last one");
        disk.settle();
    }
    offline.core->start(offline.meta);
    for (int i = 0; i < 500 && offline.core->writable(); ++i) std::this_thread::sleep_for(10ms);
    REQUIRE(offline.core->stat(Disk::path("/new.txt")));
    CHECK(offline.read("/a.txt") == "changed");
    CHECK(offline.read("/new.txt") == "in the place of the last one");
    CHECK(offline.read(a) == "1");
    CHECK(offline.read(last) == "2");
    offline.core->close(a);
    offline.core->close(last);
    CHECK(offline.read("/a.txt") == "changed");
}

TEST_CASE("write: a cut during a rebuild leaves the old index in place, and nothing is lost") {
    const Folder channels;
    Machine machine(channels);
    machine.put("sent", "/a.txt");
    {
        Disk disk(machine, channels, 1h, 1ull << 30, false);
        disk.save("/report.txt", "not sent yet");
        REQUIRE_FALSE(disk.core->make_folder(Disk::path("/folder")));  // an operation waits for META
    }
    machine.meta.hook = [](std::string_view step) {
        if (step == "append") throw Error("cut");
    };
    CHECK_THROWS_WITH(machine.rebuild(), "cut");
    machine.meta.hook = [](std::string_view) {};
    SECTION("rebuilt later") { machine.rebuild(); }
    SECTION("not rebuilt") {}
    Disk disk(machine, channels);
    CHECK(disk.read("/a.txt") == "sent");
    CHECK(disk.read("/report.txt") == "not sent yet");
    CHECK(disk.core->stat(Disk::path("/folder")));
}

TEST_CASE("write: a checkpoint is added to META once enough segments were published") {
    const Folder channels;
    Machine machine(channels);
    {
        Index index(machine.index_file);
        for (int i = 0; i < 98; ++i) {
            index.transaction([&] { record(index, "mkdir", Disk::path(std::format("/{}", i)), "", machine.writer); });
            sync(index, machine.meta);
        }
    }
    const auto checkpoints = [&] {
        return std::ranges::count_if(fs::directory_iterator(channels.path / "meta"),
                                     [](const auto& entry) { return entry.path().extension() == ".checkpoint"; });
    };
    const auto wait = [&](auto done) {
        for (int i = 0; i < 500 && !done(); ++i) std::this_thread::sleep_for(10ms);
        return done();
    };
    {
        Disk disk(machine, channels);
        disk.save("/a.txt", "a");
        disk.settle();
        CHECK(checkpoints() == 0);  // 99 segments
        std::atomic<int> failures = 0;
        disk.meta.hook = [&](std::string_view step) {
            if (step == "append" && disk.meta.since_checkpoint().get() == 100 && failures++ == 0) throw Error("cut");
        };
        disk.save("/b.txt", "b");
        CHECK(wait([&] { return failures == 1; }));
        CHECK(disk.core->waiting().problem.empty());  // the failure of a checkpoint stops nothing
        disk.save("/c.txt", "c");
        disk.settle();
        CHECK(checkpoints() == 0);
    }
    Disk disk(machine, channels);  // counts again
    CHECK(wait([&] { return checkpoints() == 1; }));
    CHECK(disk.meta.since_checkpoint().get() == 0);

    Machine second(channels);
    second.rebuild();
    CHECK(second.tree() == machine.tree());
}

TEST_CASE("write: a disk where nothing was ever sent keeps its files at the next mount") {
    const Folder channels;
    Machine machine(channels);
    Disk(machine, channels, 1h).save("/a.txt", "new");
    CHECK(Disk(machine, channels, 1h).read("/a.txt") == "new");
}

TEST_CASE("write: a rebuild keeps what was not sent, even without an index") {
    const Folder channels;
    Machine machine(channels);
    machine.put("sent", "/a.txt");
    {
        Disk disk(machine, channels, 1h);
        disk.save("/a.txt", "changed");
        disk.save("/b.txt", "new");
    }
    CHECK_THROWS_AS(machine.get("/a.txt"), Error);
    CHECK_THROWS_AS(machine.put("other", "/a.txt"), Error);
    SECTION("readable index") {
        machine.rebuild();
        Disk disk(machine, channels);
        CHECK(disk.read("/a.txt") == "changed");
        disk.settle();
        CHECK(disk.read("/b.txt") == "new");
    }
    SECTION("lost index") {
        for (const auto* suffix : {"", "-wal", "-shm"}) fs::remove(fs::path(machine.index_file) += suffix);
        SECTION("rebuilt") { machine.rebuild(); }
        SECTION("rebuilt after a command has created it again") {
            CHECK(machine.tree().empty());
            machine.rebuild();
        }
        SECTION("not rebuilt") {}
        Disk disk(machine, channels);
        for (int i = 0; i < 1000 && !disk.core->stat(Disk::path("/a.txt")); ++i) std::this_thread::sleep_for(10ms);
        CHECK(disk.read("/a.txt") == "sent");
        std::vector<std::string> kept;
        for (const auto& folder : fs::directory_iterator(machine.folder.path))
            if (utf8(folder.path().filename()).starts_with("staging-lost-"))
                for (const auto& file : fs::directory_iterator(folder)) kept.push_back(read_file(file));
        std::ranges::sort(kept);
        CHECK(kept == std::vector<std::string>{"changed", "new"});
    }
}

TEST_CASE("gc erases what is old enough and nothing else, verify sees what is missing") {
    const Folder channels;
    Machine machine(channels);
    const auto common = random_content(block);
    machine.put(common + "1", "/a.bin");
    machine.put(common + "2", "/a.bin");  // shares its first block
    machine.put("deleted", "/b.txt");
    machine.put("kept", "/c.txt");
    write_file(machine.folder.path / "orphan", "x");
    machine.data.put(random_id(), machine.folder.path / "orphan").get();
    {
        Disk disk(machine, channels);
        CHECK_FALSE(disk.core->remove(Disk::path("/b.txt")));
        disk.settle();
    }
    const auto collect = [&](std::uint32_t days, bool dry_run) {
        Index index(machine.index_file);
        return collect_garbage(index, machine.data, machine.meta, machine.writer, days, dry_run);
    };
    CHECK(machine.sent() == 6);
    CHECK(collect(7, false).expired == 0);
    CHECK(machine.sent() == 6);
    std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
    CHECK(collect(0, true).expired == 2);
    CHECK(collect(0, true).orphans == 1);
    CHECK(machine.sent() == 6);
    CHECK(collect(0, false).expired == 2);
    CHECK(machine.sent() == 3);
    CHECK(collect(0, false).expired == 0);
    CHECK(verify(*std::make_unique<Index>(machine.index_file), machine.data, true) == 0);
    machine.rebuild();
    CHECK((machine.get("/a.bin") == common + "2"));
    CHECK(machine.get("/c.txt") == "kept");

    Index rebuilt(machine.index_file);
    const auto last = machine.data.list().get().back();
    flip_byte(channels.path / "data" / std::format("{:012}-{}.bin", last.id, hex(last.uid)), 0);
    CHECK(verify(rebuilt, machine.data, false) == 0);
    CHECK(verify(rebuilt, machine.data, true) == 1);
    machine.data.remove(std::vector{last.id}).get();
    CHECK(verify(rebuilt, machine.data, false) == 1);
}

TEST_CASE("a version erased before it was published does not replace the older one") {
    const Folder channels;
    Machine first(channels), second(channels);
    first.put("version 1", "/a.txt");
    first.meta.hook = [](std::string_view step) {
        if (step == "append") throw Error("cut");
    };
    CHECK_THROWS(first.put("version 2", "/a.txt"));  // "tgdisk put" keeps no copy
    first.meta.hook = [](std::string_view) {};
    second.rebuild();
    second.take_over();
    std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
    {
        Index index(second.index_file);
        CHECK(collect_garbage(index, second.data, second.meta, second.writer, 0, false).orphans == 1);
    }
    first.rebuild();
    CHECK(first.get("/a.txt") == "version 1");
}

TEST_CASE("gc leaves a disk where nothing was published yet: another computer may be sending its first file") {
    const Folder channels;
    Machine machine(channels);
    write_file(machine.folder.path / "first", "x");
    machine.data.put(random_id(), machine.folder.path / "first").get();
    std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
    Index index(machine.index_file);
    CHECK(collect_garbage(index, machine.data, machine.meta, machine.writer, 0, false).orphans == 0);
    CHECK(machine.sent() == 1);
}

TEST_CASE("deleted files come back without being sent again, until gc") {
    const Folder channels;
    Machine machine(channels);
    const auto big = random_content(block + 5);
    machine.put(big, "/Films/big.bin");
    machine.put("first", "/Films/a.txt");
    machine.put("second", "/Films/a.txt");
    machine.put("target", "/target.txt");
    machine.put("moved", "/moved.txt");
    machine.put("", "/empty.txt");
    machine.put("alive", "/alive.txt");
    const auto mtime = Index(machine.index_file).stat(TgPath::parse("/Films/big.bin"))->mtime_ns;
    {
        Disk disk(machine, channels);
        for (const auto* name : {"/Films/big.bin", "/Films/a.txt", "/Films", "/empty.txt"})
            REQUIRE_FALSE(disk.core->remove(Disk::path(name)));
        REQUIRE_FALSE(disk.core->rename(Disk::path("/moved.txt"), Disk::path("/target.txt"), true));
        disk.settle();
    }
    const auto sent = machine.sent();
    const auto deleted = [&] {
        std::set<std::string> paths;
        for (const auto& file : Index(machine.index_file).deleted()) paths.insert(file.path.str());
        return paths;
    };
    const auto restore = [&](std::vector<std::string> names) {
        std::vector<TgPath> paths;
        for (const auto& name : names) paths.push_back(TgPath::parse(name));
        Index index(machine.index_file);
        return tgdisk::restore(index, machine.meta, paths, machine.writer, machine.capacity);
    };
    const std::set<std::string> all{"/Films/a.txt", "/Films/big.bin", "/target.txt"};
    CHECK(deleted() == all);
    machine.rebuild();  // on another computer too
    CHECK(deleted() == all);

    SECTION("a folder, and its files only once") {
        CHECK(restore({"/films", "/FILMS/big.bin"}) == 2);
        CHECK(deleted() == std::set<std::string>{"/target.txt"});
        CHECK(Index(machine.index_file).stat(TgPath::parse("/Films/big.bin"))->mtime_ns == mtime);
        CHECK(machine.sent() == sent);
        std::this_thread::sleep_for(1100ms);  // the dates of the messages are in seconds
        {
            Index index(machine.index_file);
            CHECK(collect_garbage(index, machine.data, machine.meta, machine.writer, 0, false).expired == 2);
            CHECK(verify(index, machine.data, true) == 0);
        }
        CHECK(deleted().empty());
        machine.rebuild();
        CHECK((machine.get("/Films/big.bin") == big));
        CHECK(machine.get("/Films/a.txt") == "second");
        CHECK_THROWS_WITH(restore({"/target.txt"}), ContainsSubstring("no deleted file"));
        machine.put("third", "/Films/a.txt");  // restored files are ordinary files
        CHECK(machine.get("/Films/a.txt") == "third");
    }
    SECTION("nothing is overwritten") {
        CHECK(restore({"/"}) == 2);  // the path of the third one is taken
        CHECK(restore({"/target.txt"}) == 1);
        CHECK(machine.get("/target.txt") == "moved");
        CHECK(machine.get("/target (recovered).txt") == "target");
        CHECK(machine.get("/alive.txt") == "alive");
    }
    SECTION("a file took the place of the folder") {
        machine.put("file", "/Films");
        CHECK(restore({"/Films/a.txt"}) == 1);
        CHECK(machine.get("/a (recovered).txt") == "second");
        CHECK(machine.get("/Films") == "file");
    }
    SECTION("all or nothing") {
        CHECK_THROWS_WITH(restore({"/Films/a.txt", "/missing"}), ContainsSubstring("/missing: no deleted file"));
        machine.capacity = block;
        CHECK_THROWS_WITH(restore({"/Films"}), ContainsSubstring("not enough room"));
        machine.capacity = 1ull << 40;
        machine.writer = random_id();
        CHECK_THROWS_WITH(restore({"/Films"}), ContainsSubstring("takeover"));
        CHECK(deleted() == all);
    }
}

namespace {

// Steps of the process that gets killed. What it has finished is written to a file, as a user would remember it.
void crash_child(const fs::path& channels_folder, const fs::path& folder, const Id& writer, int last_step, int delay_us) {
    std::atomic<int> steps = 0;
    const auto step = [&] {
        if (++steps == last_step) TerminateProcess(GetCurrentProcess(), 9);
    };
    std::thread killer;
    if (delay_us > 0) {
        killer = std::thread([&] {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
            TerminateProcess(GetCurrentProcess(), 9);
        });
        killer.detach();
    }
    LocalFile done(folder / "done", true);
    std::uint64_t position = 0;
    const auto finished = [&](std::string_view what) {
        done.write(position, std::as_bytes(std::span(what)));
        position += what.size();
        step();
    };
    const auto path = [](std::string_view text) { return TgPath::parse(text); };
    const auto write = [&](FileSystemCore& core, Handle handle, std::uint64_t offset, const std::string& text) {
        core.write(handle, offset, std::as_bytes(std::span(text)));
        step();
    };

    Index index(folder / "index.db");
    LocalStore data(channels_folder / "data");
    LocalMetaLog meta(channels_folder / "meta");
    data.hook = meta.hook = [&](std::string_view) { step(); };
    const auto limit = std::make_shared<StagingLimit>();
    limit->min_disk_free = 0;
    FileSystemCore core(index, data, {folder / "frames", 1ull << 30, 0}, 32,
                        WriteOptions{folder, writer, 1ull << 40, 1, 0ms, 0ms, limit});
    core.start(meta);

    // These three stay open until the end. Explorer announces the size of a copy before its contents.
    write(core, *core.create(path("/~$doc.txt"), true), 0, "deleted by Windows once closed");
    const auto recording = *core.create(path("/recording.bin"));
    write(core, recording, 0, std::string(frame, 'R'));
    write(core, recording, frame, std::string(10, 'R'));
    finished("R");
    const auto copy = *core.create(path("/copy.bin"));
    core.resize(copy, 3 * frame);
    step();
    write(core, copy, 0, std::string(frame, 'C'));
    finished("C");
    const auto fresh = *core.create(path("/new.bin"));
    write(core, fresh, 0, std::string(frame, 'N'));
    write(core, fresh, frame, std::string(10, 'N'));
    core.close(fresh);
    finished("N");
    const auto old = *core.open(path("/old.bin"), OpenMode::write);
    write(core, old, 3, "XX");
    write(core, old, frame, "YY");
    core.close(old);
    finished("O");
    const auto temporary = *core.create(path("/doc.tmp"));
    write(core, temporary, 0, "document 2");
    core.close(temporary);
    step();
    core.rename(path("/doc.tmp"), path("/doc.txt"), true);
    finished("D");
    core.remove(path("/gone.txt"));
    finished("G");
    core.make_folder(path("/folder"));
    core.rename(path("/moved.txt"), path("/folder/moved.txt"), false);
    finished("M");
    for (int i = 0; i < 500; ++i, std::this_thread::sleep_for(10ms)) {
        const auto waiting = core.waiting();
        if (waiting.files == 3 && waiting.operations == 0) break;
    }
    finished("S");
    TerminateProcess(GetCurrentProcess(), 0);
}

int run_child(const Folder& channels, const Machine& machine, int last_step, int delay_us) {
    SetEnvironmentVariableW(L"TGDISK_CRASH", std::format(L"{}|{}|{}|{}|{}", channels.path.wstring(), machine.folder.path.wstring(),
                                                         fs::path(hex(machine.writer)).wstring(), last_step, delay_us).c_str());
    std::wstring command = L"\"" + (program_folder() / "tgdisk_tests.exe").wstring() + L"\" [.crash-child]";
    STARTUPINFOW startup{.cb = sizeof(startup)};
    startup.dwFlags = STARTF_USESTDHANDLES;
    PROCESS_INFORMATION process{};
    REQUIRE(CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, 0, nullptr, nullptr, &startup, &process));
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return static_cast<int>(code);
}

// Kills the child, then checks that the next session finds all that was finished, and sends it. True if it was killed.
bool crash(int last_step, int delay_us) {
    INFO("step " << last_step << ", after " << delay_us << " us");
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 1;
    const std::string old(2 * frame + 100, 'o');  // its last block is never changed
    machine.put(old, "/old.bin");
    machine.put("document 1", "/doc.txt");
    machine.put("gone", "/gone.txt");
    machine.put("moved", "/moved.txt");
    const auto code = run_child(channels, machine, last_step, delay_us);
    REQUIRE((code == 0 || code == 9));
    const auto log = machine.folder.path / "done";
    const auto done = fs::exists(log) ? read_file(log) : std::string();
    INFO("finished: " << done);

    std::string tree;
    {
        Disk disk(machine, channels);
        auto& core = *disk.core;
        disk.settle();
        const auto exists = [&](std::string_view name) { return static_cast<bool>(core.stat(Disk::path(name))); };
        const auto has = [&](char what) { return done.find(what) != std::string::npos; };
        auto changed = old;
        changed.replace(3, 2, "XX").replace(frame, 2, "YY");

        // A file still open keeps all that was written to it, and does not look finished if it is not.
        const auto written = [&](char what, std::string_view name, std::size_t size) {
            if (!has(what) && !exists(name)) return;
            const auto kept = disk.read(name);
            CHECK((kept == std::string(kept.size(), what) && (kept.size() == size || !has(what))));
        };
        written('R', "/recording.bin", frame + 10);
        written('C', "/copy (recovered).bin", frame);
        written('N', "/new.bin", frame + 10);
        CHECK_FALSE(exists("/copy.bin"));
        CHECK_FALSE(exists("/~$doc.txt"));
        const auto now = disk.read("/old.bin");
        CHECK((now == changed || (!has('O') && now == old)));
        if (exists("/old (recovered).bin")) {
            const auto kept = disk.read("/old (recovered).bin");
            CHECK((now == old && (kept == changed || kept == std::string(old).replace(3, 2, "XX"))));
        }
        const auto document = disk.read("/doc.txt");
        CHECK((document == "document 2" || (!has('D') && document == "document 1")));
        CHECK((!exists("/gone.txt") || !has('G')));
        CHECK(exists("/moved.txt") != exists("/folder/moved.txt"));
        if (has('M')) CHECK(exists("/folder/moved.txt"));
        CHECK(disk.staged_files(machine) == 0);
        CHECK(disk.limit->used == 0);
    }
    CHECK(Index(machine.index_file).pending().empty());
    tree = machine.tree();
    machine.rebuild();
    CHECK(machine.tree() == tree);
    Index index(machine.index_file);
    CHECK(verify(index, machine.data, true) == 0);
    return code == 9;
}

}  // namespace

TEST_CASE("the process that gets killed", "[.crash-child]") {
    std::wstring text(4096, L'\0');
    text.resize(GetEnvironmentVariableW(L"TGDISK_CRASH", text.data(), static_cast<DWORD>(text.size())));
    REQUIRE_FALSE(text.empty());
    std::vector<fs::path> fields;
    for (std::size_t begin = 0; begin <= text.size();) {
        const auto end = std::min(text.find(L'|', begin), text.size());
        fields.emplace_back(text.substr(begin, end - begin));
        begin = end + 1;
    }
    REQUIRE(fields.size() == 5);
    crash_child(fields[0], fields[1], parse_id(utf8(fields[2])).value(), std::stoi(utf8(fields[3])), std::stoi(utf8(fields[4])));
}

TEST_CASE("sudden stop: the process killed at each step of a write loses no closed file", "[crash-steps]") {
    int step = 1;
    while (crash(step, 0)) ++step;
    CHECK(step > 30);  // otherwise the steps are no longer followed
}

TEST_CASE("sudden stop: the process killed at any moment loses no closed file", "[crash-any]") {
    std::mt19937 random(7);
    int killed = 0;
    for (int i = 0; i < 40; ++i) killed += crash(0, 1 + static_cast<int>(random() % 300'000));
    CHECK(killed > 5);
}
