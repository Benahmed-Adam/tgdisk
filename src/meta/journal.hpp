#pragma once

#include <filesystem>
#include <mutex>
#include <string>

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgfs {

// Ajoute le fichier à l'arbre et au journal, avec les dossiers manquants, en une seule transaction.
void commit_file(Index& index, const TgPath& path, const File& file, std::int64_t mtime_ns, const Id& writer);

// Publie sur META les enregistrements en attente. Lève Error si META a avancé sans cet index : publier par-dessus
// créerait deux suites concurrentes du journal, et plus aucun rebuild ne serait possible.
void sync(Index& index, MetaLog& meta);

// Applique à l'index ce que META a publié depuis, sans rien publier. Renvoie le nombre d'opérations ajoutées, et lève
// Error si les deux ont divergé. `mutex` protège l'index et reste libre pendant les échanges avec META.
std::int64_t catch_up(Index& index, std::mutex& mutex, MetaLog& meta);

// Remplace l'index par celui que décrit META, et signale les blocs absents ou orphelins sur DATA.
void rebuild(const std::filesystem::path& index_file, MetaLog& meta, BlockStore& data);

}  // namespace tgfs
