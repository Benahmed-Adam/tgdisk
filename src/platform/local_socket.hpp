#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace tgdisk {

// How tgdisk talks to the daemon: a one-line question, a text answer. The folder of the socket is reserved for the current
// user.
class LocalServer {
public:
    // Replaces a socket left by a crash: the caller guarantees that no other daemon is running.
    explicit LocalServer(const std::filesystem::path& socket);
    ~LocalServer();
    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

    // Handles the questions one by one, until `answer` returns nullopt. The connection of that last question only gets its
    // answer, empty, on destruction: its author thus knows when everything is finished.
    void run(const std::function<std::optional<std::string>(const std::string&)>& answer);

private:
    std::filesystem::path socket_;
    std::intptr_t listener_;
    std::intptr_t last_;
};

// Answer of the daemon, or nullopt if it is not running. Throws Error if it does not answer within 30 s.
std::optional<std::string> ask_server(const std::filesystem::path& socket, const std::string& question);

}  // namespace tgdisk
