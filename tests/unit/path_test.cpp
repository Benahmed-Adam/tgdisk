#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/path.hpp"
#include "core/types.hpp"

using namespace tgdisk;

TEST_CASE("splitting a path") {
    CHECK(TgPath::parse("/").names.empty());
    CHECK(TgPath::parse("").str() == "/");
    CHECK(TgPath::parse("/films/café 2026/a.mkv").names == std::vector<std::string>{"films", "café 2026", "a.mkv"});
    CHECK(TgPath::parse("films//a.mkv/").str() == "/films/a.mkv");
}

TEST_CASE("names forbidden by Windows are refused everywhere") {
    const std::string name = GENERATE("CON", "nul", "Com1.txt", "LPT9", "com¹", "aux .log", "a:b", "a\\b", "a?b", "a*", "\"a\"",
                                      "a<b", "a|b", "end.", "end ", ".", "..", "a\nb", "\xff\xfe");
    INFO(name);
    CHECK_THROWS_AS(TgPath::parse("/folder/" + name), Error);
    CHECK_THROWS_AS(TgPath::parse(name + "/file"), Error);
}

TEST_CASE("ordinary names are accepted") {
    const std::string name = GENERATE("console.txt", "com10", "lpt", "nul-where", ".gitignore", "a.b.c", "日本語.txt", "😀.png", "l'été & co");
    INFO(name);
    CHECK(TgPath::parse(name).names == std::vector{name});
}

TEST_CASE("length limit of a name, in UTF-16 units like Windows") {
    CHECK_NOTHROW(TgPath::parse(std::string(255, 'a')));
    CHECK_THROWS_AS(TgPath::parse(std::string(256, 'a')), Error);
}

TEST_CASE("name comparison") {
    CHECK(name_key("Notes.txt") == name_key("notes.TXT"));
    CHECK(name_key("\u00c9T\u00c9") == name_key("e\u0301te\u0301"));  // upper-case NFC, lower-case NFD
    CHECK(name_key("ΣΊΣΥΦΟΣ") == name_key("σίσυφος"));
    CHECK(name_key("𐐀") == name_key("𐐨"));  // outside the basic plane
    // Different for NTFS, hence here too.
    CHECK(name_key("Straße") != name_key("Strasse"));
    CHECK(name_key("café") != name_key("cafe"));
}
