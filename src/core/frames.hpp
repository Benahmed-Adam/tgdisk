#pragma once

#include "index/index.hpp"
#include "transport/block_store.hpp"

namespace tgfs {

// Trames par requête de lecture anticipée. Assez pour le débit, assez peu pour qu'une application qui attend une trame
// déjà en route ne patiente pas plus de 2 secondes.
inline constexpr std::uint32_t prefetch_group = 8;

// Vrai si `frames`, une ou plusieurs trames à la suite, a les hash attendus.
bool frames_valid(View frames, View hashes);

// Table de hash du bloc n° `block_index` d'un fichier, lue dans son pied : après un rebuild, l'index ne la connaît plus.
Bytes read_hashes(BlockStore& data, const BlockRef& block, const Id& file_id, std::uint32_t block_index, Priority priority);

// Lit et vérifie `count` trames à partir de `first`, ou moins à la fin du bloc.
Bytes read_frames(BlockStore& data, const BlockRef& block, std::uint32_t first, std::uint32_t count, Priority priority);

}  // namespace tgfs
