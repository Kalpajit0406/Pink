// Host test for the DLSS modes and presets (runtime/src/dlss_modes.h):
// mode scales and sl values, the mode a render size calls for, the
// driver-override range fallback, and preset parsing/resolution. Mirrors
// the fork's plan.rs tests (the_title_render_sizes_pick_their_mode,
// series_s_takes_dlaa_at_quality, one_size_for_every_mode_is_told_with_
// its_mode, names_and_presets). Pure logic: no SDK, no DLLs, no GPU.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_modes.h"

#include <cstdio>
#include <cstdlib>
#include <optional>
#include <utility>
#include <vector>

namespace {

using namespace leonida;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

// DLSS's optimal render sizes for a 2560x1440 output, as the 310 SDK
// reports them (fork plan.rs test; ultra quality has none).
std::optional<std::pair<std::uint32_t, std::uint32_t>> optimal_1440p(std::uint32_t mode) {
    switch (mode) {
        case kDlssModeDlaa: return std::pair<std::uint32_t, std::uint32_t>{2560, 1440};
        case kDlssModeMaxQuality: return std::pair<std::uint32_t, std::uint32_t>{1707, 960};
        case kDlssModeBalanced: return std::pair<std::uint32_t, std::uint32_t>{1485, 835};
        case kDlssModeMaxPerformance: return std::pair<std::uint32_t, std::uint32_t>{1280, 720};
        case kDlssModeUltraPerformance: return std::pair<std::uint32_t, std::uint32_t>{853, 480};
        default: return std::nullopt;
    }
}

}  // namespace

int main() {
    // (1) sl::DLSSMode values, verified against sl_dlss.h.
    check(kDlssModeOff == 0 && kDlssModeMaxPerformance == 1 && kDlssModeBalanced == 2 &&
              kDlssModeMaxQuality == 3 && kDlssModeUltraPerformance == 4 &&
              kDlssModeUltraQuality == 5 && kDlssModeDlaa == 6,
          "sl::DLSSMode values match sl_dlss.h");
    check(kDlssPresetK == 11 && kDlssPresetL == 12 && kDlssPresetM == 13,
          "sl::DLSSPreset K/L/M values match sl_dlss.h");

    // (2) Each mode's own render size picks that mode.
    const std::uint32_t out_w = 2560;
    const std::uint32_t out_h = 1440;
    const DlssMode modes[6] = {DlssMode::Dlaa, DlssMode::UltraQuality, DlssMode::Quality,
                               DlssMode::Balanced, DlssMode::Performance,
                               DlssMode::UltraPerformance};
    const std::uint32_t sl_modes[6] = {kDlssModeDlaa, kDlssModeUltraQuality, kDlssModeMaxQuality,
                                       kDlssModeBalanced, kDlssModeMaxPerformance,
                                       kDlssModeUltraPerformance};
    for (int i = 0; i < 6; ++i) {
        if (modes[i] == DlssMode::UltraQuality) continue;  // no optimal answer in the table
        std::uint32_t rw = 0;
        std::uint32_t rh = 0;
        dlss_mode_render_size(modes[i], out_w, out_h, rw, rh);
        const auto picked = dlss_pick_mode(rw, rh, out_w, out_h, optimal_1440p);
        check(picked.has_value() && *picked == sl_modes[i], "mode's own render picks that mode");
        check(dlss_mode_sl_mode(modes[i]) == sl_modes[i], "mode maps to its sl mode");
        check(dlss_mode_from_name(dlss_mode_name(modes[i])) == modes[i],
              "mode name round-trips");
    }
    std::uint32_t qw = 0;
    std::uint32_t qh = 0;
    dlss_mode_render_size(DlssMode::Quality, out_w, out_h, qw, qh);
    check(qw == 1706 && qh == 960, "quality render size is 1706x960 (truncated)");
    std::uint32_t bw = 0;
    std::uint32_t bh = 0;
    dlss_mode_render_size(DlssMode::Balanced, out_w, out_h, bw, bh);
    check(bw == 1484 && bh == 835, "balanced render size is 1484x835 (truncated)");
    // Series S: a 1280x720 scene for a 1920x1080 output is quality.
    auto scaled = [](std::uint32_t mode) {
        auto s = optimal_1440p(mode);
        if (!s) return s;
        return std::optional<std::pair<std::uint32_t, std::uint32_t>>{
            {s->first * 3 / 4, s->second * 3 / 4}};
    };
    check(dlss_pick_mode(1280, 720, 1920, 1080, scaled) == kDlssModeMaxQuality,
          "Series S 1280x720 scene is quality");
    // A size between modes takes the next larger one.
    check(dlss_pick_mode(1600, 900, out_w, out_h, optimal_1440p) == kDlssModeMaxQuality,
          "1600x900 takes quality (next larger)");
    // Nothing for a render larger than the output, or empty, or unanswered.
    check(!dlss_pick_mode(2561, 1440, out_w, out_h, optimal_1440p).has_value(),
          "render larger than output: no mode");
    check(!dlss_pick_mode(0, 1440, out_w, out_h, optimal_1440p).has_value(),
          "empty render: no mode");
    check(!dlss_pick_mode(1280, 720, out_w, out_h,
                          [](std::uint32_t) -> std::optional<std::pair<std::uint32_t, std::uint32_t>> {
                              return std::nullopt;
                          })
               .has_value(),
          "no optimal answers: no mode");

    // (3) Series S takes DLAA and UltraQuality at quality; every other
    // mode stays (UltraQuality renders 1476x830 for 1080p — above the
    // title's own 1280x720 scene, so it downgrades like DLAA).
    check(dlss_mode_on_console(DlssMode::Dlaa, true) == DlssMode::Quality,
          "Series S: DLAA becomes quality");
    check(dlss_mode_on_console(DlssMode::UltraQuality, true) == DlssMode::Quality,
          "Series S: ultra quality becomes quality");
    for (DlssMode m : modes) {
        check(dlss_mode_on_console(m, false) == m, "Series X: mode unchanged");
        if (m != DlssMode::Dlaa && m != DlssMode::UltraQuality)
            check(dlss_mode_on_console(m, true) == m, "Series S: mode kept");
        std::uint32_t rw = 0;
        std::uint32_t rh = 0;
        dlss_mode_render_size(dlss_mode_on_console(m, true), 1920, 1080, rw, rh);
        check(rw <= 1280 && rh <= 720, "Series S: never above the 1280x720 scene");
    }
    check(dlss_mode_for_scene(DlssMode::Dlaa, false) == DlssMode::Quality,
          "DLAA without room becomes quality");
    check(dlss_mode_for_scene(DlssMode::Dlaa, true) == DlssMode::Dlaa, "DLAA with room stays");
    check(dlss_mode_for_scene(DlssMode::Performance, false) == DlssMode::Performance,
          "performance never downgraded");

    // (4) One size for every mode is told with its mode (driver override).
    using Opt = std::optional<std::pair<std::uint32_t, std::uint32_t>>;
    std::vector<Opt> fixed;
    for (std::uint32_t m : kDlssModesInOrder) {
        (void)m;
        fixed.push_back(Opt{std::pair<std::uint32_t, std::uint32_t>{640, 360}});
    }
    auto fixed_opt = [&fixed](std::uint32_t mode) -> Opt {
        for (std::size_t i = 0; i < 6; ++i) {
            if (kDlssModesInOrder[i] == mode) return fixed[i];
        }
        return std::nullopt;
    };
    check(!dlss_pick_mode(960, 540, 1920, 1080, fixed_opt).has_value(),
          "override: 960x540 scene fits no mode");
    const auto one = dlss_one_size_for_all(fixed);
    check(one.has_value() && one->first == 640 && one->second == 360,
          "override: one size for all modes is 640x360");
    check(dlss_mode_of_size(640, 360, 1920, 1080) == DlssMode::UltraPerformance,
          "640x360 for 1080p is ultra performance");
    check(dlss_pick_mode(640, 360, 1920, 1080, fixed_opt) == kDlssModeDlaa,
          "override: 640x360 takes the first mode (DLAA) on ties");
    // Sizes of their own, a gap, or a single mode: not one size.
    std::vector<Opt> own;
    for (std::uint32_t m : kDlssModesInOrder) own.push_back(scaled(m));
    check(!dlss_one_size_for_all(own).has_value(), "own sizes are not one size");
    std::vector<Opt> gap = fixed;
    gap[2] = std::nullopt;
    check(!dlss_one_size_for_all(gap).has_value(), "a gap is not one size");
    check(!dlss_one_size_for_all(std::vector<Opt>{fixed[0]}).has_value(),
          "a single mode is not one size");
    check(!dlss_one_size_for_all(std::vector<Opt>{}).has_value(), "no modes is not one size");
    for (DlssMode m : modes) {
        std::uint32_t rw = 0;
        std::uint32_t rh = 0;
        dlss_mode_render_size(m, 1920, 1080, rw, rh);
        check(dlss_mode_of_size(rw, rh, 1920, 1080) == m, "each mode's own scene is found again");
    }
    check(!dlss_mode_of_size(1000, 600, 1920, 1080).has_value(), "a size of none is not a mode");

    // (5) Names and presets.
    check(dlss_mode_from_name(" Quality ") == DlssMode::Quality, "name trims spaces");
    check(dlss_mode_from_name("ultra-performance") == DlssMode::UltraPerformance,
          "ultra-performance parses");
    check(!dlss_mode_from_name("fast").has_value(), "unknown mode name is none");
    check(dlss_mode_ffx_mode(DlssMode::Balanced) == 2, "balanced FFX mode is 2");
    check(dlss_preset_from_name("K") == 11, "preset K is 11");
    check(dlss_preset_from_name("default") == 0, "preset default is 0");
    check(!dlss_preset_from_name("a").has_value(), "preset A is unknown");
    check(dlss_preset_from_name("auto") == kDlssPresetAuto, "preset auto is the AUTO sentinel");
    check(dlss_preset_resolve(kDlssPresetAuto, kDlssModeMaxPerformance) == kDlssPresetM,
          "auto resolves to M for performance");
    check(dlss_preset_resolve(kDlssPresetAuto, kDlssModeUltraPerformance) == kDlssPresetL,
          "auto resolves to L for ultra performance");
    check(dlss_preset_resolve(kDlssPresetAuto, kDlssModeMaxQuality) == kDlssPresetK,
          "auto resolves to K for quality");
    check(dlss_preset_resolve(kDlssPresetAuto, kDlssModeDlaa) == kDlssPresetK,
          "auto resolves to K for DLAA");
    check(dlss_preset_resolve(12, kDlssModeMaxPerformance) == 12,
          "a named model is handed over as-is");
    check(std::string(dlss_preset_name(kDlssPresetAuto)) == "auto", "preset name auto");
    check(std::string(dlss_preset_name(13)) == "m", "preset name m");
    check(std::string(dlss_sl_mode_name(kDlssModeDlaa)) == "DLAA", "sl mode name DLAA");

    // (6) Range fallback: optimal smaller than the scene but the range
    // holds it -> offer the mode's maximum; otherwise the optimal.
    const auto offered = dlss_range_offer(960, 540, 640, 360, 1280, 720, 1280, 720, true);
    check(offered.has_value() && offered->first == 1280 && offered->second == 720,
          "range holds the scene: offer the maximum");
    const auto kept = dlss_range_offer(960, 540, 640, 360, 1280, 720, 1280, 720, false);
    check(kept.has_value() && kept->first == 960 && kept->second == 540,
          "range off: offer the optimal");
    const auto not_held = dlss_range_offer(960, 540, 640, 360, 1280, 720, 1920, 1080, true);
    check(not_held.has_value() && not_held->first == 960,
          "range does not hold the scene: offer the optimal");
    const auto fits = dlss_range_offer(1280, 720, 640, 360, 1920, 1080, 1280, 720, true);
    check(fits.has_value() && fits->first == 1280, "optimal already covers: offer the optimal");

    if (failures) {
        std::fprintf(stderr, "dlss_modes_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_modes: scales, pick, Series S, override, presets, range: ok\n");
    return EXIT_SUCCESS;
}
