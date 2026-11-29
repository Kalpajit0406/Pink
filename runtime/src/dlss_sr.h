#pragma once
// The DLSS SR evaluate path: decision, failure latch, and the wiring
// points (round 3, cluster A).
//
// DESIGN: FINAL. The forwarded Streamline/NGX deep research lifted the
// design hold; the per-frame flow below is the documented one
// (ProgrammingGuideDLSS.md §3.0–§6.0, verified against the fetched
// Streamline 2.14.16 headers):
//   slDLSSGetOptimalSettings -> slDLSSSetOptions -> tag resources
//   (slSetTagForFrame) -> slSetConstants -> slEvaluateFeature(kFeatureDLSS,
//   frameToken, inputs, count, cmdList)
// with the frame token and viewport matching across every call, and the
// host restoring command-list state afterwards.
//
// What is NOT built here: the typed call layer. No SDK header is vendored
// in this tree (house rule), so the Streamline function pointers stay
// opaque void* exactly as DlssLoader holds them (dlss_route.h precedent)
// and the D3D12-resource -> sl::Resource tagging (which needs the
// runtime's VkImage / VkImageView / VkDeviceMemory / VkImageLayout for
// each title resource) is a follow-up .cpp, not a guess in this header.
// The DlssSrBackend struct below is the seam that follow-up fills: every
// pointer it needs, nothing it does not, with the exact signatures
// quoted from the verified headers in the comments. Until it is filled,
// dlss_sr_decide() answers ForwardToFsr4 with reason BackendNotWired —
// never a half-wired evaluate.
//
// The one decision this header DOES make, and the follow-up must keep:
// a refused dispatch falls back to the title's own upscaling (the real
// ffxDispatch), never to a black frame. On a context created at the
// shipping clamp, the title's own upscale at the asked output size would
// read past its tables — there the fallback is the plain bilinear
// upscale the fork uses (victory_gpu::upscale_fallback), and only when
// even that cannot run does the output keep the last frame.
//
// SPDX-License-Identifier: MIT

#include <cstdint>

#include "dlss_constants.h"
#include "dlss_env.h"
#include "dlss_ffx.h"
#include "dlss_identity.h"
#include "dlss_modes.h"

namespace leonida {

// --- Frame-generation VRAM funding (for Cluster B's room reservation) ----
// DLSS-G memory footprint, NVIDIA's own table (ProgrammingGuideDLSS_G.md,
// v2.14.16, "Memory Cost": 1080p 272 MB, 1440p 489 MB, 4K 725 MB — the
// footprint "does not change significantly between single-frame
// generation and multi-frame generation modes"). The fork measured the
// same 489 MB at 1440p (docs/dlss.md) and derives ~200-250 MB at 720p.
// The 720p row is an ESTIMATE scaled from the guide's 1080p/1440p rows,
// not a guide-stated or measured number — Cluster B reserves against the
// FSR3 FG figure (~100-150 MB at 720p; 150 MiB on, 75 MiB ready-but-off),
// NOT this 200-250 MB DLSS-FG estimate. The Dell run measures the real
// DLSS-FG number from slDLSSGetState().estimatedVRAMUsageInBytes.
inline constexpr std::uint32_t kDlssFgVramMb1080p = 272;
inline constexpr std::uint32_t kDlssFgVramMb1440p = 489;
inline constexpr std::uint32_t kDlssFgVramMb4k = 725;
inline constexpr std::uint32_t kDlssFgVramMb720pEstimateMin = 200;
inline constexpr std::uint32_t kDlssFgVramMb720pEstimateMax = 250;

// --- The failure latch (fork streamline.rs:346-368) -----------------------
// NGX evaluate failures counted; DLSS given up for the run after 90
// failures at a >=90% failure rate. A refused evaluation leaves the
// output as it was, so without the latch the screen stays black with
// the sound running (fork #449: 599 of ~600 evaluations failed with
// 0xbad00005 under an NVIDIA App DLSS override).
inline constexpr std::uint64_t kDlssNgxFailedEnough = 90;

class DlssSrFailureLatch {
public:
    void record_evaluation(bool ok) {
        ++evaluated_;
        if (!ok) ++failed_;
        if (!given_up_ && failed_ >= kDlssNgxFailedEnough &&
            failed_ * 10 >= evaluated_ * 9) {
            given_up_ = true;
        }
    }
    bool given_up() const { return given_up_; }
    std::uint64_t failed() const { return failed_; }
    std::uint64_t evaluated() const { return evaluated_; }
    void reset() {
        failed_ = 0;
        evaluated_ = 0;
        given_up_ = false;
    }

private:
    std::uint64_t failed_ = 0;
    std::uint64_t evaluated_ = 0;
    bool given_up_ = false;
};

// --- The routing decision for one upscale dispatch -----------------------
enum class DlssSrDecision { TakeDlss, ForwardToFsr4 };

enum class DlssSrDecisionReason {
    Ready,              // every gate passed; DLSS takes this upscale
    Disabled,           // LEONIDA_DLSS was never asked for
    StreamlineMissing,  // the Streamline DLLs are not loaded
    NoNgxIdentity,      // neither applicationId nor project UUID
    AdapterUnsupported, // slIsFeatureSupported said no for this adapter
    BackendNotWired,    // the typed call layer is not filled in yet
    NgxGivenUp,         // the failure latch tripped for this run
    NoModeForRenderSize,  // no DLSS mode takes this render size
};

inline const char* dlss_sr_decision_reason_text(DlssSrDecisionReason reason) {
    switch (reason) {
        case DlssSrDecisionReason::Ready: return "DLSS ready";
        case DlssSrDecisionReason::Disabled: return "DLSS not requested (LEONIDA_DLSS unset or 0)";
        case DlssSrDecisionReason::StreamlineMissing: return "Streamline DLLs not loaded";
        case DlssSrDecisionReason::NoNgxIdentity: return "no NGX identity (no applicationId/projectId)";
        case DlssSrDecisionReason::AdapterUnsupported: return "adapter does not support DLSS";
        case DlssSrDecisionReason::BackendNotWired: return "DLSS backend not wired (typed call layer pending)";
        case DlssSrDecisionReason::NgxGivenUp: return "NGX evaluations failing: DLSS given up for this run";
        case DlssSrDecisionReason::NoModeForRenderSize: return "no DLSS mode takes this render size";
    }
    return "unknown";
}

// One upscale dispatch, as the DLSS path needs it: the capture's frame
// (ffx_frame_capture.h) reduced to plain values, so this decision needs
// no FFX types and no SDK types. `mode_available` is the result of
// dlss_pick_mode() against the cached slDLSSGetOptimalSettings answers;
// `backend_wired` is dlss_sr_backend_ready() below.
inline DlssSrDecision dlss_sr_decide(bool dlss_requested, bool loader_live,
                                     bool identity_present, bool adapter_supports_dlss,
                                     bool backend_wired, const DlssSrFailureLatch& latch,
                                     bool mode_available, DlssSrDecisionReason& reason) {
    if (!dlss_requested) {
        reason = DlssSrDecisionReason::Disabled;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (!loader_live) {
        reason = DlssSrDecisionReason::StreamlineMissing;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (!identity_present) {
        reason = DlssSrDecisionReason::NoNgxIdentity;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (!adapter_supports_dlss) {
        reason = DlssSrDecisionReason::AdapterUnsupported;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (!backend_wired) {
        reason = DlssSrDecisionReason::BackendNotWired;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (latch.given_up()) {
        reason = DlssSrDecisionReason::NgxGivenUp;
        return DlssSrDecision::ForwardToFsr4;
    }
    if (!mode_available) {
        reason = DlssSrDecisionReason::NoModeForRenderSize;
        return DlssSrDecision::ForwardToFsr4;
    }
    reason = DlssSrDecisionReason::Ready;
    return DlssSrDecision::TakeDlss;
}

// --- The typed-call seam (DRAFT implementation, FINAL interface) ---------
// Opaque entry points, exactly as DlssLoader holds them. The signatures
// (verified against include/sl_core_api.h and include/sl_dlss.h,
// Streamline 2.14.16) the follow-up fills them with:
//   slInit:                 Result(const Preferences&, uint64_t sdkVersion)
//   slShutdown:             Result()
//   slIsFeatureSupported:   Result(Feature, const AdapterInfo&)
//   slSetVulkanInfo:        Result(const VulkanInfo&)
//                             — VulkanInfo{ VkDevice device; VkInstance
//                               instance; VkPhysicalDevice physicalDevice;
//                               compute/graphics/opticalFlow queue family
//                               + index; ... } (sl_helpers_vk.h)
//   slGetFeatureFunction:   Result(Feature, const char* name, void*& fn)
//   slSetTagForFrame:       Result(const FrameToken&, const ViewportHandle&,
//                                  const ResourceTag*, uint32_t, CommandBuffer*)
//   slSetConstants:         Result(const Constants&, const FrameToken&,
//                                  const ViewportHandle&)
//   slDLSSGetOptimalSettings: Result(const DLSSOptions&, DLSSOptimalSettings&)
//   slDLSSSetOptions:       Result(const ViewportHandle&, const DLSSOptions&)
//   slDLSSGetState:         Result(const ViewportHandle&, DLSSState&)
//   slEvaluateFeature:      Result(Feature, const FrameToken&,
//                                  const BaseStructure**, uint32_t, CommandBuffer*)
//   slGetNewFrameToken:     Result(FrameToken*&, const uint32_t* frameIndex)
struct DlssSrBackend {
    void* sl_init = nullptr;
    void* sl_shutdown = nullptr;
    void* sl_is_feature_supported = nullptr;
    void* sl_set_vulkan_info = nullptr;
    void* sl_get_feature_function = nullptr;
    void* sl_set_tag_for_frame = nullptr;
    void* sl_set_constants = nullptr;
    void* sl_dlss_get_optimal_settings = nullptr;
    void* sl_dlss_set_options = nullptr;
    void* sl_dlss_get_state = nullptr;
    void* sl_evaluate_feature = nullptr;
    void* sl_get_new_frame_token = nullptr;
};

// Every pointer the evaluate path needs. False until the follow-up fills
// the backend from the SDK headers — the decision then stays FSR4 by
// construction (reason BackendNotWired), never a half-wired evaluate.
inline bool dlss_sr_backend_ready(const DlssSrBackend& backend) {
    return backend.sl_init && backend.sl_shutdown && backend.sl_is_feature_supported &&
           backend.sl_set_vulkan_info && backend.sl_get_feature_function &&
           backend.sl_set_tag_for_frame && backend.sl_set_constants &&
           backend.sl_dlss_get_optimal_settings && backend.sl_dlss_set_options &&
           backend.sl_dlss_get_state && backend.sl_evaluate_feature &&
           backend.sl_get_new_frame_token;
}

// --- Operational details (#36) -------------------------------------------
// Reflex: slReflexSleep is NOT called. The fork measured it putting the
// submitting thread to sleep in the present with the card idle behind it
// (RTX 4080, 4K, DLSS Performance, FG ready-but-off: 25.0 fps with
// Reflex on vs 26.8 off, three runs each — ~7%). Pink's SR-only
// configuration does not load kFeatureReflex at all (featuresToLoad is
// { kFeatureDLSS }), so there is no Reflex plugin to sleep on. This
// disagrees with the Reflex guide's "slReflexSleep must always be called
// even when Reflex Low Latency mode is Off" — that instruction applies
// when kFeatureReflex IS loaded. If DLSS-G ever lands here (it cannot on
// this RTX 3050: no optical-flow accelerator), Reflex loads with it and
// this decision is revisited with a fresh measurement.
inline bool dlss_sr_reflex_sleep_called() { return false; }

// Presents: Streamline MUST see every present or its common plugin never
// runs presentCommon() and retired DLSS memory is never freed (fork
// docs/dlss.md; ProgrammingGuideManualHooking.md: "you must ensure the
// common plugin's presentCommon() function is called every frame.
// Failing to invoke presentCommon() will lead to incorrect behavior and
// memory growth (especially across swapchain resizes)"). The recommended
// mechanism is slUpgradeInterface on the presentation interface right
// after it is created, so Streamline integrates with the present path.
// Pink's presenter (runtime/src/vulkan_present.h) creates its own
// VkSwapchainKHR — the exact upgrade point (which Vulkan hook ID, and
// whether the proxy swapchain or the upgrade-interface path) is the one
// DRAFT item left in this design, to be settled by the follow-up against
// the manual-hooking guide's Vulkan hook list. Until it is wired, the
// route stays FSR4 (BackendNotWired), so an unwired present path can
// never leak DLSS memory.
enum class DlssPresentWiring {
    NotWired,         // no present path reaches Streamline yet
    ProxySwapchain,   // presents go through Streamline's proxy swapchain
    UpgradeInterface, // slUpgradeInterface on the presentation interface
};

inline const char* dlss_present_wiring_name(DlssPresentWiring wiring) {
    switch (wiring) {
        case DlssPresentWiring::NotWired: return "not wired";
        case DlssPresentWiring::ProxySwapchain: return "proxy swapchain";
        case DlssPresentWiring::UpgradeInterface: return "upgrade interface";
    }
    return "unknown";
}

// The resource-tagging contract for the follow-up (DLSS guide §4.0,
// verified against sl_core_types.h — the buffer-type VALUES, not the
// guide's names; see the note below):
//   colour in  kBufferTypeScalingInputColor  = 3, eOnlyValidNow
//   colour out kBufferTypeScalingOutputColor = 4, eOnlyValidNow
//   depth      kBufferTypeDepth              = 0, eValidUntilPresent
//   motion vec kBufferTypeMotionVectors      = 1, eOnlyValidNow
//   exposure   kBufferTypeExposure           = 13 (optional, 1x1);
//              untagged, or useAutoExposure, means auto-exposure.
// Lifecycles: eOnlyValidNow=0, eValidUntilPresent=1, eValidUntilEvaluate=2.
// NAME CORRECTION: the DLSS guide's §4.0 sample writes
// `sl::kBufferTypeMvec` for the motion vectors. That name DOES NOT
// EXIST in the 2.14.16 headers — grep over the fetched include/ finds
// only kBufferTypeMotionVectors (= 1, sl_core_types.h:68), which is also
// what the fork uses (abi.rs BUFFER_MOTION_VECTORS = 1). The guide
// text is stale relative to its own headers; use kBufferTypeMotionVectors.
// FORMATS UNVERIFIED: no DLSS Vulkan resource format requirement exists
// in the primary sources (ProgrammingGuideDLSS.md, sl_dlss.h). The
// secondary claim (colour R16G16B16A16_SFLOAT, MVs R16G16/R32G32_SFLOAT,
// depth D24/D32) is NOT asserted here — the follow-up confirms the
// formats from the title's own images and the NGX log on the Dell run.
inline constexpr std::uint32_t kSlBufferDepth = 0;
inline constexpr std::uint32_t kSlBufferMotionVectors = 1;
inline constexpr std::uint32_t kSlBufferScalingInputColor = 3;
inline constexpr std::uint32_t kSlBufferScalingOutputColor = 4;
inline constexpr std::uint32_t kSlBufferExposure = 13;
inline constexpr std::uint32_t kSlLifecycleOnlyValidNow = 0;
inline constexpr std::uint32_t kSlLifecycleValidUntilPresent = 1;
inline constexpr std::uint32_t kSlLifecycleValidUntilEvaluate = 2;

// The VulkanInfo handover Pink must hand to slSetVulkanInfo (manual
// hooking): its OWN native VkDevice / VkInstance / VkPhysicalDevice plus
// the graphics and compute queue families and indices it created them
// with (sl_helpers_vk.h). Handles are opaque here (no Vulkan types in
// this header); the follow-up fills them from the runtime's device.
// slSetVulkanInfo is MANDATORY for Pink: Pink creates its own instance
// and device (vkCreateInstance/vkCreateDevice are NOT handled by SL).
// Init order (guide §2.0, non-negotiable): slInit FIRST, before any
// Vulkan API call — which means the DLSS init must be hoisted to
// process start, ahead of the runtime's Vulkan init, not called lazily
// from the first upscale. That hoisting is follow-up work; until it
// lands the route stays FSR4.
struct DlssSrVulkanHandover {
    void* device = nullptr;           // VkDevice (native, Pink's own)
    void* instance = nullptr;         // VkInstance (native)
    void* physical_device = nullptr;  // VkPhysicalDevice (native)
    std::uint32_t graphics_queue_family = 0;
    std::uint32_t graphics_queue_index = 0;
    std::uint32_t compute_queue_family = 0;
    std::uint32_t compute_queue_index = 0;
};

inline bool dlss_sr_handover_complete(const DlssSrVulkanHandover& handover) {
    return handover.device != nullptr && handover.instance != nullptr &&
           handover.physical_device != nullptr;
}

}  // namespace leonida
