#include "platform/local_socket.hpp"

#include <catch2/catch_test_macros.hpp>
#include <future>

#include "folder.hpp"
#include "platform/platform.hpp"

using namespace std::chrono_literals;
using namespace tgfs;

TEST_CASE("socket locale : questions, arrêt, et reprise après un arrêt brutal") {
    const Folder folder;
    const auto path = folder.path / "run" / "été.sock";
    CHECK_FALSE(ask_server(path, "status"));

    std::filesystem::create_directories(path.parent_path());
    write_file(path, "reste d'un arrêt brutal");
    CHECK_FALSE(ask_server(path, "status"));

    std::optional<LocalServer> server(path);
    auto running = std::async(std::launch::async, [&] {
        server->run([](const std::string& question) -> std::optional<std::string> {
            if (question == "stop") return std::nullopt;
            return "reçu : " + question + "\nfin\n";
        });
    });
    CHECK(ask_server(path, "status") == "reçu : status\nfin\n");
    CHECK(ask_server(path, std::string(3000, 'a')) == "reçu : " + std::string(3000, 'a') + "\nfin\n");

    // L'auteur de l'arrêt n'est libéré qu'une fois tout terminé.
    auto stop = std::async(std::launch::async, [&] { return ask_server(path, "stop"); });
    running.get();
    CHECK(stop.wait_for(50ms) == std::future_status::timeout);
    server.reset();
    CHECK(stop.get() == "");
    CHECK_FALSE(ask_server(path, "status"));
}
