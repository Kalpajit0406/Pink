// Levels-on-demand (#3) decision logic + design for round-4 wiring;
// NOT consulted by any production path yet.
//
// Takeaway #3 (VICTORY_NVIDIA_TAKEAWAYS.md §1.3, fork
// crates/victory-gpu/src/tiles.rs:1-50): a title texture's host copy used
// to be a committed texture, every mip level taking VRAM from the first
// upload. Measured on the fork (runs 188-189): 2.2-3.0 GB of 4.3-5.5 GB
// of host copies sat in levels whose title memory was not mapped. The
// fix is a reserved resource whose levels are committed only when their
// title memory is mapped. The Vulkan equivalent is a sparse-resident
// image (VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT); see
// docs/levels_on_demand_design.md for the full design, the Dell
// preconditions, and why the Vulkan-backend wiring is deferred to round 4.
//
// What this header IS: the testable decision logic round 4 will consult
// at staging-fill time — mip-tail grouping, the held_levels decision
// from a mapped-level set, and the bind-ordering gate (bind fence must
// signal before any copy of a newly bound level may run).
// What it is NOT: it creates no image, binds no memory, touches no
// queue, and includes no Vulkan header. Nothing in runtime/ calls it.
// Any claim that levels-on-demand is live in this tree is false until
// round 4 wires it in (see the design doc's integration points).
//
// Budget: this header adds no budget constant and raises none. The
// saving it models is VRAM never allocated for unheld levels.
//
// SPDX-License-Identifier: MIT (this project's license)
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace leonida::sparse_levels {

// Sparse blocks are 64 KiB (VkMemoryRequirements::alignment for sparse
// images; see the deep-research report, Topic 1.5). Partially-used edge
// blocks still cost their full block size.
inline constexpr std::uint64_t kSparseBlockBytes = 64ull * 1024;

// Number of mip levels for an image of the given extent: one per halving
// of the longest side, down to 1x1. Zero extent is invalid input -> 0.
inline std::uint32_t mip_count_for_extent(std::uint32_t width, std::uint32_t height) {
    const std::uint32_t longest = width > height ? width : height;
    if (longest == 0) return 0;
    std::uint32_t count = 1;
    std::uint32_t side = longest;
    while (side > 1) {
        side >>= 1;
        ++count;
    }
    return count;
}

// Extent of one side at a mip level: halved per level, floored at 1.
inline std::uint32_t mip_extent(std::uint32_t base, std::uint32_t level) {
    if (level >= 32) return 1;
    const std::uint32_t extent = base >> level;
    return extent == 0 ? 1 : extent;
}

// First mip level in the mip tail, or mip_count when there is no tail
// (every level is individually bindable). Small mips are grouped into a
// per-layer tail bound ONLY opaquely (VkSparseImageOpaqueMemoryBindInfo);
// the tail holds the image metadata and must be bound before device use.
//   - Without VK_SPARSE_IMAGE_FORMAT_ALIGNED_MIP_SIZE_BIT: a level is in
//     the tail when either side is smaller than the sparse-block shape.
//   - With it: a level is also in the tail when either side is not an
//     integer multiple of the block shape, and so is every later level.
// Degenerate block shape (0 in either dimension) -> no tail computable,
// returns mip_count so the caller treats every level as individually
// bindable rather than guessing.
inline std::uint32_t mip_tail_first_lod(std::uint32_t width, std::uint32_t height,
                                        std::uint32_t mip_count, std::uint32_t block_width,
                                        std::uint32_t block_height, bool aligned_mip_size) {
    if (mip_count == 0 || block_width == 0 || block_height == 0) return mip_count;
    for (std::uint32_t lod = 0; lod < mip_count; ++lod) {
        const std::uint32_t w = mip_extent(width, lod);
        const std::uint32_t h = mip_extent(height, lod);
        bool in_tail = (w < block_width) || (h < block_height);
        if (aligned_mip_size) in_tail = in_tail || (w % block_width != 0) || (h % block_height != 0);
        if (in_tail) return lod;
    }
    return mip_count;
}

// Bytes of one (uncompressed) mip level: extent product * texel size.
// Block-compressed formats need block-rounded math (4x4 blocks); round 4
// must not feed BC extents through this function.
inline std::uint64_t mip_level_bytes(std::uint32_t width, std::uint32_t height,
                                     std::uint32_t level, std::uint32_t bytes_per_texel) {
    if (bytes_per_texel == 0) return 0;
    return static_cast<std::uint64_t>(mip_extent(width, level)) *
           static_cast<std::uint64_t>(mip_extent(height, level)) * bytes_per_texel;
}

// Result of the held_levels decision (the fork's Staging::held_levels,
// ported to Pink's inputs). Held = levels whose title memory is mapped,
// plus the mip tail (always bound when the image is in use at all, since
// the metadata lives there). Unheld levels are never allocated: that is
// the whole saving. show_from is the first held level; the sampled view
// is built from it and remade when it changes. When nothing is mapped
// the image is unused and nothing is bound, tail included.
//   - mapped_mask: bit i set = level i's title pages are mapped (the
//     caller derives this from the page table; see the design doc). Bits
//     at or above mip_count are ignored. Only the first 64 levels are
//     addressable; real title textures have at most ~16.
//   - bytes_over_budget: the current texture-VRAM overrun (0 = in
//     budget). Pressure does NOT change which levels are held — mapped
//     levels are the minimum correct set, and dropping one would sample
//     an unbound level. It only reports the shortfall the unheld levels
//     do not cover, so the caller escalates (drop whole textures / lower
//     the mip cap) instead of silently dropping a mapped level.
struct HeldLevels {
    std::uint64_t mask = 0;              // bit i set = level i is held (bound)
    std::uint32_t show_from = 0;         // first held level, or mip_count when none held
    std::uint64_t held_bytes = 0;        // VRAM the held levels cost
    std::uint64_t unheld_bytes = 0;      // VRAM the unheld levels save
    std::uint64_t pressure_shortfall_bytes = 0;  // over-budget bytes NOT covered by unheld levels
};

inline HeldLevels decide_held_levels(std::uint64_t mapped_mask, std::uint32_t mip_count,
                                     std::uint32_t tail_first_lod,
                                     std::span<const std::uint64_t> level_bytes,
                                     std::uint64_t bytes_over_budget) {
    HeldLevels out;
    out.show_from = mip_count;
    const std::uint32_t levels = mip_count > 64 ? 64 : mip_count;
    std::uint64_t mapped_held = 0;
    for (std::uint32_t lod = 0; lod < levels; ++lod) {
        if ((mapped_mask >> lod) & 1u) mapped_held |= (1ull << lod);
    }
    // No mapped level: the image is unused; bind nothing, tail included.
    if (mapped_held == 0) {
        for (std::uint32_t lod = 0; lod < levels; ++lod) {
            out.unheld_bytes += lod < level_bytes.size() ? level_bytes[lod] : 0;
        }
        out.pressure_shortfall_bytes =
            bytes_over_budget > out.unheld_bytes ? bytes_over_budget - out.unheld_bytes : 0;
        return out;
    }
    for (std::uint32_t lod = 0; lod < levels; ++lod) {
        const bool mapped = (mapped_held >> lod) & 1u;
        const bool in_tail = lod >= tail_first_lod;
        const std::uint64_t bytes = lod < level_bytes.size() ? level_bytes[lod] : 0;
        if (mapped || in_tail) {
            out.mask |= (1ull << lod);
            out.held_bytes += bytes;
            if (lod < out.show_from) out.show_from = lod;
        } else {
            out.unheld_bytes += bytes;
        }
    }
    out.pressure_shortfall_bytes =
        bytes_over_budget > out.unheld_bytes ? bytes_over_budget - out.unheld_bytes : 0;
    return out;
}

// Bind-ordering gate (the load-bearing synchronisation rule). Sparse
// binds are NOT auto-ordered against command-buffer execution, even
// within a single queue (vkQueueBindSparse refpage): the mapping must be
// ordered ahead of the copy with explicit synchronisation. The gate
// models the bind fence: submit_bind() is the vkQueueBindSparse call
// (with a fence), mark_bind_complete() is that fence signalling, and a
// copy of a newly bound level may only be submitted once copy_allowed()
// is true. In Vulkan terms the copy submission must additionally wait on
// the bind semaphore/fence before it executes; this gate is the
// host-side record of that wait, not a substitute for it. unbind()
// models a vkQueueBindSparse with VK_NULL_HANDLE memory; the caller must
// guarantee no copy of the level is in flight (fence-joined first).
enum class BindState { kUnbound, kBindSubmitted, kBound };

class BindGate {
public:
    BindState state() const { return state_; }

    // Unbound -> BindSubmitted. False from any other state (a bind is
    // already in flight or complete; re-binding must be ordered, not
    // stacked blindly).
    bool submit_bind() {
        if (state_ != BindState::kUnbound) return false;
        state_ = BindState::kBindSubmitted;
        return true;
    }

    // BindSubmitted -> Bound. False otherwise: a fence cannot signal a
    // bind that was never submitted, and a completed bind is not
    // re-completed.
    bool mark_bind_complete() {
        if (state_ != BindState::kBindSubmitted) return false;
        state_ = BindState::kBound;
        return true;
    }

    // True only once the bind fence has signalled. The copy of a newly
    // bound level must not be submitted before this.
    bool copy_allowed() const { return state_ == BindState::kBound; }

    // Bound -> Unbound. False from any other state.
    bool unbind() {
        if (state_ != BindState::kBound) return false;
        state_ = BindState::kUnbound;
        return true;
    }

private:
    BindState state_ = BindState::kUnbound;
};

// Device-capability decision for the two image paths. sparseResidencyImage2D
// is on ~48% of devices (gpuinfo.org, deep-research report Topic 1.5),
// so the committed-texture fallback is a first-class path, not an error:
// a device without the feature keeps today's fully-committed uploads and
// simply does not get the unmapped-level saving.
enum class SparsePath { kSparseResident, kCommittedFallback };

inline SparsePath sparse_path_for_device(bool sparse_residency_image2d) {
    return sparse_residency_image2d ? SparsePath::kSparseResident : SparsePath::kCommittedFallback;
}

// The shared-zeroed-dummy-block safe practice for unbound regions needs
// the aliased flag (one physical range backing many sparse locations).
// Without sparseResidencyAliased the view-from-first-bound-mip practice
// is the only safe option. Unverified either way: whether sparse bindings
// into host-imported memory are legal (see the design doc); the no-mix
// rule with the in-place host heap stands regardless.
inline bool dummy_block_available(bool sparse_residency_aliased) {
    return sparse_residency_aliased;
}

}  // namespace leonida::sparse_levels
