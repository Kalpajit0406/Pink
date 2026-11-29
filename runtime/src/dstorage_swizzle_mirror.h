#pragma once
// The GPU swizzle kernel's indexing, transcribed to C++ so it can be tested byte-for-byte
// against unshuffle() (runtime/src/dstorage_swizzle.h) without a GPU or a GLSL compiler.
//
// The mirror iterates work-items (flat id -> group + stripe) exactly as the kernel's 2D
// dispatch would; it is NOT unshuffle() rewritten — unshuffle iterates stripes outer and
// groups inner, so its source runs contiguously, while the mirror computes each work-item's
// source and destination from its own (group, stripe) ids, the way the kernel does. If the
// mirror matches unshuffle on every mode and size, the kernel's indexing is right; the only
// unverified parts are the GLSL syntax (the Dell build compiles it) and the dispatch (the P1
// backend, still remaining work).
//
// The stripe table here MUST match the one in runtime/src/dstorage_swizzle.comp — keep the
// two in sync. (The test verifies this table against unshuffle(); the GLSL table is verified
// by the Dell compile + the Dell run's fallback counters.)

#include <cstdint>
#include <cstring>
#include <span>

#include "dstorage_swizzle.h"

namespace leonida::dstorage {

// stripes[mode][stripe] = 4 KiB pages in that stripe; 0 terminates the row.
inline constexpr int gpu_swizzle_stripes[][5] = {{}, {1, 1, 2}, {1, 1, 6}, {1, 3, 1, 1, 2}, {1, 3, 1, 3}};

inline unsigned gpu_swizzle_stripe_count(unsigned mode) {
    if (mode < 1 || mode > 4) return 0;
    unsigned count = 0;
    for (int pages : gpu_swizzle_stripes[mode]) {
        if (!pages) break;
        ++count;
    }
    return count;
}

// The kernel's per-work-item computation: given (group, stripe), the byte ranges it copies.
// Returns false for a stripe with no pages (a work-item that would early-out in the kernel).
inline bool gpu_swizzle_work_item(unsigned mode, std::size_t groups, std::size_t group, unsigned stripe,
                                  std::size_t& src, std::size_t& dst, std::size_t& bytes) {
    if (mode < 1 || mode > 4 || group >= groups) return false;
    const int pages = gpu_swizzle_stripes[mode][stripe];
    if (pages == 0) return false;
    bytes = static_cast<std::size_t>(pages) * 4096;
    std::size_t offset = 0;
    for (unsigned k = 0; k < stripe; ++k)
        offset += static_cast<std::size_t>(gpu_swizzle_stripes[mode][k]) * 4096;
    src = offset * groups + group * bytes;
    dst = group * group_size(mode) + offset;
    return true;
}

// The whole kernel, run on the CPU: one work-item per (group, stripe), in flat-id order.
// Same validation as unshuffle(): mode 1..4, equal sizes, size a multiple of group_size.
inline bool gpu_swizzle_mirror(unsigned mode, std::span<const std::uint8_t> input, std::span<std::uint8_t> out) {
    if (!mode || mode > 4 || input.size() != out.size() || input.size() % group_size(mode)) return false;
    const std::size_t groups = input.size() / group_size(mode);
    const unsigned stripes = gpu_swizzle_stripe_count(mode);
    for (std::size_t group = 0; group < groups; ++group) {
        for (unsigned stripe = 0; stripe < stripes; ++stripe) {
            std::size_t src = 0, dst = 0, bytes = 0;
            if (!gpu_swizzle_work_item(mode, groups, group, stripe, src, dst, bytes)) return false;
            std::memcpy(out.data() + dst, input.data() + src, bytes);
        }
    }
    return true;
}

}  // namespace leonida::dstorage
