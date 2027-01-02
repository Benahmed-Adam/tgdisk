#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <CLI/CLI.hpp>
#include <algorithm>
#include <format>
#include <iostream>
#include <utility>

#include <windows.h>

#include "core/config.hpp"
#include "core/maintenance.hpp"
#include "core/transfer.hpp"
#include "meta/journal.hpp"
#include "platform/local_socket.hpp"
#include "platform/platform.hpp"
#include "transport/encrypted_store.hpp"
#include "transport/local_store.hpp"
#include "transport/telegram_store.hpp"

namespace fs = std::filesystem;
using namespace tgdisk;

namespace {

std::string ask(std::string_view question, bool secret) {
    std::cerr << question << ": " << std::flush;
    return read_line(secret);
}

// The answer to a yes or no question: "y", "Y" and "Yes" are the same.
bool answers(const std::string& text, char letter) { return !text.empty() && (text[0] | 0x20) == letter; }

// Everything the commands share.
struct Context {
    fs::path config_file;
    std::string local_store;
    Config config;
    mutable std::string passphrase;  // last one that opened a disk: the others may have the same

    fs::path folder(const DiskConfig& disk) const { return config.data_dir / "disks" / fs::path(disk.name); }

    // The disk named on the command line, or the only one.
    const DiskConfig& disk(const std::string& name) const {
        if (config.disks.empty()) throw Error("there is no disk yet: run \"tgdisk create\"");
        if (name.empty() && config.disks.size() == 1) return config.disks.front();
        std::string names;
        for (const auto& disk : config.disks) {
            if (!name.empty() && name_key(disk.name) == name_key(name)) return disk;
            names += (names.empty() ? "" : ", ") + disk.name;
        }
        throw Error(name.empty() ? std::format("choose a disk with --disk: {}", names)
                                 : std::format("no disk named \"{}\", only: {}", name, names));
    }
};

struct Stores {
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
};

std::shared_ptr<TelegramClient> connect(const Config& config, const Ask& ask = {}) {
    auto client = std::make_shared<TelegramClient>(config.data_dir / "session", config.cache_dir);
    client->connect(ask);
    return client;
}

// What the channels hold, encrypted or not.
Stores open_channels(const Context& context, const DiskConfig& disk, std::shared_ptr<TelegramClient> client = {}) {
    if (!context.local_store.empty()) {
        const auto folder = fs::path(context.local_store) / fs::path(disk.name);
        return {std::make_unique<LocalStore>(folder / "data"), std::make_unique<LocalMetaLog>(folder / "meta")};
    }
    if (!client) client = connect(context.config);
    return {std::make_unique<TelegramStore>(client, disk.data_chat_id), std::make_unique<TelegramMetaLog>(client, disk.meta_chat_id)};
}

Stores open_stores(const Context& context, const DiskConfig& disk, const std::shared_ptr<TelegramClient>& client = {}) {
    if (disk.encrypted && !saved_key(context.folder(disk)))
        throw Error(std::format("the key of \"{}\" is not on this computer: run \"tgdisk unlock\" and type its passphrase", disk.name));
    auto stores = open_channels(context, disk, client);
    if (disk.encrypted) encrypt(stores.data, stores.meta, context.folder(disk));
    return stores;
}

constexpr auto key_segment = "000000000000-key.jsonl";

std::string choose_passphrase(const DiskConfig& disk) {
    std::cerr << std::format("The passphrase of \"{}\" will be asked once on each computer. Choose several words that nobody would guess:\n"
                             "whoever has the Telegram account can try as many as they like.\n", disk.name);
    std::string passphrase;
    for (;;) {
        passphrase = ask(std::format("Passphrase, at least {} characters", shortest_passphrase), true);
        if (!long_enough(passphrase)) std::cerr << "Too short.\n";
        else if (ask("The same again", true) == passphrase) return passphrase;
        else std::cerr << "They are different.\n";
    }
}

// Locks a new disk. Its channels must be empty.
void create_key(const Context& context, const DiskConfig& disk, MetaLog& meta) {
    const auto passphrase = choose_passphrase(disk);
    const auto key = random_key();
    const auto record = key_record(key, passphrase);
    // Before anything is stored: after an interruption, the passphrase is enough to go on.
    std::cout << std::format("\nRecovery code of \"{}\", shown only this once:\n\n  {}\n\n"
                             "Write it down, away from this computer. Without the passphrase and without this code, the files are lost.\n\n",
                             disk.name, recovery_code(key))
              << std::flush;
    meta.append(key_segment, record).get();
    if (meta.first().get() != record) throw Error("another computer is creating the same disk: try again");
    save_key(context.folder(disk), key);
}

// Asks for the key of a disk created on another computer, unless it is already here.
void fetch_key(const Context& context, const DiskConfig& disk, const std::string& record) {
    if (const auto key = saved_key(context.folder(disk)); key && opens(record, *key)) return;
    std::optional<Key> key;
    if (!context.passphrase.empty()) key = unlock_key(record, context.passphrase);
    while (!key) {
        const auto secret = ask(std::format("Passphrase of \"{}\", or its recovery code (empty to give up)", disk.name), true);
        if (secret.empty()) throw Error("this disk is encrypted: it needs its passphrase");
        key = parse_recovery_code(secret);
        if (key && !opens(record, *key)) key.reset();
        if (!key && (key = unlock_key(record, secret))) context.passphrase = secret;
        if (!key) std::cerr << "It does not open this disk.\n";
    }
    save_key(context.folder(disk), *key);
}

// The key stays the same, and so do the blocks, the recovery code and what the other computers saved.
void change_passphrase(const Context& context, const DiskConfig& disk, MetaLog& meta) {
    const auto record = key_record(saved_key(context.folder(disk)).value(), choose_passphrase(disk));
    meta.replace_first(key_segment, record).get();
    if (meta.first().get() != record) throw Error("another computer is changing the same passphrase: try again");
    std::cout << std::format("\nPassphrase of \"{}\" changed. Its recovery code is still the same.\n", disk.name);
}

void check_size(std::uint64_t size, const fs::path& index_file) {
    if (const auto used = Index(index_file).total_size(); size < used)
        throw Error(std::format("the disk already holds {}: it cannot be smaller", size_text(used)));
}

// Explorer only shows letters that are free. T first, as in "Telegram", then upwards, then downwards.
std::string free_letter(const Config& config) {
    for (const char letter : std::string_view("TUVWXYZSRQPONMLKJIHGFED")) {
        const std::string text{letter, ':'};
        if (!letter_in_use(letter) && std::ranges::find(config.disks, text, &DiskConfig::letter) == config.disks.end()) return text;
    }
    throw Error("no free drive letter");
}

// Writes the name and the size where the other computers will find them.
void describe(const Context& context, const DiskConfig& disk, TelegramClient* client) {
    if (client) client->describe_disk(disk);
    else describe_local_disk(context.local_store, disk);
}

void create(const Context& context, DiskConfig disk, std::shared_ptr<TelegramClient> client = {}) {
    if (disk.letter.empty()) disk.letter = free_letter(context.config);
    add_disk(context.config_file, disk);  // refuses a wrong name, letter or size before touching Telegram
    if (letter_in_use(disk.letter[0])) throw Error(std::format("{} is already in use on this computer", disk.letter));
    if (context.local_store.empty() && !client) client = connect(context.config);
    if (client && disk.data_chat_id == 0) {
        disk.data_chat_id = client->find_or_create_channel(std::format("tgdisk {} DATA", disk.name));
        disk.meta_chat_id = client->find_or_create_channel(std::format("tgdisk {} META", disk.name));
    }
    // The channels may already exist, from another computer or a lost configuration: their files come back.
    fs::create_directories(context.folder(disk));
    {
        const auto channels = open_channels(context, disk, client);
        const auto first = channels.meta->first().get();
        if (is_key_record(first)) {
            fetch_key(context, disk, first);
            disk.encrypted = true;
        } else if (disk.encrypted) {
            if (!first.empty()) throw Error(std::format("the disk \"{}\" already exists, without encryption: choose another name", disk.name));
            create_key(context, disk, *channels.meta);
        }
    }
    const auto stores = open_stores(context, disk, client);
    const auto index_file = context.folder(disk) / "index.db";
    rebuild(index_file, *stores.meta, *stores.data);
    check_size(disk.size, index_file);
    describe(context, disk, client.get());
    save_config(context.config_file, add_disk(context.config_file, disk));
    std::cout << std::format("Disk \"{}\" ready: {} on {}{}\n", disk.name, size_text(disk.size), disk.letter,
                             disk.encrypted ? ", encrypted" : "");
}

// Once started, it can be run again until it succeeds: the disk leaves the configuration last.
void delete_disk(const Context& context, const DiskConfig& disk) {
    const auto text = remove_disk(context.config_file, disk.name);  // fails before anything is deleted
    const auto client = context.local_store.empty() ? connect(context.config) : nullptr;
    std::cout << std::format("Disk \"{}\" on {}", disk.name, disk.letter);
    if (const auto index_file = context.folder(disk) / "index.db"; fs::exists(index_file)) {
        try {
            Index index(index_file);
            std::cout << std::format(", {} used", size_text(index.total_size()));
            if (const auto unsent = index.staged().size(); unsent > 0)
                std::cout << std::format(", {} file{} never sent", unsent, unsent == 1 ? "" : "s");
        } catch (const std::exception& error) {
            spdlog::warn("{}", error.what());  // a damaged index must not prevent the deletion
        }
    }
    std::cout << "\nAll its files will be erased from Telegram, for every computer, and from this one. This cannot be undone.\n"
              << std::flush;
    if (ask("Type \"delete\" to confirm", false) != "delete") throw Error("nothing was deleted");
    if (client) {
        if (client->delete_disk(disk) == 0) std::cout << "Its channels were no longer on this Telegram account.\n";
    } else {
        fs::remove_all(fs::path(context.local_store) / fs::path(disk.name));
    }
    fs::remove_all(context.folder(disk));
    fs::remove_all(context.config.cache_dir / "disks" / fs::path(disk.name));
    save_config(context.config_file, text);
    std::cout << std::format("Disk \"{}\" deleted.\n", disk.name);
}

// Adds the disks created on other computers, and takes the sizes changed there.
void find_disks(Context& context, const std::shared_ptr<TelegramClient>& client) {
    for (auto& found : client ? client->disks() : local_disks(context.local_store)) {
        try {
            const auto known = std::ranges::find_if(context.config.disks, [&](const DiskConfig& disk) {
                return client ? disk.data_chat_id == found.data_chat_id : disk.name == found.name;
            });
            if (known == context.config.disks.end()) {
                if (found.size == 0)
                    throw Error(std::format("found on the account, but its size is missing. To add it: tgdisk create \"{}\" --size 100GB",
                                            found.name));
                create(context, found, client);
            } else {
                if (found.size != 0 && found.size != known->size) {
                    save_config(context.config_file, change_disk(context.config_file, known->name, found.size, {}));
                    std::cout << std::format("Disk \"{}\": its size is now {}\n", known->name, size_text(found.size));
                }
                if (known->encrypted && !saved_key(context.folder(*known)))
                    fetch_key(context, *known, open_channels(context, *known, client).meta->first().get());
            }
            context.config = load_config(context.config_file);
        } catch (const std::exception& error) {
            spdlog::error("{}: {}", found.name, error.what());
        }
    }
}

void list_disks(const Context& context) {
    if (context.config.disks.empty()) std::cout << "No disk yet: run \"tgdisk create\".\n";
    for (const auto& disk : context.config.disks)
        std::cout << std::format("{}  {}: {} used of {}{}\n", disk.letter, disk.name,
                                 size_text(Index(context.folder(disk) / "index.db").total_size()), size_text(disk.size),
                                 disk.encrypted ? ", encrypted" : "");
}

void list_deleted(Index index) {
    const auto files = index.deleted();
    if (files.empty()) std::cout << "No deleted file to restore.\n";
    for (const auto& file : files)
        std::cout << std::format("{}  {:>9}  {}\n", local_time(file.time_ns), size_text(file.size), file.path.str());
}

void mount(const Context& context, const fs::path& socket, const std::string& config_file) {
    if (const auto status = ask_server(socket, "status")) {
        std::cout << "Already mounted.\n" << *status;
        return;
    }
    // Forward slashes and absolute paths: the daemon has another current folder.
    std::vector<std::string> arguments;
    const auto add = [&](const char* option, const std::string& path) {
        if (!path.empty()) arguments.insert(arguments.end(), {option, utf8(fs::absolute(path).generic_u8string())});
    };
    add("--config", config_file);
    add("--local-store", context.local_store);
    const auto daemon = program_folder() / "tgdiskd.exe";
    if (!fs::exists(daemon)) throw Error(std::format("{} not found", utf8(daemon)));
    std::optional<std::string> status;
    const auto ready = [&] { return (status = ask_server(socket, "status")).has_value(); };
    if (!start_background(daemon, arguments, context.config.data_dir, ready)) {
        const auto log = context.config.data_dir / "tgdiskd.log";
        auto reason = fs::exists(log) ? read_file(log) : std::string("no log");
        reason.erase(reason.find_last_not_of("\r\n") + 1);
        throw Error(std::format("nothing could be mounted\n{}", reason.substr(reason.rfind('\n') + 1)));
    }
    std::cout << *status;
}

// Guided configuration, opened by the installer and by the Start menu.
void setup(Context& context, const fs::path& socket, const std::string& config_file) {
    const auto& config = context.config;
    if (ask_server(socket, "stop")) std::cout << "Disks unmounted during the setup.\n";
    {
        const ProcessLock lock(config.data_dir / "tgdisk.lock");
        std::shared_ptr<TelegramClient> client;
        if (context.local_store.empty()) {
            client = connect(config, [first = true](std::string_view question, bool secret) mutable {
                if (std::exchange(first, false))
                    std::cout << "First, log in to Telegram, if possible with an account used only for tgdisk.\n"
                                 "1. Open https://my.telegram.org and sign in with the phone number of the account.\n"
                                 "2. Choose \"API development tools\" and create an application, with any name.\n"
                                 "3. Copy its api_id and api_hash here.\n\n";
                return ask(question, secret);
            });
            std::cout << "Logged in to Telegram.\n";
        }
        find_disks(context, client);
        list_disks(context);
        while (config.disks.empty() || answers(ask("\nCreate another disk? [y/N]", false), 'y')) {
            const auto answer = [](const std::string& question, const std::string& fallback) {
                const auto text = ask(std::format("{} [{}]", question, fallback), false);
                return text.empty() ? fallback : text;
            };
            DiskConfig disk;
            disk.name = answer("\nName of the disk", "tgdisk");
            const auto size = answer("Size, such as 500MB, 100GB or 2TB", "100GB");
            disk.letter = answer("Drive letter", free_letter(config));
            // Nobody else could read its files, but losing the passphrase loses them.
            disk.encrypted = !answers(answer("Encrypt its files, with a passphrase? y or n", "y"), 'n');
            try {
                disk.size = parse_size(size);
                create(context, disk, client);
                context.config = load_config(context.config_file);
            } catch (const std::exception& error) {
                spdlog::error("{}", error.what());
            }
        }
    }
    mount(context, socket, config_file);
}

void bench(Index& index, BlockStore& data, const TgPath& path) {
    const auto [bytes, seconds, seeks, busy_seeks] = bench_file(index, data, path);
    const auto speed = bytes * 8 / seconds / 1e6;
    const auto latency = [](const std::vector<double>& sorted) {
        return std::format("median {:.2f} s, 95% under {:.2f} s, maximum {:.2f} s", sorted[49], sorted[94], sorted[99]);
    };
    const bool reached = speed > 20 && seeks[94] < 2 && busy_seeks[94] < 2;  // the 95th seek out of 100
    std::cout << std::format("Sustained throughput: {:.0f} Mbit/s, over {:.0f} MB in {:.0f} s\n", speed, bytes / 1e6, seconds)
              << std::format("Seek latency: {}\n", latency(seeks))
              << std::format("During a sequential read: {}\n", latency(busy_seeks))
              << std::format("Target (over 20 Mbit/s, 95% of seeks under 2 s): {}\n", reached ? "met" : "missed");
}

// A window opened only for this program closes with it: leave time to read. tgdiskw gives it a hidden one, and types nothing.
int finish(int code, bool always) {
    DWORD process = 0, mode = 0;
    if ((code != 0 || always) && GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &mode) && GetConsoleProcessList(&process, 1) == 1) {
        std::cout << "\nPress Enter to close this window." << std::flush;
        std::cin.clear();
        std::string line;
        std::getline(std::cin, line);
    }
    return code;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    CLI::App app{"tgdisk: private Telegram channels as disks in Windows Explorer"};
    app.require_subcommand(1);
    app.allow_windows_style_options(false);  // otherwise "/films" is read as an option on Windows
    // Notice required by the WinFsp licence.
    app.footer("WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos\nhttps://github.com/winfsp/winfsp");
    std::string config_file, local_store;
    app.add_option("--config", config_file, "Configuration file");
    app.add_option("--local-store", local_store, "Replaces Telegram with this folder, to test without a network");

    DiskConfig disk;
    std::string size, chosen;
    auto* guided = app.add_subcommand("setup", "Asks for everything needed: login, first disk, then mounts it");
    auto* login = app.add_subcommand("login", "Logs the dedicated account in, and adds the disks it already has");
    auto* create_disk = app.add_subcommand("create", "Creates a disk");
    create_disk->add_option("name", disk.name, "Name shown in Explorer")->required();
    create_disk->add_option("--size", size, "Size, such as 500MB, 100GB or 2TB")->required();
    create_disk->add_option("--letter", disk.letter, "Drive letter, such as T: (default: the first free one)");
    create_disk->add_flag("--encrypt", disk.encrypted, "Asks for a passphrase, without which nobody can read the files or their names");
    auto* set = app.add_subcommand("set", "Changes the size or the letter of a disk");
    set->add_option("name", chosen)->required();
    auto* new_size = set->add_option("--size", size, "New size, such as 500MB, 100GB or 2TB");
    auto* new_letter = set->add_option("--letter", disk.letter, "New drive letter, such as T:");
    auto* remove = app.add_subcommand("delete", "Deletes a disk and all its files, here and on Telegram");
    remove->add_option("name", chosen)->required();
    auto* unlock = app.add_subcommand("unlock", "Asks again for the passphrase of an encrypted disk, when its key is no longer here");
    unlock->add_option("name", chosen, "Name of the disk, needed when there are several");
    auto* passphrase = app.add_subcommand("passphrase", "Changes the passphrase of an encrypted disk");
    passphrase->add_option("name", chosen, "Name of the disk, needed when there are several");
    auto* disks = app.add_subcommand("disks", "Lists the disks");
    auto* mount_disks = app.add_subcommand("mount", "Mounts all the disks");
    auto* unmount = app.add_subcommand("unmount", "Unmounts all the disks");
    auto* status = app.add_subcommand("status", "Shows the connection, the mounted disks and what is still to be sent");

    const auto on_disk = [&](const char* name, const char* description) {
        auto* command = app.add_subcommand(name, description);
        command->add_option("--disk", chosen, "Name of the disk, needed when there are several");
        return command;
    };
    std::string local;
    std::string remote = "/";
    auto* put = on_disk("put", "Uploads a file");
    put->add_option("local", local)->required();
    put->add_option("remote", remote)->required();
    auto* get = on_disk("get", "Downloads a file and checks its hashes");
    get->add_option("remote", remote)->required();
    get->add_option("local", local)->required();
    auto* ls = on_disk("ls", "Lists a folder");
    ls->add_option("remote", remote);
    auto* rebuild_index = on_disk("rebuild", "Rebuilds the index from META");
    bool deep = false, dry_run = false;
    auto* check = on_disk("verify", "Checks that every file is complete on Telegram");
    check->add_flag("--deep", deep, "Downloads everything to check the contents too");
    auto* gc = on_disk("gc", "Erases from Telegram the files deleted or replaced long enough ago");
    gc->add_flag("--dry-run", dry_run, "Only says what would be erased");
    std::vector<std::string> paths;
    auto* restore_files = on_disk("restore", "Lists the deleted files that can come back, or brings some back");
    restore_files->add_option("paths", paths, "Files or folders to bring back, / for everything, - to read them from the input");
    auto* takeover = on_disk("takeover", "Lets this computer write to a disk last used on another one");
    auto* bench_disk = on_disk("bench", "Measures throughput and seek latency in a file already uploaded");
    bench_disk->add_option("remote", remote)->required();
    CLI11_PARSE(app, argc, argv);

    try {
        spdlog::set_default_logger(spdlog::stderr_color_mt("tgdisk"));
        spdlog::set_pattern("%^%v%$");
        Context context{config_file.empty() ? default_folders().config / "config.toml" : fs::path(config_file), local_store, {}};
        context.config = load_config(context.config_file);
        const auto& config = context.config;
        spdlog::set_level(spdlog::level::from_str(config.log_level));
        // The daemon does the same at each start: this folder may have been created by an older version.
        if (const auto folder = config.data_dir / "disks"; fs::create_directories(folder)) make_private(folder);

        if (*disks) {
            list_disks(context);
            return 0;
        }
        if (*ls) {
            for (const auto& entry : Index(context.folder(context.disk(chosen)) / "index.db").list(TgPath::parse(remote)))
                std::cout << std::format("{:>15}  {}{}\n", entry.directory ? "-" : std::to_string(entry.size), entry.name,
                                         entry.directory ? "/" : "");
            return 0;
        }
        if (*restore_files && paths.empty()) {
            list_deleted(Index(context.folder(context.disk(chosen)) / "index.db"));
            return 0;
        }
        const auto socket = config.data_dir / "run" / "tgdiskd.sock";
        if (*guided) {
            setup(context, socket, config_file);
            return finish(0, true);
        }
        if (*mount_disks) {
            mount(context, socket, config_file);
            return 0;
        }
        if (*unmount) {
            // Otherwise the user could believe that everything is on Telegram.
            const auto before = ask_server(socket, "status").value_or("");
            if (before.find("waiting to be sent") != std::string::npos)
                std::cout << "Some files are not on Telegram yet. They stay on this computer, and leave at the next mount.\n";
        }
        if (*unmount || *status) {
            const auto answer = ask_server(socket, *unmount ? "stop" : "status");
            std::cout << (!answer ? "No disk mounted.\n" : *unmount ? "Disks unmounted.\n" : *answer);
            return 0;
        }

        const ProcessLock lock(config.data_dir / "tgdisk.lock");
        if (*login) {
            find_disks(context, context.local_store.empty() ? connect(config, ask) : nullptr);
            list_disks(context);
            return 0;
        }
        if (*create_disk) {
            disk.size = parse_size(size);
            create(context, disk);
            return 0;
        }

        const auto& target = context.disk(chosen);
        if (*remove) {
            delete_disk(context, target);
            return 0;
        }
        if (*unlock || *passphrase) {
            const auto channels = open_channels(context, target);
            const auto record = channels.meta->first().get();
            if (!is_key_record(record)) throw Error(std::format("the disk \"{}\" is not encrypted", target.name));
            fetch_key(context, target, record);
            if (*passphrase) change_passphrase(context, target, *channels.meta);
            else std::cout << std::format("Disk \"{}\" unlocked.\n", target.name);
            return 0;
        }
        const auto index_file = context.folder(target) / "index.db";
        if (*set) {
            if (!*new_size && !*new_letter) throw Error("nothing to change: give --size or --letter");
            auto changed = target;
            std::optional<std::uint64_t> bytes;
            if (*new_size) bytes = changed.size = parse_size(size);
            if (bytes) check_size(*bytes, index_file);
            const auto text = change_disk(context.config_file, target.name, bytes,
                                          *new_letter ? std::optional(disk.letter) : std::nullopt);
            if (bytes) describe(context, changed, context.local_store.empty() ? connect(config).get() : nullptr);
            save_config(context.config_file, text);
            context.config = load_config(context.config_file);
            list_disks(context);
            return 0;
        }
        const auto stores = open_stores(context, target);
        if (*rebuild_index) {
            rebuild(index_file, *stores.meta, *stores.data);
            return 0;
        }
        Index index(index_file);
        set_aside_nameless(index, context.folder(target) / "staging");
        const auto writer = machine_id(config.data_dir);
        if (*check) {
            const auto damaged = verify(index, *stores.data, deep);
            if (damaged > 0) throw Error(std::format("{} damaged file{}", damaged, damaged == 1 ? "" : "s"));
            std::cout << "Every file is complete.\n";
        } else if (*gc) {
            const auto found = collect_garbage(index, *stores.data, *stores.meta, writer, config.retention_days, dry_run);
            std::cout << std::format("{} {} block{} of deleted or replaced files and {} of interrupted uploads.\n",
                                     dry_run ? "To erase:" : "Erased:", found.expired, found.expired == 1 ? "" : "s", found.orphans);
        } else if (*restore_files) {
            std::vector<TgPath> wanted;
            if (paths == std::vector<std::string>{"-"}) {  // the window may send more than a command line can hold
                paths.clear();
                for (std::string line; std::getline(std::cin, line);)
                    if (!line.empty()) paths.push_back(line);
            }
            for (const auto& path : paths) wanted.push_back(TgPath::parse(path));
            const auto count = restore(index, *stores.meta, wanted, writer, target.size);
            std::cout << std::format("{} file{} restored.\n", count, count == 1 ? "" : "s");
        } else if (*takeover) {
            take_over(index, *stores.data, *stores.meta, writer);
            std::cout << std::format("This computer can now write to \"{}\". Do not use the other one before unmounting here.\n",
                                     target.name);
        } else if (*put) {
            const fs::path file = local;
            if (remote.ends_with('/') || index.is_directory(TgPath::parse(remote))) remote += '/' + utf8(file.filename());
            put_file(index, *stores.data, *stores.meta, file, TgPath::parse(remote),
                     {context.folder(target) / "upload", config.frames_per_block, writer, target.size});
        } else if (*get) {
            const auto path = TgPath::parse(remote);
            fs::path file = local;
            if (fs::is_directory(file) && !path.names.empty()) file /= path.names.back();
            get_file(index, *stores.data, path, file);
        } else if (*bench_disk) {
            bench(index, *stores.data, TgPath::parse(remote));
        }
        return 0;
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return finish(1, false);
    }
}
