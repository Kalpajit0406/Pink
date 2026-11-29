// Ambient light estimate (cluster E, round 3).
//
// Fork evidence: crates/victory-gpu/src/ambient.rs (whole file); design in
// docs/fork-ray-tracing.md.
//   Without BVH, every ray misses and interiors go black. After the title's
//   CS_ScreenProbes_TemporalResolve, inject an estimate: the title's own
//   screen-space radiance cache (CS_CacheScreenSpaceRadiance, 1280x720)
//   averaged in 64x36 cells at 160x90 points, weighted by surroundings, as a
//   directional value, interpolated per pixel by depth with normal + crease
//   shading. VICTORY_AMBIENT=0.8 is the shipped default. Plus the opt-in
//   chroma scrub (VICTORY_AMBIENT_CHROMA_SCRUB=1).
//
// Pink equivalent: LEONIDA_AMBIENT=<share> (OFF by default — unset or 0),
// LEONIDA_AMBIENT_CHROMA_SCRUB=1 (opt-in). The compute pass is
// runtime/src/ambient.comp (GLSL; compiled to SPIR-V by glslangValidator
// like the other .comp shaders here — ambient_spv.h is generated, not
// hand-written). The pass runs after the title's
// CS_ScreenProbes_TemporalResolve dispatch and before the next use of the
// probe resolve target; it reads the 1280x720 radiance cache + depth and
// writes the ambient estimate into the resolve target, bounded by a
// multiple of the estimate (the fork's band).
//
// Visual quality, after run 133, not a crash fix. The hookup — identifying
// the title's CS_ScreenProbes_TemporalResolve dispatch and the radiance
// cache descriptor in Pink's replay path — is NOT done here: it needs the
// dispatch identity out of the compute-pipeline census (vulkan_replay.h,
// owned by another cluster this round). This header + shader are the
// pass and its configuration; the dispatch hookup is an honest remainder.
#pragma once

#include <cstdlib>
#include <cstring>

#include "env_switch.h"

namespace leonida::ambient {

// Grid constants from the fork's ambient.rs — do not retune without a
// visual comparison: 64x36 cells over the 1280x720 radiance cache, sampled
// at 160x90 points (one per 8x8 pixels).
inline constexpr int kCellsX = 64;
inline constexpr int kCellsY = 36;
inline constexpr int kSamplePointsX = 160;
inline constexpr int kSamplePointsY = 90;
inline constexpr int kRadianceWidth = 1280;
inline constexpr int kRadianceHeight = 720;

// Share of the estimate to inject: 0 (off) by default. LEONIDA_AMBIENT=<share>
// (a number; 1 = all of it) or "constant:<level>" for the constant form the
// fork carries from Belobug. Anything unparseable is off.
inline double share() {
    const char* value = std::getenv("LEONIDA_AMBIENT");
    if (value == nullptr || *value == '\0') return 0.0;
    if (std::strncmp(value, "constant:", 9) == 0) {
        char* end = nullptr;
        const double level = std::strtod(value + 9, &end);
        if (end != value + 9 && *end == '\0' && level > 0.0) return -level;  // negative = constant
        return 0.0;
    }
    char* end = nullptr;
    const double share = std::strtod(value, &end);
    if (end == value || *end != '\0' || !(share > 0.0)) return 0.0;
    return share;
}

inline bool enabled() { return share() != 0.0; }

// True when the constant form ("constant:<level>") is selected; the level
// is -share() in that case.
inline bool constant_form(double& level) {
    const double value = share();
    if (value < 0.0) {
        level = -value;
        return true;
    }
    return false;
}

// Opt-in chroma scrub: removes chromatic probe garbage.
inline bool chroma_scrub() { return leonida_env_asked_for("LEONIDA_AMBIENT_CHROMA_SCRUB"); }

// Push constants for the ambient compute pass (ambient.comp).
struct PushConstants {
    float share = 0.0f;       // estimate share (0 = off; constant form uses constant_level)
    float constant_level = 0.0f;
    float shade_strength = 0.0f;  // crease shading strength (LEONIDA_AMBIENT_SHADE strength)
    float shade_radius_m = 0.0f;  // crease shading radius in metres
    std::uint32_t chroma_scrub = 0;
};

}  // namespace leonida::ambient
