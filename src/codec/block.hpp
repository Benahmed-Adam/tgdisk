#pragma once

#include <initializer_list>

#include "core/types.hpp"

namespace tgfs {

inline constexpr std::uint32_t frame_size = 1 << 20;  // trame stockée
inline constexpr std::uint32_t max_frames_per_block = 256;
inline constexpr std::size_t hash_size = 32;
inline constexpr std::size_t footer_size = 96;

// Octets utiles d'une trame. À toujours demander ici : le codec chiffré y perdra 16 octets.
struct FrameCodec {
    static constexpr std::uint8_t cipher = 0;
    static constexpr std::uint32_t frame_payload = frame_size;
};

struct BlockFooter {
    Id file_id{};
    std::uint64_t generation = 0;
    std::uint32_t block_index = 0;
    std::uint32_t block_count = 0;
    std::uint64_t data_size = 0;
};

Bytes blake3(std::initializer_list<View> parts);

std::uint32_t frame_count(std::uint64_t data_size);

// Table de hash puis pied : ce qui suit les trames dans un bloc.
Bytes make_trailer(const BlockFooter& footer, View frame_hashes);

struct Trailer {
    BlockFooter footer;
    Bytes frame_hashes;
};

// Lève Error si un seul octet de la table ou du pied a changé.
Trailer parse_trailer(View trailer);

}  // namespace tgfs
