// Unit test for the levels-on-demand decision logic
// (runtime/src/sparse_levels.h, round-3 F2 fix). Pure arithmetic and
// state-machine transitions: no GPU, no Vulkan headers, no game.
// Build: g++ -std=c++20 -I../src sparse_levels_test.cpp -o /tmp/sparse_levels_test
//   (or the CMake target sparse_levels_test).
// Every number below is hand-computed; the mip byte table for a 1024x1024
// RGBA8 texture is the pinned reference (level bytes 4 MiB, 1 MiB,
// 256 KiB, 64 KiB, 16 KiB, 4 KiB, 1 KiB, 256, 64, 16, 4; total 5,592,404).

#include <array>
#include <cstdint>
#include <cstdio>

#include "../src/sparse_levels.h"

namespace sl = leonida::sparse_levels;

static int failures = 0;
#define CHECK(cond)                                                                            \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            ++failures;                                                                        \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                      \
    } while (0)

// 1024x1024 RGBA8 (4 bytes/texel), 11 mips, 128x128 sparse blocks:
// tail starts at lod 4 (64x64 < 128x128); levels 0-3 are individually
// bindable. Level bytes pinned by hand (see the header comment above).
static constexpr std::array<std::uint64_t, 11> kLevelBytes1024 = {
    4194304ull, 1048576ull, 262144ull, 65536ull, 16384ull,
    4096ull,    1024ull,    256ull,    64ull,     16ull,  4ull,
};

int main() {
    // ---- mip counts ----
    CHECK(sl::mip_count_for_extent(1, 1) == 1);
    CHECK(sl::mip_count_for_extent(1024, 1024) == 11);
    CHECK(sl::mip_count_for_extent(1000, 1000) == 10);
    CHECK(sl::mip_count_for_extent(4096, 512) == 13);
    CHECK(sl::mip_count_for_extent(0, 0) == 0);
    CHECK(sl::mip_count_for_extent(2, 1) == 2);

    // ---- mip extents ----
    CHECK(sl::mip_extent(1024, 0) == 1024);
    CHECK(sl::mip_extent(1024, 3) == 128);
    CHECK(sl::mip_extent(1024, 10) == 1);
    CHECK(sl::mip_extent(1024, 30) == 1);  // past the last level: floors at 1
    CHECK(sl::mip_extent(1000, 1) == 500);

    // ---- mip-tail grouping (128x128 sparse blocks) ----
    CHECK(sl::mip_tail_first_lod(1024, 1024, 11, 128, 128, false) == 4);
    CHECK(sl::mip_tail_first_lod(1024, 1024, 11, 128, 128, true) == 4);
    CHECK(sl::mip_tail_first_lod(256, 256, 9, 128, 128, false) == 2);
    // 1000x1000, unaligned: 1000 -> 500 -> 250 -> 125 (< 128) at lod 3.
    CHECK(sl::mip_tail_first_lod(1000, 1000, 10, 128, 128, false) == 3);
    // Same texture with ALIGNED_MIP_SIZE: 1000 is not a multiple of 128,
    // so the tail starts at lod 0.
    CHECK(sl::mip_tail_first_lod(1000, 1000, 10, 128, 128, true) == 0);
    // Whole image smaller than one block: everything is tail.
    CHECK(sl::mip_tail_first_lod(64, 64, 7, 128, 128, false) == 0);
    // Degenerate block shape: no tail computable, nothing guessed.
    CHECK(sl::mip_tail_first_lod(1024, 1024, 11, 0, 128, false) == 11);
    CHECK(sl::mip_tail_first_lod(1024, 1024, 0, 128, 128, false) == 0);

    // ---- mip level bytes ----
    CHECK(sl::mip_level_bytes(1024, 1024, 0, 4) == 4194304ull);
    CHECK(sl::mip_level_bytes(1024, 1024, 10, 4) == 4ull);
    CHECK(sl::mip_level_bytes(1024, 1024, 0, 0) == 0);
    CHECK(kLevelBytes1024[0] + kLevelBytes1024[1] + kLevelBytes1024[2] +
              kLevelBytes1024[3] + kLevelBytes1024[4] + kLevelBytes1024[5] +
              kLevelBytes1024[6] + kLevelBytes1024[7] + kLevelBytes1024[8] +
              kLevelBytes1024[9] + kLevelBytes1024[10] ==
          5592404ull);

    // ---- held_levels: levels 0-2 mapped, tail 4-10 always bound ----
    {
        const sl::HeldLevels held =
            sl::decide_held_levels(0b111ull, 11, 4, kLevelBytes1024, 0);
        CHECK(held.mask == 0x7F7ull);  // bits 0,1,2 and 4..10
        CHECK(held.show_from == 0);
        // Held: 4 MiB + 1 MiB + 256 KiB + tail (16 KiB + 4 KiB + 1 KiB +
        // 256 + 64 + 16 + 4) = 5,526,868. Unheld: lod 3 only, 64 KiB.
        CHECK(held.held_bytes == 5526868ull);
        CHECK(held.unheld_bytes == 65536ull);
        CHECK(held.held_bytes + held.unheld_bytes == 5592404ull);
        CHECK(held.pressure_shortfall_bytes == 0);
    }
    // ---- held_levels under pressure: mapped levels are never dropped ----
    {
        // Over budget by 100,000 bytes; leaving lod 3 unheld covers
        // 65,536, so the shortfall is 34,464 and must be escalated, not
        // taken out of a mapped level.
        const sl::HeldLevels held =
            sl::decide_held_levels(0b111ull, 11, 4, kLevelBytes1024, 100000ull);
        CHECK(held.mask == 0x7F7ull);
        CHECK(held.pressure_shortfall_bytes == 34464ull);
        // Overrun fully covered by the unheld level: no shortfall.
        const sl::HeldLevels covered =
            sl::decide_held_levels(0b111ull, 11, 4, kLevelBytes1024, 65536ull);
        CHECK(covered.pressure_shortfall_bytes == 0);
    }
    // ---- held_levels: nothing mapped -> nothing bound, tail included ----
    {
        const sl::HeldLevels held =
            sl::decide_held_levels(0ull, 11, 4, kLevelBytes1024, 0);
        CHECK(held.mask == 0ull);
        CHECK(held.show_from == 11);
        CHECK(held.held_bytes == 0);
        CHECK(held.unheld_bytes == 5592404ull);
    }
    // ---- held_levels: only a tail level mapped -> tail bound, view from 4 ----
    {
        const sl::HeldLevels held =
            sl::decide_held_levels(1ull << 10, 11, 4, kLevelBytes1024, 0);
        CHECK(held.mask == 0x7F0ull);  // bits 4..10
        CHECK(held.show_from == 4);
        CHECK(held.unheld_bytes == 4194304ull + 1048576ull + 262144ull + 65536ull);
    }
    // ---- held_levels: mapped bits at/above mip_count are ignored ----
    {
        const sl::HeldLevels held =
            sl::decide_held_levels(~0ull, 3, 3, kLevelBytes1024, 0);
        CHECK(held.mask == 0b111ull);
        CHECK(held.show_from == 0);
    }
    // ---- held_levels: no tail (tail_first_lod == mip_count) ----
    {
        const sl::HeldLevels held =
            sl::decide_held_levels(0b101ull, 3, 3, kLevelBytes1024, 0);
        CHECK(held.mask == 0b101ull);
        CHECK(held.show_from == 0);
        CHECK(held.unheld_bytes == 1048576ull);  // lod 1 only
    }

    // ---- bind-ordering gate: the fence is the gate ----
    {
        sl::BindGate gate;
        CHECK(gate.state() == sl::BindState::kUnbound);
        CHECK(!gate.copy_allowed());
        CHECK(!gate.mark_bind_complete());  // no bind submitted: cannot complete
        CHECK(!gate.unbind());              // nothing bound: cannot unbind
        CHECK(gate.submit_bind());
        CHECK(gate.state() == sl::BindState::kBindSubmitted);
        CHECK(!gate.copy_allowed());  // bind in flight: copy must wait
        CHECK(!gate.submit_bind());   // a bind is already in flight
        CHECK(gate.mark_bind_complete());
        CHECK(gate.state() == sl::BindState::kBound);
        CHECK(gate.copy_allowed());  // fence signalled: copy may run
        CHECK(!gate.mark_bind_complete());  // already complete
        CHECK(gate.unbind());
        CHECK(gate.state() == sl::BindState::kUnbound);
        CHECK(!gate.copy_allowed());
        // Full cycle again: the gate is reusable per bind.
        CHECK(gate.submit_bind());
        CHECK(gate.mark_bind_complete());
        CHECK(gate.copy_allowed());
    }

    // ---- device capability: ~52% of devices take the fallback ----
    CHECK(sl::sparse_path_for_device(true) == sl::SparsePath::kSparseResident);
    CHECK(sl::sparse_path_for_device(false) == sl::SparsePath::kCommittedFallback);
    CHECK(sl::dummy_block_available(true));
    CHECK(!sl::dummy_block_available(false));

    // ---- constants ----
    CHECK(sl::kSparseBlockBytes == 65536ull);

    if (failures == 0) std::printf("sparse_levels: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
