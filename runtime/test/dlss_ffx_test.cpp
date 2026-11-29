// Host test for the FidelityFX side of the DLSS takeover
// (runtime/src/dlss_ffx.h): dispatch-type check, shipping-FSR4 clamp and
// create-descriptor rewrite/restore. The dispatch offsets are
// static_asserted in the header against ffx_api.h; this test covers the
// runtime behaviour. No SDK headers, no DLLs, no GPU.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_ffx.h"

#include <cstdio>
#include <cstdlib>

namespace {

using namespace leonida;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

}  // namespace

int main() {
    // (1) The upscale dispatch type is 0x10001, and only it is taken.
    check(kFfxDispatchUpscaleType == 0x10001, "upscale dispatch type is 0x10001");
    ffx::Header upscale{};
    upscale.type = kFfxDispatchUpscaleType;
    check(dlss_ffx_is_upscale_dispatch(&upscale), "upscale header is an upscale dispatch");
    ffx::Header other{};
    other.type = 0x10002;
    check(!dlss_ffx_is_upscale_dispatch(&other), "other dispatch type is not upscale");
    check(!dlss_ffx_is_upscale_dispatch(nullptr), "null header is not upscale");

    // (2) The shipping sizes need no clamp when already shipping.
    check(!dlss_ffx_shipping_sizes({1280, 720}, {1920, 1080}).has_value(),
          "shipping sizes need no clamp");
    // Any other sizes clamp to 1280x720 in / 1920x1080 out.
    const auto clamped = dlss_ffx_shipping_sizes({2560, 1440}, {2560, 1440});
    check(clamped.has_value(), "1440p sizes need a clamp");
    if (clamped) {
        check(clamped->first.width == 1280 && clamped->first.height == 720,
              "clamped render is 1280x720");
        check(clamped->second.width == 1920 && clamped->second.height == 1080,
              "clamped output is 1920x1080");
    }
    // A render at shipping size but an output above it still clamps.
    check(dlss_ffx_shipping_sizes({1280, 720}, {2560, 1440}).has_value(),
          "shipping render with larger output still clamps");

    // (3) Rewrite/restore round-trips the title's descriptor.
    DlssFfxCreateUpscale desc{};
    desc.header.type = 0x10000;
    desc.flags = kFfxUpscaleHighDynamicRange | kFfxUpscaleDepthInverted;
    desc.max_render_size = {2560, 1440};
    desc.max_upscale_size = {2560, 1440};
    const DlssFfxSizes asked = dlss_ffx_clamp_create_upscale(&desc);
    check(asked.first.width == 2560 && asked.second.width == 2560,
          "clamp returns the asked sizes");
    check(desc.max_render_size.width == 1280 && desc.max_render_size.height == 720,
          "desc rewritten to shipping render");
    check(desc.max_upscale_size.width == 1920 && desc.max_upscale_size.height == 1080,
          "desc rewritten to shipping output");
    check(desc.flags == (kFfxUpscaleHighDynamicRange | kFfxUpscaleDepthInverted),
          "clamp does not touch flags");
    dlss_ffx_restore_create_upscale(&desc, asked);
    check(desc.max_render_size.width == 2560 && desc.max_upscale_size.width == 2560,
          "desc restored to the asked sizes");

    // A descriptor already at shipping sizes is left alone.
    DlssFfxCreateUpscale shipping{};
    shipping.max_render_size = {1280, 720};
    shipping.max_upscale_size = {1920, 1080};
    dlss_ffx_clamp_create_upscale(&shipping);
    check(shipping.max_render_size.width == 1280 && shipping.max_upscale_size.width == 1920,
          "shipping desc is untouched by the clamp");

    // Null-safe.
    check(dlss_ffx_clamp_create_upscale(nullptr).first.width == 0, "null clamp is a no-op");
    dlss_ffx_restore_create_upscale(nullptr, {{1, 1}, {1, 1}});

    // (4) The create-flag values match the FFX_UPSCALE_ENABLE_* bits.
    check(kFfxUpscaleHighDynamicRange == (1u << 0), "HDR flag bit");
    check(kFfxUpscaleDisplayResolutionMotionVectors == (1u << 1), "display-MV flag bit");
    check(kFfxUpscaleMotionVectorsJitterCancellation == (1u << 2), "jitter-cancel flag bit");
    check(kFfxUpscaleDepthInverted == (1u << 3), "depth-inverted flag bit");
    check(kFfxUpscaleDepthInfinite == (1u << 4), "depth-infinite flag bit");
    check(kFfxUpscaleAutoExposure == (1u << 5), "auto-exposure flag bit");

    if (failures) {
        std::fprintf(stderr, "dlss_ffx_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_ffx: dispatch type, shipping clamp, rewrite/restore: ok\n");
    return EXIT_SUCCESS;
}
