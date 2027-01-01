#include "core/transfer.hpp"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <set>

#include "codec/block.hpp"
#include "machine.hpp"

using namespace tgfs;
using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::MessageMatches;
namespace fs = std::filesystem;

TEST_CASE("un fichier relu est identique, avant et après un rebuild") {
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

TEST_CASE("autour de 256 Mio, avec la vraie taille de bloc", "[256mio]") {
    const Folder channels;
    Machine machine(channels);
    machine.frames_per_block = 256;
    const auto size = 256 * frame + GENERATE(-1, 0, 1);
    const auto content = random_content(size);
    machine.put(content, "/gros.bin");
    CHECK(machine.sent() == (size > 256 * frame ? 2 : 1));
    machine.rebuild();
    CHECK((machine.get("/gros.bin") == content));
    if (size == 256 * frame)
        CHECK(fs::file_size(*fs::directory_iterator(channels.path / "data")) == 268'435'456 + 8'288);
}

TEST_CASE("bench lit tout le fichier puis saute dans tous ses blocs, sans rien envoyer", "[256mio]") {
    // Retient les blocs où une trame a été lue seule.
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
    machine.frames_per_block = 40;  // plus d'une lecture de 32 trames par bloc
    machine.put(random_content(100'000'000), "/gros.bin");
    machine.put("petit", "/petit.txt");
    machine.rebuild();
    const auto sent = machine.sent();
    Index index(machine.index_file);
    Recorder data(channels.path / "data");
    const auto result = bench_file(index, data, TgPath::parse("/gros.bin"));
    CHECK(data.jumped.size() == 3);
    CHECK(result.bytes == 100'000'000);
    CHECK(result.seconds > 0);
    CHECK(result.seeks.size() == 100);
    CHECK(std::ranges::is_sorted(result.seeks));
    CHECK(result.busy_seeks.size() == 100);
    CHECK(std::ranges::is_sorted(result.busy_seeks));
    CHECK(machine.sent() == sent);
    CHECK_THROWS_AS(bench_file(index, machine.data, TgPath::parse("/petit.txt")), Error);
    CHECK_THROWS_AS(bench_file(index, machine.data, TgPath::parse("/absent.bin")), Error);
}

TEST_CASE("seuls les blocs modifiés sont renvoyés") {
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
        INFO("tour " << round);
        CHECK(machine.sent() - sent == changed);
        REQUIRE((machine.get("/a.bin") == content));
    }
    machine.rebuild();
    CHECK((machine.get("/a.bin") == content));
}

TEST_CASE("un octet abîmé sur DATA est détecté") {
    const Folder channels;
    Machine machine(channels);
    machine.put(random_content(frame + 5), "/a.bin");
    const fs::path block = *fs::directory_iterator(channels.path / "data");
    // Première trame, seconde trame, table de hash, pied.
    flip_byte(block, GENERATE(as<std::size_t>(), 0, frame + 2, frame + 10, frame + 5 + 64 + 20));
    machine.rebuild();
    CHECK_THROWS_AS(machine.get("/a.bin"), Error);
    CHECK(fs::is_empty(machine.folder.path / "staging"));
    CHECK_FALSE(fs::exists(machine.folder.path / "copie.tgfs-part"));
}

TEST_CASE("une arborescence passe d'une machine à l'autre") {
    const Folder channels;
    Machine first(channels);
    first.put("un", "/Été/Noël.txt");
    first.put("deux", "/Été/sous-dossier/b.txt");
    first.put("trois", "/racine.txt");
    first.put("remplacé", "/ÉTÉ/noe\u0308l.TXT");
    CHECK(first.tree() == "/Été 0\n/Été/sous-dossier 0\n/Été/sous-dossier/b.txt 4\n/Été/Noël.txt 9\n/racine.txt 5\n");

    Machine second(channels);
    second.rebuild();
    CHECK(second.tree() == first.tree());
    CHECK(second.get("/été/noël.txt") == "remplacé");
}

TEST_CASE("deux machines ne créent jamais deux journaux concurrents") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    first.put("1", "/a.txt");
    const auto behind = MessageMatches(ContainsSubstring("rebuild"));
    CHECK_THROWS_MATCHES(second.put("2", "/b.txt"), Error, behind);
    CHECK(second.sent() == 1);
    second.rebuild();
    second.put("2", "/b.txt");
    CHECK_THROWS_MATCHES(first.put("3", "/c.txt"), Error, behind);
    first.rebuild();
    first.put("3", "/c.txt");
    CHECK(first.tree() == "/a.txt 1\n/b.txt 1\n/c.txt 1\n");
}

TEST_CASE("un index en retard rattrape META, et une divergence est signalée") {
    const Folder channels;
    Machine first(channels);
    Machine second(channels);
    std::mutex mutex;
    const auto catch_up = [&] {
        Index index(second.index_file);
        return tgfs::catch_up(index, mutex, second.meta);
    };
    CHECK(catch_up() == 0);
    for (int i = 0; i < 12; ++i) first.put(std::to_string(i), "/" + std::to_string(i) + ".txt");
    CHECK(catch_up() == 12);
    first.put("nouveau", "/dossier/0.txt");
    first.put("remplacé", "/0.txt");
    CHECK(catch_up() == 3);
    CHECK(catch_up() == 0);
    CHECK(second.tree() == first.tree());
    CHECK(second.get("/0.txt") == "remplacé");

    first.rebuild();
    const auto segment = channels.path / "meta" / "000000000015-000000000015.jsonl";
    auto record = read_file(segment);
    write_file(segment, record.replace(record.find("/0.txt"), 6, "/1.txt"));
    CHECK_THROWS_AS(catch_up(), Error);
}

TEST_CASE("un journal META abîmé est refusé et l'index reste en place") {
    const Folder channels;
    Machine machine(channels);
    for (const auto* name : {"/a.txt", "/b.txt", "/c.txt"}) machine.put("contenu", name);
    const auto segment = channels.path / "meta" / "000000000002-000000000002.jsonl";
    REQUIRE(fs::exists(segment));
    SECTION("segment manquant") { fs::remove(segment); }
    SECTION("segment modifié") {
        auto record = read_file(segment);
        record.replace(record.find("/b.txt"), 6, "/z.txt");
        write_file(segment, record);
    }
    SECTION("segment tronqué") { write_file(segment, read_file(segment).substr(0, 40)); }
    CHECK_THROWS_AS(machine.rebuild(), Error);
    CHECK(machine.get("/b.txt") == "contenu");
}

TEST_CASE("un segment publié deux fois n'a pas d'effet") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    machine.put("2", "/b.txt");
    fs::copy_file(channels.path / "meta" / "000000000001-000000000001.jsonl", channels.path / "meta" / "9.jsonl");
    machine.rebuild();
    CHECK(machine.tree() == "/a.txt 1\n/b.txt 1\n");
}

TEST_CASE("segment publié mais confirmation perdue") {
    struct Lossy : LocalMetaLog {
        using LocalMetaLog::LocalMetaLog;
        Task<void> append(const std::string& name, const std::string& segment) override {
            LocalMetaLog::append(name, segment).get();
            throw Error("coupure");
        }
    };
    const Folder channels;
    Machine machine(channels);
    const auto file = machine.folder.path / "source";
    write_file(file, "contenu");
    {
        Lossy meta(channels.path / "meta");
        Index index(machine.index_file);
        CHECK_THROWS_AS(put_file(index, machine.data, meta, file, TgPath::parse("/a.txt"),
                                 {machine.folder.path / "staging", 2, machine.writer}),
                        Error);
        CHECK(index.pending().size() == 1);
    }
    machine.put("suite", "/b.txt");
    CHECK(machine.meta.segments(10).get().size() == 2);
    CHECK(Index(machine.index_file).pending().empty());
    machine.rebuild();
    CHECK(machine.tree() == "/a.txt 7\n/b.txt 5\n");
}

TEST_CASE("un envoi raté ne laisse rien dans l'index") {
    const Folder channels;
    Machine machine(channels);
    const std::string when = GENERATE("put", "put:sent");
    machine.data.hook = [&](std::string_view operation) {
        if (operation == when) throw Error("coupure");
    };
    CHECK_THROWS_AS(machine.put("contenu", "/dossier/a.txt"), Error);
    machine.data.hook = [](std::string_view) {};
    CHECK(machine.tree().empty());
    if (when == "put:sent") {
        const auto orphan = machine.data.list().get().at(0);
        CHECK(machine.data.find(orphan.uid, 0).get() == orphan.id);
        CHECK_FALSE(machine.data.find(orphan.uid, orphan.id).get());
        machine.data.remove(std::vector{orphan.id}).get();
        CHECK(machine.sent() == 0);
    }
    machine.put("contenu", "/dossier/a.txt");
    CHECK(machine.get("/dossier/a.txt") == "contenu");
}

TEST_CASE("conflits de noms et fichiers locaux existants") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    machine.put("2", "/dossier/b.txt");
    CHECK_THROWS_AS(machine.put("3", "/a.txt/c.txt"), Error);
    CHECK_THROWS_AS(machine.put("3", "/dossier"), Error);
    CHECK(machine.sent() == 2);
    CHECK_THROWS_AS(machine.get("/absent.txt"), Error);
    CHECK_THROWS_AS(machine.get("/dossier"), Error);

    const auto local = machine.folder.path / "précieux.txt";
    write_file(local, "à garder");
    Index index(machine.index_file);
    CHECK_THROWS_AS(get_file(index, machine.data, TgPath::parse("/a.txt"), local), Error);
    CHECK(read_file(local) == "à garder");
}

TEST_CASE("un index écrit par une version plus récente est refusé") {
    const Folder channels;
    Machine machine(channels);
    machine.put("1", "/a.txt");
    // « PRAGMA user_version » est un entier gros-boutiste à l'octet 60 du fichier SQLite.
    auto content = read_file(machine.index_file);
    content[63] = 99;
    write_file(machine.index_file, content);
    CHECK_THROWS_MATCHES(Index(machine.index_file), Error, MessageMatches(ContainsSubstring("plus récente")));
}
