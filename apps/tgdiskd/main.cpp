// The daemon: mounts the disk, then connects to Telegram in the background. "tgdisk mount" starts it, "tgdisk unmount" stops
// it.
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/spdlog.h>

#include <CLI/CLI.hpp>
#include <format>
#include <thread>

#include "core/config.hpp"
#include "core/file_system.hpp"
#include "platform/local_socket.hpp"
#include "platform/platform.hpp"
#include "transport/local_store.hpp"
#include "transport/telegram_store.hpp"
#include "vfs/mount.hpp"

namespace fs = std::filesystem;
using namespace tgdisk;

namespace {

// What the background connection came to.
class Progress {
public:
    void set(std::string text) {
        const std::lock_guard lock(mutex_);
        text_ = std::move(text);
    }
    std::string get() {
        const std::lock_guard lock(mutex_);
        return text_;
    }

private:
    std::mutex mutex_;
    std::string text_ = "connecting";
};

void run(const Config& config, const std::string& local_store) {
    if (is_elevated())
        throw Error("run tgdisk without administrator rights: Explorer would not see the disk");

    // Destroyed after the lock: when "tgdisk unmount" ends, another command can take it at once.
    std::optional<LocalServer> server;
    const ProcessLock lock(config.data_dir / "tgdisk.lock");
    Index index(config.data_dir / "index.db");
    index.check();

    std::shared_ptr<TelegramClient> client;
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
    if (local_store.empty()) {
        if (config.data_chat_id == 0 || config.meta_chat_id == 0) throw Error("no channel configured: run \"tgdisk init\"");
        client = std::make_shared<TelegramClient>(config.data_dir / "session", config.cache_dir);
        data = std::make_unique<TelegramStore>(client, config.data_chat_id);
        meta = std::make_unique<TelegramMetaLog>(client, config.meta_chat_id);
    } else {
        data = std::make_unique<LocalStore>(fs::path(local_store) / "data");
        meta = std::make_unique<LocalMetaLog>(fs::path(local_store) / "meta");
    }

    FileSystemCore core(index, *data, {config.cache_dir / "frames", config.cache_max_bytes, config.min_disk_free},
                        config.prefetch_frames);
    auto disk = mount_disk(core, config.mount_point, config.volume_label);
    spdlog::info("disk mounted on {}", config.mount_point);

    Progress progress;
    std::thread connection([&] {
        try {
            if (client) client->connect();
            const auto added = core.catch_up(*meta);
            spdlog::info("connected, {} operations received from META", added);
            progress.set("");
        } catch (const std::exception& error) {
            spdlog::error("{}", error.what());
            progress.set(error.what());
        }
    });

    std::exception_ptr failure;
    try {
        server.emplace(config.data_dir / "run" / "tgdiskd.sock");
        server->run([&](const std::string& question) -> std::optional<std::string> {
            if (question == "stop") return std::nullopt;
            auto state = progress.get();
            if (state.empty()) state = !client ? "local folder" : client->online() ? "connected" : "offline";
            return std::format("Disk: {}, read-only\nTelegram: {}\nCache: {:.1f} GB of {:.1f} GB\n",
                               config.mount_point, state, core.cached() / 1e9, config.cache_max_bytes / 1e9);
        });
    } catch (...) {
        failure = std::current_exception();
    }

    // Running reads fail at once, instead of holding up the unmount for up to 30 s.
    data->close();
    disk.reset();
    connection.join();
    spdlog::info("disk unmounted");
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
        const auto config = load_config(config_file.empty() ? default_folders().config / "config.toml" : fs::path(config_file));
        fs::create_directories(config.data_dir);
        // shortcut: a configuration error has no log yet; "tgdisk mount" detects it before starting the daemon.
        spdlog::set_default_logger(spdlog::rotating_logger_mt("tgdiskd", utf8(config.data_dir / "tgdiskd.log"), 1 << 20, 1));
        spdlog::set_pattern("%Y-%m-%d %H:%M:%S %l: %v");
        spdlog::set_level(spdlog::level::from_str(config.log_level));
        spdlog::flush_on(spdlog::level::info);
        run(config, local_store);
        return 0;
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return 1;
    }
}
