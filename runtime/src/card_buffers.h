// Card-side buffers + GPU 64 KiB hash compare (round 3, cluster C, item #4).
// Port of the foxhound-line method in trustno1-coder/VIctory-NVIDIA
// (crates/victory-gpu/src/shadow.rs:200-310, cards()/card_before/card_back/
// card_merge, default_card_limits_mb at :290-310).
//
// The fork's method: title buffers >= a size threshold get two sides, a CPU
// staging side and a card-side copy in device-local memory. Shaders read the
// card side (no PCIe bus reads). CPU changes are copied to the card before
// each submission. After submission a compute pass compares each declared
// range by 64 KiB piece against pre-submission hashes (16 bytes/piece,
// stored on the card) and only differing pieces are fetched and merged back.
// No CPU snapshot, no CPU compare. Measured on RTX 4070 SUPER: the six
// heaviest compute passes 42/32/27/22/19/19 ms -> 0.19/0.25/0.41 ms;
// gameplay 21-25 fps (was ~3 fps).
//
// Pink's round 1 does the same job with a CPU per-256-byte compare and
// CPU-side shadow copies (ShadowPages::refresh, runtime/shims/
// d3d12_vulkan_device.cpp, "shadow-keep"). This header is the GPU-side
// replacement's bookkeeping: thresholds, the card-side registry, dirty
// ranges, piece maps, and the verification mode that cross-checks the GPU
// compare against the CPU compare and reports mismatches.
//
// STATUS (honest): the bookkeeping, the thresholds, the hash/compare compute
// shader (runtime/src/card_hash_compare.comp + card_hash_compare_mirror.h)
// and the host tests are built here. The GPU dispatch itself -- creating the
// pipeline from the SPIR-V and recording the dispatch alongside
// heap_gpu->queue_copy (runtime/shims/d3d12_vulkan_device.cpp,
// gpu_copy_shadow) -- is NOT built: it needs backend plumbing in
// vulkan_backend.h, which is outside this cluster's files. The registry is
// wired to the declared-write path (DeviceState::note_title_write) so the
// counts are real from the first run; the card side stays OFF by default
// (LEONIDA_CARD_BUFFERS=1 to ask for it) until a Dell run proves the
// compare path, because it changes correctness-critical shadow behaviour.
//
// Env vars (read through the Cluster E shared API, runtime/src/env_switch.h):
//   LEONIDA_CARD_BUFFERS          ask for card-side buffers; default OFF (0).
//   LEONIDA_CARD_BUFFERS_MIN_MB   override the minimum buffer size (MiB).
//   LEONIDA_CARD_BUFFERS_MB       override the maximum total card bytes (MiB).
//   LEONIDA_CARD_BUFFERS_VERIFY   =1: verification mode -- every GPU compare
//                                 result is cross-checked against the CPU
//                                 per-256-byte compare and mismatches are
//                                 logged (never silently trusted).
// Budget source: Pink's DXGI VRAM probe (round 2, governor_vram_probe.h,
// published as LEONIDA_MAX_VRAM_MB) via budget_config().max_vram_bytes;
// when that is 0 (probe unavailable) the budget falls back to the
// effective VRAM budget. No budget constant is raised anywhere here.
#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "env_switch.h"

namespace leonida {

// ---------------------------------------------------------------------------
// Shared range math. The RO registry (xmem.cpp), the card piece map below,
// the WC census (wc_measure.h) and the texback census (texback_census.h)
// all need the same three operations on sorted, merged [begin, end)
// intervals; one implementation, tested once (card_buffers_test.cpp).
// ---------------------------------------------------------------------------
namespace ranges {

// A sorted, non-overlapping, merged set of [begin, end) intervals.
struct IntervalSet {
    std::vector<std::pair<std::uint64_t, std::uint64_t>> spans;  // sorted, disjoint, merged

    bool empty() const { return spans.empty(); }
    void clear() { spans.clear(); }

    // Total covered bytes (saturating).
    std::uint64_t total_bytes() const {
        std::uint64_t total = 0;
        for (const auto& [a, b] : spans) total += b - a;
        return total;
    }

    bool contains(std::uint64_t at) const {
        for (const auto& [a, b] : spans) {
            if (at < a) return false;
            if (at < b) return true;
        }
        return false;
    }

    // Bytes of [begin, end) covered by this set.
    std::uint64_t overlap_bytes(std::uint64_t begin, std::uint64_t end) const {
        if (begin >= end) return 0;
        std::uint64_t total = 0;
        for (const auto& [a, b] : spans) {
            if (b <= begin) continue;
            if (a >= end) break;
            total += std::min(b, end) - std::max(a, begin);
        }
        return total;
    }

    bool overlaps(std::uint64_t begin, std::uint64_t end) const { return overlap_bytes(begin, end) != 0; }

    void insert(std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        out.reserve(spans.size() + 1);
        bool placed = false;
        for (const auto& [a, b] : spans) {
            if (b < begin || a > end) {
                if (!placed && a > end) {
                    out.emplace_back(begin, end);
                    placed = true;
                }
                out.emplace_back(a, b);
            } else {
                begin = std::min(begin, a);
                end = std::max(end, b);
            }
        }
        if (!placed) out.emplace_back(begin, end);
        spans = std::move(out);
    }

    void remove(std::uint64_t begin, std::uint64_t end) {
        if (begin >= end || spans.empty()) return;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        for (const auto& [a, b] : spans) {
            if (b <= begin || a >= end) {
                out.emplace_back(a, b);
                continue;
            }
            if (a < begin) out.emplace_back(a, begin);
            if (b > end) out.emplace_back(end, b);
        }
        spans = std::move(out);
    }

    // [begin, end) minus this set: the remaining sub-ranges. Empty when the
    // set covers the whole range. This is the fork's writable_subranges()
    // (shadow.rs:3765), used by the RO clip (which stays OFF -- see gpu_ro).
    std::vector<std::pair<std::uint64_t, std::uint64_t>> subtract(std::uint64_t begin,
                                                                  std::uint64_t end) const {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> out;
        if (begin >= end) return out;
        std::uint64_t cur = begin;
        for (const auto& [a, b] : spans) {
            if (b <= cur) continue;
            if (a >= end) break;
            if (a > cur) out.emplace_back(cur, std::min(a, end));
            cur = std::max(cur, b);
            if (cur >= end) break;
        }
        if (cur < end) out.emplace_back(cur, end);
        return out;
    }
};

}  // namespace ranges

// ---------------------------------------------------------------------------
// GPU-read-only tracking (item #6). Fork: crates/victory-hle/src/modules/
// xmem.rs:77-130, crates/victory-gpu/src/shadow.rs:3633-3645, :5348-5390,
// :3765. Pink DROPS the PAGE_GRAPHICS_* bits (runtime/shims/xmem.cpp:2328,
// host_protect) -- no RO tracking exists. The live registry lives in
// xmem.cpp (recorded at TitleVirtualAlloc, removed at title_release); the
// bit classification and the range math live here so they are unit-testable.
// ---------------------------------------------------------------------------
namespace gpu_ro {

// The console's PAGE_GRAPHICS_* protection bits (winnt.h). Must match
// kPageGraphicsMask in xmem.cpp (0x0007F800).
inline constexpr std::uint32_t kPageGraphicsReadonly = 0x00001000;
inline constexpr std::uint32_t kPageGraphicsReadwrite = 0x00002000;
inline constexpr std::uint32_t kPageGraphicsExecute = 0x00004000;
inline constexpr std::uint32_t kPageGraphicsExecuteRead = 0x00008000;
inline constexpr std::uint32_t kPageGraphicsExecuteReadwrite = 0x00010000;
inline constexpr std::uint32_t kPageGraphicsNoaccess = 0x00000800;
inline constexpr std::uint32_t kPageGraphicsRoMask =
    kPageGraphicsReadonly | kPageGraphicsExecute | kPageGraphicsExecuteRead;
inline constexpr std::uint32_t kPageGraphicsRwMask =
    kPageGraphicsReadwrite | kPageGraphicsExecuteReadwrite;

enum class Protection { kReadOnly, kClear, kKeep };

// Port of classify_gpu_protection() (fork xmem.rs:110-125). A region
// carrying a GPU-read-only bit and neither GPU-writable bit cannot be
// written by shaders; a region carrying a writable bit, or no GPU bits at
// all (e.g. plain PAGE_READWRITE on re-commit), clears any prior RO
// tracking so it cannot stay stale; PAGE_GRAPHICS_NOACCESS alone keeps
// whatever was recorded (titles pass PAGE_NOACCESS|PAGE_GRAPHICS_NOACCESS
// on empty MEM_RESERVE_PLACEHOLDER reservations before replacing
// sub-ranges, and that must not read as read-only).
inline Protection classify_gpu_protection(std::uint32_t asked) {
    if ((asked & kPageGraphicsRoMask) != 0 && (asked & kPageGraphicsRwMask) == 0) return Protection::kReadOnly;
    if ((asked & kPageGraphicsRwMask) != 0 || (asked & (kPageGraphicsNoaccess | kPageGraphicsRoMask)) == 0)
        return Protection::kClear;
    return Protection::kKeep;
}

// CLIPPING STAYS OFF. The fork clips RO sub-ranges out of UAV write
// declarations (shadow.rs:5348-5390, VICTORY_GPU_RO_SKIP, measured +16.1%
// median FPS). Pink does NOT clip: the census (LEONIDA_GPU_RO_CHECK) has
// not run on the Dell yet, and clipping on uncensused ranges risks
// dropping real shader writes. This function exists only so the clip, when
// the census justifies it, is one call to ranges::subtract at the
// declaration site -- it is never called by shipped code today.
inline std::vector<std::pair<std::uint64_t, std::uint64_t>> clip_writable(
    const ranges::IntervalSet& ro, std::uint64_t begin, std::uint64_t end) {
    return ro.subtract(begin, end);
}

// The CHECK verification mode (LEONIDA_GPU_RO_CHECK=1, off by default):
// keep full UAV ranges declared and warn if any GPU compare / merge ever
// sees changed bytes inside a GPU-read-only region. Expect 0 warnings --
// this is the Dell RO census instrument. Port of the fork's
// VICTORY_GPU_RO_CHECK=1 (host.rs:3677-3701, shadow.rs:5553-5572).
inline bool gpu_ro_check_enabled() {
    static const bool on = leonida_env_asked_for("LEONIDA_GPU_RO_CHECK");
    return on;
}

// Live RO registry. DEFINED in runtime/shims/xmem.cpp (Windows-only);
// declared here so the declaration sites (d3d12_vulkan_device.cpp) and
// the classification above share one API. record_range classifies the
// protect bits (ReadOnly inserts, Clear removes, Keep leaves the record
// alone); remove_range drops the range on release; overlap_bytes answers
// the CHECK query: bytes of [base, base+size) that are RO.
void record_range(std::uint64_t base, std::uint64_t size, std::uint32_t protect);
void remove_range(std::uint64_t base, std::uint64_t size);
std::uint64_t overlap_bytes(std::uint64_t base, std::uint64_t size);

}  // namespace gpu_ro

// ---------------------------------------------------------------------------
// Card-side buffers (item #4).
// ---------------------------------------------------------------------------
namespace card_buffers {

// One 64 KiB piece. The fork hashes 16 bytes/piece, stored on the card
// (shadow.rs:200-310). The hash here is four 32-bit FNV-1a lanes with
// different offset bases -- the same function the GLSL kernel
// (card_hash_compare.comp) and its C++ mirror (card_hash_compare_mirror.h)
// compute, so the CPU verification mode and the GPU pass agree bit for bit.
inline constexpr std::uint64_t kPieceBytes = 64ull << 10;
inline constexpr std::uint32_t kHashBytesPerPiece = 16;
inline constexpr std::uint32_t kPieceHashLanes = 4;

inline constexpr std::uint32_t piece_hash_basis(unsigned lane) {
    // FNV-1a 32-bit offset basis, xor-folded per lane so the four lanes are
    // independent. Must match card_hash_compare.comp / mirror exactly.
    return 0x811c9dc5u ^ (0x01000193u * (lane + 1u) * 0x9e3779b1u);
}

inline std::uint32_t piece_count_for(std::uint64_t bytes) {
    return static_cast<std::uint32_t>((bytes + kPieceBytes - 1) / kPieceBytes);
}

// Thresholds, ported exactly from the fork's default_card_limits_mb +
// resolve_card_limits (shadow.rs:290-355). budget_mb is the DXGI budget in
// MiB (Pink: LEONIDA_MAX_VRAM_MB as probed, 5,233 MB effective on the Dell
// -- note the fork works in MiB while Pink's budget line is quoted in MB;
// the 18% figure is applied to the MiB number, which is the conservative
// direction by ~5%). Returns (min_bytes, max_bytes):
//   unknown budget            -> (512 KiB floor, 512 MiB)
//   <= 12 GiB                 -> (512 KiB floor, 18% of budget clamped to 512..2048 MiB)
//   > 12 GiB and < 20 GiB     -> (1 MiB, 2048 MiB)
//   >= 20 GiB                 -> (1 MiB, min(budget/4, 8192 MiB))
// On Pink's 5,233 MiB budget that is 941 MiB max. The min floor of
// 512 KiB is the fork's resolve step ("half a MiB is the smallest copy
// worth handing to the card").
inline std::pair<std::uint64_t, std::uint64_t> default_card_limits_mb(std::uint64_t budget_mb,
                                                                      bool budget_known) {
    constexpr std::uint64_t kMib = 1ull << 20;
    constexpr std::uint64_t kMinFloor = 512ull << 10;
    if (!budget_known) return {kMinFloor, 512 * kMib};
    constexpr std::uint64_t kTwelveGibMb = 12ull * 1024;
    constexpr std::uint64_t kTwentyGibMb = 20ull * 1024;
    if (budget_mb <= kTwelveGibMb) {
        const std::uint64_t pct = budget_mb * 18 / 100;
        const std::uint64_t max_mb = std::min(std::max(pct, std::uint64_t{512}), std::uint64_t{2048});
        return {kMinFloor, max_mb * kMib};
    }
    if (budget_mb < kTwentyGibMb) return {1 * kMib, 2048 * kMib};
    return {1 * kMib, std::min(budget_mb / 4, std::uint64_t{8192}) * kMib};
}

// Explicit overrides (LEONIDA_CARD_BUFFERS_MIN_MB / _MB), same shape as the
// fork's VICTORY_CARD_BUFFERS_MIN_MB / _MB. Overrides are read fresh (they
// are consulted once per process in practice, but a test must be able to
// change them, so no caching here -- the caller caches).
inline std::pair<std::uint64_t, std::uint64_t> resolve_card_limits(std::uint64_t budget_mb, bool budget_known) {
    auto [min_bytes, max_bytes] = default_card_limits_mb(budget_mb, budget_known);
    const auto env_mb = [](const char* name, std::uint64_t& out) {
        const char* v = std::getenv(name);
        if (!v || !*v) return false;
        char* end = nullptr;
        const unsigned long long n = std::strtoull(v, &end, 10);
        if (end == v) return false;
        out = static_cast<std::uint64_t>(n);
        return true;
    };
    std::uint64_t override_mb = 0;
    if (env_mb("LEONIDA_CARD_BUFFERS_MIN_MB", override_mb))
        min_bytes = std::max(override_mb * (std::uint64_t{1} << 20), std::uint64_t{512} << 10);
    if (env_mb("LEONIDA_CARD_BUFFERS_MB", override_mb)) max_bytes = override_mb * (1ull << 20);
    return {min_bytes, max_bytes};
}

inline bool card_buffers_enabled() {
    static const bool on = leonida_env_asked_for("LEONIDA_CARD_BUFFERS");
    return on;
}

inline bool card_buffers_verify() {
    static const bool on = leonida_env_asked_for("LEONIDA_CARD_BUFFERS_VERIFY");
    return on;
}

// One card-side buffer mirror: the CPU-side bookkeeping for a title buffer
// whose shaders read the card side. The Vulkan objects (device-local buffer,
// before-hash buffer, pipeline) are owned by the backend integration (see
// the header comment); this struct is deliberately GPU-handle-free so it is
// host-testable.
struct CardBuffer {
    std::uint64_t title_base = 0;   // title VA of the buffer
    std::uint64_t size = 0;         // bytes, rounded up to 64 KiB pieces
    bool carded = false;            // card side allocated within the cap
    std::uint64_t card_bytes = 0;   // device-local bytes held (== size when carded)
    ranges::IntervalSet dirty;      // CPU-side ranges not yet copied to the card
    std::uint64_t pieces_compared = 0;   // pieces the GPU compare pass covered
    std::uint64_t pieces_changed = 0;    // pieces the compare flagged different
    std::uint64_t pieces_fetched = 0;    // pieces actually fetched and merged back
    std::uint64_t verify_mismatches = 0; // GPU-vs-CPU compare disagreements
};

// Registry: which title buffers are carded, how much card memory they
// hold, and what the compare passes found. Thread-safe; the submission path
// calls note_declared_write per declared range, the backend calls
// note_compare_result per compare pass.
class CardRegistry {
  public:
    explicit CardRegistry(std::uint64_t max_card_bytes) : max_card_bytes_(max_card_bytes) {}

    std::uint64_t max_card_bytes() const { return max_card_bytes_; }
    std::uint64_t card_bytes_used() const {
        const std::lock_guard lock(mutex_);
        return card_bytes_used_;
    }
    std::uint64_t buffers_carded() const {
        const std::lock_guard lock(mutex_);
        return buffers_carded_;
    }

    // Try to card a buffer of `size` bytes at `title_base`. False when the
    // buffer is below the minimum, or the cap would be exceeded (the buffer
    // stays CPU-side, exactly as the fork's card_for refusal).
    bool try_card(std::uint64_t title_base, std::uint64_t size, std::uint64_t min_bytes) {
        if (size < min_bytes || size == 0) return false;
        const std::lock_guard lock(mutex_);
        auto& slot = buffers_[title_base];
        if (slot.carded) return true;
        const std::uint64_t rounded = piece_count_for(size) * kPieceBytes;
        if (card_bytes_used_ + rounded > max_card_bytes_) return false;
        slot.title_base = title_base;
        slot.size = rounded;
        slot.carded = true;
        slot.card_bytes = rounded;
        card_bytes_used_ += rounded;
        ++buffers_carded_;
        return true;
    }

    void uncard(std::uint64_t title_base) {
        const std::lock_guard lock(mutex_);
        const auto it = buffers_.find(title_base);
        if (it == buffers_.end() || !it->second.carded) return;
        card_bytes_used_ -= it->second.card_bytes;
        --buffers_carded_;
        buffers_.erase(it);
    }

    // A declared shader-write range (from note_title_write): mark the
    // overlapped carded buffers' pieces dirty on the CPU side (to be copied
    // to the card before the next submission) and count the bytes. Returns
    // the bytes that landed on a carded buffer.
    std::uint64_t note_declared_write(std::uint64_t va, std::uint64_t bytes) {
        if (!va || !bytes) return 0;
        const std::lock_guard lock(mutex_);
        std::uint64_t hit = 0;
        const std::uint64_t end = va + bytes;
        for (auto& [base, buf] : buffers_) {
            if (!buf.carded) continue;
            const std::uint64_t b = std::max(va, base), e = std::min(end, base + buf.size);
            if (b >= e) continue;
            buf.dirty.insert(b, e);
            hit += e - b;
        }
        return hit;
    }

    // A compare pass finished for one buffer: `compared` pieces covered,
    // `changed` flagged different, `fetched` merged back. In verification
    // mode the caller also passes the CPU compare's changed count; a
    // disagreement is logged (loud, throttled) and counted -- the GPU
    // result is never silently trusted.
    void note_compare_result(std::uint64_t title_base, std::uint64_t compared, std::uint64_t changed,
                             std::uint64_t fetched, std::uint64_t cpu_changed,
                             bool verify_mode) {
        const std::lock_guard lock(mutex_);
        auto& buf = buffers_[title_base];
        buf.pieces_compared += compared;
        buf.pieces_changed += changed;
        buf.pieces_fetched += fetched;
        if (verify_mode && changed != cpu_changed) {
            ++buf.verify_mismatches;
            ++verify_mismatches_;
            if (buf.verify_mismatches <= 8 || (buf.verify_mismatches & (buf.verify_mismatches - 1)) == 0)
                std::fprintf(stderr,
                             "[rt] card_buffers: VERIFY mismatch on 0x%llx: GPU compare flagged %llu pieces, CPU "
                             "compare %llu (mismatch %llu)\n",
                             static_cast<unsigned long long>(title_base),
                             static_cast<unsigned long long>(changed),
                             static_cast<unsigned long long>(cpu_changed),
                             static_cast<unsigned long long>(buf.verify_mismatches));
        }
    }

    std::uint64_t verify_mismatches() const {
        const std::lock_guard lock(mutex_);
        return verify_mismatches_;
    }

    // One-line summary for the periodic log. Returns false when nothing
    // has been carded (the caller then logs nothing).
    bool summary(char* out, std::size_t out_size) const {
        const std::lock_guard lock(mutex_);
        std::uint64_t compared = 0, changed = 0, fetched = 0, mismatches = 0;
        for (const auto& [base, buf] : buffers_) {
            (void)base;
            compared += buf.pieces_compared;
            changed += buf.pieces_changed;
            fetched += buf.pieces_fetched;
            mismatches += buf.verify_mismatches;
        }
        if (buffers_carded_ == 0 && compared == 0) return false;
        std::snprintf(out, out_size,
                      "[rt] card_buffers: %llu buffers carded, %llu MiB of %llu MiB cap; compare passes: %llu "
                      "pieces compared, %llu changed, %llu fetched; verify mismatches %llu\n",
                      static_cast<unsigned long long>(buffers_carded_),
                      static_cast<unsigned long long>(card_bytes_used_ >> 20),
                      static_cast<unsigned long long>(max_card_bytes_ >> 20),
                      static_cast<unsigned long long>(compared), static_cast<unsigned long long>(changed),
                      static_cast<unsigned long long>(fetched), static_cast<unsigned long long>(mismatches));
        return true;
    }

  private:
    const std::uint64_t max_card_bytes_;
    mutable std::mutex mutex_;
    std::map<std::uint64_t, CardBuffer> buffers_;
    std::uint64_t card_bytes_used_ = 0;
    std::uint64_t buffers_carded_ = 0;
    std::uint64_t verify_mismatches_ = 0;
};

}  // namespace card_buffers
}  // namespace leonida
