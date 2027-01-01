#include "core/frames.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <format>

#include "codec/block.hpp"
#include "codec/cipher.hpp"

namespace tgdisk {

bool frames_valid(View frames, View hashes) {
    for (; !frames.empty(); hashes = hashes.subspan(hash_size)) {
        const auto frame = frames.first(std::min<std::size_t>(frames.size(), FrameCodec::frame_payload));
        if (!std::ranges::equal(blake3({frame}), hashes.first(hash_size))) return false;
        frames = frames.subspan(frame.size());
    }
    return true;
}

Bytes read_hashes(BlockStore& data, const BlockRef& block, const Id& file_id, std::uint32_t block_index, Priority priority) {
    const auto* cipher = data.cipher();
    const auto size = static_cast<std::uint32_t>(frame_count(block.data_size) * hash_size + footer_size + (cipher ? Cipher::overhead : 0));
    auto bytes = data.read(block.message_id, block.data_size, size, priority).get();
    if (cipher) bytes = cipher->open(sealed_trailer, bytes, block.uid);
    auto trailer = parse_trailer(bytes);
    if (trailer.footer.file_id != file_id || trailer.footer.block_index != block_index ||
        trailer.footer.data_size != block.data_size)
        throw Error(std::format("block {} belongs to another file", hex(block.uid)));
    return std::move(trailer.frame_hashes);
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
