#include "platform/platform.hpp"

#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <system_error>

#include <windows.h>

#include <aclapi.h>

#include "core/types.hpp"

namespace fs = std::filesystem;

namespace tgfs {
namespace {

fs::path folder(const char* variable) {
    const char* value = std::getenv(variable);
    if (!value || !*value) throw Error(std::format("la variable d'environnement {} n'est pas définie", variable));
    return value;
}

}  // namespace

Folders default_folders() {
    const auto local = folder("LOCALAPPDATA") / "TgFS";
    return {folder("APPDATA") / "TgFS", local / "data", local / "cache", "T:"};
}

ProcessLock::ProcessLock(const fs::path& file) {
    const HANDLE handle =
        CreateFileW(file.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_SHARING_VIOLATION)
            throw Error("ce dossier de données est déjà utilisé par une autre commande tgfs, ou par le disque monté (« tgfs unmount »)");
        throw std::system_error(static_cast<int>(code), std::system_category(), utf8(file));
    }
    handle_ = reinterpret_cast<std::intptr_t>(handle);
}

ProcessLock::~ProcessLock() { CloseHandle(reinterpret_cast<HANDLE>(handle_)); }

void make_private(const fs::path& folder) {
    alignas(TOKEN_USER) std::byte user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE];
    DWORD size = 0;
    bool done = GetTokenInformation(GetCurrentProcessToken(), TokenUser, user, sizeof(user), &size);
    PACL acl = nullptr;
    if (done) {
        EXPLICIT_ACCESSW access{GENERIC_ALL, SET_ACCESS, SUB_CONTAINERS_AND_OBJECTS_INHERIT, {}};
        BuildTrusteeWithSidW(&access.Trustee, reinterpret_cast<TOKEN_USER*>(user)->User.Sid);
        // « Protected » : rien n'est hérité du dossier parent.
        done = SetEntriesInAclW(1, &access, nullptr, &acl) == ERROR_SUCCESS &&
               SetNamedSecurityInfoW(const_cast<wchar_t*>(folder.c_str()), SE_FILE_OBJECT,
                                     DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr, nullptr,
                                     acl, nullptr) == ERROR_SUCCESS;
        LocalFree(acl);
    }
    if (!done) throw Error(std::format("impossible de réserver {} à l'utilisateur", utf8(folder)));
}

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
    // Les arguments sont des options et des chemins : ni guillemet, ni antislash final, donc rien à échapper.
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
    if (secret && GetConsoleMode(input, &mode)) {
        wchar_t buffer[1024];
        DWORD length = 0;
        SetConsoleMode(input, mode & ~static_cast<DWORD>(ENABLE_ECHO_INPUT));
        const BOOL done = ReadConsoleW(input, buffer, static_cast<DWORD>(std::size(buffer)), &length, nullptr);
        SetConsoleMode(input, mode);
        std::cerr << '\n';
        if (!done || length == 0) throw Error("saisie interrompue");
        line = utf8(std::wstring(buffer, length));  // fs::path fait la conversion vers UTF-8
        line.erase(line.find_last_not_of("\r\n") + 1);
        return line;
    }
    std::getline(std::cin, line);
    if (!std::cin) throw Error("saisie interrompue");
    return line;
}

std::string utf8(const fs::path& path) {
    const auto text = path.u8string();
    return {text.begin(), text.end()};
}

std::int64_t mtime_ns(const fs::path& file) {
    const auto time = fs::last_write_time(file);
    // Dixièmes de microseconde depuis 1601, comme FILETIME.
    return (time.time_since_epoch().count() - 116'444'736'000'000'000) * 100;
}

std::string read_file(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string content{std::istreambuf_iterator<char>(in), {}};
    if (!in) throw Error(std::format("lecture impossible : {}", utf8(file)));
    return content;
}

void write_file(const fs::path& file, std::string_view content) {
    auto temporary = file;
    temporary += ".tmp";
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) throw Error(std::format("écriture impossible : {}", utf8(temporary)));
    fs::rename(temporary, file);
}

}  // namespace tgfs
