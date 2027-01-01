#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <CLI/CLI.hpp>
#include <format>
#include <iostream>

#include <windows.h>

#include "core/config.hpp"
#include "core/transfer.hpp"
#include "meta/journal.hpp"
#include "platform/local_socket.hpp"
#include "platform/platform.hpp"
#include "transport/local_store.hpp"
#include "transport/telegram_store.hpp"

namespace fs = std::filesystem;
using namespace tgfs;

namespace {

std::string ask(std::string_view question, bool secret) {
    std::cerr << question << " : " << std::flush;
    return read_line(secret);
}

// Identifiant de cette machine dans le journal. Hors de l'index, pour survivre à un rebuild.
Id machine_id(const fs::path& data_dir) {
    const auto file = data_dir / "machine_id";
    if (!fs::exists(file)) write_file(file, hex(random_id()));
    const auto id = parse_id(read_file(file));
    if (!id) throw Error(std::format("{} est abîmé", utf8(file)));
    return *id;
}

struct Stores {
    std::unique_ptr<BlockStore> data;
    std::unique_ptr<MetaLog> meta;
};

Stores open_stores(const Config& config, const std::string& local_store) {
    if (!local_store.empty())
        return {std::make_unique<LocalStore>(fs::path(local_store) / "data"),
                std::make_unique<LocalMetaLog>(fs::path(local_store) / "meta")};
    if (config.data_chat_id == 0 || config.meta_chat_id == 0) throw Error("aucun canal configuré : lancez « tgfs init »");
    const auto client = std::make_shared<TelegramClient>(config.data_dir / "session", config.cache_dir);
    client->connect();
    return {std::make_unique<TelegramStore>(client, config.data_chat_id),
            std::make_unique<TelegramMetaLog>(client, config.meta_chat_id)};
}

void mount(const Config& config, const fs::path& socket, const std::string& config_file, const std::string& local_store) {
    if (const auto status = ask_server(socket, "status")) {
        std::cout << "Déjà monté.\n" << *status;
        return;
    }
    // Barres obliques et chemins absolus : le démon a un autre dossier courant.
    std::vector<std::string> arguments;
    const auto add = [&](const char* option, const std::string& path) {
        if (!path.empty()) arguments.insert(arguments.end(), {option, utf8(fs::absolute(path).generic_u8string())});
    };
    add("--config", config_file);
    add("--local-store", local_store);
    const auto daemon = program_folder() / "tgfsd.exe";
    if (!fs::exists(daemon)) throw Error(std::format("{} est introuvable", utf8(daemon)));
    std::optional<std::string> status;
    const auto ready = [&] { return (status = ask_server(socket, "status")).has_value(); };
    if (!start_background(daemon, arguments, config.data_dir, ready)) {
        const auto log = config.data_dir / "tgfsd.log";
        auto reason = fs::exists(log) ? read_file(log) : std::string("aucun journal");
        reason.erase(reason.find_last_not_of("\r\n") + 1);
        throw Error(std::format("le disque n'a pas pu être monté\n{}", reason.substr(reason.rfind('\n') + 1)));
    }
    std::cout << *status;
}

}  // namespace

int main(int argc, char** argv) {
    SetConsoleOutputCP(CP_UTF8);
    CLI::App app{"TgFS : un canal Telegram privé comme espace de fichiers"};
    app.require_subcommand(1);
    app.allow_windows_style_options(false);  // sinon « /films » est lu comme une option sous Windows
    // Mention demandée par la licence de WinFsp.
    app.footer("WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos\nhttps://github.com/winfsp/winfsp");
    std::string config_file;
    std::string local_store;
    app.add_option("--config", config_file, "Fichier de configuration");
    app.add_option("--local-store", local_store, "Remplace Telegram par ce dossier, pour tester sans réseau");

    auto* login = app.add_subcommand("login", "Connecte le compte dédié et enregistre la session");
    auto* init = app.add_subcommand("init", "Crée ou choisit les canaux DATA et META");
    std::string local;
    std::string remote = "/";
    auto* put = app.add_subcommand("put", "Envoie un fichier");
    put->add_option("local", local)->required();
    put->add_option("distant", remote)->required();
    auto* get = app.add_subcommand("get", "Récupère un fichier et vérifie ses hash");
    get->add_option("distant", remote)->required();
    get->add_option("local", local)->required();
    auto* ls = app.add_subcommand("ls", "Liste un dossier");
    ls->add_option("distant", remote);
    auto* rebuild_index = app.add_subcommand("rebuild", "Reconstruit l'index depuis META");
    auto* bench = app.add_subcommand("bench", "Mesure le débit et la latence des sauts dans un fichier déjà envoyé");
    bench->add_option("distant", remote)->required();
    auto* mount_disk = app.add_subcommand("mount", "Monte le disque en lecture seule");
    auto* unmount = app.add_subcommand("unmount", "Démonte le disque");
    auto* status = app.add_subcommand("status", "Affiche la connexion et le cache du disque monté");
    CLI11_PARSE(app, argc, argv);

    try {
        spdlog::set_default_logger(spdlog::stderr_color_mt("tgfs"));
        spdlog::set_pattern("%^%v%$");
        const auto config_path = config_file.empty() ? default_folders().config / "config.toml" : fs::path(config_file);
        const auto config = load_config(config_path);
        spdlog::set_level(spdlog::level::from_str(config.log_level));
        fs::create_directories(config.data_dir);
        const auto index_file = config.data_dir / "index.db";

        if (*ls) {
            for (const auto& entry : Index(index_file).list(TgPath::parse(remote)))
                std::cout << std::format("{:>15}  {}{}\n", entry.directory ? "-" : std::to_string(entry.size), entry.name,
                                         entry.directory ? "/" : "");
            return 0;
        }

        const auto socket = config.data_dir / "run" / "tgfsd.sock";
        if (*mount_disk) {
            mount(config, socket, config_file, local_store);
            return 0;
        }
        if (*unmount || *status) {
            const auto answer = ask_server(socket, *unmount ? "stop" : "status");
            std::cout << (!answer ? "Aucun disque monté.\n" : *unmount ? "Disque démonté.\n" : *answer);
            return 0;
        }

        const ProcessLock lock(config.data_dir / "tgfs.lock");
        if (*login) {
            TelegramClient(config.data_dir / "session", config.cache_dir).connect(ask);
            spdlog::info("Session enregistrée. Étape suivante : tgfs init");
        } else if (*init) {
            TelegramClient client(config.data_dir / "session", config.cache_dir);
            client.connect();
            auto data = config.data_chat_id, meta = config.meta_chat_id;
            if (data == 0 && meta == 0) {
                data = client.find_or_create_channel("TgFS DATA");
                meta = client.find_or_create_channel("TgFS META");
                save_channels(config_path, data, meta);
            }
            spdlog::info("DATA : {} ({})", client.channel_title(data), data);
            spdlog::info("META : {} ({})", client.channel_title(meta), meta);
            spdlog::info("Si ces canaux contiennent déjà des fichiers, lancez tgfs rebuild");
        } else if (*rebuild_index) {
            const auto stores = open_stores(config, local_store);
            rebuild(index_file, *stores.meta, *stores.data);
        } else {
            const auto stores = open_stores(config, local_store);
            Index index(index_file);
            if (*put) {
                const fs::path file = local;
                if (remote.ends_with('/') || index.is_directory(TgPath::parse(remote))) remote += '/' + utf8(file.filename());
                put_file(index, *stores.data, *stores.meta, file, TgPath::parse(remote),
                         {config.data_dir / "staging", config.frames_per_block, machine_id(config.data_dir)});
            } else if (*get) {
                const auto path = TgPath::parse(remote);
                fs::path file = local;
                if (fs::is_directory(file) && !path.names.empty()) file /= path.names.back();
                get_file(index, *stores.data, path, file);
            } else if (*bench) {
                const auto [bytes, seconds, seeks, busy_seeks] = bench_file(index, *stores.data, TgPath::parse(remote));
                const auto speed = bytes * 8 / seconds / 1e6;
                const auto latency = [](const std::vector<double>& sorted) {
                    return std::format("médiane {:.2f} s, 95 % sous {:.2f} s, maximum {:.2f} s", sorted[49], sorted[94],
                                       sorted[99]);
                };
                const bool reached = speed > 20 && seeks[94] < 2 && busy_seeks[94] < 2;  // le 95e saut sur 100
                std::cout << std::format("Débit soutenu : {:.0f} Mbit/s, sur {:.0f} Mo en {:.0f} s\n", speed, bytes / 1e6,
                                         seconds)
                          << std::format("Latence d'un saut : {}\n", latency(seeks))
                          << std::format("Pendant une lecture suivie : {}\n", latency(busy_seeks))
                          << std::format("Objectif (plus de 20 Mbit/s, 95 % des sauts sous 2 s) : {}\n",
                                         reached ? "atteint" : "manqué");
            }
        }
        return 0;
    } catch (const std::exception& error) {
        spdlog::error("{}", error.what());
        return 1;
    }
}
