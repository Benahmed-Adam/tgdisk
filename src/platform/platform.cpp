#include "platform/platform.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <system_error>

#include <windows.h>

#include <aclapi.h>
#include <dpapi.h>
#include <winioctl.h>

namespace fs = std::filesystem;

namespace tgdisk {
namespace {

fs::path folder(const char* variable) {
    const char* value = std::getenv(variable);
    if (!value || !*value) throw Error(std::format("environment variable {} is not set", variable));
    return value;
}

}  // namespace

Folders default_folders() {
    const auto local = folder("LOCALAPPDATA") / "tgdisk";
    return {folder("APPDATA") / "tgdisk", local / "data", local / "cache"};
}

ProcessLock::ProcessLock(const fs::path& file) {
    const HANDLE handle =
        CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_SHARING_VIOLATION)
            throw Error("this data folder is already used by another tgdisk command, or by the mounted disk (\"tgdisk unmount\")");
        throw std::system_error(static_cast<int>(code), std::system_category(), utf8(file));
    }
    handle_ = reinterpret_cast<std::intptr_t>(handle);
}

ProcessLock::~ProcessLock() { CloseHandle(reinterpret_cast<HANDLE>(handle_)); }

namespace {

[[noreturn]] void fail(const char* what) {
    const auto code = GetLastError();
    throw std::system_error(static_cast<int>(code), std::system_category(), what);
}

HANDLE native(std::intptr_t handle) { return reinterpret_cast<HANDLE>(handle); }

OVERLAPPED at(std::uint64_t offset) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    return position;
}

constexpr std::size_t largest_transfer = 64 << 20;  // a DWORD would limit it to 4 GB

}  // namespace

LocalFile::LocalFile(const fs::path& file, bool create) {
    const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ | GENERIC_WRITE,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      create ? CREATE_NEW : OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) fail("staging file");
    handle_ = reinterpret_cast<std::intptr_t>(handle);
}

LocalFile::~LocalFile() {
    if (handle_ != -1) CloseHandle(native(handle_));
}

std::size_t LocalFile::read(std::uint64_t offset, std::span<std::byte> out) const {
    std::size_t done = 0;
    while (done < out.size()) {
        auto position = at(offset + done);
        DWORD count = 0;
        const auto size = static_cast<DWORD>(std::min(out.size() - done, largest_transfer));
        if (!ReadFile(native(handle_), out.data() + done, size, &count, &position)) {
            if (GetLastError() == ERROR_HANDLE_EOF) break;
            fail("reading the staging file");
        }
        if (count == 0) break;
        done += count;
    }
    return done;
}

void LocalFile::write(std::uint64_t offset, View bytes) {
    while (!bytes.empty()) {
        auto position = at(offset);
        DWORD count = 0;
        const auto size = static_cast<DWORD>(std::min(bytes.size(), largest_transfer));
        if (!WriteFile(native(handle_), bytes.data(), size, &count, &position)) fail("writing the staging file");
        bytes = bytes.subspan(count);
        offset += count;
    }
}

void LocalFile::resize(std::uint64_t size) {
    FILE_END_OF_FILE_INFO end{};
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(native(handle_), FileEndOfFileInfo, &end, sizeof(end))) fail("resizing the staging file");
}

void LocalFile::make_sparse() {
    DWORD ignored = 0;
    DeviceIoControl(native(handle_), FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &ignored, nullptr);
}

void LocalFile::flush() {
    if (!FlushFileBuffers(native(handle_))) fail("flushing the staging file");
}

std::uint64_t LocalFile::size() const {
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(native(handle_), &size)) fail("staging file");
    return static_cast<std::uint64_t>(size.QuadPart);
}

std::optional<std::uint64_t> LocalFile::written() const {
    const auto whole = size();
    if (whole <= 4096) {
        // NTFS keeps a tiny file in its own table, and then counts all of it as written.
        Bytes content(static_cast<std::size_t>(whole));
        read(0, content);
        if (std::ranges::all_of(content, [](std::byte byte) { return byte == std::byte{}; })) return 0;
    }
    FILE_REGION_INPUT asked{0, static_cast<LONGLONG>(whole), FILE_REGION_USAGE_VALID_CACHED_DATA};
    struct {
        FILE_REGION_OUTPUT regions;
        FILE_REGION_INFO second;  // what was never written
    } answer{};
    DWORD count = 0;
    if (!DeviceIoControl(native(handle_), FSCTL_QUERY_FILE_REGIONS, &asked, sizeof(asked), &answer, sizeof(answer), &count, nullptr))
        return std::nullopt;
    const auto& first = answer.regions.Region[0];
    return first.Usage == FILE_REGION_USAGE_VALID_CACHED_DATA ? static_cast<std::uint64_t>(first.Length) : 0;
}

Id machine_id(const fs::path& data_dir) {
    const auto file = data_dir / "machine_id";
    if (!fs::exists(file)) write_file(file, hex(random_id()));
    const auto id = parse_id(read_file(file));
    if (!id) throw Error(std::format("{} is damaged", utf8(file)));
    return *id;
}

void make_private(const fs::path& folder) {
    alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    bool done = GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size);
    PACL acl = nullptr;
    if (done) {
        EXPLICIT_ACCESSW access{GENERIC_ALL, SET_ACCESS, SUB_CONTAINERS_AND_OBJECTS_INHERIT, {}};
        BuildTrusteeWithSidW(&access.Trustee, reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
        // "Protected": nothing is inherited from the parent folder.
        done = SetEntriesInAclW(1, &access, nullptr, &acl) == ERROR_SUCCESS &&
               SetNamedSecurityInfoW(const_cast<wchar_t*>(folder.c_str()), SE_FILE_OBJECT,
                                     DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                     acl, nullptr) == ERROR_SUCCESS;
        LocalFree(acl);
    }
    if (!done) throw Error(std::format("cannot reserve {} for the user", utf8(folder)));
}

namespace {

Bytes convert(View in, bool protect) {
    DATA_BLOB from{static_cast<DWORD>(in.size()), reinterpret_cast<BYTE*>(const_cast<std::byte*>(in.data()))}, to{};
    const auto done = protect ? CryptProtectData(&from, L"tgdisk", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &to)
                              : CryptUnprotectData(&from, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &to);
    if (!done) fail("key protected by Windows");
    const auto* data = reinterpret_cast<const std::byte*>(to.pbData);
    Bytes out(data, data + to.cbData);
    SecureZeroMemory(to.pbData, to.cbData);
    LocalFree(to.pbData);
    return out;
}

}  // namespace

Bytes protect(View secret) { return convert(secret, true); }

Bytes unprotect(View protected_secret) { return convert(protected_secret, false); }

bool letter_in_use(char letter) { return (GetLogicalDrives() >> ((letter | 0x20) - 'a') & 1) != 0; }

bool is_elevated() {
    TOKEN_ELEVATION elevation{};
    DWORD size = 0;
    return GetTokenInformation(GetCurrentProcessToken(), TokenElevation, &elevation, sizeof(elevation), &size) &&
           elevation.TokenIsElevated != 0;
}

fs::path program_folder() {
    std::wstring path(32768, L'\0');
    path.resize(GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
    return fs::path(path).parent_path();
}

bool start_background(const fs::path& program, const std::vector<std::string>& arguments, const fs::path& folder,
                      const std::function<bool()>& ready) {
    // The arguments are options and paths: no quote, no trailing backslash, hence nothing to escape.
    auto line = std::format(L"\"{}\"", program.wstring());
    for (const auto& argument : arguments) line += std::format(L" \"{}\"", fs::path(argument).wstring());
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, FALSE, DETACHED_PROCESS, nullptr, folder.c_str(),
                        &startup, &process))
        throw std::system_error(static_cast<int>(GetLastError()), std::system_category(), utf8(program));
    CloseHandle(process.hThread);
    bool done = false;
    while (!(done = ready()) && WaitForSingleObject(process.hProcess, 50) == WAIT_TIMEOUT) {
    }
    CloseHandle(process.hProcess);
    return done;
}

std::string read_line(bool secret) {
    std::string line;
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode = 0;
    // std::cin would receive accented letters in an older encoding than UTF-8.
    if (GetConsoleMode(input, &mode)) {
        wchar_t buffer[1024];
        DWORD length = 0;
        if (secret) SetConsoleMode(input, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
        const BOOL done = ReadConsoleW(input, buffer, static_cast<DWORD>(std::size(buffer)), &length, nullptr);
        if (secret) {
            SetConsoleMode(input, mode);
            std::cerr << '\n';
        }
        if (!done || length == 0 || buffer[0] == 0x1A) throw Error("input interrupted");  // 0x1A: Ctrl+Z
        line = utf8(std::wstring(buffer, length));  // fs::path converts to UTF-8
        line.erase(line.find_last_not_of("\r\n") + 1);
        return line;
    }
    std::getline(std::cin, line);
    if (!std::cin) throw Error("input interrupted");
    return line;
}

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

std::string local_time(std::int64_t time_ns) {
    const std::time_t seconds = time_ns / 1'000'000'000;
    std::tm time{};
    char text[32] = "?";
    if (localtime_s(&time, &seconds) == 0) std::strftime(text, sizeof(text), "%Y-%m-%d %H:%M", &time);
    return text;
}

std::int64_t mtime_ns(const fs::path& file) {
    return from_filetime(fs::last_write_time(file).time_since_epoch().count());
}

std::int64_t from_filetime(std::int64_t time) {
    constexpr auto furthest = std::numeric_limits<std::int64_t>::max() / 100;
    return std::clamp(time - 116'444'736'000'000'000, -furthest, furthest) * 100;
}

std::string read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string content{std::istreambuf_iterator<char>(in), {}};
    if (!in) throw Error(std::format("cannot read {}", utf8(file)));
    return content;
}

void write_file(const fs::path& file, std::string_view content, bool durable) {
    auto temporary = file;
    temporary += ".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) throw Error(std::format("cannot write {}", utf8(temporary)));
    // Windows may otherwise rename the file before its contents reach the drive.
    if (durable) LocalFile(temporary, false).flush();
    fs::rename(temporary, file);
}

bool rename_if_free(const fs::path& from, const fs::path& to) {
    if (MoveFileExW(from.c_str(), to.c_str(), 0)) return true;
    const auto code = GetLastError();
    if (code == ERROR_ALREADY_EXISTS) return false;
    throw std::system_error(static_cast<int>(code), std::system_category(), std::format("renaming {}", utf8(from)));
}

}  // namespace tgdisk
