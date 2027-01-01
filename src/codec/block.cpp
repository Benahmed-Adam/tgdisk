#include "codec/block.hpp"

#include <blake3.h>

#include <algorithm>

namespace tgdisk {
namespace {

// Part of the stored format, like the caption of the messages: changing it would make existing disks unreadable.
constexpr std::array magic{std::byte{'T'}, std::byte{'G'}, std::byte{'F'}, std::byte{'B'}};
constexpr std::uint16_t version = 1;
constexpr std::uint8_t hash_blake3 = 1;
constexpr std::size_t hashed_footer = 56;  // footer bytes covered by footer_hash

template <class T>
void append(Bytes& out, T value) {
    for (std::size_t i = 0; i < sizeof(T); ++i) out.push_back(static_cast<std::byte>(value >> (8 * i)));
}

template <class T>
T read(View in, std::size_t offset) {
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i) value |= static_cast<T>(std::to_integer<T>(in[offset + i]) << (8 * i));
    return value;
}

}  // namespace

Bytes blake3(std::initializer_list<View> parts) {
    blake3_hasher hasher;
    blake3_hasher_init(&hasher);
    for (const auto part : parts) blake3_hasher_update(&hasher, part.data(), part.size());
    Bytes hash(hash_size);
    blake3_hasher_finalize(&hasher, reinterpret_cast<std::uint8_t*>(hash.data()), hash.size());
    return hash;
}

std::uint32_t frame_count(std::uint64_t data_size) {
    return static_cast<std::uint32_t>((data_size + FrameCodec::frame_payload - 1) / FrameCodec::frame_payload);
}

std::uint64_t frames_size(std::uint64_t block_size) {
    constexpr std::uint64_t stored = FrameCodec::frame_payload + hash_size;  // a whole frame and its hash
    if (block_size < footer_size) throw Error("this file is not a block");
    const auto rest = block_size - footer_size, frames = (rest + stored - 1) / stored;
    if (rest < frames * hash_size || frame_count(rest - frames * hash_size) != frames) throw Error("this file is not a block");
    return rest - frames * hash_size;
}

Bytes make_trailer(const BlockFooter& footer, View frame_hashes) {
    Bytes out(frame_hashes.begin(), frame_hashes.end());
    out.insert(out.end(), footer.file_id.begin(), footer.file_id.end());
    append(out, footer.generation);
    append(out, footer.block_index);
    append(out, footer.block_count);
    append(out, frame_size);
    append(out, frame_count(footer.data_size));
    append(out, footer.data_size);
    append(out, version);
    append(out, FrameCodec::cipher);
    append(out, hash_blake3);
    append(out, std::uint32_t{0});
    const auto hash = blake3({out});
    out.insert(out.end(), hash.begin(), hash.end());
    append(out, static_cast<std::uint32_t>(footer_size));
    out.insert(out.end(), magic.begin(), magic.end());
    return out;
}

Trailer parse_trailer(View trailer) {
    if (trailer.size() < footer_size || !std::ranges::equal(trailer.last(4), magic))
        throw Error("block footer missing or damaged");
    const auto raw = trailer.last(footer_size);
    const auto table = trailer.first(trailer.size() - footer_size);
    if (read<std::uint32_t>(raw, 88) != footer_size || read<std::uint16_t>(raw, 48) != version)
        throw Error("unknown block version or damaged footer");
    if (!std::ranges::equal(blake3({table, raw.first(hashed_footer)}), raw.subspan(hashed_footer, hash_size)))
        throw Error("damaged block hash table or footer");

    Trailer out;
    std::ranges::copy(raw.first(16), out.footer.file_id.begin());
    out.footer.generation = read<std::uint64_t>(raw, 16);
    out.footer.block_index = read<std::uint32_t>(raw, 24);
    out.footer.block_count = read<std::uint32_t>(raw, 28);
    out.footer.data_size = read<std::uint64_t>(raw, 40);
    out.frame_hashes.assign(table.begin(), table.end());
    if (read<std::uint32_t>(raw, 32) != frame_size || read<std::uint8_t>(raw, 50) != FrameCodec::cipher ||
        read<std::uint8_t>(raw, 51) != hash_blake3)
        throw Error("block written with an unsupported cipher or hash");
    if (out.footer.data_size > std::uint64_t{max_frames_per_block} * FrameCodec::frame_payload ||
        read<std::uint32_t>(raw, 36) != frame_count(out.footer.data_size) ||
        table.size() != frame_count(out.footer.data_size) * hash_size)
        throw Error("inconsistent block footer");
    return out;
}

}  // namespace tgdisk
