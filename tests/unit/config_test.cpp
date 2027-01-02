#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/config.hpp"
#include "core/types.hpp"
#include "folder.hpp"
#include "platform/platform.hpp"

#include <windows.h>

#include <aclapi.h>

using namespace tgdisk;

TEST_CASE("missing configuration: default values") {
    const Folder folder;
    const auto config = load_config(folder.path / "missing.toml");
    CHECK(config.data_dir == default_folders().data);
    CHECK(config.frames_per_block == 256);
    CHECK(config.disks.empty());
}

TEST_CASE("the provided example is valid") {
    const auto config = load_config(TGDISK_FIXTURES "/../../config/tgdisk.example.toml");
    CHECK(config.frames_per_block == 256);
    CHECK(config.log_level == "info");
    CHECK(config.cache_max_bytes == 20ull << 30);
    CHECK(config.min_disk_free == 5ull << 30);
    CHECK(config.prefetch_frames == 32);
    REQUIRE(config.disks.size() == 2);
    CHECK(config.disks[1].letter == "U:");
    CHECK(config.disks[1].size == 500ull << 30);
}

TEST_CASE("sizes, in the binary units of Explorer") {
    CHECK(parse_size("500MB") == 500ull << 20);
    CHECK(parse_size("100GiB") == 100ull << 30);
    CHECK(parse_size("2TB") == 2ull << 40);
    const auto* wrong = GENERATE("", "GB", "100", "-1GB", "1.5GB", "10 GB", "10gb", "10XB", "99999999999GB");
    CHECK_THROWS_AS(parse_size(wrong), Error);
    CHECK(size_text(0) == "0 bytes");
    CHECK(size_text(1536) == "1.5 KB");
    CHECK(size_text(100ull << 30) == "100 GB");
}

TEST_CASE("a wrong configuration is refused") {
    const Folder folder;
    const auto file = folder.path / "config.toml";
    const std::string disk = "[[disks]]\nname = \"A\"\nletter = \"T:\"\nsize = \"1GB\"\n";
    write_file(file, GENERATE_COPY(
        std::string("data_dir = 3"), "[blocks]\nframes_per_block = 0", "[blocks]\nframes_per_block = 257",
        "[blocks]\nframes_per_block = \"256\"", "[log]\nlevel = \"chatty\"", "not toml at all", "[cache]\nmax_bytes = \"20\"",
        "[cache]\nmax_bytes = \"63MiB\"", "[cache]\nprefetch_frames = 257", "disks = 3", "disks = [3]", "[disks]\nname = \"A\"",
        disk + "data_chat_id = \"a\"", "[[disks]]\nletter = \"T:\"\nsize = \"1GB\"", "[[disks]]\nname = \"A\"\nsize = \"1GB\"",
        "[[disks]]\nname = \"A\"\nletter = \"T:\"", "[[disks]]\nname = \"a/b\"\nletter = \"T:\"\nsize = \"1GB\"",
        "[[disks]]\nname = \"A\"\nletter = \"5:\"\nsize = \"1GB\"", "[[disks]]\nname = \"A\"\nletter = \"T:\"\nsize = \"0GB\"",
        disk + "[[disks]]\nname = \"a\"\nletter = \"U:\"\nsize = \"1GB\"", disk + "[[disks]]\nname = \"B\"\nletter = \"t:\"\nsize = \"1GB\"",
        disk + "[[disks]]\nname = \"B\"\nletter = \"U:\"\nsize = \"1GB\"\n[cache]\nmax_bytes = \"100MiB\""));
    CHECK_THROWS_AS(load_config(file), Error);
}

TEST_CASE("disks are added and changed without touching the rest") {
    const Folder folder;
    const auto file = folder.path / "new" / "config.toml";
    save_config(file, add_disk(file, {"Vidéos", "t:", 100ull << 30, -1001, -1002}));
    save_config(file, "# mine\n" + add_disk(file, {"Photos", "U:", 1536ull << 20}) + "# end\n[log]\nlevel = \"warn\" # quiet\n");
    save_config(file, add_disk(file, {"Music", "V:", 3ull << 40}));

    auto disks = load_config(file).disks;
    REQUIRE(disks.size() == 3);
    CHECK(disks[0].name == "Vidéos");
    CHECK(disks[0].letter == "T:");
    CHECK(disks[0].data_chat_id == -1001);
    CHECK(disks[0].meta_chat_id == -1002);
    CHECK(disks[1].size == 1536ull << 20);
    CHECK(disks[2].size == 3ull << 40);

    const auto before = read_file(file);
    auto expected = before;
    expected.replace(expected.find("1536MiB"), 7, "200GiB");
    expected.replace(expected.find("U:"), 2, "W:");
    CHECK(change_disk(file, "PHOTOS", 200ull << 30, "W:") == expected);
    CHECK(read_file(file) == before);

    CHECK_THROWS_AS(change_disk(file, "Photos", {}, "T:"), Error);
    CHECK_THROWS_AS(change_disk(file, "Photos", {}, "nope"), Error);
    CHECK_THROWS_AS(change_disk(file, "Missing", 1ull << 30, {}), Error);
    CHECK_THROWS_AS(add_disk(file, {"music", "X:", 1ull << 30}), Error);
    CHECK_THROWS_AS(add_disk(file, {"Other", "V:", 1ull << 30}), Error);
    CHECK_THROWS_AS(add_disk(file, {"Other", "X:", 0}), Error);
    CHECK_THROWS_AS(add_disk(file, {std::string(33, 'a'), "X:", 1ull << 30}), Error);
    CHECK_THROWS_AS(change_disk(folder.path / "missing.toml", "A", 1ull << 30, {}), Error);
}

TEST_CASE("a disk leaves the configuration without disturbing the rest") {
    const Folder folder;
    const auto file = folder.path / "config.toml";
    const std::string start = "# mine\n[cache]\nmax_bytes = \"10GiB\"\n\n";
    const std::string one = "[[disks]]\nname = \"One\"\nletter = \"T:\"\nsize = \"1GB\"  # small\n\n";
    const std::string two = "[[disks]]\nsize = \"2GB\"\nname = \"Two\"\ndata_chat_id = -1\nmeta_chat_id = -2\nletter = \"U:\"\n\n";
    const std::string rest = "# about the log\n[log]\nlevel = \"info\"";
    write_file(file, start + one + two + rest);
    CHECK(remove_disk(file, "one") == start + two + rest);
    CHECK(remove_disk(file, "Two") == start + one + rest);
    CHECK_THROWS_AS(remove_disk(file, "Three"), Error);
    CHECK(read_file(file) == start + one + two + rest);

    write_file(file, one + two.substr(0, two.size() - 2));  // no end of line
    CHECK(remove_disk(file, "Two") == one);
    write_file(file, one);
    CHECK(remove_disk(file, "One").empty());
    write_file(file, "disks = [{name = \"One\", letter = \"T:\", size = \"1GB\"},\n{name = \"Two\", letter = \"U:\", size = \"1GB\"}]\n");
    CHECK_THROWS_AS(remove_disk(file, "One"), Error);
}

TEST_CASE("a second process is refused") {
    const Folder folder;
    const auto file = folder.path / "tgdisk.lock";
    {
        const ProcessLock lock(file);
        CHECK_THROWS_AS(ProcessLock(file), Error);
    }
    CHECK_NOTHROW(ProcessLock(file));
}

TEST_CASE("a line typed in a console keeps its accents") {
    const bool secret = GENERATE(false, true);
    AllocConsole();  // fails if there is one already, which is fine
    FILE* stream = nullptr;
    REQUIRE(freopen_s(&stream, "CONIN$", "r", stdin) == 0);
    const auto keyboard = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, 0, nullptr);
    REQUIRE(keyboard != INVALID_HANDLE_VALUE);
    DWORD mode = 0;
    REQUIRE(GetConsoleMode(keyboard, &mode));
    SetConsoleMode(keyboard, ENABLE_PROCESSED_INPUT | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT);
    FlushConsoleInputBuffer(keyboard);
    const auto type = [&](std::wstring_view text) {
        for (const auto letter : text) {
            INPUT_RECORD key{.EventType = KEY_EVENT};
            key.Event.KeyEvent.bKeyDown = TRUE;
            key.Event.KeyEvent.wRepeatCount = 1;
            key.Event.KeyEvent.uChar.UnicodeChar = letter;
            DWORD written = 0;
            REQUIRE(WriteConsoleInputW(keyboard, &key, 1, &written));
        }
    };
    type(L"Vid\u00e9os \u65e5\u672c\r");
    CHECK(read_line(secret) == "Vidéos 日本");
    type(L"\r");
    CHECK(read_line(secret).empty());
    SetConsoleMode(keyboard, mode);
    CloseHandle(keyboard);
}

TEST_CASE("a private folder is only accessible to the user") {
    const Folder folder;
    write_file(folder.path / "before", "x");
    make_private(folder.path);
    write_file(folder.path / "after", "x");
    CHECK(read_file(folder.path / "before") == "x");
    alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    REQUIRE(GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size));
    for (const auto& file : {folder.path, folder.path / "before", folder.path / "after"}) {
        PACL acl = nullptr;
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        REQUIRE(GetNamedSecurityInfoW(file.c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl,
                                      nullptr, &descriptor) == ERROR_SUCCESS);
        CHECK(acl->AceCount > 0);
        for (DWORD i = 0; i < acl->AceCount; ++i) {
            ACCESS_ALLOWED_ACE* ace = nullptr;
            REQUIRE(GetAce(acl, i, reinterpret_cast<void**>(&ace)));
            CHECK(EqualSid(&ace->SidStart, reinterpret_cast<TOKEN_USER*>(user)->User.Sid));
        }
        LocalFree(descriptor);
    }
}
