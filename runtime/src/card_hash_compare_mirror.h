// The card hash/compare kernel's indexing and hash, transcribed to C++ so
// it can be tested byte-for-byte against a reference implementation without
// a GPU or a GLSL compiler.
//
// The mirror hashes one 64 KiB piece exactly as the kernel's work-item
// would: four FNV-1a 32-bit lanes, one per quarter of the piece, bytes
// little-endian within each word. If the mirror matches the reference on
// every input, the kernel's hash is right; the only unverified parts are
// the GLSL syntax (the Dell build compiles it) and the dispatch (the
// backend integration, still remaining work -- see card_buffers.h).
//
// The hash MUST match card_hash_compare.comp and piece_hash_basis() in
// card_buffers.h -- keep the three in sync. (The test verifies this
// header's hash against an independent byte-at-a-time FNV-1a reference;
// the GLSL is verified by the Dell compile + the Dell run's verify mode.)
#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <span>

namespace leonida::card_buffers {

// One piece's hash: 16 bytes = four 32-bit FNV-1a lanes.
using PieceHash = std::array<std::uint32_t, 4>;

inline constexpr std::uint32_t kHashWordsPerPiece = 16384;  // 64 KiB / 4
inline constexpr std::uint32_t kHashWordsPerLane = 4096;

inline PieceHash hash_piece_mirror(std::span<const std::uint32_t> words) {
    // words is exactly one 64 KiB piece (16384 words). Out-of-range input
    // is a caller bug; the test only ever passes full pieces.
    PieceHash h{piece_hash_basis(0), piece_hash_basis(1), piece_hash_basis(2), piece_hash_basis(3)};
    for (std::uint32_t w = 0; w < kHashWordsPerLane; ++w) {
        const std::uint32_t word[4] = {words[w], words[kHashWordsPerLane + w],
                                       words[2 * kHashWordsPerLane + w], words[3 * kHashWordsPerLane + w]};
        for (unsigned b = 0; b < 4; ++b) {
            for (unsigned lane = 0; lane < 4; ++lane)
                h[lane] = (h[lane] ^ ((word[lane] >> (b * 8u)) & 0xffu)) * 0x01000193u;
        }
    }
    return h;
}

// The reference: plain byte-at-a-time FNV-1a over the piece's bytes in
// address order, per lane over its own quarter. Independent of the
// word/stride structure above, so a mirror bug cannot hide behind the same
// shape. The test compares hash_piece_mirror against this.
inline PieceHash hash_piece_reference(std::span<const std::uint8_t> bytes) {
    PieceHash h{piece_hash_basis(0), piece_hash_basis(1), piece_hash_basis(2), piece_hash_basis(3)};
    const std::size_t quarter = bytes.size() / 4;
    for (unsigned lane = 0; lane < 4; ++lane) {
        const std::uint8_t* p = bytes.data() + lane * quarter;
        for (std::size_t i = 0; i < quarter; ++i) h[lane] = (h[lane] ^ p[i]) * 0x01000193u;
    }
    return h;
}

// Mode 0 (store) / mode 1 (compare) over whole buffers, in the shape the
// dispatch would take: piece_count pieces, hashes stored in before[], flags
// in changed[]. Used by the test to prove the compare flags exactly the
// pieces whose bytes differ.
inline void hash_compare_mirror(std::span<const std::uint32_t> card_words, std::uint32_t piece_count,
                                unsigned mode, std::span<PieceHash> before, std::span<std::uint32_t> changed) {
    for (std::uint32_t piece = 0; piece < piece_count; ++piece) {
        const auto words = card_words.subspan(piece * kHashWordsPerPiece, kHashWordsPerPiece);
        const PieceHash h = hash_piece_mirror(words);
        if (mode == 0) {
            before[piece] = h;
            changed[piece] = 0;
        } else {
            changed[piece] = (h != before[piece]) ? 1u : 0u;
        }
    }
}

}  // namespace leonida::card_buffers
