// Un vrai disque monté sur une lettre libre, avec les canaux dans un dossier local. Il faut le pilote.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <fstream>
#include <future>

#include "machine.hpp"
#include "vfs/mount.hpp"

#include <windows.h>

#include <aclapi.h>

using Catch::Matchers::ContainsSubstring;
using Catch::Matchers::MessageMatches;

namespace {

std::string free_letter() {
    for (char letter = 'Z'; letter > 'D'; --letter)
        if ((GetLogicalDrives() & (1u << (letter - 'A'))) == 0) return {letter, ':'};
    throw Error("aucune lettre libre");
}

struct Disk {
    explicit Disk(Machine& machine, const Folder& channels)
        : index(machine.index_file),
          data(channels.path / "data"),
          core(index, data, {machine.folder.path / "frames", 1ull << 30, 0}),
          mount(mount_disk(core, letter, "Été")) {}

    fs::path path(std::string_view name) const { return fs::path(letter + '/') / name; }

    std::string letter = free_letter();
    Index index;
    LocalStore data;
    FileSystemCore core;
    std::unique_ptr<Mount> mount;
};

// Code d'erreur de Windows à l'ouverture, 0 si elle réussit.
DWORD open_error(const fs::path& path, DWORD access, DWORD creation) {
    const auto handle = CreateFileW(path.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    creation, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return GetLastError();
    CloseHandle(handle);
    return 0;
}

std::vector<std::string> names(const fs::path& folder) {
    std::vector<std::string> out;
    for (const auto& entry : fs::directory_iterator(folder)) out.push_back(utf8(entry.path().filename()));
    std::ranges::sort(out);
    return out;
}

}  // namespace

TEST_CASE("disque : dossiers, noms et propriétés") {
    const Folder channels;
    Machine machine(channels);
    machine.put("bonjour", "/Été/Lettre à 😀.txt");
    machine.put("", "/vide.txt");
    for (int i = 0; i < 10; ++i) machine.put("x", "/beaucoup/" + std::string(200, 'n') + std::to_string(i) + ".txt");
    const auto mtime = Index(machine.index_file).stat(TgPath::parse("/vide.txt")).value().mtime_ns;
    const Disk disk(machine, channels);

    CHECK(names(disk.path("")) == std::vector<std::string>{"beaucoup", "vide.txt", "Été"});
    CHECK(names(disk.path("beaucoup")).size() == 10);
    CHECK(names(disk.path("ÉTÉ")) == std::vector<std::string>{"Lettre à 😀.txt"});
    CHECK(read_file(disk.path("été/LETTRE À 😀.TXT")) == "bonjour");
    CHECK(read_file(disk.path("vide.txt")).empty());
    CHECK(fs::file_size(disk.path("Été/Lettre à 😀.txt")) == 7);
    CHECK(mtime_ns(disk.path("vide.txt")) / 100 == mtime / 100);

    CHECK(open_error(disk.path("absent.txt"), GENERIC_READ, OPEN_EXISTING) == ERROR_FILE_NOT_FOUND);
    CHECK(open_error(disk.path("absent/a.txt"), GENERIC_READ, OPEN_EXISTING) == ERROR_PATH_NOT_FOUND);
    CHECK(open_error(disk.path("vide.txt:flux"), GENERIC_READ, OPEN_EXISTING) != 0);

    wchar_t label[64]{};
    wchar_t system[64]{};
    DWORD flags = 0;
    const auto root = disk.path("").make_preferred();
    REQUIRE(GetVolumeInformationW(root.c_str(), label, 64, nullptr, nullptr, &flags, system, 64));
    CHECK(label == std::wstring(L"Été"));
    CHECK(system == std::wstring(L"TgFS"));
    CHECK((flags & FILE_READ_ONLY_VOLUME) != 0);
    CHECK(GetDriveTypeW(root.c_str()) == DRIVE_FIXED);
}

TEST_CASE("disque : lecture à n'importe quelle position, par plusieurs programmes à la fois") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(5 * frame + 123);
    machine.put(content, "/gros.bin");
    const Disk disk(machine, channels);
    CHECK(read_file(disk.path("gros.bin")) == content);

    std::vector<std::future<bool>> readers;
    for (unsigned seed = 0; seed < 8; ++seed) {
        readers.push_back(std::async(std::launch::async, [&, seed] {
            std::mt19937 random(seed);
            std::ifstream file(disk.path("gros.bin"), std::ios::binary);
            for (int i = 0; i < 50; ++i) {
                const auto offset = random() % content.size();
                const auto size = std::min<std::size_t>(1 + random() % (2 * frame), content.size() - offset);
                std::string out(size, '\0');
                file.seekg(static_cast<std::streamoff>(offset));
                file.read(out.data(), static_cast<std::streamsize>(size));
                if (!file || out != content.substr(offset, size)) return false;
            }
            return true;
        }));
    }
    for (auto& reader : readers) CHECK(reader.get());
}

TEST_CASE("disque : toute écriture est refusée, et rien ne change") {
    const Folder channels;
    Machine machine(channels);
    machine.put("original", "/dossier/a.txt");
    const auto before = machine.tree();
    const Disk disk(machine, channels);
    const auto file = disk.path("dossier/a.txt");

    CHECK(open_error(disk.path("nouveau.txt"), GENERIC_WRITE, CREATE_NEW) != 0);
    for (const DWORD access : {DWORD{GENERIC_WRITE}, DWORD{FILE_APPEND_DATA}, DWORD{DELETE}, DWORD{FILE_WRITE_ATTRIBUTES}}) {
        INFO("accès " << access);
        CHECK(open_error(file, access, OPEN_EXISTING) != 0);
    }
    CHECK(open_error(file, GENERIC_WRITE, CREATE_ALWAYS) != 0);
    CHECK(open_error(file, GENERIC_WRITE, TRUNCATE_EXISTING) != 0);
    CHECK_FALSE(CreateDirectoryW(disk.path("nouveau").c_str(), nullptr));
    CHECK_FALSE(DeleteFileW(file.c_str()));
    CHECK_FALSE(MoveFileW(file.c_str(), disk.path("b.txt").c_str()));
    CHECK_FALSE(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_HIDDEN));
    CHECK_FALSE(RemoveDirectoryW(disk.path("dossier").c_str()));
    // Windows laisse toujours le propriétaire demander à changer les droits : c'est le changement qui doit échouer.
    CHECK(SetNamedSecurityInfoW(fs::path(file).make_preferred().wstring().data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                nullptr, nullptr, nullptr, nullptr) == ERROR_WRITE_PROTECT);
    CHECK_FALSE(SetVolumeLabelW(disk.path("").make_preferred().c_str(), L"autre"));

    CHECK(read_file(file) == "original");
    CHECK(machine.tree() == before);
}

TEST_CASE("disque : réservé à l'utilisateur") {
    const Folder channels;
    Machine machine(channels);
    machine.put("a", "/a.txt");
    const Disk disk(machine, channels);
    PACL list = nullptr;
    PSECURITY_DESCRIPTOR security = nullptr;
    REQUIRE(GetNamedSecurityInfoW(disk.path("a.txt").make_preferred().c_str(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                  nullptr, nullptr, &list, nullptr, &security) == ERROR_SUCCESS);
    REQUIRE(list != nullptr);
    REQUIRE(list->AceCount == 1);
    ACCESS_ALLOWED_ACE* entry = nullptr;
    REQUIRE(GetAce(list, 0, reinterpret_cast<void**>(&entry)));
    alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    REQUIRE(GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size));
    CHECK(EqualSid(&entry->SidStart, reinterpret_cast<TOKEN_USER*>(user)->User.Sid));
    CHECK(entry->Mask == (FILE_GENERIC_READ | FILE_GENERIC_EXECUTE));
    LocalFree(security);
}

TEST_CASE("disque : lettre déjà prise, puis rendue au démontage") {
    const Folder channels;
    Machine machine(channels);
    machine.put("a", "/a.txt");
    Disk disk(machine, channels);
    CHECK_THROWS_MATCHES(mount_disk(disk.core, disk.letter, "TgFS"), Error, MessageMatches(ContainsSubstring("déjà utilisé")));
    CHECK(read_file(disk.path("a.txt")) == "a");

    // Un fichier encore ouvert n'empêche pas de démonter.
    std::ifstream open_file(disk.path("a.txt"), std::ios::binary);
    REQUIRE(open_file);
    disk.mount.reset();
    CHECK_FALSE(fs::exists(disk.path("a.txt")));
    disk.mount = mount_disk(disk.core, disk.letter, "TgFS");
    CHECK(read_file(disk.path("a.txt")) == "a");
}
