// The icon next to the clock and its window. Every change goes through tgdisk.exe, which has the checks: nothing here talks to
// Telegram or writes to a disk.
#include <CLI/CLI.hpp>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <format>
#include <mutex>
#include <optional>
#include <set>
#include <thread>

#include <windows.h>

#include <commctrl.h>
#include <shellapi.h>

#include "codec/cipher.hpp"
#include "core/config.hpp"
#include "index/index.hpp"
#include "panel.hpp"
#include "platform/local_socket.hpp"
#include "platform/platform.hpp"
#include "resource.h"
#include "transport/encrypted_store.hpp"

namespace fs = std::filesystem;
using namespace tgdisk;

namespace {

constexpr auto window_class = L"tgdiskw";
constexpr UINT message_icon = WM_APP, message_snapshot = WM_APP + 1, message_done = WM_APP + 2, message_show = WM_APP + 3,
               message_quit = WM_APP + 4, message_columns = WM_APP + 5;

struct Usage {
    std::string used;
    std::size_t unsent = 0;
};

// Everything shown, read by the background thread.
struct Snapshot {
    std::string error;
    Config config;
    std::optional<Status> status;  // empty: nothing is mounted
    std::map<std::string, Usage> usage;  // by name, while nothing is mounted
    std::set<std::string> locked;        // names of the encrypted disks whose key is not here
};

// Drive, name, used, size, encrypted, state.
constexpr int column_count = 6;
using Row = std::array<std::wstring, column_count>;

struct Job {
    std::string title;
    std::function<Outcome()> work;
    bool show_output = false;
};

struct Done {
    Job job;
    Outcome outcome;
};

fs::path config_file;
std::vector<std::string> options;  // --config and --local-store, given back to tgdisk.exe

HWND window;
Snapshot shown;
std::vector<Row> rows;
std::map<std::string, std::string> notified;  // last problem shown for each letter
std::string busy;                             // title of the job in progress
bool quit_when_done = false;
bool updating = false;  // the list is being filled: its selection means nothing

std::mutex mutex;  // guards `next_job`
std::condition_variable wake;
std::optional<Job> next_job;

std::wstring wide(const std::string& text) { return fs::path(text).wstring(); }
HWND control(int id) { return GetDlgItem(window, id); }

fs::path folder_of(const Config& config, const DiskConfig& disk) { return config.data_dir / "disks" / fs::path(disk.name); }

// ---- Commands

std::wstring command_line(const std::vector<std::string>& arguments) {
    // Names, sizes, letters and paths with forward slashes: nothing to escape.
    auto line = std::format(L"\"{}\"", (program_folder() / "tgdisk.exe").wstring());
    for (const auto& list : {options, arguments})
        for (const auto& argument : list) line += std::format(L" \"{}\"", wide(argument));
    return line;
}

// Runs tgdisk.exe without a window, and waits for its end.
Outcome run_command(const std::vector<std::string>& arguments, const std::string& input) {
    SECURITY_ATTRIBUTES inherited{sizeof(inherited), nullptr, TRUE};
    HANDLE input_read, input_write, output_read, output_write;
    if (!CreatePipe(&input_read, &input_write, &inherited, 0)) return {false, "no pipe"};
    if (!CreatePipe(&output_read, &output_write, &inherited, 0)) {
        CloseHandle(input_read);
        CloseHandle(input_write);
        return {false, "no pipe"};
    }
    SetHandleInformation(input_write, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(output_read, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = input_read;
    startup.hStdOutput = startup.hStdError = output_write;
    PROCESS_INFORMATION process{};
    auto line = command_line(arguments);
    const bool started = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup,
                                        &process);
    CloseHandle(input_read);
    CloseHandle(output_write);
    Outcome outcome;
    DWORD count = 0;
    if (started) {
        WriteFile(input_write, input.data(), static_cast<DWORD>(input.size()), &count, nullptr);
        CloseHandle(input_write);
        for (char buffer[4096]; ReadFile(output_read, buffer, sizeof(buffer), &count, nullptr) && count > 0;)
            outcome.output.append(buffer, count);
        WaitForSingleObject(process.hProcess, INFINITE);
        DWORD code = 1;
        GetExitCodeProcess(process.hProcess, &code);
        outcome.done = code == 0;
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
    } else {
        CloseHandle(input_write);
        outcome.output = "tgdisk.exe cannot be started. Install tgdisk again.";
    }
    CloseHandle(output_read);
    std::erase(outcome.output, '\r');
    return outcome;
}

// ---- Background thread

Usage usage(const Config& config, const DiskConfig& disk) {
    const auto file = folder_of(config, disk) / "index.db";
    if (!fs::exists(file)) return {"?"};
    Index index(file);
    return {size_text(index.total_size()), index.staged().size()};
}

Snapshot take_snapshot(const Snapshot& before) {
    Snapshot snapshot;
    try {
        snapshot.config = load_config(config_file);
        for (const auto& disk : snapshot.config.disks)
            if (disk.encrypted && !saved_key(folder_of(snapshot.config, disk))) snapshot.locked.insert(disk.name);
        if (const auto answer = ask_server(snapshot.config.data_dir / "run" / "tgdiskd.sock", "status")) {
            snapshot.status = parse_status(*answer);
            return snapshot;
        }
        // shortcut: read once while nothing is mounted, so as not to hold the index when a command of a terminal deletes it. What
        // such a command changes shows at the next mount.
        for (const auto& disk : snapshot.config.disks) {
            const auto known = before.usage.find(disk.name);
            snapshot.usage[disk.name] = known != before.usage.end() ? known->second : usage(snapshot.config, disk);
        }
    } catch (const std::exception& error) {
        snapshot.error = error.what();
    }
    return snapshot;
}

template <class T>
void post(UINT message, T value) {
    auto* copy = new T(std::move(value));
    if (!PostMessageW(window, message, 0, reinterpret_cast<LPARAM>(copy))) delete copy;
}

void work() {
    Snapshot last;
    for (;;) {
        last = take_snapshot(last);
        post(message_snapshot, last);
        std::unique_lock lock(mutex);
        if (!wake.wait_for(lock, std::chrono::seconds(3), [] { return next_job.has_value(); })) continue;
        Job job = *std::exchange(next_job, {});
        lock.unlock();
        auto outcome = job.work();
        last = take_snapshot({});
        post(message_snapshot, last);
        post(message_done, Done{std::move(job), std::move(outcome)});
    }
}

// ---- Window

void update_buttons();
void update_details();

void start(Job job) {
    busy = job.title;
    {
        const std::lock_guard lock(mutex);
        next_job = std::move(job);
    }
    wake.notify_one();
    update_buttons();
    update_details();
}

const DiskConfig* selected() {
    const auto row = ListView_GetNextItem(control(ID_LIST), -1, LVNI_SELECTED);
    return row >= 0 && row < static_cast<int>(shown.config.disks.size()) ? &shown.config.disks[row] : nullptr;
}

const DiskStatus* status_of(const DiskConfig& disk) {
    if (!shown.status) return nullptr;
    const auto found = shown.status->disks.find(disk.letter);
    return found == shown.status->disks.end() ? nullptr : &found->second;
}

Row row_of(const DiskConfig& disk) {
    std::string used = "?", state = "Not mounted";
    if (const auto* status = status_of(disk)) {
        if (status->mounted) {
            used = status->used;
            state = status->read_only          ? "Read-only"
                    : !status->waiting.empty() ? "Sending"
                                               : "Mounted";
            if (status->read_only && shown.status->connection == "connecting") state = "Connecting";
        }
    } else if (const auto found = shown.usage.find(disk.name); found != shown.usage.end()) {
        used = found->second.used;
        if (found->second.unsent > 0) state = "Files to send";
    }
    if (shown.locked.contains(disk.name)) state = "Locked";
    return {wide(disk.letter), wide(disk.name), wide(used), wide(size_text(disk.size)), disk.encrypted ? L"Yes" : L"No", wide(state)};
}

void update_list() {
    const auto list = control(ID_LIST);
    const auto& disks = shown.config.disks;
    std::vector<Row> fresh;
    for (const auto& disk : disks) fresh.push_back(row_of(disk));
    if (fresh == rows) return;
    // The selection follows the disk, not its position.
    const auto row = ListView_GetNextItem(list, -1, LVNI_SELECTED);
    const auto name = row >= 0 && row < static_cast<int>(rows.size()) ? rows[row][1] : L"";
    rows = std::move(fresh);
    updating = true;
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(list);
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        LVITEMW item{};
        item.mask = LVIF_TEXT;
        item.iItem = i;
        item.pszText = rows[i][0].data();
        ListView_InsertItem(list, &item);
        for (int column = 1; column < column_count; ++column) ListView_SetItemText(list, i, column, rows[i][column].data());
        if (rows[i][1] == name || (name.empty() && i == 0))
            ListView_SetItemState(list, i, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
    }
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
    updating = false;
}

void update_details() {
    std::string text;
    if (!busy.empty()) {
        text = busy + "...";
    } else if (!shown.error.empty()) {
        text = shown.error;
    } else if (shown.config.disks.empty()) {
        text = "No disk yet. Log in to Telegram first, then create a disk.";
    } else {
        text = shown.status ? std::format("Telegram: {}. Cache: {}", shown.status->connection, shown.status->cache)
                            : "The disks are not mounted.";
        for (const auto& disk : shown.config.disks) {
            if (shown.locked.contains(disk.name)) {
                text += std::format("\n{}: its key is not on this computer. Choose \"Unlock\" and type its passphrase", disk.name);
            } else if (const auto* status = status_of(disk)) {
                if (!status->waiting.empty()) text += std::format("\n{}: {} not on Telegram yet", disk.name, status->waiting);
                if (!status->problem.empty()) text += std::format("\n{}: {}", disk.name, status->problem);
            } else if (const auto found = shown.usage.find(disk.name); found != shown.usage.end() && found->second.unsent > 0) {
                text += std::format("\n{}: {} file{} not on Telegram yet, sent once mounted", disk.name, found->second.unsent,
                                    found->second.unsent == 1 ? "" : "s");
            }
        }
        if (shown.status && !shown.status->others.empty()) text += '\n' + shown.status->others;
    }
    wchar_t now[2048];
    GetDlgItemTextW(window, ID_DETAILS, now, static_cast<int>(std::size(now)));
    if (const auto fresh = wide(text); fresh != now) SetDlgItemTextW(window, ID_DETAILS, fresh.c_str());
}

void update_buttons() {
    const bool idle = busy.empty();
    const auto* disk = selected();
    const auto* status = disk ? status_of(*disk) : nullptr;
    const bool locked = disk && shown.locked.contains(disk->name);
    const std::pair<int, bool> states[] = {{ID_CREATE, idle && shown.error.empty()},
                                           {ID_CHANGE, idle && disk},
                                           {ID_DELETE, idle && disk},
                                           {ID_CLEAN, idle && disk},
                                           {ID_RESTORE, idle && disk},
                                           {ID_TAKEOVER, idle && status && status->other_writer},
                                           {ID_LOGIN, idle},
                                           {ID_OPEN, idle && (locked || (status && status->mounted))},
                                           {ID_MOUNT, idle && !shown.config.disks.empty()}};
    const auto focus = GetFocus();
    for (const auto& [id, enabled] : states) EnableWindow(control(id), enabled);
    // A disabled button that keeps the focus would leave the keyboard without effect.
    if (focus && !IsWindowEnabled(focus) && IsChild(window, focus)) SetFocus(control(ID_LIST));
    SetDlgItemTextW(window, ID_OPEN, locked ? L"&Unlock..." : L"&Open in Explorer");
    SetDlgItemTextW(window, ID_MOUNT, shown.status ? L"Un&mount" : L"&Mount");
    const auto progress = control(ID_PROGRESS);
    SendMessageW(progress, PBM_SETMARQUEE, !idle, 0);
    ShowWindow(progress, idle ? SW_HIDE : SW_SHOW);
}

void set_columns() {
    const auto list = control(ID_LIST);
    RECT area;
    GetClientRect(list, &area);
    constexpr int percent[column_count] = {9, 29, 14, 14, 14, 20};
    for (int i = 0; i < column_count; ++i) ListView_SetColumnWidth(list, i, area.right * percent[i] / 100);
}

void show_window() {
    ShowWindow(window, IsIconic(window) ? SW_RESTORE : SW_SHOW);
    SetForegroundWindow(window);
}

// True if `button` was chosen. Without it, the box only informs.
bool dialog(const std::string& title, const std::string& text, const wchar_t* button, PCWSTR icon) {
    TASKDIALOGCONFIG config{};
    config.cbSize = sizeof(config);
    config.hwndParent = window;
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW | TDF_SIZE_TO_CONTENT;
    config.pszWindowTitle = L"tgdisk";
    config.pszMainIcon = icon;
    const auto wide_title = wide(title), wide_text = wide(text);
    config.pszMainInstruction = wide_title.c_str();
    config.pszContent = wide_text.c_str();
    const TASKDIALOG_BUTTON buttons[] = {{IDOK, button}, {IDCANCEL, L"Cancel"}};
    if (button) {
        config.pButtons = buttons;
        config.cButtons = 2;
        config.nDefaultButton = IDCANCEL;
    } else {
        config.dwCommonButtons = TDCBF_OK_BUTTON;
    }
    int pressed = IDCANCEL;
    TaskDialogIndirect(&config, &pressed, nullptr, nullptr);
    return pressed == IDOK;
}

// Changing a disk unmounts them all: what is open on them must be closed first.
std::string unmount_notice() {
    return shown.status ? "\n\nThe disks are unmounted for a moment: close the files open on them first." : "";
}

// ---- Icon

NOTIFYICONDATAW icon_data() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = window;
    data.uID = 1;
    return data;
}

void update_icon(DWORD action = NIM_MODIFY) {
    auto data = icon_data();
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    data.uCallbackMessage = message_icon;
    static std::map<int, HICON> icons;
    auto& icon = icons[shown.status ? ICON_ON : ICON_OFF];
    if (!icon) LoadIconMetric(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(shown.status ? ICON_ON : ICON_OFF), LIM_SMALL, &icon);
    data.hIcon = icon;
    std::string tip = "tgdisk: ";
    if (!busy.empty()) tip += busy;
    else if (!shown.status) tip += "disks not mounted";
    else {
        tip += shown.status->connection;
        for (const auto& [letter, disk] : shown.status->disks)
            if (!disk.waiting.empty()) tip += std::format("\n{} to send: {}", letter, disk.waiting);
    }
    wcsncpy_s(data.szTip, wide(tip).c_str(), _TRUNCATE);
    Shell_NotifyIconW(action, &data);
    if (action == NIM_ADD) {
        data.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &data);
    }
}

void notify(const std::string& title, const std::string& text) {
    auto data = icon_data();
    data.uFlags = NIF_INFO;
    data.dwInfoFlags = NIIF_WARNING;
    wcsncpy_s(data.szInfoTitle, wide(title).c_str(), _TRUNCATE);
    wcsncpy_s(data.szInfo, wide(text).c_str(), _TRUNCATE);
    Shell_NotifyIconW(NIM_MODIFY, &data);
}

// Each new problem once, when the window is not there to show it.
void notify_problems() {
    std::map<std::string, std::string> problems;
    if (shown.status)
        for (const auto& [letter, disk] : shown.status->disks)
            if (!disk.problem.empty()) problems[letter] = disk.problem;
    if (!IsWindowVisible(window))
        for (const auto& [letter, problem] : problems)
            if (const auto known = notified.find(letter); known == notified.end() || known->second != problem)
                notify("Disk " + letter, problem);
    notified = std::move(problems);
}

[[noreturn]] void leave() {
    auto data = icon_data();
    Shell_NotifyIconW(NIM_DELETE, &data);
    ExitProcess(0);  // without waiting for the background thread, which only reads when no job is in progress
}

void open_disk(const DiskConfig& disk) {
    ShellExecuteW(window, L"open", wide(disk.letter + "\\").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void show_menu(int x, int y) {
    const auto menu = CreatePopupMenu();
    AppendMenuW(menu, MF_STRING, ID_SHOW, L"&Open tgdisk");
    SetMenuDefaultItem(menu, ID_SHOW, FALSE);
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    const auto& disks = shown.config.disks;
    for (std::size_t i = 0; i < disks.size(); ++i) {
        const auto* status = status_of(disks[i]);
        std::string name;
        for (const char c : disks[i].name) name += c == '&' ? "&&" : std::string(1, c);  // a single one underlines the next letter
        AppendMenuW(menu, status && status->mounted ? MF_STRING : MF_STRING | MF_GRAYED, ID_FIRST_DISK + i,
                    wide(std::format("{}  {}", disks[i].letter, name)).c_str());
    }
    if (!disks.empty()) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, busy.empty() && !disks.empty() ? MF_STRING : MF_STRING | MF_GRAYED, ID_MOUNT,
                shown.status ? L"Un&mount the disks" : L"&Mount the disks");
    AppendMenuW(menu, busy.empty() ? MF_STRING : MF_STRING | MF_GRAYED, ID_EXIT,
                shown.status ? L"E&xit (the disks stay mounted)" : L"E&xit");
    SetForegroundWindow(window);  // otherwise the menu would stay after a click elsewhere
    TrackPopupMenuEx(menu, TPM_RIGHTBUTTON, x, y, window, nullptr);
    DestroyMenu(menu);
}

// ---- Actions

std::string text_of(HWND box, int id) {
    wchar_t buffer[256];
    GetDlgItemTextW(box, id, buffer, static_cast<int>(std::size(buffer)));
    return utf8(fs::path(buffer));
}

struct Form {
    DiskConfig disk;
    bool create;
};

INT_PTR CALLBACK form_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam) {
    constexpr const wchar_t* units[] = {L"MB", L"GB", L"TB"};
    auto* form = reinterpret_cast<Form*>(GetWindowLongPtrW(box, DWLP_USER));
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(box, DWLP_USER, lparam);
        form = reinterpret_cast<Form*>(lparam);
        SetWindowTextW(box, form->create ? L"New disk" : L"Change a disk");
        SetDlgItemTextW(box, IDOK, form->create ? L"Create" : L"Change");
        SetDlgItemTextW(box, ID_NAME, wide(form->disk.name).c_str());
        SendDlgItemMessageW(box, ID_NAME, EM_LIMITTEXT, 32, 0);
        EnableWindow(GetDlgItem(box, ID_NAME), form->create);
        CheckDlgButton(box, ID_ENCRYPT, form->disk.encrypted ? BST_CHECKED : BST_UNCHECKED);
        // Encrypted or not, for good: only the passphrase can change, and a locked disk first needs the current one.
        ShowWindow(GetDlgItem(box, ID_ENCRYPT), form->create ? SW_SHOW : SW_HIDE);
        ShowWindow(GetDlgItem(box, ID_NEW_PASSPHRASE), !form->create && form->disk.encrypted ? SW_SHOW : SW_HIDE);
        EnableWindow(GetDlgItem(box, ID_NEW_PASSPHRASE), !shown.locked.contains(form->disk.name));
        for (const auto* unit : units) SendDlgItemMessageW(box, ID_UNIT, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(unit));
        const auto size = exact_size(form->disk.size);
        const auto digits = size.find_first_not_of("0123456789");
        SetDlgItemTextW(box, ID_SIZE, wide(size.substr(0, digits)).c_str());
        SendDlgItemMessageW(box, ID_SIZE, EM_LIMITTEXT, 7, 0);
        SendDlgItemMessageW(box, ID_UNIT, CB_SETCURSEL, std::string_view("MGT").find(size[digits]), 0);
        // Only the letters that are free, and the current one. T first, as in "Telegram".
        const auto& current = form->disk.letter;
        const auto& disks = shown.config.disks;
        int chosen = -1;
        char best = 0;
        for (char letter = 'D'; letter <= 'Z'; ++letter) {
            const std::string text{letter, ':'};
            const bool taken = letter_in_use(letter) || std::ranges::find(disks, text, &DiskConfig::letter) != disks.end();
            if (taken && text != current) continue;
            const auto row = SendDlgItemMessageW(box, ID_LETTER, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wide(text).c_str()));
            if (current.empty() ? best == 0 || (letter >= 'T' && best < 'T') : text == current) {
                chosen = static_cast<int>(row);
                best = letter;
            }
        }
        SendDlgItemMessageW(box, ID_LETTER, CB_SETCURSEL, chosen, 0);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == IDCANCEL || LOWORD(wparam) == ID_NEW_PASSPHRASE) EndDialog(box, LOWORD(wparam));
    if (LOWORD(wparam) != IDOK) return LOWORD(wparam) == IDCANCEL;
    try {
        auto disk = form->disk;
        disk.name = text_of(box, ID_NAME);
        disk.letter = text_of(box, ID_LETTER);
        disk.size = parse_size(text_of(box, ID_SIZE) + text_of(box, ID_UNIT));
        disk.encrypted = IsDlgButtonChecked(box, ID_ENCRYPT) == BST_CHECKED;
        // Refused here rather than once the disks are unmounted.
        if (form->create) add_disk(config_file, disk);
        else change_disk(config_file, disk.name, disk.size, disk.letter);
        form->disk = disk;
        EndDialog(box, IDOK);
    } catch (const std::exception& error) {
        MessageBoxW(box, wide(error.what()).c_str(), L"tgdisk", MB_ICONWARNING);
    }
    return TRUE;
}

// The button pressed.
INT_PTR fill(Form& form) {
    return DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(DIALOG_DISK), window, form_procedure,
                           reinterpret_cast<LPARAM>(&form));
}

struct Secret {
    std::string title;
    std::string text;
    const wchar_t* button;
    std::string typed;
};

// To choose a passphrase, typed twice, or to give the one of a disk.
INT_PTR CALLBACK secret_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(box, DWLP_USER, lparam);
        const auto& secret = *reinterpret_cast<const Secret*>(lparam);
        SetWindowTextW(box, wide(secret.title).c_str());
        SetDlgItemTextW(box, ID_DETAILS, wide(secret.text).c_str());
        SetDlgItemTextW(box, IDOK, secret.button);
        for (const int id : {ID_PASSPHRASE, ID_AGAIN}) SendDlgItemMessageW(box, id, EM_LIMITTEXT, 200, 0);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == ID_REVEAL) {
        const bool reveal = IsDlgButtonChecked(box, ID_REVEAL) == BST_CHECKED;
        for (const int id : {ID_PASSPHRASE, ID_AGAIN}) {
            SendDlgItemMessageW(box, id, EM_SETPASSWORDCHAR, reveal ? 0 : L'\u25CF', 0);
            InvalidateRect(GetDlgItem(box, id), nullptr, TRUE);
        }
    }
    if (LOWORD(wparam) == IDCANCEL) EndDialog(box, IDCANCEL);
    if (LOWORD(wparam) != IDOK) return TRUE;
    try {
        const bool choose = GetDlgItem(box, ID_AGAIN) != nullptr;
        const auto typed = text_of(box, ID_PASSPHRASE);
        if (choose && !long_enough(typed)) throw Error(std::format("Type at least {} characters.", shortest_passphrase));
        if (choose && text_of(box, ID_AGAIN) != typed) throw Error("The two passphrases are different.");
        if (typed.empty()) throw Error("Type the passphrase.");
        reinterpret_cast<Secret*>(GetWindowLongPtrW(box, DWLP_USER))->typed = typed;
        EndDialog(box, IDOK);
    } catch (const std::exception& error) {
        MessageBoxW(box, wide(error.what()).c_str(), L"tgdisk", MB_ICONWARNING);
    }
    return TRUE;
}

bool ask_secret(int dialog_id, Secret& secret) {
    return DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(dialog_id), window, secret_procedure,
                           reinterpret_cast<LPARAM>(&secret)) == IDOK;
}

// Shown once: it only closes once the user says that the code is written down.
INT_PTR CALLBACK recovery_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        const auto& [recovery, created] = *reinterpret_cast<const std::pair<Recovery, bool>*>(lparam);
        SetWindowTextW(box, wide(recovery.title).c_str());
        std::string text = "Write this code down, away from this computer: it is shown only once. It opens the disk if you forget the "
                           "passphrase. If you lose both, the files are lost, and nobody can bring them back.";
        if (!created) text += "\n\nThe disk is not ready. If another code is shown when you create it again, only that one counts.";
        SetDlgItemTextW(box, ID_DETAILS, wide(text).c_str());
        SetDlgItemTextW(box, ID_CODE, wide(recovery.code).c_str());
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    const bool ticked = IsDlgButtonChecked(box, ID_UNDERSTOOD) == BST_CHECKED;
    if (LOWORD(wparam) == ID_UNDERSTOOD) EnableWindow(GetDlgItem(box, IDOK), ticked);
    if (LOWORD(wparam) == IDOK && ticked) EndDialog(box, IDOK);
    return TRUE;
}

// A disk changes, which needs them all unmounted.
Job change_job(std::string title, std::vector<std::string> arguments, std::string input, Remount remount, bool show_output = false) {
    return {std::move(title), [=] { return run_unmounted(run_command, arguments, input, remount); }, show_output};
}

void create_disk() {
    Form form{{.size = 100ull << 30, .encrypted = true}, true};
    if (fill(form) != IDOK) return;
    const auto& disk = form.disk;
    std::vector<std::string> arguments{"create", disk.name, "--size", exact_size(disk.size), "--letter", disk.letter};
    Secret secret{std::format("Passphrase of \"{}\"", disk.name),
                  "Each computer asks for it once. Choose several words that nobody would guess: whoever has the Telegram account can "
                  "try as many as they like.\n\nIf you lose both the passphrase and the recovery code shown next, the files are lost."
                  "\n\nIf the disk already exists on the account, type its passphrase to bring it back.", L"Create", {}};
    if (disk.encrypted) {
        if (!ask_secret(DIALOG_PASSPHRASE, secret)) return;
        arguments.push_back("--encrypt");
    }
    if (shown.status && !dialog(std::format("Create \"{}\"?", disk.name), unmount_notice().substr(2), L"Create", nullptr)) return;
    start(change_job(std::format("Creating \"{}\"", disk.name),
                     arguments, disk.encrypted ? secret.typed + '\n' + secret.typed + '\n' : "\n", Remount::always));
}

void unlock(const DiskConfig& disk) {
    Secret secret{std::format("Unlock \"{}\"", disk.name),
                  "Type the passphrase of this disk, or its recovery code. Windows then keeps the key for you." + unmount_notice(),
                  L"Unlock", {}};
    if (!ask_secret(DIALOG_UNLOCK, secret)) return;
    start(change_job(std::format("Unlocking \"{}\"", disk.name), {"unlock", disk.name}, secret.typed + '\n', Remount::always));
}

void change_passphrase(const DiskConfig& disk) {
    Secret secret{std::format("New passphrase of \"{}\"", disk.name),
                  "The old passphrase is not needed on this computer. The recovery code stays the same, and the other computers have "
                  "nothing to do.\n\nSomeone who already opened the disk can still read it: only another disk would lock them out." +
                      unmount_notice(), L"Change", {}};
    if (!ask_secret(DIALOG_PASSPHRASE, secret)) return;
    start(change_job(std::format("Changing the passphrase of \"{}\"", disk.name), {"passphrase", disk.name},
                     secret.typed + '\n' + secret.typed + '\n', Remount::as_before, true));
}

void change(const DiskConfig& before) {
    Form form{before, false};
    const auto pressed = fill(form);
    if (pressed == ID_NEW_PASSPHRASE) return change_passphrase(before);
    if (pressed != IDOK) return;
    std::vector<std::string> arguments{"set", before.name};
    if (form.disk.size != before.size) arguments.insert(arguments.end(), {"--size", exact_size(form.disk.size)});
    if (form.disk.letter != before.letter) arguments.insert(arguments.end(), {"--letter", form.disk.letter});
    if (arguments.size() == 2) return;
    if (shown.status && !dialog(std::format("Change \"{}\"?", before.name), unmount_notice().substr(2), L"Change", nullptr)) return;
    start(change_job(std::format("Changing \"{}\"", before.name), arguments, "", Remount::as_before));
}

INT_PTR CALLBACK delete_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam) {
    if (message == WM_INITDIALOG) {
        const auto& [title, text] = *reinterpret_cast<const std::pair<std::string, std::string>*>(lparam);
        SetWindowTextW(box, wide(title).c_str());
        SetDlgItemTextW(box, ID_DETAILS, wide(text).c_str());
        SendDlgItemMessageW(box, IDC_STATIC, STM_SETICON, reinterpret_cast<WPARAM>(LoadIconW(nullptr, IDI_WARNING)), 0);
        SetFocus(GetDlgItem(box, IDCANCEL));
        return FALSE;  // the focus is set
    }
    if (message != WM_COMMAND) return FALSE;
    const bool ticked = IsDlgButtonChecked(box, ID_UNDERSTOOD) == BST_CHECKED;
    if (LOWORD(wparam) == ID_UNDERSTOOD) EnableWindow(GetDlgItem(box, IDOK), ticked);
    if (LOWORD(wparam) == IDCANCEL || (LOWORD(wparam) == IDOK && ticked)) EndDialog(box, LOWORD(wparam));
    return TRUE;
}

void delete_disk(const DiskConfig& disk) {
    std::string contents;
    try {
        const auto [used, unsent] = usage(shown.config, disk);
        contents = std::format("It holds {}", used);
        if (unsent > 0) contents += std::format(", and {} file{} never sent to Telegram", unsent, unsent == 1 ? "" : "s");
        contents += ".\n\n";
    } catch (const std::exception&) {
        // A damaged index must not prevent the deletion.
    }
    const std::pair question(std::format("Delete \"{}\" ({})", disk.name, disk.letter),
                             contents + "All its files will be erased from Telegram, for every computer, and from this one. Nothing "
                                        "brings them back." + unmount_notice());
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(DIALOG_DELETE), window, delete_procedure,
                        reinterpret_cast<LPARAM>(&question)) != IDOK)
        return;
    start(change_job(std::format("Deleting \"{}\"", disk.name), {"delete", disk.name}, "delete\n",
                     shown.config.disks.size() == 1 ? Remount::unless_done : Remount::as_before));
}

void clean(const DiskConfig& disk) {
    const auto text = std::format("What was deleted or replaced more than {} days ago is erased from Telegram. The files you see on the "
                                  "disk stay.", shown.config.retention_days) + unmount_notice();
    if (!dialog(std::format("Free up the space of \"{}\"?", disk.name), text, L"Free up space", nullptr)) return;
    start(change_job(std::format("Cleaning \"{}\"", disk.name), {"gc", "--disk", disk.name}, "", Remount::as_before, true));
}

void take_over(const DiskConfig& disk) {
    const auto text = "Another computer was the last to write to it. Before you go on, let that computer finish sending its files, and "
                      "unmount its disks: two computers writing at the same time would damage the list of files." + unmount_notice();
    if (!dialog(std::format("Write to \"{}\" from this computer?", disk.name), text, L"Take over", TD_WARNING_ICON)) return;
    start(change_job(std::format("Taking over \"{}\"", disk.name), {"takeover", "--disk", disk.name}, "", Remount::as_before));
}

struct Choice {
    std::string disk;
    std::vector<DeletedFile> files;
    std::string paths;  // chosen, one per line
};

INT_PTR CALLBACK restore_procedure(HWND box, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* choice = reinterpret_cast<Choice*>(GetWindowLongPtrW(box, DWLP_USER));
    const auto list = GetDlgItem(box, ID_LIST);
    if (message == WM_INITDIALOG) {
        choice = reinterpret_cast<Choice*>(lparam);
        SetWindowTextW(box, wide(std::format("Restore files of \"{}\"", choice->disk)).c_str());
        SetDlgItemTextW(box, ID_DETAILS,
                        wide("Files come back where they were, without being sent again. If another file took the place of one of "
                             "them, both are kept." + unmount_notice()).c_str());
        ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
        RECT area;
        GetClientRect(list, &area);
        const int width = area.right - GetSystemMetrics(SM_CXVSCROLL);
        const std::pair<const wchar_t*, int> columns[] = {{L"Deleted", 24}, {L"Size", 14}, {L"File", 62}};
        for (int i = 0; i < 3; ++i) {
            LVCOLUMNW column{};
            column.mask = LVCF_TEXT | LVCF_WIDTH;
            column.pszText = const_cast<wchar_t*>(columns[i].first);
            column.cx = width * columns[i].second / 100;
            ListView_InsertColumn(list, i, &column);
        }
        SendMessageW(list, WM_SETREDRAW, FALSE, 0);
        for (int i = 0; i < static_cast<int>(choice->files.size()); ++i) {
            const auto& file = choice->files[i];
            std::wstring texts[] = {wide(local_time(file.time_ns)), wide(size_text(file.size)), wide(file.path.str())};
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = i;
            item.pszText = texts[0].data();
            ListView_InsertItem(list, &item);
            for (int column = 1; column < 3; ++column) ListView_SetItemText(list, i, column, texts[column].data());
        }
        SendMessageW(list, WM_SETREDRAW, TRUE, 0);
        SetWindowLongPtrW(box, DWLP_USER, lparam);
        return TRUE;
    }
    if (message == WM_NOTIFY && choice) {
        const auto& event = *reinterpret_cast<const NMHDR*>(lparam);
        if (event.idFrom == ID_LIST && event.code == LVN_ITEMCHANGED)
            EnableWindow(GetDlgItem(box, IDOK), ListView_GetSelectedCount(list) > 0);
        return FALSE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wparam) == ID_ALL) {
        ListView_SetItemState(list, -1, LVIS_SELECTED, LVIS_SELECTED);
        SetFocus(list);
    }
    if (LOWORD(wparam) == IDOK)
        for (int row = -1; (row = ListView_GetNextItem(list, row, LVNI_SELECTED)) >= 0;)
            choice->paths += choice->files[row].path.str() + '\n';
    if (LOWORD(wparam) == IDOK || LOWORD(wparam) == IDCANCEL) EndDialog(box, LOWORD(wparam));
    return TRUE;
}

void restore_files(const DiskConfig& disk) {
    Choice choice{disk.name, {}, {}};
    try {
        const auto file = folder_of(shown.config, disk) / "index.db";
        if (fs::exists(file)) choice.files = Index(file).deleted();
    } catch (const std::exception& error) {
        dialog("The deleted files cannot be read", error.what(), nullptr, TD_ERROR_ICON);
        return;
    }
    if (choice.files.empty()) {
        dialog(std::format("No deleted file to restore on \"{}\"", disk.name),
               "Deleted files can come back until the space they take is freed up.", nullptr, TD_INFORMATION_ICON);
        return;
    }
    if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(DIALOG_RESTORE), window, restore_procedure,
                        reinterpret_cast<LPARAM>(&choice)) != IDOK)
        return;
    start(change_job(std::format("Restoring files of \"{}\"", disk.name), {"restore", "--disk", disk.name, "-"}, choice.paths,
                     Remount::as_before, true));
}

void mount() { start({"Mounting the disks", [] { return run_command({"mount"}, ""); }}); }

void mount_or_unmount() {
    if (!shown.status) return mount();
    const bool waiting = std::ranges::any_of(shown.status->disks, [](const auto& disk) { return !disk.second.waiting.empty(); });
    if (waiting && !dialog("Unmount the disks?",
                           "Some files are not on Telegram yet. They stay on this computer, and leave at the next mount.",
                           L"Unmount", TD_WARNING_ICON))
        return;
    start({"Unmounting the disks", [] { return run_command({"unmount"}, ""); }});
}

// The login asks for codes and passwords: it stays in the guided setup, in a console of its own.
void log_in() {
    if (shown.status && !dialog("Log in to Telegram?", unmount_notice().substr(2), L"Log in", nullptr)) return;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    auto line = command_line({"setup"});
    if (!CreateProcessW(nullptr, line.data(), nullptr, nullptr, FALSE, CREATE_NEW_CONSOLE, nullptr, nullptr, &startup, &process)) {
        dialog("The setup cannot be started", "Install tgdisk again.", nullptr, TD_ERROR_ICON);
        return;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
}

void finished(const Done& done) {
    auto output = done.outcome.output;
    // While `busy` is set, nothing closes the window before the code is written down.
    if (const auto recovery = take_recovery(output)) {
        show_window();
        const std::pair shown_once(*recovery, done.outcome.done);
        DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(DIALOG_RECOVERY), window, recovery_procedure,
                        reinterpret_cast<LPARAM>(&shown_once));
    }
    // The questions of tgdisk.exe were answered by the window: only what follows them is for the user.
    constexpr std::string_view last_question = "The same again: ";
    if (const auto at = output.find(last_question); at != output.npos) output.erase(0, at + last_question.size());
    output.erase(0, output.find_first_not_of('\n'));
    busy.clear();
    if (quit_when_done) leave();
    update_buttons();
    update_details();
    update_icon();
    auto text = output.substr(output.size() - std::min<std::size_t>(output.size(), 1500));
    text.erase(text.find_last_not_of('\n') + 1);
    if (text.find("no Telegram session") != std::string::npos) text = "You are not logged in to Telegram yet: choose \"Log in\" first.";
    if (text.find("It does not open this disk") != std::string::npos)
        text = done.job.title.starts_with("Creating") ? "A disk with this name already exists, and this passphrase does not open it."
                                                      : "This passphrase does not open the disk.";
    if (text.find("it needs its passphrase") != std::string::npos)
        text = "A disk with this name already exists, and it is encrypted: tick \"Encrypt its files\" and type its passphrase.";
    if (text.find("run \"tgdisk takeover\"") != std::string::npos)
        text = "Another computer was the last to write to this disk. If it has finished, mount the disks, then choose \"Take over\".";
    text = name_buttons(std::move(text));
    if (!done.outcome.done) {
        const auto title = done.job.title + " failed";
        if (IsWindowVisible(window)) dialog(title, text, nullptr, TD_ERROR_ICON);
        else notify(title, text);
    } else if (done.job.show_output) {
        dialog(done.job.title, text, nullptr, TD_INFORMATION_ICON);
    }
}

void command(int id) {
    if (id == ID_SHOW) return show_window();
    if (id >= ID_FIRST_DISK && id < ID_FIRST_DISK + static_cast<int>(shown.config.disks.size()))
        return open_disk(shown.config.disks[id - ID_FIRST_DISK]);
    if (!busy.empty() || !IsWindowEnabled(window)) return;  // a question is on screen: the menu of the icon still works
    // A copy: what is shown changes while a question is on screen.
    std::optional<DiskConfig> disk;
    if (const auto* row = selected()) disk = *row;
    switch (id) {
        case ID_CREATE: return create_disk();
        case ID_LOGIN: return log_in();
        case ID_MOUNT: return mount_or_unmount();
        case ID_EXIT: return leave();
    }
    if (!disk) return;
    switch (id) {
        case ID_OPEN: return shown.locked.contains(disk->name) ? unlock(*disk) : open_disk(*disk);
        case ID_CHANGE: return change(*disk);
        case ID_DELETE: return delete_disk(*disk);
        case ID_CLEAN: return clean(*disk);
        case ID_RESTORE: return restore_files(*disk);
        case ID_TAKEOVER: return take_over(*disk);
    }
}

INT_PTR CALLBACK procedure(HWND handle, UINT message, WPARAM wparam, LPARAM lparam) {
    static const UINT taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    if (message == taskbar_created) update_icon(NIM_ADD);  // Explorer restarted
    switch (message) {
        case WM_INITDIALOG: {
            window = handle;
            const auto list = control(ID_LIST);
            ListView_SetExtendedListViewStyle(list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            const wchar_t* titles[column_count] = {L"Drive", L"Name", L"Used", L"Size", L"Encrypted", L"State"};
            for (int i = 0; i < column_count; ++i) {
                LVCOLUMNW column{};
                column.mask = LVCF_TEXT;
                column.pszText = const_cast<wchar_t*>(titles[i]);
                ListView_InsertColumn(list, i, &column);
            }
            set_columns();
            update_buttons();
            update_icon(NIM_ADD);
            return TRUE;
        }
        case message_snapshot: {
            const std::unique_ptr<Snapshot> snapshot(reinterpret_cast<Snapshot*>(lparam));
            shown = std::move(*snapshot);
            update_list();
            update_buttons();
            update_details();
            update_icon();
            notify_problems();
            return TRUE;
        }
        case message_done:
            finished(*std::unique_ptr<Done>(reinterpret_cast<Done*>(lparam)));
            return TRUE;
        case message_icon:
            if (LOWORD(lparam) == NIN_SELECT || LOWORD(lparam) == NIN_KEYSELECT) show_window();
            if (LOWORD(lparam) == WM_CONTEXTMENU) show_menu(static_cast<short>(LOWORD(wparam)), static_cast<short>(HIWORD(wparam)));
            return TRUE;
        case message_show:
            show_window();
            return TRUE;
        case message_quit:  // by the installer: a job in progress ends first
            if (busy.empty()) leave();
            quit_when_done = true;
            return TRUE;
        case WM_DPICHANGED:
            PostMessageW(handle, message_columns, 0, 0);  // once the dialog has resized its controls
            return FALSE;
        case message_columns:
            set_columns();
            return TRUE;
        case WM_NOTIFY: {
            const auto& event = *reinterpret_cast<const NMHDR*>(lparam);
            if (event.idFrom != ID_LIST) return FALSE;
            if (event.code == LVN_ITEMCHANGED && !updating) update_buttons();
            if (event.code == NM_DBLCLK && IsWindowEnabled(control(ID_OPEN))) command(ID_OPEN);
            return TRUE;
        }
        case WM_COMMAND:
            if (LOWORD(wparam) == IDCANCEL) ShowWindow(handle, SW_HIDE);  // the icon stays
            else command(LOWORD(wparam));
            return TRUE;
        case WM_ENDSESSION:
            if (wparam) leave();
            return TRUE;
    }
    return FALSE;
}

// The one already running is asked to close, or to show itself.
bool tell_other(const std::wstring& title, UINT message, DWORD wait) {
    const auto other = FindWindowW(window_class, title.c_str());
    if (!other) return true;
    DWORD id = 0;
    GetWindowThreadProcessId(other, &id);
    AllowSetForegroundWindow(id);
    const auto process = OpenProcess(SYNCHRONIZE, FALSE, id);
    PostMessageW(other, message, 0, 0);
    const bool ended = !process || WaitForSingleObject(process, wait) == WAIT_OBJECT_0;
    if (process) CloseHandle(process);
    return ended;
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"Icon and window of tgdisk"};
    app.allow_windows_style_options(false);
    std::string config, local_store;
    bool startup = false, quit = false;
    app.add_option("--config", config, "Configuration file");
    app.add_option("--local-store", local_store, "Replaces Telegram with this folder, to test without a network");
    app.add_flag("--startup", startup, "Mounts the disks and only shows the icon");
    app.add_flag("--quit", quit, "Closes the one already running, after what it is doing");
    CLI11_PARSE(app, argc, argv);

    config_file = config.empty() ? default_folders().config / "config.toml" : fs::absolute(config);
    // One window for each configuration: a trial never closes the real one.
    const auto title = config.empty() ? std::wstring(L"tgdisk") : L"tgdisk - " + config_file.wstring();
    if (quit) return tell_other(title, message_quit, 120'000) ? 0 : 1;
    if (FindWindowW(window_class, title.c_str())) {
        if (!startup) tell_other(title, message_show, 0);
        return 0;
    }
    const auto add = [](const char* option, const std::string& path) {
        if (!path.empty()) options.insert(options.end(), {option, utf8(fs::absolute(path).generic_u8string())});
    };
    add("--config", config);
    add("--local-store", local_store);

    const INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES | ICC_PROGRESS_CLASS | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&controls);
    const auto instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW type{};
    type.cbSize = sizeof(type);
    GetClassInfoExW(nullptr, WC_DIALOG, &type);
    type.hInstance = instance;
    type.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(ICON_ON));
    type.lpszClassName = window_class;
    type.style &= ~CS_GLOBALCLASS;
    RegisterClassExW(&type);
    if (!CreateDialogParamW(instance, MAKEINTRESOURCEW(DIALOG_MAIN), nullptr, procedure, 0)) return 1;
    SetWindowTextW(window, title.c_str());
    std::thread(work).detach();
    if (startup) {
        try {
            if (!load_config(config_file).disks.empty()) mount();
        } catch (const std::exception& error) {
            notify("tgdisk", error.what());
        }
    } else {
        show_window();
    }
    for (MSG message; GetMessageW(&message, nullptr, 0, 0) > 0;)
        if (!IsDialogMessageW(window, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    return 0;
}
