#pragma once
// FidelityFX side of the DLSS SR takeover (round 3, cluster A).
//
// The title imports ffxCreateContext / ffxDestroyContext / ffxConfigure /
// ffxQuery / ffxDispatch from amd_fidelityfx_loader_xbox.dll. The fork
// (VIctory-NVIDIA, crates/victory-hle/src/modules/fidelityfx.rs:151-200)
// binds those imports to its own functions, calls the title's own DLL for
// everything, and takes only an upscale ffxDispatch (type 0x10001). Pink
// already has the caller-IAT hook for the same import
// (runtime/src/ffx_frame_capture.h, ffx_dispatch_wrapper) — the dispatch
// half of the takeover. This header is the layout half: the FFX offsets,
// the create flags, and the shipping-FSR4 context clamp, so the follow-up
// wiring can read the descriptors Pink's hook already captures.
//
// Offsets — verified TWO ways, not trusted from one source:
//  * dispatch offsets: static_asserted below against Pink's own
//    leonida::ffx::DispatchDescUpscale (runtime/src/ffx_api.h), which was
//    itself checked against the FidelityFX SDK 2.4.0 headers
//    (ffx_api.h / ffx_api_types.h / ffx_upscale.h, commit 7539ae8);
//    they agree with the fork's unit tests
//    (fidelityfx.rs:505-517) field for field.
//  * create offsets: the fork's unit tests (flags 0x10, max_output 0x1c)
//    agree with AMD's own FSR 3.1 integration overview, which prints the
//    struct in order: header, flags, maxRenderSize, maxUpscaleSize,
//    fpMessage (GPUOpen, "FIDELITYFX API INTEGRATION OVERVIEW VERSION
//    3.1.0"). The DlssFfxCreateUpscale struct below is laid out in that
//    order and static_asserted; it is NOT re-derived from a fetched FFX
//    header (the raw fetch 404'd on every tried path), so the create half
//    is fork+AMD-doc verified, the dispatch half SDK-verified.
//
// SPDX-License-Identifier: MIT

#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>

#include "ffx_api.h"

namespace leonida {

// --- Dispatch descriptor offsets (ffxDispatchDescUpscale) -----------------
// All static_asserted against leonida::ffx::DispatchDescUpscale below.
inline constexpr std::size_t kFfxDispatchListOffset = 0x10;
inline constexpr std::size_t kFfxDispatchResourcesOffset = 0x18;
inline constexpr std::size_t kFfxDispatchJitterOffset = 0x168;
inline constexpr std::size_t kFfxDispatchRenderSizeOffset = 0x178;
inline constexpr std::size_t kFfxDispatchUpscaleSizeOffset = 0x180;
inline constexpr std::size_t kFfxDispatchFrameTimeDeltaOffset = 0x190;
inline constexpr std::size_t kFfxDispatchResetOffset = 0x198;
inline constexpr std::size_t kFfxDispatchCameraNearOffset = 0x19c;
inline constexpr std::size_t kFfxDispatchCameraFarOffset = 0x1a0;
inline constexpr std::size_t kFfxDispatchCameraFovOffset = 0x1a4;
inline constexpr std::size_t kFfxDispatchFlagsOffset = 0x1ac;

// The upscale dispatch type: EFFECT_ID_UPSCALE | 0x01.
inline constexpr ffx::StructType kFfxDispatchUpscaleType = 0x10001;

static_assert(ffx::DISPATCH_DESC_TYPE_UPSCALE == kFfxDispatchUpscaleType,
              "upscale dispatch type must be 0x10001");
static_assert(offsetof(ffx::DispatchDescUpscale, commandList) == kFfxDispatchListOffset,
              "dispatch list offset");
static_assert(offsetof(ffx::DispatchDescUpscale, color) == kFfxDispatchResourcesOffset,
              "dispatch resources offset");
static_assert(offsetof(ffx::DispatchDescUpscale, jitterOffset) == kFfxDispatchJitterOffset,
              "dispatch jitter offset");
static_assert(offsetof(ffx::DispatchDescUpscale, renderSize) == kFfxDispatchRenderSizeOffset,
              "dispatch renderSize offset");
static_assert(offsetof(ffx::DispatchDescUpscale, upscaleSize) == kFfxDispatchUpscaleSizeOffset,
              "dispatch upscaleSize offset");
static_assert(offsetof(ffx::DispatchDescUpscale, frameTimeDelta) ==
                  kFfxDispatchFrameTimeDeltaOffset,
              "dispatch frameTimeDelta offset");
static_assert(offsetof(ffx::DispatchDescUpscale, reset) == kFfxDispatchResetOffset,
              "dispatch reset offset");
static_assert(offsetof(ffx::DispatchDescUpscale, cameraNear) == kFfxDispatchCameraNearOffset,
              "dispatch cameraNear offset");
static_assert(offsetof(ffx::DispatchDescUpscale, cameraFar) == kFfxDispatchCameraFarOffset,
              "dispatch cameraFar offset");
static_assert(offsetof(ffx::DispatchDescUpscale, cameraFovAngleVertical) ==
                  kFfxDispatchCameraFovOffset,
              "dispatch cameraFov offset");
static_assert(offsetof(ffx::DispatchDescUpscale, flags) == kFfxDispatchFlagsOffset,
              "dispatch flags offset");

// --- Create-context descriptor (ffxCreateContextDescUpscale) -------------
// Layout per AMD's integration overview: header, flags, maxRenderSize,
// maxUpscaleSize, fpMessage. The header is type (u64) + pNext (pointer).
struct DlssFfxCreateUpscale {
    ffx::Header header;                          // 0x00
    std::uint32_t flags;                         // 0x10
    ffx::Dimensions2D max_render_size;           // 0x14
    ffx::Dimensions2D max_upscale_size;          // 0x1c
    void* message_callback;                      // 0x24 (fpMessage)
};

static_assert(offsetof(DlssFfxCreateUpscale, flags) == 0x10, "create flags offset");
static_assert(offsetof(DlssFfxCreateUpscale, max_render_size) == 0x14,
              "create maxRenderSize offset");
static_assert(offsetof(DlssFfxCreateUpscale, max_upscale_size) == 0x1c,
              "create maxUpscaleSize offset");
static_assert(sizeof(DlssFfxCreateUpscale) == 0x30, "create desc size");

// --- Upscale create flags (FFX_UPSCALE_ENABLE_*, fork plan.rs:219-224) ---
inline constexpr std::uint32_t kFfxUpscaleHighDynamicRange = 1u << 0;
inline constexpr std::uint32_t kFfxUpscaleDisplayResolutionMotionVectors = 1u << 1;
inline constexpr std::uint32_t kFfxUpscaleMotionVectorsJitterCancellation = 1u << 2;
inline constexpr std::uint32_t kFfxUpscaleDepthInverted = 1u << 3;
inline constexpr std::uint32_t kFfxUpscaleDepthInfinite = 1u << 4;
inline constexpr std::uint32_t kFfxUpscaleAutoExposure = 1u << 5;

// --- Shipping-FSR4 context clamp (fork fidelityfx.rs:220-320) -------------
// The title's shipping FSR4 carries only the fixed-resolution quality
// shader tables of the Series S: 1280x720 in, 1920x1080 out. Any other
// sizes fail context creation ("Shipping FSR4 configuration mismatch:
// maxUpscaleSize must be 1920x1080", "maxRenderSize must be 1280x720 for
// a tight fixed-resolution allocation or 1920x1080 for the legacy
// allocation"), and the title, which does not look at the result, divides
// by zero at its first upscale. With DLSS taking the upscales, the
// title's own context only has to EXIST (for its queries and the
// bookkeeping): create it at the clamped sizes and give DLSS the sizes
// the title actually asked for.
inline constexpr std::uint32_t kFfxShippingMaxRenderWidth = 1280;
inline constexpr std::uint32_t kFfxShippingMaxRenderHeight = 720;
inline constexpr std::uint32_t kFfxShippingMaxOutputWidth = 1920;
inline constexpr std::uint32_t kFfxShippingMaxOutputHeight = 1080;

using DlssFfxSizes = std::pair<ffx::Dimensions2D, ffx::Dimensions2D>;  // (render, output)

// The clamped (render, output) pair for the title's own context, when the
// asked sizes are not already the shipping sizes. nullopt when no clamp
// is needed (asked == shipping).
inline std::optional<DlssFfxSizes> dlss_ffx_shipping_sizes(ffx::Dimensions2D render,
                                                            ffx::Dimensions2D output) {
    if (render.width == kFfxShippingMaxRenderWidth &&
        render.height == kFfxShippingMaxRenderHeight &&
        output.width == kFfxShippingMaxOutputWidth &&
        output.height == kFfxShippingMaxOutputHeight) {
        return std::nullopt;
    }
    return DlssFfxSizes{{kFfxShippingMaxRenderWidth, kFfxShippingMaxRenderHeight},
                        {kFfxShippingMaxOutputWidth, kFfxShippingMaxOutputHeight}};
}

// Rewrite a create descriptor to the shipping sizes in place; returns the
// asked sizes so the caller can restore them after the real
// ffxCreateContext call (the chain is passed as the title gave it — the
// fork rewrites, calls, restores). Null-safe: a null desc is a no-op
// returning (0,0)/(0,0).
inline DlssFfxSizes dlss_ffx_clamp_create_upscale(DlssFfxCreateUpscale* desc) {
    if (!desc) return DlssFfxSizes{{0, 0}, {0, 0}};
    const DlssFfxSizes asked{desc->max_render_size, desc->max_upscale_size};
    if (const auto clamped = dlss_ffx_shipping_sizes(asked.first, asked.second)) {
        desc->max_render_size = clamped->first;
        desc->max_upscale_size = clamped->second;
    }
    return asked;
}

// Restore a descriptor rewritten by dlss_ffx_clamp_create_upscale.
inline void dlss_ffx_restore_create_upscale(DlssFfxCreateUpscale* desc, DlssFfxSizes asked) {
    if (!desc) return;
    desc->max_render_size = asked.first;
    desc->max_upscale_size = asked.second;
}

// True when a dispatch header names an upscale dispatch (the only kind
// DLSS takes). Null-safe. The fork walks a descriptor CHAIN (up to 16
// deep) because the API lets the upscale desc sit anywhere in it; Pink's
// capture (ffx_frame_capture.h) only sees the head, so this checks the
// head — chain-walking belongs to the follow-up wiring, which sees the
// same chain the title passes.
inline bool dlss_ffx_is_upscale_dispatch(const ffx::Header* desc) {
    return desc != nullptr && desc->type == kFfxDispatchUpscaleType;
}

}  // namespace leonida
