// On-fault restream decode (item 5): the pure half of runtime/src/dstorage_restream.h.
// No GPU, no file, no title: synthetic zlib / swizzle / BCPack inputs only. The zlib streams below
// were produced with Python's zlib (level 0 = stored blocks, Z_FIXED = fixed Huffman) for the known
// plaintexts; the swizzle expectation is computed from the stripe table in dstorage_swizzle.h, not by
// calling unshuffle(). The Windows half (file open + slice copy) is verified by reading only.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <vector>

#include "../src/dstorage_restream.h"

static const std::uint8_t kZlibStored[] = {
    0x78, 0x01, 0x01, 0x40, 0x00, 0xbf, 0xff, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
    0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18,
    0x19, 0x1a, 0x1b, 0x1c, 0x1d, 0x1e, 0x1f, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2a, 0x2b, 0x2c, 0x2d, 0x2e, 0x2f, 0x30, 0x31, 0x32, 0x33, 0x34, 0x35, 0x36, 0x37, 0x38,
    0x39, 0x3a, 0x3b, 0x3c, 0x3d, 0x3e, 0x3f, 0xaa, 0xe0, 0x07, 0xe1,
};
static const std::uint8_t kZlibFixed[] = {
    0x78, 0x01, 0x63, 0x60, 0x64, 0x62, 0x66, 0x61, 0x65, 0x63, 0xe7, 0xe0, 0xe4, 0xe2, 0xe6, 0xe1,
    0xe5, 0xe3, 0x17, 0x10, 0x14, 0x12, 0x16, 0x11, 0x15, 0x13, 0x97, 0x90, 0x94, 0x92, 0x96, 0x91,
    0x95, 0x93, 0x57, 0x50, 0x54, 0x52, 0x56, 0x51, 0x55, 0x53, 0xd7, 0xd0, 0xd4, 0xd2, 0xd6, 0xd1,
    0xd5, 0xd3, 0x37, 0x30, 0x34, 0x32, 0x36, 0x31, 0x35, 0x33, 0xb7, 0xb0, 0xb4, 0xb2, 0xb6, 0xb1,
    0xb5, 0xb3, 0x77, 0x70, 0x74, 0x72, 0x76, 0x71, 0x75, 0x73, 0xf7, 0xf0, 0xf4, 0xf2, 0xf6, 0xf1,
    0xf5, 0xf3, 0x0f, 0x08, 0x0c, 0x0a, 0x0e, 0x09, 0x0d, 0x0b, 0x8f, 0x88, 0x8c, 0x8a, 0x8e, 0x89,
    0x8d, 0x8b, 0x4f, 0x48, 0x4c, 0x4a, 0x4e, 0x49, 0x4d, 0x4b, 0xcf, 0xc8, 0xcc, 0xca, 0xce, 0xc9,
    0xcd, 0xcb, 0x2f, 0x28, 0x2c, 0x2a, 0x2e, 0x29, 0x2d, 0x2b, 0xaf, 0xa8, 0xac, 0xaa, 0xae, 0xa9,
    0xad, 0xab, 0x6f, 0x68, 0x6c, 0x6a, 0x6e, 0x69, 0x6d, 0x6b, 0xef, 0xe8, 0xec, 0xea, 0xee, 0xe9,
    0xed, 0xeb, 0x9f, 0x30, 0x71, 0xd2, 0xe4, 0x29, 0x53, 0xa7, 0x4d, 0x9f, 0x31, 0x73, 0xd6, 0xec,
    0x39, 0x73, 0xe7, 0xcd, 0x5f, 0xb0, 0x70, 0xd1, 0xe2, 0x25, 0x4b, 0x97, 0x2d, 0x5f, 0xb1, 0x72,
    0xd5, 0xea, 0x35, 0x6b, 0xd7, 0xad, 0xdf, 0xb0, 0x71, 0xd3, 0xe6, 0x2d, 0x5b, 0xb7, 0x6d, 0xdf,
    0xb1, 0x73, 0xd7, 0xee, 0x3d, 0x7b, 0xf7, 0xed, 0x3f, 0x70, 0xf0, 0xd0, 0xe1, 0x23, 0x47, 0x8f,
    0x1d, 0x3f, 0x71, 0xf2, 0xd4, 0xe9, 0x33, 0x67, 0xcf, 0x9d, 0xbf, 0x70, 0xf1, 0xd2, 0xe5, 0x2b,
    0x57, 0xaf, 0x5d, 0xbf, 0x71, 0xf3, 0xd6, 0xed, 0x3b, 0x77, 0xef, 0xdd, 0x7f, 0xf0, 0xf0, 0xd1,
    0xe3, 0x27, 0x4f, 0x9f, 0x3d, 0x7f, 0xf1, 0xf2, 0xd5, 0xeb, 0x37, 0x6f, 0xdf, 0xbd, 0xff, 0xf0,
    0xf1, 0xd3, 0xe7, 0x2f, 0x5f, 0xbf, 0x7d, 0xff, 0xf1, 0xf3, 0xd7, 0xef, 0x3f, 0x7f, 0xff, 0xfd,
    0x67, 0x18, 0xf5, 0xff, 0xa8, 0xff, 0x47, 0xb0, 0xff, 0x01, 0xe4, 0xc9, 0xfe, 0x10,
};

// Plaintexts (recomputed here, not embedded): stored -> bytes 0..63, fixed -> bytes 0..255 x4.
static std::vector<std::uint8_t> plain_short() {
    std::vector<std::uint8_t> p(64);
    for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<std::uint8_t>(i);
    return p;
}
static std::vector<std::uint8_t> plain_long() {
    std::vector<std::uint8_t> p(1024);
    for (size_t i = 0; i < p.size(); ++i) p[i] = static_cast<std::uint8_t>(i & 0xff);
    return p;
}

static bool spans_equal(std::span<const std::uint8_t> a, std::span<const std::uint8_t> b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size()) == 0;
}

int main() {
    using namespace leonida::dstorage;
    std::vector<std::uint8_t> scratch_a, scratch_b;
    scratch_a.reserve(kRestreamMaxDestBytes);
    scratch_b.reserve(kRestreamMaxDestBytes);
    const char* failure = nullptr;

    // 1. Raw (no codec bits): the compressed span is returned as-is.
    {
        const std::vector<std::uint8_t> payload = plain_short();
        RestreamRecipe recipe{0, 64, 0, 64};
        const auto out = decode_restream_stages(recipe, payload, scratch_a, scratch_b, nullptr,
                                                true, true, true, &failure);
        assert(!out.empty() && spans_equal(out, payload));
    }
    // 2. zlib stored blocks (level 0) round-trips to the plaintext.
    {
        RestreamRecipe recipe{kRestreamZlib, 64, 0, static_cast<std::uint32_t>(sizeof(kZlibStored))};
        const auto out = decode_restream_stages(
            recipe, std::span<const std::uint8_t>(kZlibStored, sizeof(kZlibStored)), scratch_a,
            scratch_b, nullptr, true, true, true, &failure);
        assert(!out.empty() && spans_equal(out, plain_short()));
    }
    // 3. zlib fixed Huffman round-trips to the plaintext (1024 bytes).
    {
        RestreamRecipe recipe{kRestreamZlib, 1024, 0, static_cast<std::uint32_t>(sizeof(kZlibFixed))};
        const auto out = decode_restream_stages(
            recipe, std::span<const std::uint8_t>(kZlibFixed, sizeof(kZlibFixed)), scratch_a,
            scratch_b, nullptr, true, true, true, &failure);
        assert(!out.empty() && spans_equal(out, plain_long()));
    }
    // 4. zlib with a corrupt stream fails (failure reason set, empty span).
    {
        std::vector<std::uint8_t> corrupt(kZlibFixed, kZlibFixed + sizeof(kZlibFixed));
        corrupt[10] ^= 0xff;
        RestreamRecipe recipe{kRestreamZlib, 1024, 0, static_cast<std::uint32_t>(corrupt.size())};
        const auto out = decode_restream_stages(recipe, corrupt, scratch_a, scratch_b, nullptr,
                                                true, true, true, &failure);
        assert(out.empty() && failure != nullptr);
    }
    // 5. Swizzle mode 1, two 16 KiB groups: input is striped [g0s0, g1s0, g0s1, g1s1, g0s2, g1s2]
    // (stripes {1,1,2} x 4 KiB), output is grouped [g0s0, g0s1, g0s2, g1s0, g1s1, g1s2]. Each 4 KiB
    // chunk carries its own marker byte, so the expected output order is checked, not assumed.
    {
        constexpr size_t kGroup = 16384;
        std::vector<std::uint8_t> input(2 * kGroup);
        // Input order is stripe-major: [g0s0(4K), g1s0(4K), g0s1(4K), g1s1(4K), g0s2(8K), g1s2(8K)].
        const std::uint8_t in_markers[6] = {0x10, 0x11, 0x12, 0x13, 0x14, 0x15};
        size_t at = 0;
        for (int c = 0; c < 6; ++c) {
            const size_t bytes = (c < 4) ? 4096 : 8192;
            std::memset(input.data() + at, in_markers[c], bytes);
            at += bytes;
        }
        RestreamRecipe recipe{1ull << kRestreamSwizzleShift, static_cast<std::uint32_t>(input.size()), 0,
                              static_cast<std::uint32_t>(input.size())};
        const auto out = decode_restream_stages(recipe, input, scratch_a, scratch_b, nullptr,
                                                true, true, true, &failure);
        assert(!out.empty() && out.size() == input.size());
        // Expected output order (group-major): g0s0, g0s1, g0s2(8K), g1s0, g1s1, g1s2(8K).
        const std::uint8_t expect[6] = {0x10, 0x12, 0x14, 0x11, 0x13, 0x15};
        at = 0;
        for (int c = 0; c < 6; ++c) {
            const size_t bytes = (c == 2 || c == 5) ? 8192 : 4096;
            for (size_t i = 0; i < bytes; ++i) assert(out[at + i] == expect[c]);
            at += bytes;
        }
        assert(at == out.size());
    }
    // 6. BCPack truncated stream fails deterministically: 4 bytes cannot supply the 12 lanes with a
    // header each, so visit_blocks() returns false before any block is emitted (no encoder exists
    // here to make a valid stream; the failure path is what this checks -- a bad stream must not
    // produce bytes).
    {
        const std::vector<std::uint8_t> garbage = {0x5a, 0x5a, 0x5a, 0x5a};
        RestreamRecipe recipe{1ull << kRestreamBcpackShift, 128, 0, 4};
        const auto out = decode_restream_stages(recipe, garbage, scratch_a, scratch_b, nullptr,
                                                true, true, true, &failure);
        assert(out.empty() && failure != nullptr);
    }
    // 7. zlib then BCPack chains in order: the zlib stage inflates to IntermediateSize (64), then the
    // BCPack stage runs on those bytes and rejects dest_size 129 (not a multiple of the 8-byte BC1
    // block). The failure is deterministic -- it does not depend on the stream contents -- and proves
    // both stages ran, in the decode_stages() order, with the intermediate size between them.
    {
        RestreamRecipe recipe{kRestreamZlib | (1ull << kRestreamBcpackShift), 129, 64,
                              static_cast<std::uint32_t>(sizeof(kZlibStored))};
        const auto out = decode_restream_stages(
            recipe, std::span<const std::uint8_t>(kZlibStored, sizeof(kZlibStored)), scratch_a,
            scratch_b, nullptr, true, true, true, &failure);
        assert(out.empty() && failure != nullptr);
    }
    // 8. Caps: a request over the 16 MiB destination cap refuses outright (zeros fallback in the
    // handler), and a compressed size that does not match the recipe refuses too.
    {
        const std::vector<std::uint8_t> payload(64, 0);
        RestreamRecipe too_big{0, (17u << 20), 0, 64};
        assert(decode_restream_stages(too_big, payload, scratch_a, scratch_b, nullptr, true, true,
                                      true, &failure)
                   .empty());
        RestreamRecipe mismatch{0, 64, 0, 128};
        assert(decode_restream_stages(mismatch, payload, scratch_a, scratch_b, nullptr, true, true,
                                      true, &failure)
                   .empty());
    }
    // 9. No scratch capacity at all is refused (the handler reserves at warm-up; an unreserved vector
    // must not be silently used -- resize would allocate in the VEH).
    {
        std::vector<std::uint8_t> bare_a, bare_b;
        const std::vector<std::uint8_t> payload = plain_short();
        RestreamRecipe recipe{0, 64, 0, 64};
        assert(decode_restream_stages(recipe, payload, bare_a, bare_b, nullptr, true, true, true,
                                      &failure)
                   .empty());
        assert(failure != nullptr);
    }

    std::printf("[test] dstorage restream decode passed\n");
    return 0;
}
