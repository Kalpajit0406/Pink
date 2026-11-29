#pragma once
// Commit-reserve admission gates + OOM backoff + host-RAM tiers + first-upload
// allowance (round3 cluster B; takeaways #11, #25, #26).
// Fork evidence: crates/victory-gpu/src/residency.rs:180-290 (gates, hysteresis,
// tiers) and crates/victory-gpu/src/resource.rs:2136-2290 (first-upload allowance,
// issue #1496 fix). Pure logic only: the caller supplies the sampled commit
// figure (see pagefile_commit.h for the growth-aware Windows sampler) and the
// clock in milliseconds. No Windows calls here, so the Linux host tests can
// exercise every branch.
//
// Env flags use Cluster E's env_switch.h (it owns that API): the boolean
// readers below forward to leonida_env_toggled / leonida_env_asked_for.
// The numeric reader stays local — env_switch.h has no numeric API — and
// is the only local reader left (review fix F9: the boolean fallback
// branches were deleted once env_switch.h landed).

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>

#include "env_switch.h"

namespace leonida::commit_gates {

inline constexpr uint64_t kMiB = 1ull << 20;
inline constexpr uint64_t kGiB = 1ull << 30;

// --- env readers ---
// Numeric reader (local): env_switch.h covers booleans only. Used for
// LEONIDA_TEXTURE_FIRST_UPLOAD_MB.
namespace detail {
inline uint64_t env_u64_local(const char* name, uint64_t fallback, uint64_t min_val, uint64_t max_val) {
    if (!name) return fallback;
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(v, &end, 10);
    if (!end || end == v) return fallback;
    return (std::clamp)(static_cast<uint64_t>(parsed), min_val, max_val);
}
}  // namespace detail

inline bool cluster_b_env_toggled(const char* name, bool fallback = true) {
    (void)fallback;
    return leonida_env_toggled(name);
}
inline bool cluster_b_env_asked(const char* name) { return leonida_env_asked_for(name); }

// --- #11: reserve gates (fork has_upload_reserve / has_growth_reserve) ---
// Uploads need >= 256 MiB commit headroom for bakes, 512 MiB otherwise; growing
// a fresh 64 MiB staging block needs 256 / 1,024 MiB. Thresholds are absolute
// commit headroom, not scaled: the fork's rationale (a floor against Rust/game
// OOM aborts without starving bindless world textures or one-shot bakes) holds
// unchanged on a 24 GiB host, where steady-state headroom sits in the 1-4 GiB
// range the fork tuned for.
inline bool has_upload_reserve(uint64_t commit_headroom_bytes, bool bake) {
    return commit_headroom_bytes >= (bake ? 256 * kMiB : 512 * kMiB);
}

inline bool has_growth_reserve(uint64_t commit_headroom_bytes, bool bake) {
    return commit_headroom_bytes >= (bake ? 256 * kMiB : 1024 * kMiB);
}

// --- #11: hysteresis (fork next_pressure) ---
// Enter pressure at phys <= 3 GiB or commit <= 4 GiB; once pressured, exit only
// at phys >= 5 GiB AND commit >= 6 GiB. The asymmetry is the point: without it
// the prefetch tier flaps every pass at the boundary.
inline bool next_pressure(bool was_pressured, uint64_t avail_phys_bytes, uint64_t avail_commit_bytes) {
    if (was_pressured) return avail_phys_bytes < 5 * kGiB || avail_commit_bytes < 6 * kGiB;
    return avail_phys_bytes <= 3 * kGiB || avail_commit_bytes <= 4 * kGiB;
}

// Hysteresis state, updated at most once a second (fork refresh()).
class HostPressure {
public:
    // Returns the (possibly changed) pressured state. A failed sample (both
    // figures 0) keeps the last state.
    bool update(uint64_t avail_phys_bytes, uint64_t avail_commit_bytes, uint64_t now_ms) {
        if (now_ms < next_update_ms_) return pressured_;
        next_update_ms_ = now_ms + 1000;
        if (!avail_phys_bytes && !avail_commit_bytes) return pressured_;
        pressured_ = next_pressure(pressured_, avail_phys_bytes, avail_commit_bytes);
        return pressured_;
    }
    bool pressured() const { return pressured_; }

private:
    bool pressured_ = false;
    uint64_t next_update_ms_ = 0;
};

// --- #11: OOM backoff + 32 ms sampling (fork upload_refused / sample_commit) ---
// Any E_OUTOFMEMORY sets a 500 ms refusal window; commit is sampled at most
// once per 32 ms. critical_commit() is < 1.5 GiB available commit or a recent
// OOM -- the same 1.5 GiB the prefetch tiers already use for "critical".
class CommitGates {
public:
    static constexpr uint64_t kOomBackoffMs = 500;
    static constexpr uint64_t kSampleIntervalMs = 32;
    static constexpr uint64_t kCriticalCommitBytes = 1536 * kMiB;

    void note_oom(uint64_t now_ms) { retry_until_ms_.store(now_ms + kOomBackoffMs, std::memory_order_relaxed); }

    bool in_backoff(uint64_t now_ms) const {
        return now_ms < retry_until_ms_.load(std::memory_order_relaxed);
    }

    // Admission for a texture pass (fork admit_texture_pass). `avail_commit_now`
    // is the caller's freshest figure; it is cached for 32 ms between calls.
    bool admit_texture_pass(uint64_t avail_commit_now, bool bake, uint64_t now_ms) {
        if (in_backoff(now_ms)) return false;
        return has_upload_reserve(sample_commit(avail_commit_now, now_ms), bake);
    }

    // Admission for growing a fresh staging block (fork allow_staging_growth).
    // Reusing free ranges in already-committed pool blocks stays open whenever
    // admit_texture_pass is true; only fresh OS commits go through this gate.
    bool allow_staging_growth(uint64_t avail_commit_now, bool bake, uint64_t now_ms) {
        if (in_backoff(now_ms)) return false;
        return has_growth_reserve(sample_commit(avail_commit_now, now_ms), bake);
    }

    bool critical_commit(uint64_t avail_commit_now, uint64_t now_ms) {
        return in_backoff(now_ms) || sample_commit(avail_commit_now, now_ms) < kCriticalCommitBytes;
    }

    // Test hook: the cached sample (0 until the first call).
    uint64_t cached_commit() const { return cached_commit_.load(std::memory_order_relaxed); }

private:
    uint64_t sample_commit(uint64_t fresh, uint64_t now_ms) {
        uint64_t next = next_sample_ms_.load(std::memory_order_relaxed);
        if (now_ms >= next &&
            next_sample_ms_.compare_exchange_strong(next, now_ms + kSampleIntervalMs,
                                                    std::memory_order_relaxed, std::memory_order_relaxed)) {
            cached_commit_.store(fresh, std::memory_order_relaxed);
        }
        return cached_commit_.load(std::memory_order_relaxed);
    }

    std::atomic<uint64_t> retry_until_ms_{0};
    std::atomic<uint64_t> next_sample_ms_{0};
    std::atomic<uint64_t> cached_commit_{0};
};

// --- #26: host-RAM tiers (fork small_host_ram / limited_host_ram) ---
// small_host_ram(): total phys < 24 GiB. limited_host_ram(): total phys <= 32 GiB.
// Pink's machine is 24 GiB, so it is limited but NOT small by these definitions.
enum class HostRamTier : uint8_t { Small = 0, Limited, Large };

inline HostRamTier host_ram_tier(uint64_t total_phys_bytes) {
    if (total_phys_bytes != 0 && total_phys_bytes < 24 * kGiB) return HostRamTier::Small;
    if (total_phys_bytes != 0 && total_phys_bytes <= 32 * kGiB) return HostRamTier::Limited;
    if (total_phys_bytes == 0) return HostRamTier::Large;  // RAM unreadable: nothing is scaled
    return HostRamTier::Large;
}

inline bool small_host_ram(uint64_t total_phys_bytes) {
    return host_ram_tier(total_phys_bytes) == HostRamTier::Small;
}

inline bool limited_host_ram(uint64_t total_phys_bytes) {
    const HostRamTier tier = host_ram_tier(total_phys_bytes);
    return tier == HostRamTier::Small || tier == HostRamTier::Limited;
}

// The fork's scaled_default: the explicit value wins, else the small-host value
// on a small host, else the large-host value.
inline uint64_t scaled_default(std::optional<uint64_t> found, uint64_t small_host_value, uint64_t large,
                               bool is_small_host) {
    if (found.has_value()) return *found;
    return is_small_host ? small_host_value : large;
}

// Pool defaults (fork residency.rs:259-285, pool.rs:1276, shadow.rs:789,
// texture/ahead.rs:107). Small-host values are the fork's; large-host values are
// the pre-scaling defaults the fork replaced. A limited host (Pink's 24 GiB)
// takes the LARGE values -- only small hosts scale down -- except the prefetch
// cap, which the fork drops to 32 MiB on limited hosts (texture/ahead.rs:107).
struct PoolDefaults {
    uint64_t upload_pool_mb;    // staging upload pool
    uint64_t exact_pool_mb;     // exact-size pool
    uint64_t buffers_ahead_mb;  // buffers made ahead
    uint64_t send_spares_mb;    // submission send spares
    uint64_t hot_floor_mb;      // hot-floor for kept buffers
    uint64_t prefetch_most_mb;  // speculative-prefetch cap (ahead.rs MOST)
};

inline PoolDefaults pool_defaults_for(HostRamTier tier) {
    if (tier == HostRamTier::Small)
        return PoolDefaults{128, 64, 512, 128, 16, 32};
    if (tier == HostRamTier::Limited)
        return PoolDefaults{1024, 256, 4096, 768, 16, 32};
    return PoolDefaults{1024, 256, 4096, 768, 16, 64};
}

// --- #25: first-upload allowance with refusal accounting (fork #1496) ---
// A bounded allowance over the normal room line, spent only on slots that have
// never had a host texture (they draw black while waiting), never past 80% of
// the card budget; render-target and buffer-copy reserves still have to fit.
// This copies the #1496 FIX, not the bug:
//   * a refused request spends nothing (the decision is pure -- no counters
//     are charged on any path, allow or refuse);
//   * over budget, an upload must fit a free range that exists NOW: the old
//     code charged uploads against a sum that double-counted targets and
//     refused 60,000 faces in five seconds. `free_blocks_bytes` is the free
//     part of the texture heaps (reused before a new block is asked for) and
//     `widest_free_bytes` is the widest single free range in them; only bytes
//     past the free blocks can ask for a new heap, and over budget those still
//     have to fit under the budget.
//   * the 80% ceiling is weighed on TEXTURE copies held (filled_bytes), not on
//     whole-card use -- the old code counted render targets twice.
enum class FirstUploadDecision : uint8_t {
    Allow = 0,
    ExplicitBudget,  // an explicit byte limit on texture copies stays absolute
    NoMemory,        // no card-memory figure available
    AllowanceOff,    // allowance is 0
    FilledCeiling,   // texture copies + this upload reached the 80% ceiling
    WholeCard        // the new heap bytes would reach the card budget
};

// LEONIDA_TEXTURE_FIRST_UPLOAD_MB (default 128, 0..512). 128 MiB is kept
// absolute, not re-scaled: it is 2.4% of Pink's 5,233 MiB budget against 1.2%
// of the fork's 10,600 MiB -- same order, and it is bounded by the 80% ceiling
// either way.
inline uint64_t first_upload_allowance_mb() {
    static const uint64_t mb = detail::env_u64_local("LEONIDA_TEXTURE_FIRST_UPLOAD_MB", 128, 0, 512);
    return mb;
}

// The ceiling for first uploads: room line + allowance, never past 80% of budget.
inline uint64_t first_upload_ceiling(uint64_t room_line_bytes, uint64_t allowance_mb, uint64_t budget_bytes) {
    const uint64_t ceiling = room_line_bytes + allowance_mb * kMiB;
    const uint64_t cap = budget_bytes * 80 / 100;  // multiply first: 5,233*80/100 = 4,186
    return ceiling < cap ? ceiling : cap;
}

// Replayable form: every input passed in, so a test (or a log line) can replay
// the decision. `room_line_bytes` is the line room_ok was weighed against.
inline FirstUploadDecision first_upload_decision_with_line(bool room_ok, bool explicit_limit,
                                                           uint64_t allowance_mb, uint64_t room_line_bytes,
                                                           uint64_t filled_bytes, uint64_t reserve_bytes,
                                                           uint64_t free_blocks_bytes, uint64_t widest_free_bytes,
                                                           uint64_t budget_bytes, uint64_t used_bytes) {
    if (room_ok) return FirstUploadDecision::Allow;
    if (explicit_limit) return FirstUploadDecision::ExplicitBudget;
    if (!budget_bytes) return FirstUploadDecision::NoMemory;
    if (allowance_mb == 0) return FirstUploadDecision::AllowanceOff;
    const uint64_t ceiling = first_upload_ceiling(room_line_bytes, allowance_mb, budget_bytes);
    if (filled_bytes + reserve_bytes >= ceiling) return FirstUploadDecision::FilledCeiling;
    // A placed texture takes the free part of the texture heaps first, so an
    // upload that fits there commits no more card memory at all. Only bytes
    // past the free blocks can ask for a new heap.
    const uint64_t new_card_bytes =
        reserve_bytes > free_blocks_bytes ? reserve_bytes - free_blocks_bytes : 0;
    const bool needs_new_block = new_card_bytes > 0 || reserve_bytes > widest_free_bytes;
    if (needs_new_block && used_bytes + new_card_bytes >= budget_bytes)
        return FirstUploadDecision::WholeCard;
    return FirstUploadDecision::Allow;
}

// Widest single free range among the pool's free ranges (sizes in bytes).
// The pool accessor that feeds this in Pink lives in vulkan_title_image_pool.h,
// outside Cluster B's ownership, so the device call site passes 0 (conservative:
// over budget, any reserve then needs a new block) until that one-method
// accessor lands. See docs/memory_admission.md.
inline uint64_t widest_free_range(const uint64_t* sizes, size_t count) {
    uint64_t widest = 0;
    for (size_t i = 0; i < count; ++i) widest = (std::max)(widest, sizes[i]);
    return widest;
}

}  // namespace leonida::commit_gates
