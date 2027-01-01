#pragma once

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace tgfs {

// Par où tgfs parle au démon : une question d'une ligne, une réponse en texte. Le dossier de la socket est réservé à
// l'utilisateur courant.
class LocalServer {
public:
    // Remplace une socket laissée par un arrêt brutal : l'appelant garantit qu'aucun autre démon ne tourne.
    explicit LocalServer(const std::filesystem::path& socket);
    ~LocalServer();
    LocalServer(const LocalServer&) = delete;
    LocalServer& operator=(const LocalServer&) = delete;

    // Traite les questions une par une, jusqu'à ce que `answer` renvoie nullopt. La connexion de cette dernière question
    // ne reçoit sa réponse, vide, qu'à la destruction : son auteur sait ainsi quand tout est terminé.
    void run(const std::function<std::optional<std::string>(const std::string&)>& answer);

private:
    std::filesystem::path socket_;
    std::intptr_t listener_;
    std::intptr_t last_;
};

// Réponse du démon, ou nullopt s'il ne tourne pas. Lève Error s'il ne répond pas en 30 s.
std::optional<std::string> ask_server(const std::filesystem::path& socket, const std::string& question);

}  // namespace tgfs
