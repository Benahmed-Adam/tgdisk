#include "core/frames.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>

#include "codec/block.hpp"
#include "codec/cipher.hpp"

namespace tgdisk {
namespace {

std::uint32_t trailer_size(const BlockStore& data, const BlockRef& block) {
    return static_cast<std::uint32_t>(frame_count(block.data_size) * hash_size + footer_size + (data.cipher() ? Cipher::overhead : 0));
}

Bytes open_trailer(const BlockStore& data, const BlockRef& block, const Id& file_id, std::uint32_t block_index, View bytes) {
    const auto* cipher = data.cipher();
    auto trailer = parse_trailer(cipher ? cipher->open(sealed_trailer, bytes, block.uid) : Bytes(bytes.begin(), bytes.end()));
    if (trailer.footer.file_id != file_id || trailer.footer.block_index != block_index ||
        trailer.footer.data_size != block.data_size)
        throw Error(std::format("block {} belongs to another file", hex(block.uid)));
    return std::move(trailer.frame_hashes);
}

}  // namespace

bool frames_valid(View frames, View hashes) {
    for (; !frames.empty(); hashes = hashes.subspan(hash_size)) {
        const auto frame = frames.first(std::min<std::size_t>(frames.size(), FrameCodec::frame_payload));
        if (!std::ranges::equal(blake3({frame}), hashes.first(hash_size))) return false;
        frames = frames.subspan(frame.size());
    }
    return true;
}

Bytes read_hashes(BlockStore& data, const BlockRef& block, const Id& file_id, std::uint32_t block_index, Priority priority) {
    return open_trailer(data, block, file_id, block_index,
                        data.read(block.message_id, block.data_size, trailer_size(data, block), priority).get());
}

Bytes read_to_end(BlockStore& data, BlockRef& block, const Id& file_id, std::uint32_t block_index, std::uint32_t first,
                  Priority priority) {
    const auto offset = std::uint64_t{first} * FrameCodec::frame_payload;
    const auto size = static_cast<std::uint32_t>(block.data_size - offset), trailer = trailer_size(data, block);
    auto bytes = data.read(block.message_id, offset, size + trailer, priority).get();
    if (bytes.size() != std::size_t{size} + trailer) throw Error(std::format("block {} is cut short", hex(block.uid)));
    block.frame_hashes = open_trailer(data, block, file_id, block_index, View(bytes).subspan(size));
    bytes.resize(size);
    if (const auto* cipher = data.cipher()) cipher->crypt(block.uid, offset, bytes);
    if (frames_valid(bytes, View(block.frame_hashes).subspan(first * hash_size))) return bytes;
    return read_frames(data, block, first, frame_count(block.data_size) - first, priority);  // as after any corrupted frame
}

Bytes read_frames(BlockStore& data, const BlockRef& block, std::uint32_t first, std::uint32_t count, Priority priority) {
    const auto offset = std::uint64_t{first} * FrameCodec::frame_payload;
    const auto size = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(block.data_size - offset, std::uint64_t{count} * FrameCodec::frame_payload));
    for (int attempt = 0; attempt < 2; ++attempt) {
        auto bytes = data.read(block.message_id, offset, size, priority).get();
        if (const auto* cipher = data.cipher()) cipher->crypt(block.uid, offset, bytes);
        if (bytes.size() == size && frames_valid(bytes, View(block.frame_hashes).subspan(first * hash_size))) return bytes;
        spdlog::warn("block {}: corrupted frame, trying again", hex(block.uid));
    }
    throw Error(std::format("block {}: corrupted frame on DATA", hex(block.uid)));
}

}  // namespace tgdisk
