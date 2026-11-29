#pragma once
// DLSS modes, presets, and the mode a render size calls for (round 3,
// cluster A). Port of the fork's
// crates/victory-gpu/src/streamline/plan.rs:1-216 (Mode, preset,
// resolve, pick_mode, one_size_for_all), with the sl::DLSSMode /
// sl::DLSSPreset values verified against the fetched Streamline 2.14.16
// headers (include/sl_dlss.h:34-65):
//   DLSSMode: eOff=0, eMaxPerformance=1, eBalanced=2, eMaxQuality=3,
//             eUltraPerformance=4, eUltraQuality=5, eDLAA=6
//   DLSSPreset: eDefault=0, ePresetE=5, ePresetF=6, ePresetJ=10,
//               ePresetK=11, ePresetL=12, ePresetM=13
// The fork's abi.rs constants agree with the header on every value.
//
// ONE ADDITION vs the fork: the fork's Mode enum has no UltraQuality
// (its MODES query list does include DLSS_ULTRA_QUALITY). Pink's enum
// includes it, with scale 1/1.3 from the DLSS guide's scaling table
// (ProgrammingGuideDLSS.md: UltraQuality 1.3x), so a picked
// UltraQuality mode has a name and a scale instead of being an unnamed
// integer. from_name() accepts "ultraquality" / "ultra-quality".
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstring>
#include <optional>
#include <string>
#include <utility>

namespace leonida {

// sl::DLSSMode values (sl_dlss.h).
inline constexpr std::uint32_t kDlssModeOff = 0;
inline constexpr std::uint32_t kDlssModeMaxPerformance = 1;
inline constexpr std::uint32_t kDlssModeBalanced = 2;
inline constexpr std::uint32_t kDlssModeMaxQuality = 3;
inline constexpr std::uint32_t kDlssModeUltraPerformance = 4;
inline constexpr std::uint32_t kDlssModeUltraQuality = 5;
inline constexpr std::uint32_t kDlssModeDlaa = 6;

// sl::DLSSPreset values (sl_dlss.h). Presets A–D were removed (use J/K);
// E/F deprecated; G/H/I revert to default; N/O revert to default.
// K is the default preset for DLAA/Balanced/Quality, L for
// UltraPerformance, M for Performance (transformer models).
inline constexpr std::uint32_t kDlssPresetDefault = 0;
inline constexpr std::uint32_t kDlssPresetJ = 10;
inline constexpr std::uint32_t kDlssPresetK = 11;
inline constexpr std::uint32_t kDlssPresetL = 12;
inline constexpr std::uint32_t kDlssPresetM = 13;

// LEONIDA_DLSS_PRESET=auto: not a sl::DLSSPreset but a promise to name
// one per the mode actually taken (resolve()).
inline constexpr std::uint32_t kDlssPresetAuto = 0xffffffffu;

// The DLSS modes tried for a render size, largest render size first
// (fork plan.rs MODES). pick_mode() keeps the FIRST smallest fitting
// optimal in this order on ties (Rust min_by_key keeps the first
// minimum); the test pins the all-equal case to DLAA.
inline constexpr std::uint32_t kDlssModesInOrder[6] = {
    kDlssModeDlaa, kDlssModeUltraQuality, kDlssModeMaxQuality,
    kDlssModeBalanced, kDlssModeMaxPerformance, kDlssModeUltraPerformance,
};

enum class DlssMode {
    Dlaa,
    UltraQuality,
    Quality,
    Balanced,
    Performance,
    UltraPerformance,
};

inline const char* dlss_mode_name(DlssMode mode) {
    switch (mode) {
        case DlssMode::Dlaa: return "dlaa";
        case DlssMode::UltraQuality: return "ultraquality";
        case DlssMode::Quality: return "quality";
        case DlssMode::Balanced: return "balanced";
        case DlssMode::Performance: return "performance";
        case DlssMode::UltraPerformance: return "ultraperformance";
    }
    return "?";
}

inline std::optional<DlssMode> dlss_mode_from_name(const char* name) {
    if (!name) return std::nullopt;
    std::string lower;
    for (const char* p = name; *p; ++p) {
        if (*p != ' ' && *p != '\t') lower += static_cast<char>(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    }
    if (lower == "dlaa" || lower == "native") return DlssMode::Dlaa;
    if (lower == "ultraquality" || lower == "ultra-quality" || lower == "ultra_quality")
        return DlssMode::UltraQuality;
    if (lower == "quality") return DlssMode::Quality;
    if (lower == "balanced") return DlssMode::Balanced;
    if (lower == "performance") return DlssMode::Performance;
    if (lower == "ultraperformance" || lower == "ultra-performance" ||
        lower == "ultra_performance")
        return DlssMode::UltraPerformance;
    return std::nullopt;
}

// The render size over the output size (DLSS's ratios).
inline float dlss_mode_scale(DlssMode mode) {
    switch (mode) {
        case DlssMode::Dlaa: return 1.0f;
        case DlssMode::UltraQuality: return 1.0f / 1.3f;
        case DlssMode::Quality: return 2.0f / 3.0f;
        case DlssMode::Balanced: return 0.58f;
        case DlssMode::Performance: return 0.5f;
        case DlssMode::UltraPerformance: return 1.0f / 3.0f;
    }
    return 1.0f;
}

// The FidelityFX quality mode of the same ratio (native AA, quality,
// balanced, performance, ultra performance), which the title notes.
inline std::uint8_t dlss_mode_ffx_mode(DlssMode mode) {
    switch (mode) {
        case DlssMode::Dlaa: return 0;
        case DlssMode::UltraQuality: return 1;  // nearest FFX mode; no FFX ultra-quality
        case DlssMode::Quality: return 1;
        case DlssMode::Balanced: return 2;
        case DlssMode::Performance: return 3;
        case DlssMode::UltraPerformance: return 4;
    }
    return 0;
}

// The sl::DLSSMode of the same ratio.
inline std::uint32_t dlss_mode_sl_mode(DlssMode mode) {
    switch (mode) {
        case DlssMode::Dlaa: return kDlssModeDlaa;
        case DlssMode::UltraQuality: return kDlssModeUltraQuality;
        case DlssMode::Quality: return kDlssModeMaxQuality;
        case DlssMode::Balanced: return kDlssModeBalanced;
        case DlssMode::Performance: return kDlssModeMaxPerformance;
        case DlssMode::UltraPerformance: return kDlssModeUltraPerformance;
    }
    return kDlssModeOff;
}

// The mode the title has room for. DLAA's scene is the output's full
// size, so it runs only where that fits; everywhere else DLAA is
// quality. (Fork plan.rs `for_scene`; the fork's #663: a Series S title
// stops with a full-size scene.)
inline DlssMode dlss_mode_for_scene(DlssMode mode, bool full_size_fits) {
    if (!full_size_fits && mode == DlssMode::Dlaa) return DlssMode::Quality;
    return mode;
}

// DLAA on a Series S title is quality (the Series S title renders its
// scene at 1280x720 for its 1920x1080 picture — quality's scale — and
// stops with the scene at DLAA's 1920x1080). UltraQuality (1.3x) renders
// 1476x830 for the same output, also above the title's own 1280x720
// scene, so it downgrades the same way. Pink IS a Series S title
// (LEONIDA_DEVICE_TYPE=6), so this is the default, not the exception.
inline DlssMode dlss_mode_on_console(DlssMode mode, bool series_s) {
    if (series_s && (mode == DlssMode::Dlaa || mode == DlssMode::UltraQuality))
        return DlssMode::Quality;
    return mode;
}

// The render size the title makes of `output` at this scale (it
// truncates, as the title's own sizing code does).
inline void dlss_mode_render_size(DlssMode mode, std::uint32_t output_w, std::uint32_t output_h,
                                  std::uint32_t& render_w, std::uint32_t& render_h) {
    const float s = dlss_mode_scale(mode);
    render_w = static_cast<std::uint32_t>(static_cast<float>(output_w) * s);
    render_h = static_cast<std::uint32_t>(static_cast<float>(output_h) * s);
}

// The mode whose scene for `output` is `size` (within a pixel), if one is.
inline std::optional<DlssMode> dlss_mode_of_size(std::uint32_t size_w, std::uint32_t size_h,
                                                 std::uint32_t output_w, std::uint32_t output_h) {
    const DlssMode all[6] = {DlssMode::Dlaa, DlssMode::UltraQuality, DlssMode::Quality,
                             DlssMode::Balanced, DlssMode::Performance, DlssMode::UltraPerformance};
    for (DlssMode m : all) {
        std::uint32_t rw = 0;
        std::uint32_t rh = 0;
        dlss_mode_render_size(m, output_w, output_h, rw, rh);
        const std::uint32_t dw = rw > size_w ? rw - size_w : size_w - rw;
        const std::uint32_t dh = rh > size_h ? rh - size_h : size_h - rh;
        if (dw <= 1 && dh <= 1) return m;
    }
    return std::nullopt;
}

// LEONIDA_DLSS_PRESET: the DLSS model for every mode (sl::DLSSPreset),
// or kDlssPresetAuto to pick it by the mode. Unknown names are nullopt
// (the caller keeps the previous preset and logs once).
inline std::optional<std::uint32_t> dlss_preset_from_name(const char* name) {
    if (!name) return std::nullopt;
    std::string lower;
    for (const char* p = name; *p; ++p) {
        if (*p != ' ' && *p != '\t') lower += static_cast<char>(*p >= 'A' && *p <= 'Z' ? *p + 32 : *p);
    }
    if (lower.empty() || lower == "default") return kDlssPresetDefault;
    if (lower == "auto" || lower == "recommended") return kDlssPresetAuto;
    if (lower == "e") return 5u;
    if (lower == "f") return 6u;
    if (lower == "j") return kDlssPresetJ;
    if (lower == "k") return kDlssPresetK;
    if (lower == "l") return kDlssPresetL;
    if (lower == "m") return kDlssPresetM;
    return std::nullopt;
}

// The model to hand to Streamline for `sl_mode`: `asked` itself, or,
// for kDlssPresetAuto, what NVIDIA's own recommendation names per mode
// — M for performance, L for ultra performance, K for the rest.
inline std::uint32_t dlss_preset_resolve(std::uint32_t asked, std::uint32_t sl_mode) {
    if (asked != kDlssPresetAuto) return asked;
    if (sl_mode == kDlssModeMaxPerformance) return kDlssPresetM;
    if (sl_mode == kDlssModeUltraPerformance) return kDlssPresetL;
    return kDlssPresetK;
}

inline const char* dlss_preset_name(std::uint32_t preset) {
    switch (preset) {
        case kDlssPresetDefault: return "default";
        case 5u: return "e";
        case 6u: return "f";
        case kDlssPresetJ: return "j";
        case kDlssPresetK: return "k";
        case kDlssPresetL: return "l";
        case kDlssPresetM: return "m";
        case kDlssPresetAuto: return "auto";
        default: return "?";
    }
}

inline const char* dlss_sl_mode_name(std::uint32_t sl_mode) {
    switch (sl_mode) {
        case kDlssModeOff: return "off";
        case kDlssModeMaxPerformance: return "performance";
        case kDlssModeBalanced: return "balanced";
        case kDlssModeMaxQuality: return "quality";
        case kDlssModeUltraPerformance: return "ultra performance";
        case kDlssModeUltraQuality: return "ultra quality";
        case kDlssModeDlaa: return "DLAA";
        default: return "?";
    }
}

// The mode a render size calls for: the mode whose optimal render size
// is the smallest that still covers the render and fits the output.
// `optimal` answers slDLSSGetOptimalSettings for one sl-mode (nullopt =
// no answer for that mode). Nothing when the render is empty, larger
// than the output, or fits no mode. (Fork plan.rs `pick_mode`.)
template <typename OptimalFn>
inline std::optional<std::uint32_t> dlss_pick_mode(std::uint32_t render_w, std::uint32_t render_h,
                                                   std::uint32_t output_w, std::uint32_t output_h,
                                                   OptimalFn optimal) {
    if (render_w == 0 || render_h == 0 || render_w > output_w || render_h > output_h) {
        return std::nullopt;
    }
    std::optional<std::uint32_t> best;
    std::uint64_t best_area = 0;
    for (std::uint32_t mode : kDlssModesInOrder) {
        const std::optional<std::pair<std::uint32_t, std::uint32_t>> size = optimal(mode);
        if (!size) continue;
        const std::uint32_t ow = size->first;
        const std::uint32_t oh = size->second;
        if (ow < render_w || oh < render_h || ow > output_w || oh > output_h) continue;
        const std::uint64_t area = static_cast<std::uint64_t>(ow) * oh;
        if (!best || area < best_area) {  // strict: first smallest wins ties
            best = mode;
            best_area = area;
        }
    }
    return best;
}

// Driver-override range fallback (fork streamline.rs `record_mode`):
// a driver-side DLSS override (NVIDIA App) answers every mode with its
// own optimal size, so a scene larger than the optimal fits none and
// every upscale is dropped (a black picture). DLSS takes any render
// between the mode's minimum and maximum: where the optimal size is
// smaller than the scene but the range holds it, offer the mode's
// maximum. Returns the size to offer, or nullopt when even the range
// does not hold the scene.
inline std::optional<std::pair<std::uint32_t, std::uint32_t>> dlss_range_offer(
    std::uint32_t optimal_w, std::uint32_t optimal_h, std::uint32_t min_w, std::uint32_t min_h,
    std::uint32_t max_w, std::uint32_t max_h, std::uint32_t render_w, std::uint32_t render_h,
    bool range_enabled) {
    const bool smaller = optimal_w < render_w || optimal_h < render_h;
    const bool held = min_w <= render_w && min_h <= render_h && max_w >= render_w &&
                      max_h >= render_h;
    if (range_enabled && smaller && held) return std::pair<std::uint32_t, std::uint32_t>{max_w, max_h};
    if (optimal_w == 0 || optimal_h == 0) return std::nullopt;
    return std::pair<std::uint32_t, std::uint32_t>{optimal_w, optimal_h};
}

// The one render size DLSS answered for every mode, if it answered the
// same for all (a driver override does this: on an RTX 3060 with the
// override at ultra performance, 640x360 for a 1920x1080 output, as
// optimal, minimum and maximum alike). A single mode or a gap is not one
// size. (Fork plan.rs `one_size_for_all`.)
template <typename Range>
inline std::optional<std::pair<std::uint32_t, std::uint32_t>> dlss_one_size_for_all(
    const Range& sizes) {
    if (sizes.size() <= 1) return std::nullopt;
    const auto first = sizes[0];
    if (!first) return std::nullopt;
    for (std::size_t i = 1; i < sizes.size(); ++i) {
        if (!sizes[i] || *sizes[i] != *first) return std::nullopt;
    }
    return first;
}

}  // namespace leonida
