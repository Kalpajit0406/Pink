#pragma once
// Single-Owner Tiered Memory (SOTM) — Real Budget Enforcement, Pressure Tiers & Adaptive Mip Policy.
// Reads LEONIDA_MAX_VRAM_MB, LEONIDA_MAX_HOST_RAM_MB, LEONIDA_MEM_STAGE_MB, LEONIDA_MEM_RING_MB,
// LEONIDA_MEM_MIP_CAP, LEONIDA_MEM_EVICT, LEONIDA_MEM_TEXTURE_STAGE_MS, LEONIDA_MEM_HANDOFF,
// LEONIDA_RT_RESERVE_MB, LEONIDA_RT_SETTLE_MS, LEONIDA_TEXTURE_ROOM_PERCENT, LEONIDA_FACE_HEADROOM_MB,
// LEONIDA_FRAMEGEN, LEONIDA_FRAMEGEN_READY (round3 cluster B: room line / FG holdback / RT settle).

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include "memory_figures.h"

namespace leonida::sotm {

enum class PressureTier : uint8_t {
    Normal = 0,
    Elevated,   // 70-85% effective budget
    Critical,   // 85-95% effective budget
    OverBudget  // >= 95% effective budget
};

inline uint64_t env_u64(const char* name, uint64_t fallback, uint64_t min_val, uint64_t max_val) {
    if (!name) return fallback;
    char buf[32]{};
#ifdef _WIN32
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return fallback;
#else
    const char* v = std::getenv(name);
    if (!v || !*v) return fallback;
    std::strncpy(buf, v, sizeof(buf) - 1);
#endif
    char* end = nullptr;
    const unsigned long long parsed = std::strtoull(buf, &end, 10);
    if (!end || end == buf) return fallback;
    return (std::clamp)(static_cast<uint64_t>(parsed), min_val, max_val);
}

inline bool env_bool(const char* name, bool fallback = false) {
    if (!name) return fallback;
#ifdef _WIN32
    char buf[8]{};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return fallback;
    return buf[0] != '0';
#else
    const char* v = std::getenv(name);
    return v && *v ? (v[0] != '0') : fallback;
#endif
}

struct BudgetConfig {
    uint64_t max_vram_bytes = 0;        // LEONIDA_MAX_VRAM_MB * 1 MiB (0 = use device budget only)
    uint64_t max_host_ram_bytes = 0;    // LEONIDA_MAX_HOST_RAM_MB * 1 MiB (0 = unbounded)
    uint64_t stage_bytes = 64ull << 20; // LEONIDA_MEM_STAGE_MB (16..512 MiB)
    uint64_t ring_bytes = 128ull << 20; // LEONIDA_MEM_RING_MB (32..1024 MiB)
    uint32_t texture_stage_ms = 6;      // LEONIDA_MEM_TEXTURE_STAGE_MS (0..50 ms)
    uint32_t mip_max_normal = 1024;     // LEONIDA_MEM_MIP_MAX_DIM (256..4096)
    bool mip_cap = false;               // LEONIDA_MEM_MIP_CAP=1
    bool evict = false;                 // LEONIDA_MEM_EVICT=1
    bool handoff = false;               // LEONIDA_MEM_HANDOFF=1
    uint64_t rt_reserve_bytes = 0;      // LEONIDA_RT_RESERVE_MB * 1 MiB (0 = no reserve): render-target
                                        // headroom counted as used (see evaluate_pressure)
    uint64_t gpu_decode_reserve_bytes = 0;  // LEONIDA_DSTORAGE_GPU_DECODE_RESERVE_MB * 1 MiB (0..256):
                                        // VRAM reserved from the upload ring for the GPU decode
                                        // staging (2 slots x 16 MiB = 32 MiB). 0 = no reservation
                                        // (the default: GPU decode is off, the ring is unchanged).
                                        // The Dell run sets 32 alongside LEONIDA_DSTORAGE_GPU_DECODE=1.
                                        // See runtime/src/dstorage_gpu_decode.h for why the ring
                                        // funds this and the arena funds the FG history instead.
};

inline BudgetConfig load_budget_config() {
    BudgetConfig c{};
    const uint64_t vram_mb = env_u64("LEONIDA_MAX_VRAM_MB", 0, 512, 65536);
    const uint64_t ram_mb = env_u64("LEONIDA_MAX_HOST_RAM_MB", 0, 2048, 262144);
    c.max_vram_bytes = (env_u64("LEONIDA_MAX_VRAM_MB", 0, 0, 65536) > 0) ? (vram_mb << 20) : 0;
    c.max_host_ram_bytes = (env_u64("LEONIDA_MAX_HOST_RAM_MB", 0, 0, 262144) > 0) ? (ram_mb << 20) : 0;
    c.stage_bytes = env_u64("LEONIDA_MEM_STAGE_MB", 64, 16, 512) << 20;
    c.ring_bytes = env_u64("LEONIDA_MEM_RING_MB", 128, 32, 1024) << 20;
    c.texture_stage_ms = static_cast<uint32_t>(env_u64("LEONIDA_MEM_TEXTURE_STAGE_MS", 6, 0, 50));
    c.mip_max_normal = static_cast<uint32_t>(env_u64("LEONIDA_MEM_MIP_MAX_DIM", 1024, 256, 4096));
    c.mip_cap = env_bool("LEONIDA_MEM_MIP_CAP", false);
    c.evict = env_bool("LEONIDA_MEM_EVICT", false);
    c.handoff = env_bool("LEONIDA_MEM_HANDOFF", false);
    // Render-target reserve (2.3): 1,888 MiB, pink's own measured render-target figure (1,887 MB), retuned
    // from the 7900XTX fork's 3,072 MB -- that is half of this 6 GiB card, too big to reserve here. Pink's
    // render targets measured 652 MB before the world and 2,255-2,352 MB right after its first frame, so the
    // reserve covers the ~1,700 MB growth with margin. Set to 0 to disable.
    c.rt_reserve_bytes = env_u64("LEONIDA_RT_RESERVE_MB", 1888, 0, 8192) << 20;
    c.gpu_decode_reserve_bytes = env_u64("LEONIDA_DSTORAGE_GPU_DECODE_RESERVE_MB", 0, 0, 256) << 20;
    return c;
}

inline const BudgetConfig& budget_config() {
    static const BudgetConfig cfg = load_budget_config();
    return cfg;
}

// The upload ring's effective cap: the configured ring minus whatever the GPU decode staging
// reserved from it (0 by default — GPU decode is off, so the ring is unchanged). The ring is
// floored at 32 MiB (the LEONIDA_MEM_RING_MB minimum): a reserve larger than ring - 32 MiB
// is clamped, not allowed to starve the publish path the ring exists for.
inline uint64_t effective_ring_bytes(const BudgetConfig& cfg = budget_config()) {
    const uint64_t floor_bytes = 32ull << 20;
    if (cfg.ring_bytes <= floor_bytes) return cfg.ring_bytes;
    const uint64_t reserve = (std::min)(cfg.gpu_decode_reserve_bytes, cfg.ring_bytes - floor_bytes);
    return cfg.ring_bytes - reserve;
}

// The budget number, decided deliberately (3.1): 6 GiB (LEONIDA_MAX_VRAM_MB=6144, LEONIDA_TITLE_MEMORY_MB=6144).
// The real Series S title limit is ~8 GiB (GDK, June 2022 and later), so 8 GiB is the "true Series S" number --
// but the target card has 6 GiB of VRAM, and the driver heap (~5.2 GiB effective) binds this budget either way,
// so 8 GiB would buy no headroom: it would only let the title allocate more than the card can hold in VRAM.
// 6 GiB is therefore a clamp for this card, not the console's number. Raising it to 8 GiB changes title
// allocation behaviour and is a separate experiment, to be tried only after the world loads at 6 GiB.
inline uint64_t effective_vram_budget(const VramBudget& vram, const BudgetConfig& cfg) {
    if (!vram.available || !vram.local_budget) return cfg.max_vram_bytes;
    return cfg.max_vram_bytes ? (std::min)(vram.local_budget, cfg.max_vram_bytes) : vram.local_budget;
}

// --- round3 cluster B: texture room line, face headroom, FG holdback, RT settle ---
// (takeaways #15, #5; fork crates/victory-gpu/src/resource.rs:2500-2600, :2335-2405, :6720.)
// The arithmetic is re-derived for Pink's 5,233 MB effective budget in docs/memory_admission.md;
// the unit tests in runtime/test/cluster_b_admission_test.cpp pin every number below.
// No budget constant is raised here: the 5,233 MB budget and the 1,888 MiB RT reserve are
// inputs, never outputs.

// The line host texture copies are admitted against, in bytes of `budget`:
// budget - max(768 MiB, budget/20), never under 90% of budget (fork line_for).
// On Pink's 5,233 MiB budget budget/20 = 261.65 MiB < 768 MiB, so the line is
// 5,233 - 768 = 4,465 MiB, floored up to 90% = 4,709.7 MiB. The formula collapses
// to flat 90% on every card of 7.5 GiB or less -- the fork says exactly that --
// so Pink's line IS 90%: 4,709.7 MiB. An explicit LEONIDA_TEXTURE_ROOM_PERCENT
// (50..97) overrides it, as in the fork.
inline uint64_t room_line_for(uint64_t budget_bytes) {
    if (!budget_bytes) return 0;
    const uint64_t headroom = (std::max)(static_cast<uint64_t>(768ull << 20), budget_bytes / 20);
    const uint64_t line = budget_bytes > headroom ? budget_bytes - headroom : 0;
    // Multiply before dividing: divide-first drops the sub-100-byte remainder
    // (7 bytes on Pink's 5,233 MiB budget); the MiB-unit form would lose ~30 MiB.
    return (std::max)(line, budget_bytes * 90 / 100);
}

inline uint64_t room_line_percent_override() {
    return env_u64("LEONIDA_TEXTURE_ROOM_PERCENT", 0, 0, 97);
}

// Headroom kept inside the room line for first uploads of slots that draw black
// until they have a host texture (fork face_headroom_bytes, default 256 MiB on a
// ~10,600 MiB budget). Re-derived proportionally: 256 * 5,233/10,600 = 126 MiB,
// rounded to 128 MiB. LEONIDA_FACE_HEADROOM_MB (0..512) overrides.
inline uint64_t face_headroom_bytes() {
    return env_u64("LEONIDA_FACE_HEADROOM_MB", 128, 0, 512) << 20;
}

// Frame-generation state, for the texture holdback. These are budget-rule inputs
// only -- they do not turn FG on; Cluster A owns the FG runtime. boot.ps1 sets
// both "0" until FG ships. LEONIDA_FRAMEGEN=1: FG on. LEONIDA_FRAMEGEN_READY=1:
// FG ready but off (it can start mid-run, so half the holdback is kept).
enum class FgState : uint8_t { Off = 0, ReadyOff, On };

inline FgState fg_state_from_env() {
    if (env_u64("LEONIDA_FRAMEGEN", 0, 0, 1) == 1) return FgState::On;
    if (env_u64("LEONIDA_FRAMEGEN_READY", 0, 0, 1) == 1) return FgState::ReadyOff;
    return FgState::Off;
}

// The FG holdback, re-derived for 5,233 MB -- the fork's 80/86% does NOT transfer.
// The fork holds back a fifth of a 12-16 GiB budget because FG takes 1.5-2 GiB
// there. Pink's FG is FSR3 FG, NOT DLSS FG: the ~200-250 MB figure in the
// takeaways (#36) is DLSS FG scaled down from ~489 MB at 1440p -- a different
// feature, and it must NOT fund this reservation. The FSR 3.1.4 manual
// (RX 7900 XTX, DX12, excl. swapchain) gives 1080p Quality upscaler 78.93 MB +
// FG 71.92 MB = 150.85 MB total, and FG 4.0.2 at 1080p is ~111 MB, so at 720p
// FSR3 FG costs on the order of ~100-150 MB. Fund from the upper end: FG on
// holds back 150 MiB, ready-but-off holds back half that (75 MiB). On the
// 4,709.7 MiB line that is 4,559.7 MiB (87.1% of budget) on and 4,634.7 MiB (88.6%)
// ready-but-off -- NOT 80/86% (which would hold back 1,047/732 MiB, 5-7x the
// measured cost). Never under 80% of budget.
// Version distinction (same SDK 2.4.0, numbers NOT interchangeable): FG 3.1.6
// is the analytical "FSR 3" version; FG 4.0.2 is the ML version. The 1080p
// Quality figures above are 3.1.4-manual / 4.0.2 respectively; the manual's
// 1440p Quality FG cell (1,496.42 MB FG vs 265.54 MB total) is internally
// inconsistent, likely a typo, and is NOT quoted anywhere.
// Sources: https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-interpolation/
// (FSR 3.1.4 manual VRAM table); https://gpuopen.com/amd-fsr-framegeneration/
// (FG 4.0.2 cost); research report
// ~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md, Topic 3.
// The FG holdback in bytes: FG on holds back 150 MiB, ready-but-off 75 MiB.
// Shared by fg_room_line and the explicit-percent path so the two can never
// disagree about what FG costs.
inline uint64_t fg_holdback_bytes(FgState state) {
    return state == FgState::On         ? (150ull << 20)
           : state == FgState::ReadyOff ? (75ull << 20)
                                        : 0;
}

inline uint64_t fg_room_line(uint64_t budget_bytes, FgState state) {
    const uint64_t line = room_line_for(budget_bytes);
    const uint64_t holdback = fg_holdback_bytes(state);
    const uint64_t fg_line = line > holdback ? line - holdback : 0;
    return (std::max)(fg_line, budget_bytes * 80 / 100);  // multiply first: see room_line_for
}

// The texture room line for this budget and FG state: an explicit percent wins,
// else the FG-adjusted line_for. (The fork additionally caps the line at 80% when
// an FG setting has no available backend; Pink has no backend-availability probe,
// so the FG state itself -- on vs ready-but-off -- carries that distinction.)
// The FG holdback still applies on top of an explicit percent: an explicit
// percent must not silently defeat it (review fix F6). No 80% floor on this
// path: the operator chose the line, the holdback only subtracts from it.
inline uint64_t texture_room_line(uint64_t budget_bytes, const BudgetConfig& cfg = budget_config()) {
    (void)cfg;
    if (const uint64_t pct = room_line_percent_override(); pct >= 50) {
        const uint64_t line = budget_bytes * pct / 100;  // multiply first: see room_line_for
        const uint64_t holdback = fg_holdback_bytes(fg_state_from_env());
        return line > holdback ? line - holdback : 0;
    }
    return fg_room_line(budget_bytes, fg_state_from_env());
}

// The ordinary-upload line: the room line less the face headroom. In Pink every
// VRAM-growing upload is a first upload (a re-fill replaces bytes already held),
// so this line is the bound the first-upload check leaves for ordinary work;
// see docs/memory_admission.md for why no separate ordinary-upload gate exists.
inline uint64_t ordinary_room_line(uint64_t budget_bytes, const BudgetConfig& cfg = budget_config()) {
    const uint64_t line = texture_room_line(budget_bytes, cfg);
    const uint64_t headroom = face_headroom_bytes();
    return line > headroom ? line - headroom : 0;
}

// Settling render-target reserve release (takeaways #5; fork resource.rs
// targets_kept / targets_seen, :2416-2462, :6720). The RT reserve (1,888 MiB,
// LEONIDA_RT_RESERVE_MB) is counted as used in the pressure ratio; once the
// render targets the world actually made reach >= 1/4 of the reserve and show
// no >= 64 MiB growth for the settle window (default 20,000 ms;
// LEONIDA_RT_SETTLE_MS, 0 = kept for the run), the kept reserve drops to 0 --
// the unused reserve returns to textures. It comes back automatically when the
// targets grow >= 64 MiB again (a new scene). Pure functions, so tests can
// replay them exactly; RtReserveTracker below holds the (last, since) record.
inline std::pair<uint64_t, uint64_t> rt_targets_seen(uint64_t last, uint64_t since_ms, uint64_t targets,
                                                     uint64_t now_ms) {
    constexpr uint64_t kStep = 64ull << 20;
    if (targets >= last + kStep) return {targets, now_ms};
    if (targets + kStep <= last) return {targets, since_ms};
    return {last, since_ms};
}

inline uint64_t rt_targets_kept(uint64_t most, uint64_t targets, uint64_t still_ms, uint64_t settle_ms) {
    if (settle_ms > 0 && targets >= most / 4 && still_ms >= settle_ms) return 0;
    return most > targets ? most - targets : 0;
}

class RtReserveTracker {
public:
    void configure(uint64_t requested_bytes, uint64_t settle_ms) {
        requested_ = requested_bytes;
        settle_ms_ = settle_ms;
    }
    // Record the targets held now; returns the reserve still kept.
    uint64_t note(uint64_t targets_held_bytes, uint64_t now_ms) {
        const auto seen = rt_targets_seen(last_, since_ms_, targets_held_bytes, now_ms);
        last_ = seen.first;
        since_ms_ = seen.second;
        const uint64_t still_ms = now_ms >= since_ms_ ? now_ms - since_ms_ : 0;
        kept_ = rt_targets_kept(requested_, targets_held_bytes, still_ms, settle_ms_);
        return kept_;
    }
    uint64_t kept() const { return kept_; }
    uint64_t targets_last() const { return last_; }

private:
    uint64_t requested_ = 0;
    uint64_t settle_ms_ = 20000;
    uint64_t last_ = 0;
    uint64_t since_ms_ = 0;
    uint64_t kept_ = 0;
};

// The process-wide tracker. The device notes the targets held each refresh pass
// (sum of backing bytes of gpu_written title textures); evaluate_pressure reads
// the kept reserve, so the release flows into every pressure consumer. Default
// state (no note yet) keeps the full configured reserve -- the old behaviour.
inline RtReserveTracker& rt_reserve_tracker() {
    static RtReserveTracker tracker;
    return tracker;
}

inline void note_rt_targets_held(uint64_t targets_held_bytes) {
    const uint64_t now_ms = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    RtReserveTracker& tracker = rt_reserve_tracker();
    static std::once_flag configured;
    std::call_once(configured, [&] {
        tracker.configure(budget_config().rt_reserve_bytes,
                          env_u64("LEONIDA_RT_SETTLE_MS", 20000, 0, 3600000));
    });
    tracker.note(targets_held_bytes, now_ms);
}

inline uint64_t rt_reserve_kept_bytes(const BudgetConfig& cfg = budget_config()) {
    // Before the first note the tracker keeps nothing yet -- fall back to the
    // full configured reserve so the world-frame guarantee holds from boot.
    RtReserveTracker& tracker = rt_reserve_tracker();
    if (tracker.targets_last() == 0 && tracker.kept() == 0) return cfg.rt_reserve_bytes;
    return tracker.kept();
}

inline PressureTier evaluate_pressure_with_released_rt(const VramBudget& vram, uint64_t process_private_bytes,
                                                       uint64_t released_rt_bytes,
                                                       const BudgetConfig& cfg = budget_config()) {
    double ratio = 0.0;
    const uint64_t vram_cap = effective_vram_budget(vram, cfg);
    if (vram_cap > 0 && vram.available) {
        // Render-target reserve (2.3): the render targets the first world frame needs (~1,888 MB) are
        // counted as already used, so the texture stream (mip cap, eviction) throttles before it eats the
        // headroom they need. Without it the card sat at 99-100.5% of budget before the world frame and
        // buffer copies were refused. Trade-off, accepted deliberately: the reserve is permanent, so in
        // steady state -- once the render targets are allocated and already inside local_usage -- it keeps
        // the tier one step tighter than the live usage alone would. That is the price of the world-frame
        // guarantee; LEONIDA_RT_RESERVE_MB=0 removes it if the world loads and the tighter mips cost more
        // than they are worth.
        // (round3 cluster B, #5) The reserve is no longer permanent: once the targets settle, the
        // unused part is released (rt_reserve_kept_bytes), and `released_rt_bytes` subtracts it
        // here. The release is a subtraction from the counted reserve only -- the configured
        // 1,888 MiB value is never raised, and a new scene growing the targets brings it back.
        const uint64_t kept_reserve =
            cfg.rt_reserve_bytes > released_rt_bytes ? cfg.rt_reserve_bytes - released_rt_bytes : 0;
        ratio = (std::max)(ratio, static_cast<double>(vram.local_usage + kept_reserve) /
                                      static_cast<double>(vram_cap));
    }
    if (cfg.max_host_ram_bytes > 0 && process_private_bytes > 0) {
        ratio = (std::max)(ratio, static_cast<double>(process_private_bytes) / static_cast<double>(cfg.max_host_ram_bytes));
    }
    if (ratio >= 0.95) return PressureTier::OverBudget;
    if (ratio >= 0.85) return PressureTier::Critical;
    if (ratio >= 0.70) return PressureTier::Elevated;
    return PressureTier::Normal;
}

inline PressureTier evaluate_pressure(const VramBudget& vram, uint64_t process_private_bytes,
                                      const BudgetConfig& cfg = budget_config()) {
    // The settled release: kept reserve now, versus the configured reserve.
    const uint64_t kept = rt_reserve_kept_bytes(cfg);
    const uint64_t released = cfg.rt_reserve_bytes > kept ? cfg.rt_reserve_bytes - kept : 0;
    return evaluate_pressure_with_released_rt(vram, process_private_bytes, released, cfg);
}

inline PressureTier current_pressure(const BudgetConfig& cfg = budget_config()) {
    static std::mutex mu;
    static auto last_sample = std::chrono::steady_clock::time_point{};
    static std::atomic<uint8_t> cached{static_cast<uint8_t>(PressureTier::Normal)};
    const auto now = std::chrono::steady_clock::now();
    if (now - last_sample < std::chrono::milliseconds(250)) {
        return static_cast<PressureTier>(cached.load(std::memory_order_relaxed));
    }
    std::lock_guard lock(mu);
    if (now - last_sample >= std::chrono::milliseconds(250)) {
        const VramBudget vram = memory_figures::latest_vram();
#ifdef _WIN32
        const uint64_t priv = cfg.max_host_ram_bytes ? memory_figures::private_bytes(memory_figures::process_memory()) : 0;
#else
        // process_memory() is Windows-only (GetProcessMemoryInfo, memory_figures.h): off Windows the
        // process figures report 0, as a read=false ProcessMemory does. Without this guard the Linux
        // host build fails in every test that includes this header (same fix as sotm_accounting.h).
        const uint64_t priv = 0;
#endif
        cached.store(static_cast<uint8_t>(evaluate_pressure(vram, priv, cfg)), std::memory_order_relaxed);
        last_sample = now;
    }
    return static_cast<PressureTier>(cached.load(std::memory_order_relaxed));
}

// Adaptive mip ceiling: drops top mips only on multi-mip textures while preserving mip chains >= 1 mip.
inline uint32_t choose_first_mip(uint32_t width, uint32_t height, uint32_t mip_levels, PressureTier tier,
                                 uint32_t max_normal_dim = 1024) {
    if (mip_levels <= 1) return 0;
    uint32_t target_max = max_normal_dim;
    switch (tier) {
    case PressureTier::Normal:     target_max = max_normal_dim; break;
    case PressureTier::Elevated:   target_max = (std::min)(max_normal_dim, 512u); break;
    case PressureTier::Critical:   target_max = (std::min)(max_normal_dim, 256u); break;
    case PressureTier::OverBudget: target_max = (std::min)(max_normal_dim, 128u); break;
    }
    uint32_t first_mip = 0;
    uint32_t w = width, h = height;
    while (first_mip + 1 < mip_levels && (w > target_max || h > target_max)) {
        w = (std::max)(1u, w >> 1);
        h = (std::max)(1u, h >> 1);
        ++first_mip;
    }
    return first_mip;
}

}  // namespace leonida::sotm
