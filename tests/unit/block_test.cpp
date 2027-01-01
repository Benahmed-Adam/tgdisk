#include <catch2/catch_test_macros.hpp>

#include "codec/block.hpp"
#include "platform/platform.hpp"

using namespace tgdisk;

namespace {

// 17 payload bytes, then table and footer. Produced by an implementation independent of the code under test.
Bytes reference_block() {
    const auto content = read_file(TGDISK_FIXTURES "/block_v1.bin");
    const auto* data = reinterpret_cast<const std::byte*>(content.data());
    return {data, data + content.size()};
}

}  // namespace

TEST_CASE("the reference block is read and rewritten identically") {
    const auto block = reference_block();
    const auto trailer = View(block).subspan(17);
    const auto parsed = parse_trailer(trailer);
    CHECK(hex(parsed.footer.file_id) == "000102030405060708090a0b0c0d0e0f");
    CHECK(parsed.footer.generation == 3);
    CHECK(parsed.footer.block_index == 1);
    CHECK(parsed.footer.block_count == 2);
    CHECK(parsed.footer.data_size == 17);
    CHECK(parsed.frame_hashes == blake3({View(block).first(17)}));
    CHECK(make_trailer(parsed.footer, parsed.frame_hashes) == Bytes(trailer.begin(), trailer.end()));
}

TEST_CASE("every byte of the table and footer is protected") {
    const auto block = reference_block();
    for (std::size_t i = 17; i < block.size(); ++i) {
        auto damaged = block;
        damaged[i] ^= std::byte{1};
        INFO("byte " << i);
        CHECK_THROWS_AS(parse_trailer(View(damaged).subspan(17)), Error);
    }
    CHECK_THROWS_AS(parse_trailer(View(block).last(50)), Error);
    CHECK_THROWS_AS(parse_trailer({}), Error);
}

TEST_CASE("number of frames in a block") {
    CHECK(frame_count(0) == 0);
    CHECK(frame_count(1) == 1);
    CHECK(frame_count(frame_size) == 1);
    CHECK(frame_count(frame_size + 1) == 2);
    CHECK(make_trailer({.data_size = 256ull * frame_size}, Bytes(256 * hash_size)).size() == 8288);
}
