#pragma once
// Host-side idle sweep for unmapped texture copies + headroom-scaled staging
// idle (round3 cluster B; takeaways #24).
// Fork evidence: crates/victory-gpu/src/residency.rs:340-380
// (host_texture_idle_ms / host_texture_idle_for), resource.rs:2955,
// pool.rs:51, host.rs:687-699 (ram_idle_ms / ram_idle_for).
// Pure logic only: the caller supplies headroom / available-physical figures
// (pagefile_commit.h's sample on Windows). No Windows calls here.
//
// Pink mapping: Pink's "host copy" of a title texture is the title memory
// itself plus the upload ring / fill scratch that stages it -- there is no
// separate host-side image cache to sweep. The fork rule therefore lands on
// Pink's existing eviction of UNMAPPED title textures
// (evict_idle_title_textures already excludes mapped textures): under host
// pressure their idle age shortens to 1 s / 5 s instead of the pressure-tier
// ages, while mapped/hot textures keep the card's long rule. The staging
// idle replaces Pink's fixed 120 s with the fork's headroom-scaled ladder.

#include <algorithm>
#include <cstdint>
#include <optional>

#include "env_switch.h"

namespace leonida::host_idle {

inline constexpr uint64_t kMiB = 1ull << 20;
inline constexpr uint64_t kGiB = 1ull << 30;

// LEONIDA_HOST_TEXTURE_SWEEP=0 restores the card-only rule (fork
// VICTORY_HOST_TEXTURE_SWEEP=0). Default on. Read through the shared
// env_switch API (review fix F9), not a local getenv parser.
inline bool host_texture_sweep_enabled() {
    return leonida_env_toggled("LEONIDA_HOST_TEXTURE_SWEEP");
}

// How long host copies of placed textures whose title memory is no longer
// mapped may stay cached: 1 s below 8 GiB headroom, 5 s below min(RAM/4,
// 16 GiB); nullopt = enough host memory, keep the card's 10-minute rule.
// (Fork host_texture_idle_for; the fork found 12.8 GB of host textures held
// on a 64 GB host with 14 GB left, 5.2 GB of it for unmapped title memory.)
inline std::optional<uint64_t> host_texture_idle_ms(uint64_t headroom_bytes, uint64_t total_phys_bytes) {
    if (total_phys_bytes == 0) return std::nullopt;
    const uint64_t line = (std::min)(total_phys_bytes / 4, 16 * kGiB);
    if (headroom_bytes < 8 * kGiB) return 1000;
    if (headroom_bytes < line) return 5000;
    return std::nullopt;
}

// Staging idle (fork ram_idle_for): 300 s idle when >= 12 GiB available,
// scaled down under pressure -- 10 s normally, 5 s below 4 GiB, 2 s below
// 2 GiB, never less than 2 s. `keep` is whether freed staging is normally
// kept (fork keep_freed && !limited_host_ram); without it the 300 s arm
// does not apply. `avail_bytes` is nullopt when unknown -> 10 s.
inline uint64_t staging_idle_ms(std::optional<uint64_t> avail_bytes, bool keep) {
    constexpr uint64_t kKeptMs = 300000;
    constexpr uint64_t kNormalMs = 10000;
    constexpr uint64_t kModerateMs = 5000;
    constexpr uint64_t kHighMs = 2000;
    if (keep && avail_bytes.has_value() && *avail_bytes >= 12 * kGiB) return kKeptMs;
    if (!avail_bytes.has_value()) return kNormalMs;
    if (*avail_bytes < 2 * kGiB) return kHighMs;
    if (*avail_bytes < 4 * kGiB) return kModerateMs;
    return kNormalMs;
}

}  // namespace leonida::host_idle
