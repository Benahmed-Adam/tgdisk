// Le cœur du disque et son cache, sans pilote ni réseau.
#include "core/file_system.hpp"

#include <atomic>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <future>

#include "core/frames.hpp"
#include "machine.hpp"

using namespace std::chrono_literals;

namespace {

// Retient les lectures demandées, et peut perdre le réseau.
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
            if (closed) throw Error("connexion fermée");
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

// Une session du disque : même index et même cache d'une ouverture à l'autre.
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
        if (!count) return "erreur";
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

TEST_CASE("disque : des plages au hasard sont identiques au fichier source") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 3;
    const auto content = random_content(20 * frame + 12'345);
    machine.put(content, "/a.bin");
    machine.rebuild();  // l'index ne connaît plus les hash
    // Un cache assez grand, puis un cache qui déborde sans cesse.
    Disk disk(machine, channels, GENERATE(64, 4) * frame);
    disk.network.hook = [](std::string_view) { std::this_thread::sleep_for(1ms); };
    const auto shared = disk.open("/a.bin");
    std::atomic<int> wrong = 0;
    std::vector<std::thread> threads;
    for (unsigned seed = 0; seed < 6; ++seed)
        threads.emplace_back([&, seed] {
            std::mt19937_64 random(seed);
            // La moitié des threads partage un fichier ouvert, les autres ouvrent le leur.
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

TEST_CASE("disque : arborescence, dates et erreurs") {
    const Folder channels;
    Machine machine(channels);
    machine.put("bonjour", "/Été/a.txt");
    machine.put("", "/vide.txt");
    Disk disk(machine, channels);
    const auto stat = [&](std::string_view path) { return disk.core.stat(TgPath::parse(path)); };
    const auto open = [&](std::string_view path, OpenMode mode) { return disk.core.open(TgPath::parse(path), mode); };

    REQUIRE(stat("/été/A.TXT"));
    CHECK(stat("/été/A.TXT")->name == "a.txt");
    CHECK(stat("/été/A.TXT")->size == 7);
    CHECK(stat("/vide.txt")->mtime_ns == mtime_ns(machine.folder.path / "source"));
    CHECK(stat("/")->directory);
    CHECK(stat("/absent").error() == Errc::not_found);
    CHECK(disk.core.list({})->size() == 2);
    CHECK(disk.core.list(TgPath::parse("/absent")).error() == Errc::not_found);
    CHECK(disk.core.list(TgPath::parse("/vide.txt")).error() == Errc::not_directory);
    CHECK(open("/absent", OpenMode::read).error() == Errc::not_found);
    CHECK(open("/Été", OpenMode::read).error() == Errc::is_directory);
    CHECK(open("/vide.txt", OpenMode::write).error() == Errc::read_only);

    CHECK(disk.read(disk.open("/vide.txt"), 0, 10).empty());
    const auto handle = disk.open("/Été/a.txt");
    CHECK(disk.read(handle, 3, 100) == "jour");
    CHECK(disk.read(handle, 7, 100).empty());
    disk.core.close(handle);
    std::byte byte;
    CHECK(disk.core.read(handle, 0, {&byte, 1}).error() == Errc::bad_handle);
}

TEST_CASE("disque : une trame voulue par plusieurs lecteurs n'est téléchargée qu'une fois") {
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

TEST_CASE("disque : la lecture anticipée suit une lecture dans l'ordre et s'arrête à un saut") {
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
    read(2);  // 4 trames d'avance
    REQUIRE(eventually([&] { return cached(machine) == 7; }));
    read(3);  // puis 8, 16 et 32
    REQUIRE(eventually([&] { return cached(machine) == 12; }));
    read(4);
    read(5);
    REQUIRE(eventually([&] { return cached(machine) == 38; }));
    read(6);  // jamais plus de 32
    REQUIRE(eventually([&] { return cached(machine) == 39; }));
    std::this_thread::sleep_for(50ms);
    CHECK(cached(machine) == 39);
    CHECK(disk.network.count(Priority::interactive) == 3);
    CHECK(disk.network.count(Priority::prefetch) <= 8);  // 36 trames, demandées par groupes
    CHECK(std::ranges::max(disk.network.reads, {}, &Network::Read::size).size == prefetch_group * frame);

    // Un saut oublie ce qui n'est pas encore parti, et passe devant le reste.
    for (std::size_t i = 60; i < 65; ++i) read(i);
    REQUIRE(eventually([&] { return cached(machine) == 39 + 5 + 16; }));
    const auto before = disk.network.count(Priority::prefetch);
    disk.network.set(disk.network.offline, true);
    read(65);  // 32 trames demandées, dont 16 nouvelles : deux groupes partent
    read(66);  // et une de plus attend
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

TEST_CASE("disque : hors ligne, le cache reste lisible et le reste échoue après le délai") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(3 * frame);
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
    CHECK(disk.read(handle, frame, 10) == "erreur");
    CHECK(disk.core.list({})->size() == 1);
    SECTION("la trame arrive avec le réseau") {
        disk.network.set(disk.network.offline, false);
        REQUIRE(eventually([&] { return cached(machine) == 2; }));
        CHECK((disk.read(handle, frame, frame) == content.substr(frame, frame)));
    }
    SECTION("l'arrêt n'attend pas le réseau") {}
}

TEST_CASE("disque : une trame abîmée sur DATA n'empêche pas de lire ses voisines") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 20;
    const auto content = random_content(12 * frame);
    machine.put(content, "/a.bin");
    flip_byte(*fs::directory_iterator(channels.path / "data"), 5 * frame + 7);
    Disk disk(machine, channels);
    const auto handle = disk.open("/a.bin");
    for (std::size_t i = 0; i < 12; ++i) {
        INFO("trame " << i);
        const auto read = disk.read(handle, i * frame, frame);
        CHECK((read == (i == 5 ? "erreur" : content.substr(i * frame, frame))));
    }
}

TEST_CASE("disque : un cache abîmé est réparé") {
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
    check(2);
    check(0);
    fs::path first;
    for (const auto& entry : fs::directory_iterator(folder))
        if (utf8(entry.path().filename()).ends_with("-0.bin")) first = entry.path();
    SECTION("octet modifié") {
        flip_byte(first, 100);
        check(1);
    }
    SECTION("fichier tronqué") {
        write_file(first, "court");
        check(1);
    }
    SECTION("fichier disparu") {
        fs::remove(first);
        check(1);
    }
    SECTION("fichier sans ligne") {
        write_file(folder / "inconnu-3.bin", "x");
        check(0);
    }
    SECTION("base illisible") {
        for (const auto* name : {"cache.db-wal", "cache.db-shm"}) fs::remove(folder / name);
        write_file(folder / "cache.db", std::string(5000, 'x'));
        check(2);
    }
    SECTION("index reconstruit") {
        machine.rebuild();
        check(2);  // le pied du bloc et la première trame, puis le cache reprend
    }
    check(0);
}

TEST_CASE("disque : le cache plein perd les trames les moins récentes, et les petits fichiers en dernier") {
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
    // Des sauts, pour ne pas déclencher de lecture anticipée.
    CHECK(read(1));
    CHECK(read(5));
    CHECK(read(9));
    CHECK_FALSE(read(1));
    CHECK(read(13));  // chasse la 5
    CHECK_FALSE(read(1));
    CHECK_FALSE(read(9));
    CHECK(read(5));
    CHECK(cached(machine) == 4);
    const auto before = disk.network.reads.size();
    CHECK(disk.read(disk.open("/note.txt"), 0, 10) == "note");
    CHECK(disk.network.reads.size() == before);
}

TEST_CASE("disque : sans place sur le disque, tout reste lisible et rien n'est téléchargé deux fois") {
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
