#include "platform/local_socket.hpp"

#include <algorithm>
#include <format>
#include <system_error>

#include <winsock2.h>

#include <afunix.h>

#include "core/types.hpp"
#include "platform/platform.hpp"

namespace fs = std::filesystem;

namespace tgfs {
namespace {

using Socket = SOCKET;
const Socket no_socket = INVALID_SOCKET;
void close_socket(Socket socket) { closesocket(socket); }
int last_error() { return WSAGetLastError(); }
void start_sockets() {
    static const int result = [] {
        WSADATA data;
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (result != 0) throw Error("sockets de Windows indisponibles");
}

[[noreturn]] void fail(const fs::path& path) {
    throw Error(std::format("socket {} : {}", utf8(path), std::system_category().message(last_error())));
}

sockaddr_un address(const fs::path& path) {
    sockaddr_un out{};
    out.sun_family = AF_UNIX;
    const auto text = utf8(path);
    if (text.size() >= sizeof(out.sun_path))
        throw Error(std::format("chemin trop long pour une socket : {}, choisissez un data_dir plus court", text));
    std::ranges::copy(text, out.sun_path);
    return out;
}

Socket open_socket(const fs::path& path) {
    start_sockets();
    const Socket opened = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (opened == no_socket) fail(path);
    return opened;
}

void send_all(Socket socket, std::string_view text) {
    while (!text.empty()) {
        const auto sent = ::send(socket, text.data(), static_cast<int>(text.size()), 0);
        if (sent <= 0) return;
        text.remove_prefix(static_cast<std::size_t>(sent));
    }
}

void limit_wait(Socket socket, int seconds) {
    const DWORD patience = static_cast<DWORD>(seconds) * 1000;
    ::setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&patience), sizeof(patience));
}

// Texte reçu avant `end`, ou nullopt si `end` n'arrive pas.
std::optional<std::string> receive(Socket socket, char end) {
    std::string text;
    char buffer[512];
    while (text.size() < 65536) {
        const auto count = ::recv(socket, buffer, sizeof(buffer), 0);
        if (count <= 0) return std::nullopt;
        text.append(buffer, static_cast<std::size_t>(count));
        if (const auto position = text.find(end); position != std::string::npos) return text.substr(0, position);
    }
    return std::nullopt;
}

// Envoie la réponse et ferme quand le client l'a lue : sous Windows, fermer aussitôt peut perdre la fin de l'échange.
void finish(Socket client, std::string reply) {
    send_all(client, reply += '\0');
    char nothing = 0;
    ::recv(client, &nothing, 1, 0);
    close_socket(client);
}

}  // namespace

LocalServer::LocalServer(const fs::path& socket) : socket_(socket), last_(static_cast<std::intptr_t>(no_socket)) {
    fs::create_directories(socket.parent_path());
    make_private(socket.parent_path());
    fs::remove(socket);
    const auto target = address(socket);
    const auto listener = open_socket(socket);
    if (::bind(listener, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0 || ::listen(listener, 8) != 0) {
        close_socket(listener);
        fail(socket);
    }
    listener_ = static_cast<std::intptr_t>(listener);
}

LocalServer::~LocalServer() {
    close_socket(static_cast<Socket>(listener_));
    std::error_code ignored;
    fs::remove(socket_, ignored);
    if (static_cast<Socket>(last_) != no_socket) finish(static_cast<Socket>(last_), {});
}

void LocalServer::run(const std::function<std::optional<std::string>(const std::string&)>& answer) {
    for (;;) {
        const auto client = ::accept(static_cast<Socket>(listener_), nullptr, nullptr);
        if (client == no_socket) fail(socket_);
        limit_wait(client, 5);  // un client muet ne doit pas bloquer les suivants
        const auto question = receive(client, '\n');
        if (!question) {
            close_socket(client);
            continue;
        }
        const auto reply = answer(*question);
        if (!reply) {
            last_ = static_cast<std::intptr_t>(client);
            return;
        }
        finish(client, *reply);
    }
}

std::optional<std::string> ask_server(const fs::path& socket, const std::string& question) {
    const auto target = address(socket);
    const auto client = open_socket(socket);
    if (::connect(client, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) != 0) {
        close_socket(client);
        return std::nullopt;
    }
    limit_wait(client, 30);
    send_all(client, question + '\n');
    auto reply = receive(client, '\0');
    close_socket(client);
    if (!reply) throw Error("le démon tgfsd ne répond pas");
    return reply;
}

}  // namespace tgfs
