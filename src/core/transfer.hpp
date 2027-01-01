#pragma once

#include <filesystem>
#include <vector>

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgfs {

struct PutOptions {
    std::filesystem::path staging;  // dossier vidé à chaque envoi
    std::uint32_t frames_per_block;
    Id writer;
};

// Envoie un fichier local, en réutilisant les blocs inchangés de la version précédente.
void put_file(Index& index, BlockStore& data, MetaLog& meta, const std::filesystem::path& local, const TgPath& remote,
              const PutOptions& options);

// Récupère un fichier en vérifiant chaque trame. N'écrase jamais `local`.
void get_file(Index& index, BlockStore& data, const TgPath& remote, const std::filesystem::path& local);

struct BenchResult {
    std::uint64_t bytes = 0;         // lus à la suite, en `seconds`
    double seconds = 0;
    std::vector<double> seeks;       // durée des 100 sauts en secondes, triées
    std::vector<double> busy_seeks;  // de même, pendant une lecture suivie en priorité basse
};

// Lit un fichier à la suite pendant une minute au plus, puis deux fois 100 trames au hasard. N'envoie rien.
BenchResult bench_file(Index& index, BlockStore& data, const TgPath& remote);

}  // namespace tgfs
