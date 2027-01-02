// The core of the disk and its cache, without driver or network.
#include "core/file_system.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <fstream>
#include <future>

#include "core/frames.hpp"
#include "machine.hpp"

using namespace std::chrono_literals;

namespace {

// Records the requested reads, and can lose the network.
struct Network : LocalStore {
    struct Read {
        std::uint64_t offset;
        std::uint32_t size;
        Priority priority;
    };

    using LocalStore::LocalStore;

    Task<Bytes> read(MessageId id, std::uint64_t offset, std::uint32_t size, Priority priority) override {
        {
            std::unique_lock lock(mutex);
            reads.push_back({offset, size, priority});
            changed.notify_all();
            changed.wait(lock, [&] { return closed || !offline; });
            if (closed) throw Error("connection closed");
        }
        return LocalStore::read(id, offset, size, priority);
    }

    void close() override { set(closed, true); }

    void set(bool& state, bool value) {
        const std::lock_guard lock(mutex);
        state = value;
        changed.notify_all();
    }

    Read last() {
        const std::lock_guard lock(mutex);
        return reads.back();
    }

    std::size_t count(Priority priority) {
        const std::lock_guard lock(mutex);
        return static_cast<std::size_t>(std::ranges::count(reads, priority, &Read::priority));
    }

    std::mutex mutex;
    std::condition_variable changed;
    std::vector<Read> reads;
    bool offline = false;
    bool closed = false;
};

// A session of the disk: same index and same cache from one opening to the next.
struct Disk {
    Disk(Machine& machine, const Folder& channels, std::uint64_t max_bytes = 1ull << 30,
         std::chrono::milliseconds timeout = 30s)
        : index(machine.index_file),
          network(channels.path / "data"),
          core(index, network, {machine.folder.path / "frames", max_bytes, 0, timeout}) {}

    Handle open(std::string_view path) {
        const auto handle = core.open(TgPath::parse(path), OpenMode::read);
        REQUIRE(handle);
        return *handle;
    }

    std::string read(Handle handle, std::uint64_t offset, std::size_t size) {
        std::string out(size, '\0');
        const auto count = core.read(handle, offset, std::as_writable_bytes(std::span(out)));
        if (!count) return "error";
        out.resize(*count);
        return out;
    }

    Index index;
    Network network;
    FileSystemCore core;
};

std::size_t cached(const Machine& machine) {
    std::size_t count = 0;
    for (const auto& entry : fs::directory_iterator(machine.folder.path / "frames")) count += entry.path().extension() == ".bin";
    return count;
}

template <class Condition>
bool eventually(Condition condition) {
    for (int i = 0; i < 1000; ++i, std::this_thread::sleep_for(10ms))
        if (condition()) return true;
    return false;
}

}  // namespace

TEST_CASE("disk: random ranges are identical to the source file") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 3;
    const auto content = random_content(20 * frame + 12'345);
    machine.put(content, "/a.bin");
    machine.rebuild();  // the index no longer knows the hashes
    // A cache that is large enough, then one that keeps overflowing.
    Disk disk(machine, channels, GENERATE(64, 4) * frame);
    disk.network.hook = [](std::string_view) { std::this_thread::sleep_for(1ms); };
    const auto shared = disk.open("/a.bin");
    std::atomic<int> wrong = 0;
    std::vector<std::thread> threads;
    for (unsigned seed = 0; seed < 6; ++seed)
        threads.emplace_back([&, seed] {
            std::mt19937_64 random(seed);
            // Half of the threads share an open file, the others open their own.
            const auto handle = seed % 2 ? shared : *disk.core.open(TgPath::parse("/a.bin"), OpenMode::read);
            std::size_t offset = 0;
            for (int i = 0; i < 60; ++i) {
                const auto size = random() % (random() % 4 ? 100'000 : 3 * frame);
                if (random() % 3 == 0) offset = random() % (content.size() + 1000);
                const auto expected = offset < content.size() ? content.substr(offset, size) : std::string();
                wrong += disk.read(handle, offset, size) != expected;
                offset += size;
            }
        });
    for (auto& thread : threads) thread.join();
    CHECK(wrong == 0);
}

TEST_CASE("disk: tree, dates and errors") {
    const Folder channels;
    Machine machine(channels);
    machine.put("welcome", "/Café/a.txt");
    machine.put("", "/empty.txt");
    Disk disk(machine, channels);
    const auto stat = [&](std::string_view path) { return disk.core.stat(TgPath::parse(path)); };
    const auto open = [&](std::string_view path, OpenMode mode) { return disk.core.open(TgPath::parse(path), mode); };

    REQUIRE(stat("/café/A.TXT"));
    CHECK(stat("/café/A.TXT")->name == "a.txt");
    CHECK(stat("/café/A.TXT")->size == 7);
    CHECK(stat("/empty.txt")->mtime_ns == mtime_ns(machine.folder.path / "source"));
    CHECK(stat("/")->directory);
    CHECK(stat("/missing").error() == Errc::not_found);
    CHECK(disk.core.list({})->size() == 2);
    CHECK(disk.core.list(TgPath::parse("/missing")).error() == Errc::not_found);
    CHECK(disk.core.list(TgPath::parse("/empty.txt")).error() == Errc::not_directory);
    CHECK(open("/missing", OpenMode::read).error() == Errc::not_found);
    CHECK(open("/Café", OpenMode::read).error() == Errc::is_directory);
    CHECK(open("/empty.txt", OpenMode::write).error() == Errc::read_only);

    CHECK(disk.read(disk.open("/empty.txt"), 0, 10).empty());
    const auto handle = disk.open("/Café/a.txt");
    CHECK(disk.read(handle, 3, 100) == "come");
    CHECK(disk.read(handle, 7, 100).empty());
    disk.core.close(handle);
    std::byte byte;
    CHECK(disk.core.read(handle, 0, {&byte, 1}).error() == Errc::bad_handle);
}

TEST_CASE("disk: a frame wanted by several readers is downloaded only once") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(frame);
    machine.put(content, "/a.bin");
    Disk disk(machine, channels);
    disk.network.offline = true;
    std::vector<std::future<std::string>> readers;
    for (int i = 0; i < 8; ++i)
        readers.push_back(std::async(std::launch::async, [&] { return disk.read(disk.open("/a.bin"), 0, frame); }));
    REQUIRE(eventually([&] { return disk.network.count(Priority::interactive) == 1; }));
    std::this_thread::sleep_for(50ms);
    disk.network.set(disk.network.offline, false);
    for (auto& reader : readers) CHECK((reader.get() == content));
    CHECK(disk.network.reads.size() == 1);
}

TEST_CASE("disk: a file of a few MiB comes in one request, with its hashes if they are unknown") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto frames = GENERATE(as<std::size_t>(), 1, 5, 8);
    const auto content = random_content(frames * frame - 1000);
    machine.put(content, "/a.bin");
    if (GENERATE(false, true)) machine.rebuild();
    {
        Disk disk(machine, channels);
        const auto handle = disk.open("/a.bin");
        for (std::size_t i = 0; i < frames; ++i) CHECK((disk.read(handle, i * frame, frame) == content.substr(i * frame, frame)));
        CHECK(disk.network.reads.size() == 1);
        CHECK(cached(machine) == frames);
    }
    Disk disk(machine, channels);  // the hashes are known from now on
    CHECK((disk.read(disk.open("/a.bin"), 0, content.size()) == content));
    CHECK(disk.network.reads.empty());
}

TEST_CASE("disk: a frame damaged in a file of a few MiB does not prevent reading its neighbours") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(5 * frame);
    machine.put(content, "/a.bin");
    if (GENERATE(false, true)) machine.rebuild();
    flip_byte(*fs::directory_iterator(channels.path / "data"), 3 * frame + 7);
    Disk disk(machine, channels);
    const auto handle = disk.open("/a.bin");
    for (std::size_t i = 0; i < 5; ++i) {
        INFO("frame " << i);
        CHECK((disk.read(handle, i * frame, frame) == (i == 3 ? "error" : content.substr(i * frame, frame))));
    }
}

TEST_CASE("disk: a slow network gets smaller requests") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(8 * frame);
    for (const auto* name : {"/a.bin", "/b.bin"}) machine.put(content, name);
    Disk disk(machine, channels, 1ull << 30, 3s);
    disk.network.hook = [](std::string_view) { std::this_thread::sleep_for(1100ms); };
    CHECK((disk.read(disk.open("/a.bin"), 0, 8 * frame) == content));
    CHECK(disk.network.last().size == 8 * frame);
    CHECK((disk.read(disk.open("/b.bin"), 0, frame) == content.substr(0, frame)));
    CHECK(disk.network.last().size == 4 * frame);
}

TEST_CASE("disk: prefetching follows a sequential read and stops at a seek") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 200;
    machine.put(random_content(150 * frame), "/a.bin");
    Disk disk(machine, channels);
    const auto handle = disk.open("/a.bin");
    const auto read = [&](std::size_t index) { disk.read(handle, index * frame, 10); };

    read(0);
    read(1);
    CHECK(cached(machine) == 2);
    read(2);  // 4 frames ahead
    REQUIRE(eventually([&] { return cached(machine) == 7; }));
    read(3);  // then 8, 16 and 32
    REQUIRE(eventually([&] { return cached(machine) == 12; }));
    read(4);
    read(5);
    REQUIRE(eventually([&] { return cached(machine) == 38; }));
    read(6);  // never more than 32
    REQUIRE(eventually([&] { return cached(machine) == 39; }));
    std::this_thread::sleep_for(50ms);
    CHECK(cached(machine) == 39);
    CHECK(disk.network.count(Priority::interactive) == 3);
    CHECK(disk.network.count(Priority::prefetch) <= 8);  // 36 frames, requested in groups
    CHECK(std::ranges::max(disk.network.reads, {}, &Network::Read::size).size == largest_group * frame);

    // A seek forgets what has not left yet, and goes ahead of the rest.
    for (std::size_t i = 60; i < 65; ++i) read(i);
    REQUIRE(eventually([&] { return cached(machine) == 39 + 5 + 16; }));
    const auto before = disk.network.count(Priority::prefetch);
    disk.network.set(disk.network.offline, true);
    read(65);  // 32 frames requested, 16 of them new: two groups leave
    read(66);  // and one more waits
    REQUIRE(eventually([&] { return disk.network.count(Priority::prefetch) == before + 2; }));
    auto jump = std::async(std::launch::async, [&] { read(140); });
    REQUIRE(eventually([&] { return disk.network.last().offset == 140 * frame; }));
    CHECK(disk.network.last().priority == Priority::interactive);
    disk.network.set(disk.network.offline, false);
    jump.get();
    REQUIRE(eventually([&] { return cached(machine) == 39 + 5 + 32 + 1; }));
    std::this_thread::sleep_for(50ms);
    CHECK(cached(machine) == 39 + 5 + 32 + 1);
}

TEST_CASE("disk: reading the files of a folder in order brings the next ones") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    std::vector<std::string> contents;
    const auto path = [](std::string_view folder, int i) { return std::format("/{}/{:02}.bin", folder, i); };
    for (int i = 0; i < 14; ++i) machine.put(contents.emplace_back(random_content(i % 3 == 0 ? frame + 10 : 100)), path("a", i));
    for (int i = 0; i < 5; ++i) machine.put("content", path("b", i));
    machine.put("content", "/a/05 folder/file.bin");
    machine.rebuild();  // the index no longer knows the hashes
    Disk disk(machine, channels);
    const auto read = [&](const std::string& file) {
        const auto handle = disk.open(file);
        const auto read = disk.read(handle, 0, 2 * frame);
        disk.core.close(handle);
        return read;
    };
    const auto downloaded = [&] {
        const std::lock_guard lock(disk.network.mutex);
        return disk.network.reads.size();
    };
    const auto settled = [&](std::size_t count) {
        const bool reached = eventually([&] { return downloaded() == count; });
        std::this_thread::sleep_for(50ms);
        return reached && downloaded() == count;
    };

    SECTION("a whole folder, each file downloaded once") {
        for (int i = 0; i < 2; ++i) CHECK((read(path("a", i)) == contents[i]));
        CHECK(settled(2));
        CHECK((read(path("a", 2)) == contents[2]));
        CHECK(settled(3 + 8));
        for (int i = 3; i < 14; ++i) CHECK((read(path("a", i)) == contents[i]));
        CHECK(settled(14));
    }
    SECTION("two folders at the same time, and a file opened twice") {
        for (int i = 0; i < 3; ++i)
            for (const auto* folder : {"a", "b", "b"}) read(path(folder, i));
        CHECK(settled(3 + 8 + 5));
    }
    SECTION("not in order") {
        for (const int i : {0, 2, 4, 6, 5, 4, 3}) read(path("a", i));
        CHECK(settled(6));
    }
    SECTION("a file opened before it arrives, and read after") {
        const auto handle = disk.open(path("a", 3));
        for (int i = 0; i < 3; ++i) read(path("a", i));
        REQUIRE(settled(3 + 8));
        CHECK((disk.read(handle, 0, 2 * frame) == contents[3]));
        CHECK(settled(3 + 9));  // and the next file of the folder
        CHECK(disk.network.count(Priority::interactive) == 3);
    }
    SECTION("a file opened while it arrives") {
        for (int i = 0; i < 2; ++i) read(path("a", i));
        disk.network.set(disk.network.offline, true);
        auto third = std::async(std::launch::async, [&] { return read(path("a", 2)); });
        REQUIRE(eventually([&] { return disk.network.count(Priority::prefetch) == 4; }));
        const auto handle = disk.open(path("a", 3));
        auto next = std::async(std::launch::async, [&] { return disk.read(handle, 0, 2 * frame); });
        std::this_thread::sleep_for(50ms);
        disk.network.set(disk.network.offline, false);
        CHECK((third.get() == contents[2]));
        CHECK((next.get() == contents[3]));
        CHECK(settled(3 + 9));
    }
}

TEST_CASE("disk: a large file is not read ahead with its folder, the small ones after it are") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 100;
    for (const auto* name : {"/a.bin", "/b.bin", "/c.bin", "/e.bin"}) machine.put("content", name);
    machine.put(random_content(9 * frame), "/d.bin");
    Disk disk(machine, channels);
    for (const auto* name : {"/a.bin", "/b.bin", "/c.bin"}) disk.read(disk.open(name), 0, 100);
    REQUIRE(eventually([&] { return cached(machine) == 4; }));
    std::this_thread::sleep_for(50ms);
    CHECK(cached(machine) == 4);
}

TEST_CASE("disk: offline, the cache stays readable and the rest fails after the timeout") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(10 * frame);
    machine.put(content, "/a.bin");
    {
        Disk disk(machine, channels);
        CHECK((disk.read(disk.open("/a.bin"), 0, frame) == content.substr(0, frame)));
    }
    Disk disk(machine, channels, 1ull << 30, 200ms);
    disk.network.offline = true;
    const auto handle = disk.open("/a.bin");
    CHECK((disk.read(handle, 0, frame) == content.substr(0, frame)));
    CHECK(disk.network.reads.empty());
    CHECK(disk.read(handle, frame, 10) == "error");
    CHECK(disk.core.list({})->size() == 1);
    SECTION("the frame arrives with the network") {
        disk.network.set(disk.network.offline, false);
        REQUIRE(eventually([&] { return cached(machine) == 2; }));
        CHECK((disk.read(handle, frame, frame) == content.substr(frame, frame)));
    }
    SECTION("stopping does not wait for the network") {}
}

TEST_CASE("disk: a frame damaged on DATA does not prevent reading its neighbours") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(12 * frame);
    machine.put(content, "/a.bin");
    flip_byte(*fs::directory_iterator(channels.path / "data"), 5 * frame + 7);
    Disk disk(machine, channels);
    const auto handle = disk.open("/a.bin");
    for (std::size_t i = 0; i < 12; ++i) {
        INFO("frame " << i);
        const auto read = disk.read(handle, i * frame, frame);
        CHECK((read == (i == 5 ? "error" : content.substr(i * frame, frame))));
    }
}

TEST_CASE("disk: a damaged cache is repaired") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(frame + 10);
    machine.put(content, "/a.bin");
    const auto folder = machine.folder.path / "frames";
    const auto check = [&](std::size_t downloads) {
        Disk disk(machine, channels);
        CHECK((disk.read(disk.open("/a.bin"), 0, content.size()) == content));
        CHECK(disk.network.reads.size() == downloads);
        CHECK(cached(machine) == 2);
    };
    check(1);
    check(0);
    fs::path first;
    for (const auto& entry : fs::directory_iterator(folder))
        if (utf8(entry.path().filename()).ends_with("-0.bin")) first = entry.path();
    SECTION("modified byte") {
        flip_byte(first, 100);
        check(1);
    }
    SECTION("truncated file") {
        write_file(first, "short");
        check(1);
    }
    SECTION("vanished file") {
        fs::remove(first);
        check(1);
    }
    SECTION("file without a row") {
        write_file(folder / "unknown-3.bin", "x");
        check(0);
    }
    SECTION("unreadable database") {
        for (const auto* name : {"cache.db-wal", "cache.db-shm"}) fs::remove(folder / name);
        write_file(folder / "cache.db", std::string(5000, 'x'));
        check(1);
    }
    SECTION("rebuilt index") {
        machine.rebuild();
        check(2);  // the block footer and the first frame, then the cache takes over
    }
    check(0);
}

TEST_CASE("disk: files stay readable when the index and the cache cannot be written") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(2 * frame);
    machine.put(content, "/a.bin");
    machine.rebuild();  // the index no longer knows the hashes
    Disk disk(machine, channels);
    const auto forbid = [](const fs::path& database, const char* change) {
        execute(open_database(database).get(),
                std::format("CREATE TRIGGER full BEFORE {} BEGIN SELECT RAISE(ABORT, 'the drive is full'); END", change).c_str());
    };
    forbid(machine.index_file, "UPDATE ON blocks");
    const auto handle = disk.open("/a.bin");
    REQUIRE((disk.read(handle, 0, content.size()) == content));

    const auto folder = machine.folder.path / "frames";
    SECTION("frames of the cache") {
        forbid(folder / "cache.db", "UPDATE ON frames");
        disk.network.set(disk.network.offline, true);
        CHECK((disk.read(handle, 0, content.size()) == content));
    }
    SECTION("damaged frame, to be downloaded again") {
        forbid(folder / "cache.db", "DELETE ON frames");
        for (const auto& entry : fs::directory_iterator(folder))
            if (utf8(entry.path().filename()).ends_with("-0.bin")) flip_byte(entry.path(), 100);
        CHECK((disk.read(handle, 0, content.size()) == content));
    }
}

TEST_CASE("disk: a full cache loses the least recent frames, and small files last") {
    const Folder channels;
    Machine machine(channels);
    machine.put("note", "/note.txt");
    machine.put(random_content(20 * frame), "/a.bin");
    Disk disk(machine, channels, 3 * frame + 100);
    const auto handle = disk.open("/a.bin");
    const auto read = [&](std::size_t index) {
        const auto before = disk.network.reads.size();
        disk.read(handle, index * frame, 10);
        return disk.network.reads.size() != before;
    };
    disk.read(disk.open("/note.txt"), 0, 10);
    // Seeks, so as not to trigger prefetching.
    CHECK(read(1));
    CHECK(read(5));
    CHECK(read(9));
    CHECK_FALSE(read(1));
    CHECK(read(13));  // evicts number 5
    CHECK_FALSE(read(1));
    CHECK_FALSE(read(9));
    CHECK(read(5));
    CHECK(cached(machine) == 4);
    const auto before = disk.network.reads.size();
    CHECK(disk.read(disk.open("/note.txt"), 0, 10) == "note");
    CHECK(disk.network.reads.size() == before);
}

TEST_CASE("disk: with no room on the drive, everything stays readable and nothing is downloaded twice") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(10 * frame);
    machine.put(content, "/a.bin");
    Disk disk(machine, channels, 0);
    const auto handle = disk.open("/a.bin");
    for (std::size_t offset = 0; offset < content.size(); offset += 100'000)
        REQUIRE((disk.read(handle, offset, 100'000) == content.substr(offset, 100'000)));
    CHECK(cached(machine) == 0);
    CHECK(disk.network.count(Priority::prefetch) == 0);
    CHECK(disk.network.count(Priority::interactive) == 10);
}

TEST_CASE("disk: one that cannot open leaves the connection to the others") {
    const Folder channels;
    Machine machine(channels);
    machine.put("content", "/a.txt");
    Index index(machine.index_file);
    Network network(channels.path / "data");
    fs::create_directories(machine.folder.path / "upload");
    const std::ofstream held(machine.folder.path / "upload" / "leftover");  // Windows refuses to delete an open file
    const auto open = [&] {
        FileSystemCore(index, network, {machine.folder.path / "frames", 1ull << 30, 0}, 32,
                       WriteOptions{.folder = machine.folder.path, .writer = machine.writer});
    };
    CHECK_THROWS_AS(open(), fs::filesystem_error);
    CHECK_FALSE(network.closed);
}
