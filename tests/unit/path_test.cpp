#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/path.hpp"
#include "core/types.hpp"
#include "folder.hpp"
#include "index/index.hpp"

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

TEST_CASE("a recovered copy of a file with a long name has a name that Windows accepts") {
    const auto repeat = [](std::string_view text, int times) {
        std::string out;
        while (times-- > 0) out += text;
        return out;
    };
    const Folder folder;
    Index index(folder.path / "index.db");
    const auto recovered = [&](const std::string& name) {
        const auto path = index.free_path(TgPath::parse(name), true);
        CHECK_NOTHROW(TgPath::parse(path.str()));
        index.add_unsent(path, random_id(), 0);
        return path.names.back();
    };
    CHECK(recovered("letter.txt") == "letter (recovered).txt");
    CHECK(recovered(repeat("a", 251) + ".txt") == repeat("a", 239) + " (recovered).txt");
    CHECK(recovered(repeat("a", 251) + ".txt") == repeat("a", 237) + " (recovered 2).txt");
    CHECK(recovered(repeat("é", 251) + ".txt") == repeat("é", 239) + " (recovered).txt");
    CHECK(recovered(repeat("😀", 125) + ".txt") == repeat("😀", 119) + " (recovered).txt");  // 2 units each
    CHECK(recovered("a." + repeat("b", 253)) == "a." + repeat("b", 241) + " (recovered)");
    const auto longest = TgPath::parse(repeat("c", 255));
    CHECK(index.free_path(longest, false).str() == longest.str());  // nothing to add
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
