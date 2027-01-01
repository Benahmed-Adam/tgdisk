#include "platform/local_socket.hpp"

#include <catch2/catch_test_macros.hpp>
#include <future>

#include "folder.hpp"
#include "platform/platform.hpp"

using namespace std::chrono_literals;
using namespace tgdisk;

TEST_CASE("local socket: questions, stop, and recovery after a crash") {
    const Folder folder;
    const auto path = folder.path / "run" / "café.sock";
    CHECK_FALSE(ask_server(path, "status"));

    std::filesystem::create_directories(path.parent_path());
    write_file(path, "left by a crash");
    CHECK_FALSE(ask_server(path, "status"));

    std::optional<LocalServer> server(path);
    auto running = std::async(std::launch::async, [&] {
        server->run([](const std::string& question) -> std::optional<std::string> {
            if (question == "stop") return std::nullopt;
            return "received: " + question + "\nend\n";
        });
    });
    CHECK(ask_server(path, "status") == "received: status\nend\n");
    CHECK(ask_server(path, std::string(3000, 'a')) == "received: " + std::string(3000, 'a') + "\nend\n");

    // Whoever asks to stop is only released once everything is finished.
    auto stop = std::async(std::launch::async, [&] { return ask_server(path, "stop"); });
    running.get();
    CHECK(stop.wait_for(50ms) == std::future_status::timeout);
    server.reset();
    CHECK(stop.get() == "");
    CHECK_FALSE(ask_server(path, "status"));
}
