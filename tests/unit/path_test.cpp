#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/path.hpp"
#include "core/types.hpp"

using namespace tgfs;

TEST_CASE("découpage d'un chemin") {
    CHECK(TgPath::parse("/").names.empty());
    CHECK(TgPath::parse("").str() == "/");
    CHECK(TgPath::parse("/films/été 2026/a.mkv").names == std::vector<std::string>{"films", "été 2026", "a.mkv"});
    CHECK(TgPath::parse("films//a.mkv/").str() == "/films/a.mkv");
}

TEST_CASE("les noms interdits par Windows sont refusés partout") {
    const std::string name = GENERATE("CON", "nul", "Com1.txt", "LPT9", "com¹", "aux .log", "a:b", "a\\b", "a?b", "a*", "\"a\"",
                                      "a<b", "a|b", "fin.", "fin ", ".", "..", "a\nb", "\xff\xfe");
    INFO(name);
    CHECK_THROWS_AS(TgPath::parse("/dossier/" + name), Error);
    CHECK_THROWS_AS(TgPath::parse(name + "/fichier"), Error);
}

TEST_CASE("les noms ordinaires sont acceptés") {
    const std::string name = GENERATE("console.txt", "com10", "lpt", "nul-part", ".gitignore", "a.b.c", "日本語.txt", "😀.png", "l'été & co");
    INFO(name);
    CHECK(TgPath::parse(name).names == std::vector{name});
}

TEST_CASE("longueur limite d'un nom, en unités UTF-16 comme sous Windows") {
    CHECK_NOTHROW(TgPath::parse(std::string(255, 'a')));
    CHECK_THROWS_AS(TgPath::parse(std::string(256, 'a')), Error);
}

TEST_CASE("comparaison des noms") {
    CHECK(name_key("Notes.txt") == name_key("notes.TXT"));
    CHECK(name_key("\u00c9T\u00c9") == name_key("e\u0301te\u0301"));  // NFC majuscule, NFD minuscule
    CHECK(name_key("ΣΊΣΥΦΟΣ") == name_key("σίσυφος"));
    CHECK(name_key("𐐀") == name_key("𐐨"));  // hors du plan de base
    // Distincts pour NTFS, donc ici aussi.
    CHECK(name_key("Straße") != name_key("Strasse"));
    CHECK(name_key("été") != name_key("ete"));
}
