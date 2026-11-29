#pragma once
// Single-Owner Tiered Memory (SOTM) — Real Budget Enforcement, Pressure Tiers & Adaptive Mip Policy.
// Reads LEONIDA_MAX_VRAM_MB, LEONIDA_MAX_HOST_RAM_MB, LEONIDA_MEM_STAGE_MB, LEONIDA_MEM_RING_MB,
// LEONIDA_MEM_MIP_CAP, LEONIDA_MEM_EVICT, LEONIDA_MEM_TEXTURE_STAGE_MS, LEONIDA_MEM_HANDOFF, and
// LEONIDA_RT_RESERVE_MB.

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

inline PressureTier evaluate_pressure(const VramBudget& vram, uint64_t process_private_bytes,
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
        ratio = (std::max)(ratio, static_cast<double>(vram.local_usage + cfg.rt_reserve_bytes) /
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
