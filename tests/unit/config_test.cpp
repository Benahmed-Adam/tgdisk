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
    CHECK(config.data_chat_id == 0);
}

TEST_CASE("the provided example is valid") {
    const auto config = load_config(TGDISK_FIXTURES "/../../config/tgdisk.example.toml");
    CHECK(config.frames_per_block == 256);
    CHECK(config.log_level == "info");
    CHECK(config.cache_max_bytes == 20ull << 30);
    CHECK(config.min_disk_free == 5ull << 30);
    CHECK(config.prefetch_frames == 32);
    CHECK(config.mount_point == utf8(default_folders().mount));
}

TEST_CASE("a wrong configuration is refused") {
    const Folder folder;
    const auto file = folder.path / "config.toml";
    write_file(file, GENERATE("data_dir = 3", "[blocks]\nframes_per_block = 0", "[blocks]\nframes_per_block = 257",
                              "[blocks]\nframes_per_block = \"256\"", "[telegram]\ndata_chat_id = \"a\"",
                              "[log]\nlevel = \"chatty\"", "not toml at all",
                              "[cache]\nmax_bytes = \"20\"", "[cache]\nmax_bytes = \"-1GiB\"", "[cache]\nmax_bytes = \"63MiB\"",
                              "[cache]\nmax_bytes = \"99999999999GiB\"", "[cache]\nprefetch_frames = 257"));
    CHECK_THROWS_AS(load_config(file), Error);
}

TEST_CASE("init adds the channels without touching the rest") {
    const Folder folder;
    const auto file = folder.path / "new" / "config.toml";
    save_channels(file, -1001, -1002);
    CHECK(load_config(file).data_chat_id == -1001);
    CHECK(load_config(file).meta_chat_id == -1002);

    write_file(file, "volume_label = \"Café\" # to keep\n[telegram]\n# empty\n[log]\nlevel = \"warn\"");
    save_channels(file, -1003, -1004);
    CHECK(read_file(file) ==
          "volume_label = \"Café\" # to keep\n[telegram]\ndata_chat_id = -1003\nmeta_chat_id = -1004\n# empty\n[log]\nlevel = \"warn\"");

    write_file(file, "[log]\nlevel = \"warn\"");
    save_channels(file, -1005, -1006);
    CHECK(load_config(file).meta_chat_id == -1006);
    CHECK(load_config(file).log_level == "warn");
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
