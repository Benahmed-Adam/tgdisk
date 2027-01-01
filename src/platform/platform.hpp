#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace tgfs {

struct Folders {
    std::filesystem::path config;
    std::filesystem::path data;  // index, session, staging
    std::filesystem::path cache;
    std::filesystem::path mount;
};

Folders default_folders();

// Un seul processus à la fois sur un dossier de données. Le système libère le verrou si le processus meurt.
class ProcessLock {
public:
    explicit ProcessLock(const std::filesystem::path& file);
    ~ProcessLock();
    ProcessLock(const ProcessLock&) = delete;
    ProcessLock& operator=(const ProcessLock&) = delete;

private:
    std::intptr_t handle_;
};

// Réserve un dossier, et ce qu'il contient, à l'utilisateur courant.
void make_private(const std::filesystem::path& folder);

// Vrai si le programme tourne en administrateur.
bool is_elevated();

// Dossier du programme en cours.
std::filesystem::path program_folder();

// Lance un programme qui survivra à celui-ci, et attend que `ready` soit vrai. Renvoie faux s'il s'arrête avant.
bool start_background(const std::filesystem::path& program, const std::vector<std::string>& arguments,
                      const std::filesystem::path& folder, const std::function<bool()>& ready);

// Lit une ligne au clavier, sans l'afficher si `secret`.
std::string read_line(bool secret);

std::string utf8(const std::filesystem::path& path);
std::int64_t mtime_ns(const std::filesystem::path& file);

std::string read_file(const std::filesystem::path& file);
// Passe par un fichier temporaire renommé : un arrêt brutal ne laisse jamais un fichier tronqué.
void write_file(const std::filesystem::path& file, std::string_view content);

}  // namespace tgfs
