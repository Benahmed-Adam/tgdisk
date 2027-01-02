// The daemon: mounts the disks, then connects to Telegram in the background. "tgdisk mount" starts it, "tgdisk unmount"
// stops it.
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <CLI/CLI.hpp>
#include <algorithm>
#include <format>
#include <thread>

#include "core/config.hpp"
#include "core/file_system.hpp"
#include "platform/local_socket.hpp"
#include "platform/platform.hpp"
#include "transport/encrypted_store.hpp"
#include "transport/local_store.hpp"
#include "transport/telegram_store.hpp"
#include "vfs/mount.hpp"

#include <windows.h>

namespace fs = std::filesystem;
using namespace tgdisk;

namespace {

struct Disk {
    DiskConfig config;
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
    std::optional<Index> index;
    // Kept even when the letter is taken: destroying it closes the session, which the other disks share.
    std::optional<FileSystemCore> core;
    std::unique_ptr<Mount> mount;
    std::string error;  // like config.size, guarded by the mutex of run()
};

void run(const Config& config, const fs::path& config_file, const std::string& local_store) {
    if (is_elevated()) throw Error("run tgdisk without administrator rights: Explorer would not see the disks");
    if (config.disks.empty()) throw Error("there is no disk yet: run \"tgdisk create\"");

    // Destroyed after the lock: when "tgdisk unmount" ends, another command can take it at once.
    std::optional<LocalServer> server;
    const ProcessLock lock(config.data_dir / "tgdisk.lock");

    std::shared_ptr<TelegramClient> client;
    if (local_store.empty()) client = std::make_shared<TelegramClient>(config.data_dir / "session", config.cache_dir);

    const auto limit = std::make_shared<StagingLimit>();
    limit->max_bytes = config.staging_max_bytes;
    limit->min_disk_free = config.min_disk_free;
    const auto writer = machine_id(config.data_dir);

    std::vector<std::unique_ptr<Disk>> disks;
    for (const auto& disk_config : config.disks) {
        auto& disk = *disks.emplace_back(std::make_unique<Disk>());
        disk.config = disk_config;
        const fs::path name(disk.config.name);
        try {
            if (client) {
                disk.data = std::make_unique<TelegramStore>(client, disk.config.data_chat_id);
                disk.meta = std::make_unique<TelegramMetaLog>(client, disk.config.meta_chat_id);
            } else {
                disk.data = std::make_unique<LocalStore>(fs::path(local_store) / name / "data");
                disk.meta = std::make_unique<LocalMetaLog>(fs::path(local_store) / name / "meta");
            }
            fs::create_directories(config.data_dir / "disks" / name);
            if (disk.config.encrypted) encrypt(disk.data, disk.meta, config.data_dir / "disks" / name);
            disk.index.emplace(config.data_dir / "disks" / name / "index.db");
            disk.index->check();
            disk.core.emplace(*disk.index, *disk.data,
                              CacheOptions{config.cache_dir / "disks" / name, config.cache_max_bytes / config.disks.size(),
                                           config.min_disk_free},
                              config.prefetch_frames,
                              WriteOptions{.folder = config.data_dir / "disks" / name,
                                           .writer = writer,
                                           .capacity = disk.config.size,
                                           .frames_per_block = config.frames_per_block,
                                           .quiet = std::chrono::seconds(config.quiet_seconds),
                                           .limit = limit});
            disk.mount = mount_disk(*disk.core, disk.config.letter, disk.config.name, disk.config.size);
            spdlog::info("{} mounted on {}", disk.config.name, disk.config.letter);
        } catch (const std::exception& error) {
            // The other disks must stay usable.
            disk.error = error.what();
            spdlog::error("{}: {}", disk.config.name, error.what());
        }
    }
    if (std::ranges::none_of(disks, [](const auto& disk) { return disk->mount != nullptr; }))
        throw Error(std::format("{}: {}", disks.front()->config.name, disks.front()->error));

    std::mutex mutex;  // guards `connection`, `others`, and the size and errors of the disks
    std::string connection = "connecting";
    std::string others;  // disks of the account missing from the configuration
    const auto report = [&](std::string& where, std::string text) {
        if (!text.empty()) spdlog::error("{}", text);
        const std::lock_guard guard(mutex);
        where = std::move(text);
    };
    std::thread background([&] {
        try {
            if (client) client->connect();
        } catch (const std::exception& error) {
            report(connection, error.what());
            return;
        }
        report(connection, "");
        try {
            // The size may have been changed, or a disk created, on another computer.
            for (const auto& found : client ? client->disks() : local_disks(local_store)) {
                const auto disk = std::ranges::find_if(disks, [&](const auto& candidate) {
                    return client ? candidate->config.data_chat_id == found.data_chat_id : candidate->config.name == found.name;
                });
                const std::lock_guard guard(mutex);
                if (disk == disks.end()) {
                    others += std::format("Not on this computer yet: {}. Run \"tgdisk unmount\", then \"tgdisk login\".\n", found.name);
                } else if (found.size != 0 && found.size != (*disk)->config.size) {
                    save_config(config_file, change_disk(config_file, (*disk)->config.name, found.size, {}));
                    (*disk)->config.size = found.size;
                    if ((*disk)->mount) (*disk)->mount->resize(found.size);
                    spdlog::info("{}: its size is now {}", found.name, size_text(found.size));
                }
            }
        } catch (const std::exception& error) {
            spdlog::error("disks of the account: {}", error.what());
        }
        for (const auto& disk : disks)
            if (disk->mount) disk->core->start(*disk->meta);
    });

    const auto describe = [&] {
        const std::lock_guard guard(mutex);
        auto text = std::format("Telegram: {}\n", !connection.empty() ? connection
                                                  : !client           ? "replaced by a local folder"
                                                  : client->online()  ? "connected"
                                                                      : "offline");
        std::uint64_t cached = 0;
        for (const auto& disk : disks) {
            text += std::format("{}  {}: ", disk->config.letter, disk->config.name);
            if (disk->mount) {
                const auto used = disk->core->stored();
                text += std::format("{} used of {}{}\n", used ? size_text(*used) : "?", size_text(disk->config.size),
                                    disk->core->writable() ? "" : ", read-only");
                const auto waiting = disk->core->waiting();
                const auto count = [](auto number, std::string_view what) { return std::format("{} {}{}", number, what, number == 1 ? "" : "s"); };
                if (waiting.files > 0 || waiting.operations > 0)
                    text += std::format("    waiting to be sent: {} ({}), {}\n", count(waiting.files, "file"), size_text(waiting.bytes),
                                        count(waiting.operations, "change"));
                if (!waiting.problem.empty()) text += std::format("    {}\n", waiting.problem);
                cached += disk->core->cached();
            }
            if (!disk->error.empty()) text += std::format("{}{}\n", disk->mount ? "    " : "not mounted, ", disk->error);
        }
        return text + others + std::format("Cache: {} of {}\n", size_text(cached), size_text(config.cache_max_bytes));
    };

    std::exception_ptr failure;
    try {
        server.emplace(config.data_dir / "run" / "tgdiskd.sock");
        server->run([&](const std::string& question) -> std::optional<std::string> {
            if (question == "stop") return std::nullopt;
            return describe();
        });
    } catch (...) {
        failure = std::current_exception();
    }

    // Running reads fail at once, instead of holding up the unmount for up to 30 s.
    for (const auto& disk : disks)
        if (disk->data) disk->data->close();
    for (const auto& disk : disks) disk->mount.reset();
    background.join();
    spdlog::info("disks unmounted");
    if (failure) std::rethrow_exception(failure);
}

}  // namespace

int main(int argc, char** argv) {
    CLI::App app{"tgdisk daemon"};
    app.allow_windows_style_options(false);
    std::string config_file;
    std::string local_store;
    app.add_option("--config", config_file, "Configuration file");
    app.add_option("--local-store", local_store, "Replaces Telegram with this folder, to test without a network");
    CLI11_PARSE(app, argc, argv);
    try {
        const auto file = config_file.empty() ? default_folders().config / "config.toml" : fs::path(config_file);
        const auto config = load_config(file);
        fs::create_directories(config.data_dir / "disks");
        make_private(config.data_dir / "disks");  // names of the user's files, and key of each disk
        // shortcut: a configuration error has no log yet; "tgdisk mount" detects it before starting the daemon.
        spdlog::file_event_handlers on_log;
        on_log.after_open = [](const std::string& log, std::FILE*) { make_private(log); };  // it contains file names
        spdlog::set_default_logger(
            spdlog::rotating_logger_mt("tgdiskd", utf8(config.data_dir / "tgdiskd.log"), 1 << 20, 1, false, on_log));
        spdlog::set_pattern("%Y-%m-%d %H:%M:%S %l: %v");
        spdlog::set_level(spdlog::level::from_str(config.log_level));
        spdlog::flush_on(spdlog::level::info);
        // When Windows shuts down, it then ends the programs first: what they close on the way is still recorded.
        SetProcessShutdownParameters(0x100, 0);
        run(config, file, local_store);
        return 0;
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return 1;
    }
}
