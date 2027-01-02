// A real disk mounted on a free letter, with the channels in a local folder. Needs the driver.
#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_exception.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <fstream>
#include <future>
#include <thread>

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
    throw Error("no free letter");
}

struct Disk {
    explicit Disk(Machine& machine, const Folder& channels, std::optional<WriteOptions> write = {})
        : index(machine.index_file),
          data(channels.path / "data"),
          meta(channels.path / "meta"),
          core(index, data, {machine.folder.path / "frames", 1ull << 30, 0}, 32, std::move(write)),
          mount(mount_disk(core, letter, "Café", size)) {}

    fs::path path(std::string_view name) const { return fs::path(letter + '/') / name; }

    std::uint64_t size = 100ull << 30;
    std::string letter = free_letter();
    Index index;
    LocalStore data;
    LocalMetaLog meta;
    FileSystemCore core;
    std::unique_ptr<Mount> mount;
};

// Windows error code on opening, 0 if it succeeds.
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

TEST_CASE("disk: folders, names and properties") {
    const Folder channels;
    Machine machine(channels);
    machine.put("welcome", "/Café/Letter à 😀.txt");
    machine.put("", "/empty.txt");
    for (int i = 0; i < 10; ++i) machine.put("x", "/many/" + std::string(200, 'n') + std::to_string(i) + ".txt");
    const auto mtime = Index(machine.index_file).stat(TgPath::parse("/empty.txt")).value().mtime_ns;
    const Disk disk(machine, channels);

    CHECK(names(disk.path("")) == std::vector<std::string>{"Café", "empty.txt", "many"});
    CHECK(names(disk.path("many")).size() == 10);
    CHECK(names(disk.path("CAFÉ")) == std::vector<std::string>{"Letter à 😀.txt"});
    CHECK(read_file(disk.path("café/LETTER À 😀.TXT")) == "welcome");
    CHECK(read_file(disk.path("empty.txt")).empty());
    CHECK(fs::file_size(disk.path("Café/Letter à 😀.txt")) == 7);
    CHECK(mtime_ns(disk.path("empty.txt")) / 100 == mtime / 100);

    CHECK(open_error(disk.path("missing.txt"), GENERIC_READ, OPEN_EXISTING) == ERROR_FILE_NOT_FOUND);
    CHECK(open_error(disk.path("missing/a.txt"), GENERIC_READ, OPEN_EXISTING) == ERROR_PATH_NOT_FOUND);
    CHECK(open_error(disk.path("empty.txt:stream"), GENERIC_READ, OPEN_EXISTING) != 0);

    wchar_t label[64]{};
    wchar_t system[64]{};
    DWORD flags = 0;
    const auto root = disk.path("").make_preferred();
    REQUIRE(GetVolumeInformationW(root.c_str(), label, 64, nullptr, nullptr, &flags, system, 64));
    CHECK(label == std::wstring(L"Café"));
    CHECK(system == std::wstring(L"tgdisk"));
    CHECK(GetDriveTypeW(root.c_str()) == DRIVE_FIXED);

    ULARGE_INTEGER total{}, available{};
    REQUIRE(GetDiskFreeSpaceExW(root.c_str(), &available, &total, nullptr));
    CHECK(total.QuadPart == disk.size);
    CHECK(total.QuadPart - available.QuadPart < 1 << 20);  // 17 bytes stored, rounded up
    disk.mount->resize(5ull << 30);
    REQUIRE(GetDiskFreeSpaceExW(root.c_str(), &available, &total, nullptr));
    CHECK(total.QuadPart == 5ull << 30);
}

TEST_CASE("disk: reads at any position, by several programs at once") {
    const Folder channels;
    Machine machine(channels);
    const auto content = random_content(5 * frame + 123);
    machine.put(content, "/big.bin");
    const Disk disk(machine, channels);
    CHECK(read_file(disk.path("big.bin")) == content);

    std::vector<std::future<bool>> readers;
    for (unsigned seed = 0; seed < 8; ++seed) {
        readers.push_back(std::async(std::launch::async, [&, seed] {
            std::mt19937 random(seed);
            std::ifstream file(disk.path("big.bin"), std::ios::binary);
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

TEST_CASE("disk: every write is refused, and nothing changes") {
    const Folder channels;
    Machine machine(channels);
    machine.put("original", "/folder/a.txt");
    const auto before = machine.tree();
    const Disk disk(machine, channels);
    const auto file = disk.path("folder/a.txt");

    CHECK(open_error(disk.path("new.txt"), GENERIC_WRITE, CREATE_NEW) != 0);
    for (const DWORD access : {DWORD{GENERIC_WRITE}, DWORD{FILE_APPEND_DATA}, DWORD{DELETE}, DWORD{FILE_WRITE_ATTRIBUTES}}) {
        INFO("access " << access);
        CHECK(open_error(file, access, OPEN_EXISTING) != 0);
    }
    CHECK(open_error(file, GENERIC_WRITE, CREATE_ALWAYS) != 0);
    CHECK(open_error(file, GENERIC_WRITE, TRUNCATE_EXISTING) != 0);
    CHECK_FALSE(CreateDirectoryW(disk.path("new").c_str(), nullptr));
    CHECK_FALSE(DeleteFileW(file.c_str()));
    CHECK_FALSE(MoveFileW(file.c_str(), disk.path("b.txt").c_str()));
    CHECK_FALSE(SetFileAttributesW(file.c_str(), FILE_ATTRIBUTE_HIDDEN));
    CHECK_FALSE(RemoveDirectoryW(disk.path("folder").c_str()));
    // Windows always lets the owner ask to change permissions: it is the change that must fail.
    CHECK(SetNamedSecurityInfoW(fs::path(file).make_preferred().wstring().data(), SE_FILE_OBJECT, DACL_SECURITY_INFORMATION,
                                nullptr, nullptr, nullptr, nullptr) == ERROR_WRITE_PROTECT);
    CHECK_FALSE(SetVolumeLabelW(disk.path("").make_preferred().c_str(), L"other"));

    CHECK(read_file(file) == "original");
    CHECK(machine.tree() == before);
}

TEST_CASE("disk: reserved for the user") {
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

TEST_CASE("disk: letter already taken, then given back on unmount") {
    const Folder channels;
    Machine machine(channels);
    machine.put("a", "/a.txt");
    Disk disk(machine, channels);
    CHECK_THROWS_MATCHES(mount_disk(disk.core, disk.letter, "tgdisk", disk.size), Error, MessageMatches(ContainsSubstring("already in use")));
    CHECK(read_file(disk.path("a.txt")) == "a");

    // A file still open does not prevent unmounting.
    std::ifstream open_file(disk.path("a.txt"), std::ios::binary);
    REQUIRE(open_file);
    disk.mount.reset();
    CHECK_FALSE(fs::exists(disk.path("a.txt")));
    disk.mount = mount_disk(disk.core, disk.letter, "tgdisk", disk.size);
    CHECK(read_file(disk.path("a.txt")) == "a");
}

namespace {

WriteOptions writing(const Machine& machine) {
    auto limit = std::make_shared<StagingLimit>();
    limit->min_disk_free = 0;
    return {machine.folder.path, machine.writer, 1ull << 40, 2, std::chrono::milliseconds(0), std::chrono::milliseconds(0), limit};
}

std::wstring native(const fs::path& path) { return fs::path(path).make_preferred().wstring(); }

void settle(Disk& disk) {
    for (int i = 0; i < 1000; ++i, std::this_thread::sleep_for(std::chrono::milliseconds(10))) {
        const auto waiting = disk.core.waiting();
        if (waiting.files == 0 && waiting.operations == 0) return;
    }
    FAIL("still waiting: " << disk.core.waiting().problem);
}

}  // namespace

TEST_CASE("disk: files are copied, replaced, renamed and deleted with the Windows functions") {
    const Folder channels;
    Machine machine(channels);
    machine.put("original", "/folder/a.txt");
    const auto big = random_content(5 * frame + 123);
    const auto source = machine.folder.path / "big.bin";
    write_file(source, big);
    {
        Disk disk(machine, channels, writing(machine));
        disk.core.start(disk.meta);

        // Like Explorer, with its dates and attributes.
        SetFileAttributesW(source.c_str(), FILE_ATTRIBUTE_READONLY);
        REQUIRE(CopyFileW(source.c_str(), native(disk.path("Café.bin")).c_str(), TRUE));
        SetFileAttributesW(source.c_str(), FILE_ATTRIBUTE_NORMAL);
        CHECK(GetLastError() == 0);
        CHECK(fs::file_size(disk.path("Café.bin")) == big.size());
        CHECK(mtime_ns(disk.path("Café.bin")) / 100 == mtime_ns(source) / 100);
        CHECK((read_file(disk.path("Café.bin")) == big));
        CHECK_FALSE(CopyFileW(source.c_str(), native(disk.path("Café.bin")).c_str(), TRUE));
        CHECK(GetLastError() == ERROR_FILE_EXISTS);
        settle(disk);
        CHECK((read_file(disk.path("Café.bin")) == big));  // from DATA this time

        {
            const auto file = CreateFileW(native(disk.path("FOLDER/A.TXT")).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
            alignas(FILE_NAME_INFO) std::byte space[1024]{};
            auto& name = *reinterpret_cast<FILE_NAME_INFO*>(space);
            CHECK(GetFileInformationByHandleEx(file, FileNameInfo, &name, sizeof(space)));
            CHECK(std::wstring(name.FileName, name.FileNameLength / sizeof(WCHAR)) == L"\\folder\\a.txt");
            CloseHandle(file);
        }

        // Like Notepad: the file is opened, written over, then cut.
        {
            std::fstream file(disk.path("folder/a.txt"), std::ios::binary | std::ios::in | std::ios::out);
            file << "new";
        }
        fs::resize_file(disk.path("folder/a.txt"), 3);
        CHECK(read_file(disk.path("folder/a.txt")) == "new");

        // Like Word: a temporary file takes the place of the document, which becomes a backup.
        write_file(disk.path("folder/new.tmp"), "version 3");
        REQUIRE(ReplaceFileW(native(disk.path("folder/a.txt")).c_str(), native(disk.path("folder/new.tmp")).c_str(),
                             native(disk.path("folder/backup.txt")).c_str(), 0, nullptr, nullptr));
        CHECK(read_file(disk.path("folder/a.txt")) == "version 3");
        CHECK(read_file(disk.path("folder/backup.txt")) == "new");

        fs::create_directories(disk.path("one/two"));
        CHECK(MoveFileExW(native(disk.path("folder/backup.txt")).c_str(), native(disk.path("one/two/b.txt")).c_str(), 0));
        write_file(disk.path("one/two/c.txt"), "c");
        CHECK(MoveFileExW(native(disk.path("one/two/c.txt")).c_str(), native(disk.path("one/two/b.txt")).c_str(), MOVEFILE_REPLACE_EXISTING));
        CHECK(read_file(disk.path("one/two/b.txt")) == "c");
        CHECK(MoveFileW(native(disk.path("one")).c_str(), native(disk.path("ONE")).c_str()));
        CHECK(names(disk.path("")) == std::vector<std::string>{"Café.bin", "ONE", "folder"});

        CHECK_FALSE(RemoveDirectoryW(native(disk.path("ONE/two")).c_str()));
        CHECK(GetLastError() == ERROR_DIR_NOT_EMPTY);
        CHECK(DeleteFileW(native(disk.path("ONE/two/b.txt")).c_str()));
        CHECK_FALSE(fs::exists(disk.path("ONE/two/b.txt")));
        CHECK(fs::remove_all(disk.path("ONE")) == 2);

        // Through a memory mapping, which writes late.
        {
            const auto file = CreateFileW(native(disk.path("mapped.bin")).c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
            REQUIRE(file != INVALID_HANDLE_VALUE);
            const auto mapping = CreateFileMappingW(file, nullptr, PAGE_READWRITE, 0, 100'000, nullptr);
            REQUIRE(mapping != nullptr);
            auto* view = static_cast<char*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 0));
            REQUIRE(view != nullptr);
            std::fill_n(view, 100'000, 'm');
            UnmapViewOfFile(view);
            CloseHandle(mapping);
            CloseHandle(file);
        }
        CHECK((read_file(disk.path("mapped.bin")) == std::string(100'000, 'm')));

        // More than the disk can hold: refused from the start, as Explorer asks for the whole size first.
        disk.mount->resize(20 * frame);
        {
            const auto file = CreateFileW(native(disk.path("huge.bin")).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            REQUIRE(file != INVALID_HANDLE_VALUE);
            LARGE_INTEGER size{};
            size.QuadPart = 30 * frame;
            CHECK(SetFilePointerEx(file, size, nullptr, FILE_BEGIN));
            CHECK_FALSE(SetEndOfFile(file));
            CHECK(GetLastError() == ERROR_DISK_FULL);
            CloseHandle(file);
        }
        CHECK_FALSE(fs::exists(disk.path("huge.bin")));
        settle(disk);
    }
    CHECK(machine.tree() == "/folder 0\n/folder/a.txt 9\n/Café.bin 5243003\n/mapped.bin 100000\n");
    const auto tree = machine.tree();
    machine.rebuild();
    CHECK(machine.tree() == tree);
    CHECK((machine.get("/Café.bin") == big));
    CHECK((machine.get("/mapped.bin") == std::string(100'000, 'm')));
}

TEST_CASE("disk: a folder renamed while a program has it open is still the one listed") {
    const Folder channels;
    Machine machine(channels);
    machine.put("x", "/folder/inside.txt");
    Disk disk(machine, channels, writing(machine));
    disk.core.start(disk.meta);
    const auto folder = CreateFileW(native(disk.path("folder")).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    REQUIRE(folder != INVALID_HANDLE_VALUE);
    const auto list = [&] {
        std::string out;
        alignas(FILE_ID_BOTH_DIR_INFO) std::byte space[4096]{};
        if (!GetFileInformationByHandleEx(folder, FileIdBothDirectoryRestartInfo, space, sizeof(space))) return out;
        for (const auto* at = space;;) {
            const auto& line = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(at);
            out += utf8(std::wstring(line.FileName, line.FileNameLength / sizeof(wchar_t))) + ' ';
            if (line.NextEntryOffset == 0) return out;
            at += line.NextEntryOffset;
        }
    };
    CHECK(list() == ". .. inside.txt ");
    fs::rename(disk.path("folder"), disk.path("renamed"));
    CHECK(list() == ". .. inside.txt ");
    fs::create_directory(disk.path("folder"));  // another one takes its name
    CHECK(list() == ". .. inside.txt ");
    CloseHandle(folder);
}

TEST_CASE("disk: a file still open at unmount is kept, unless Windows was to delete it") {
    const Folder channels;
    Machine machine(channels);
    std::vector<HANDLE> open;
    {
        Disk disk(machine, channels, writing(machine));
        for (const auto& [name, flags] : {std::pair{"recording.mkv", 0ul}, {"~$letter.docx", FILE_FLAG_DELETE_ON_CLOSE}}) {
            open.push_back(CreateFileW(native(disk.path(name)).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, flags, nullptr));
            DWORD written = 0;
            REQUIRE(WriteFile(open.back(), "content", 7, &written, nullptr));
        }
    }
    for (const auto file : open) CloseHandle(file);
    Disk disk(machine, channels, writing(machine));
    CHECK(names(disk.path("")) == std::vector<std::string>{"recording.mkv"});
    CHECK(read_file(disk.path("recording.mkv")) == "content");
}

TEST_CASE("disk: very old and very late dates stay as close as possible") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels, writing(machine));
    const auto local = machine.folder.path / "local.txt";
    for (const auto& file : {disk.path("a.txt"), local}) write_file(file, "a");
    const auto year_of = [&](int year) {
        SYSTEMTIME date{.wYear = static_cast<WORD>(year), .wMonth = 3, .wDay = 1};
        FILETIME time{};
        REQUIRE(SystemTimeToFileTime(&date, &time));
        for (const auto& file : {disk.path("a.txt"), local}) {
            const auto handle = CreateFileW(native(file).c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            REQUIRE(handle != INVALID_HANDLE_VALUE);
            CHECK(SetFileTime(handle, nullptr, nullptr, &time));
            CloseHandle(handle);
        }
        CHECK(mtime_ns(disk.path("a.txt")) / 100 == mtime_ns(local) / 100);  // "tgdisk put" agrees
        WIN32_FILE_ATTRIBUTE_DATA data{};
        REQUIRE(GetFileAttributesExW(native(disk.path("a.txt")).c_str(), GetFileExInfoStandard, &data));
        REQUIRE(FileTimeToSystemTime(&data.ftLastWriteTime, &date));
        return static_cast<int>(date.wYear);
    };
    CHECK(year_of(1601) == 1677);
    CHECK(year_of(1700) == 1700);
    CHECK(year_of(2027) == 2027);
    CHECK(year_of(2200) == 2200);
    CHECK(year_of(3000) == 2262);
    // Asks Windows not to touch the date any more: it is not a date.
    const auto before = mtime_ns(disk.path("a.txt"));
    const auto handle = CreateFileW(native(disk.path("a.txt")).c_str(), FILE_WRITE_ATTRIBUTES, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    const FILETIME keep{0xFFFFFFFF, 0xFFFFFFFF};
    CHECK(SetFileTime(handle, nullptr, nullptr, &keep));
    CloseHandle(handle);
    CHECK(mtime_ns(disk.path("a.txt")) == before);
}

TEST_CASE("disk: a date chosen by a program stays when it writes afterwards") {
    const Folder channels;
    Machine machine(channels);
    machine.put("original", "/old.txt");
    Disk disk(machine, channels, writing(machine));
    disk.core.start(disk.meta);
    const ULARGE_INTEGER chosen{.QuadPart = 126'000'000'000'000'000};  // in 2000
    const FILETIME date{chosen.LowPart, chosen.HighPart};
    const auto write = [&](const char* name, bool dated) {
        const auto file = CreateFileW(native(disk.path(name)).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, 0, nullptr);
        REQUIRE(file != INVALID_HANDLE_VALUE);
        if (dated) CHECK(SetFileTime(file, nullptr, nullptr, &date));
        DWORD count = 0;
        CHECK(WriteFile(file, "written", 7, &count, nullptr));
        CHECK(SetEndOfFile(file));
        CloseHandle(file);
        return mtime_ns(disk.path(name)) == from_filetime(126'000'000'000'000'000);
    };
    for (const auto* name : {"old.txt", "new.txt"}) {
        CHECK(write(name, true));
        settle(disk);
        CHECK(mtime_ns(disk.path(name)) == from_filetime(126'000'000'000'000'000));
        CHECK(read_file(disk.path(name)) == "written");
        CHECK_FALSE(write(name, false));
    }
}

TEST_CASE("disk: a file whose local copy has disappeared can still be deleted, renamed or saved again") {
    const Folder channels;
    Machine machine(channels);
    const auto options = writing(machine);
    Disk disk(machine, channels, options);  // never started: nothing is sent
    const auto away = machine.folder.path / "away";
    for (const auto* name : {"deleted.txt", "saved.txt", "kept.txt"}) write_file(disk.path(name), "content");
    fs::rename(options.staging(), away);
    fs::create_directories(options.staging());

    CHECK_THROWS(read_file(disk.path("kept.txt")));
    {
        std::ofstream file(disk.path("kept.txt"), std::ios::binary | std::ios::app);
        file << "more" << std::flush;
        CHECK_FALSE(file);  // what was there before would be lost
    }
    CHECK(DeleteFileW(native(disk.path("deleted.txt")).c_str()));
    CHECK(MoveFileW(native(disk.path("kept.txt")).c_str(), native(disk.path("renamed.txt")).c_str()));
    std::ofstream(disk.path("saved.txt"), std::ios::binary) << "again";
    CHECK(read_file(disk.path("saved.txt")) == "again");
    CHECK(names(disk.path("")) == std::vector<std::string>{"renamed.txt", "saved.txt"});

    for (const auto& copy : fs::directory_iterator(away)) fs::rename(copy, options.staging() / copy.path().filename());
    CHECK(read_file(disk.path("renamed.txt")) == "content");
    for (const auto* name : {"renamed.txt", "saved.txt"}) CHECK(DeleteFileW(native(disk.path(name)).c_str()));
    CHECK(options.limit->used == 0);
}

TEST_CASE("disk: several programs write at once") {
    const Folder channels;
    Machine machine(channels);
    std::vector<std::string> contents;
    for (int i = 0; i < 8; ++i) contents.push_back(random_content(frame / 2 + i * 100'000));
    {
        Disk disk(machine, channels, writing(machine));
        disk.core.start(disk.meta);
        std::vector<std::future<void>> writers;
        for (std::size_t i = 0; i < contents.size(); ++i)
            writers.push_back(std::async(std::launch::async, [&, i] {
                const auto folder = disk.path(std::to_string(i));
                fs::create_directory(folder);
                for (int file = 0; file < 5; ++file) write_file(folder / (std::to_string(file) + ".bin"), contents[i]);
                fs::remove(folder / "0.bin");
                fs::rename(folder / "1.bin", folder / "last.bin");
            }));
        for (auto& writer : writers) CHECK_NOTHROW(writer.get());
        settle(disk);
    }
    machine.rebuild();
    for (std::size_t i = 0; i < contents.size(); ++i) {
        CHECK(Index(machine.index_file).list(TgPath::parse('/' + std::to_string(i))).size() == 4);
        CHECK((machine.get('/' + std::to_string(i) + "/last.bin") == contents[i]));
    }
}

TEST_CASE("disk: a program that only asks to read can empty a file while opening it") {
    const Folder channels;
    Machine machine(channels);
    machine.put("sent", "/sent.txt");
    machine.put("sent", "/kept.txt");
    {
        Disk disk(machine, channels, writing(machine));
        disk.core.start(disk.meta);
        write_file(disk.path("new.txt"), "new");
        for (const auto* name : {"sent.txt", "new.txt"}) {
            CHECK(open_error(disk.path(name), GENERIC_READ, CREATE_ALWAYS) == 0);
            CHECK(read_file(disk.path(name)).empty());
        }
        // The program keeps its file open, and sees what another one writes to it.
        const auto reader = CreateFileW(native(disk.path("sent.txt")).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                        nullptr, CREATE_ALWAYS, 0, nullptr);
        REQUIRE(reader != INVALID_HANDLE_VALUE);
        std::ofstream(disk.path("sent.txt"), std::ios::binary | std::ios::app) << "more";
        char text[8]{};
        DWORD count = 0;
        CHECK(ReadFile(reader, text, sizeof(text), &count, nullptr));
        CHECK(std::string(text, count) == "more");
        CloseHandle(reader);
        settle(disk);
    }
    CHECK(machine.get("/sent.txt") == "more");
    CHECK(machine.get("/new.txt").empty());

    const Disk read_only(machine, channels);
    CHECK(open_error(read_only.path("kept.txt"), GENERIC_READ, CREATE_ALWAYS) != 0);
    CHECK(read_file(read_only.path("kept.txt")) == "sent");
}

TEST_CASE("disk: Windows never keeps an old size") {
    const Folder channels;
    Machine machine(channels);
    Disk disk(machine, channels, writing(machine));
    write_file(disk.path("a.txt"), "one");
    const auto file = CreateFileW(native(disk.path("a.txt")).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  nullptr, OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER size{};
    CHECK((GetFileSizeEx(file, &size) && size.QuadPart == 3));
    // A change Windows has not seen, as when it comes before the end of an opening. With the old size, a program that adds to
    // the file would write over its end.
    const auto handle = disk.core.open(TgPath::parse("/a.txt"), OpenMode::write);
    REQUIRE(handle);
    CHECK(disk.core.write(*handle, std::nullopt, std::as_bytes(std::span("two", 3))));
    CHECK((GetFileSizeEx(file, &size) && size.QuadPart == 6));
    disk.core.close(*handle);
    CloseHandle(file);
}
