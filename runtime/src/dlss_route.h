#pragma once
// DLSS super-resolution: the routing scaffolding.
//
// The interception already exists: the ffxDispatch hook in pe_loader.cpp captures every
// upscale dispatch descriptor (runtime/src/ffx_frame_capture.h) before forwarding it to the
// title's FSR4. This file is the other half — the decision of whether an upscale dispatch
// should go to DLSS instead of FSR4, and the machinery to load Streamline without linking it.
//
// SCAFFOLDING, not a working DLSS path. What is real here: the routing decision (tested),
// the dynamic loader (tested for the failure path), the NGX-identity handling, and the
// fail-safe fallback (anything that cannot run DLSS routes to FSR4, never to a broken frame).
// What is NOT here: the actual slEvaluateFeature call. The Streamline function pointers are
// deliberately OPAQUE (void*) — the exact signatures must be filled from the SDK headers when
// they are obtained (see "Remaining work" below). Writing FFI signatures from memory would
// compile cleanly (a cast hides the mismatch) and crash at runtime; an opaque pointer cannot
// be called by accident.
//
// Why no SDK files are in this tree: the Streamline framework is MIT (license.txt, NVIDIA
// 2023) but the DLSS feature DLLs and the Streamline DLLs are NOT in the GitHub repository
// (since SL 2.7.32 they come only from the release zip — Streamline 2.14.16, the version this
// scaffolding targets). No SDK header or DLL is vendored here, and no release zip was
// downloaded in this environment. The loader below needs sl.interposer.dll (plus sl.common.dll
// and sl.dlss.dll, plus the NGX runtime DLLs) next to the executable at runtime; without them
// the route is FSR4 and the log says so.
//
// The NGX identity blocker (verified against the Streamline Programming Guide and the NVIDIA
// developer forums, not assumed): slInit takes an applicationId (a uint32 issued by NVIDIA)
// or, alternatively, a projectId GUID plus engine type and version. With no valid identity,
// NGX logs "Please provide correct application id when calling slInit - NGX based features
// will be disabled" and DLSS does not run ("Missing NGX context - DLSSContext cannot run").
// No NVIDIA-issued applicationId exists for this project, and the projectId + custom-engine
// route is unproven for a custom engine (the forums show independent custom-engine developers
// hitting the same wall). Using another application's ID would be misuse. The identity is
// therefore read from the environment (LEONIDA_DLSS_APPLICATION_ID / LEONIDA_DLSS_PROJECT_ID)
// and an identity of 0 / empty means "no identity": the route stays FSR4. The user obtains
// the ID from NVIDIA; this code never invents one.
//
// Manual hooking: the runtime already proxies D3D12/Vulkan itself, so Streamline must run in
// manual-hooking mode (Preferences flag eUseManualHooking) rather than letting sl.interposer.dll
// proxy the graphics API a second time. The device is handed to Streamline with slSetVulkanInfo
// (the Vulkan backend is the load-bearing one here) and the resources are tagged with
// slSetTag / slSetTagForFrame before slEvaluateFeature(kFeatureDLSS, ...) runs the upscale.
// The FSR capture already holds the named inputs (color, depth, motion vectors, output, jitter,
// render/upscale sizes); the remaining mapping work is D3D12-resource -> sl::Resource tagging,
// which needs the exact sl.h declarations (see below).

#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#include <windows.h>
#else
// The loader is Windows-only (LoadLibrary/GetProcAddress); on Linux it always reports
// "not loaded" and the route is FSR4. The host test runs on this contract.
#endif

namespace leonida {

// Where an upscale dispatch goes. Fsr4 is the only route that runs today.
enum class DlssRoute { Fsr4, Dlss };

// Why the route is what it is — the Dell log line and the HUD carry this, not just the enum.
enum class DlssRouteReason {
    Disabled,        // LEONIDA_DLSS is unset or 0: DLSS was never asked for.
    StreamlineMissing,  // sl.interposer.dll (or one of its entry points) could not be loaded.
    NoNgxIdentity,   // No applicationId and no projectId: NGX would disable DLSS.
    AdapterUnsupported,  // slIsFeatureSupported says this adapter cannot run DLSS.
    Ready,           // The loader is live, the identity is present, the adapter supports DLSS.
};

inline const char* dlss_route_reason_text(DlssRouteReason reason) {
    switch (reason) {
        case DlssRouteReason::Disabled: return "DLSS not requested (LEONIDA_DLSS unset or 0)";
        case DlssRouteReason::StreamlineMissing: return "Streamline DLLs not loaded";
        case DlssRouteReason::NoNgxIdentity: return "no NGX identity (no applicationId/projectId)";
        case DlssRouteReason::AdapterUnsupported: return "adapter does not support DLSS";
        case DlssRouteReason::Ready: return "DLSS ready";
    }
    return "unknown";
}

// The NGX identity, read fresh from the environment on every call (no cached static: the
// route is decided at most once per frame, and a test must be able to change the variables).
// applicationId 0 means "none" — a zero is what the NGX docs suggest until NVIDIA assigns an
// ID, and SL 2.x disables NGX features for it, so it must never be treated as an identity.
struct DlssIdentity {
    std::uint32_t application_id = 0;
    std::string project_id;  // GUID string, e.g. 'a0f57b54-1daf-4934-90ae-c4035c19df04'
};

inline DlssIdentity dlss_identity_from_env() {
    DlssIdentity out;
    const char* app = std::getenv("LEONIDA_DLSS_APPLICATION_ID");
    if (app && *app) out.application_id = static_cast<std::uint32_t>(std::strtoul(app, nullptr, 0));
    const char* proj = std::getenv("LEONIDA_DLSS_PROJECT_ID");
    if (proj && *proj) out.project_id = proj;
    return out;
}

inline bool dlss_identity_present(const DlssIdentity& id) {
    return id.application_id != 0 || !id.project_id.empty();
}

// Whether DLSS was asked for at all. Default off: without an identity and the DLLs, asking
// for DLSS would only add a loud log line to every boot.
inline bool dlss_requested() {
    const char* v = std::getenv("LEONIDA_DLSS");
    if (!v || !*v) return false;
    return !(v[0] == '0' && v[1] == '\0') && std::strcmp(v, "false") != 0 &&
           std::strcmp(v, "off") != 0;
}

// The dynamic loader. Loads sl.interposer.dll (the documented entry point: slInit loads it
// and establishes the proxy chain) and resolves the entry points the route needs. Every
// resolved pointer is stored opaque (void*) — see the header comment. A loader that fails
// any step reports StreamlineMissing and the route is FSR4; nothing throws.
class DlssLoader {
public:
    DlssLoader() = default;
    DlssLoader(const DlssLoader&) = delete;
    DlssLoader& operator=(const DlssLoader&) = delete;
    ~DlssLoader() { unload(); }

    // Attempt the load. Safe to call repeatedly: a loaded loader stays loaded, a failed one
    // retries (the DLLs may appear later — e.g. the user drops the release zip next to the
    // executable and the next boot picks them up).
    bool load() {
        if (loaded_.load(std::memory_order_relaxed)) return true;
#ifdef _WIN32
        if (!module_) module_ = LoadLibraryA("sl.interposer.dll");
        if (!module_) return false;
        // The entry points the route needs. Each is resolved by name; a missing export fails
        // the load rather than leaving a null pointer to be called later.
        sl_init_ = GetProcAddress(module_, "slInit");
        sl_shutdown_ = GetProcAddress(module_, "slShutdown");
        sl_is_feature_supported_ = GetProcAddress(module_, "slIsFeatureSupported");
        sl_set_vulkan_info_ = GetProcAddress(module_, "slSetVulkanInfo");
        sl_set_tag_ = GetProcAddress(module_, "slSetTag");
        sl_evaluate_feature_ = GetProcAddress(module_, "slEvaluateFeature");
        sl_dlss_set_options_ = GetProcAddress(module_, "slDLSSSetOptions");
        sl_dlss_get_optimal_settings_ = GetProcAddress(module_, "slDLSSGetOptimalSettings");
        if (!sl_init_ || !sl_shutdown_ || !sl_is_feature_supported_ || !sl_set_vulkan_info_ ||
            !sl_set_tag_ || !sl_evaluate_feature_ || !sl_dlss_set_options_ ||
            !sl_dlss_get_optimal_settings_) {
            unload();
            return false;
        }
        loaded_.store(true, std::memory_order_relaxed);
        return true;
#else
        (void)0;  // No DLLs on Linux: the loader never succeeds here.
        return false;
#endif
    }

    void unload() {
#ifdef _WIN32
        if (module_) FreeLibrary(module_);
        module_ = nullptr;
#endif
        sl_init_ = sl_shutdown_ = sl_is_feature_supported_ = sl_set_vulkan_info_ = sl_set_tag_ =
            sl_evaluate_feature_ = sl_dlss_set_options_ = sl_dlss_get_optimal_settings_ = nullptr;
        loaded_.store(false, std::memory_order_relaxed);
    }

    bool loaded() const { return loaded_.load(std::memory_order_relaxed); }

    // Opaque entry points (see the header comment — do not call these until the signatures
    // are filled from include/sl.h and include/sl_dlss.h).
    void* sl_init() const { return sl_init_; }
    void* sl_shutdown() const { return sl_shutdown_; }
    void* sl_is_feature_supported() const { return sl_is_feature_supported_; }
    void* sl_set_vulkan_info() const { return sl_set_vulkan_info_; }
    void* sl_set_tag() const { return sl_set_tag_; }
    void* sl_evaluate_feature() const { return sl_evaluate_feature_; }
    void* sl_dlss_set_options() const { return sl_dlss_set_options_; }
    void* sl_dlss_get_optimal_settings() const { return sl_dlss_get_optimal_settings_; }

private:
#ifdef _WIN32
    HMODULE module_ = nullptr;
#endif
    std::atomic<bool> loaded_{false};
    void* sl_init_ = nullptr;
    void* sl_shutdown_ = nullptr;
    void* sl_is_feature_supported_ = nullptr;
    void* sl_set_vulkan_info_ = nullptr;
    void* sl_set_tag_ = nullptr;
    void* sl_evaluate_feature_ = nullptr;
    void* sl_dlss_set_options_ = nullptr;
    void* sl_dlss_get_optimal_settings_ = nullptr;
};

// The production loader, one per process even across TUs.
inline DlssLoader& dlss_loader() {
    static DlssLoader instance;
    return instance;
}

// The routing decision. The adapter check is a parameter because the loader cannot know the
// adapter until slIsFeatureSupported is callable (its signature is part of the remaining
// work): the caller passes the result of that check once the call exists, and passes false
// until then — which keeps the route on FSR4, the safe side.
inline DlssRoute route_upscale_to_dlss_or_fsr4(const DlssIdentity& identity, bool loader_live,
                                               bool adapter_supports_dlss,
                                               DlssRouteReason& reason) {
    if (!dlss_requested()) {
        reason = DlssRouteReason::Disabled;
        return DlssRoute::Fsr4;
    }
    if (!loader_live) {
        reason = DlssRouteReason::StreamlineMissing;
        return DlssRoute::Fsr4;
    }
    if (!dlss_identity_present(identity)) {
        reason = DlssRouteReason::NoNgxIdentity;
        return DlssRoute::Fsr4;
    }
    if (!adapter_supports_dlss) {
        reason = DlssRouteReason::AdapterUnsupported;
        return DlssRoute::Fsr4;
    }
    reason = DlssRouteReason::Ready;
    return DlssRoute::Dlss;
}

// DLSS frame generation (scaffold only — no code path, by design). Blocked on three separate
// facts, any one of which is enough: (1) hardware — DLSS-G needs an RTX 40/50-series GPU (the
// optical-flow accelerator); this machine has an RTX 3050 (Ampere), so it cannot run here;
// (2) Reflex — DLSS-G requires sl.reflex and the low-latency path (VK_NV_low_latency2), which
// the runtime does not wire up; (3) inputs — DLSS-G needs optical-flow vectors and motion
// vectors from NGX plus the camera matrices, and the ffxDispatch hook does not provide
// view/projection matrices. Do not present DLSS-G as a next step for this machine: it is a
// different GPU's feature.
inline const char* dlss_fg_blocked_reason() {
    return "DLSS frame generation needs an RTX 40/50-series GPU (optical-flow accelerator), "
           "Reflex, and camera matrices the ffxDispatch hook does not provide; this machine "
           "has an RTX 3050";
}

}  // namespace leonida

// ---------------------------------------------------------------------------
// REMAINING WORK — turning the route into a DLSS upscale (not implemented)
// ---------------------------------------------------------------------------
// 1. Obtain the SDK headers (include/sl.h, include/sl_dlss.h, include/sl_hooks.h) and the
//    release-zip DLLs (sl.interposer.dll, sl.common.dll, sl.dlss.dll, plus the NGX runtime
//    DLLs) for Streamline 2.14.16, and place the DLLs next to the executable. No SDK file is
//    vendored in this tree (see the header comment for why). Fill the DlssLoader's opaque
//    pointers with the exact signatures from those headers — slInit (Preferences: featuresToLoad
//    = { kFeatureDLSS }, eUseManualHooking, applicationId/projectId/engine), slShutdown,
//    slIsFeatureSupported (by adapter LUID), slSetVulkanInfo (the Vulkan device/instance —
//    the runtime's own VkDevice, not a proxied one), slSetTag / slSetTagForFrame, slEvaluateFeature
//    (kFeatureDLSS), slDLSSSetOptions, slDLSSGetOptimalSettings. Verify each signature against
//    the header, never from memory.
// 2. Obtain the NGX identity from NVIDIA (an applicationId, or a projectId GUID + engine type
//    and version). Until then the route is FSR4 by construction.
// 3. Wire the route into FfxFrameCapture::dispatch (runtime/src/ffx_frame_capture.h): when the
//    route is Dlss, tag the captured resources (color, depth, motion vectors, output — the
//    D3D12-resource -> sl::Resource mapping, using the runtime's resource_id()/resolve()) and
//    call slEvaluateFeature(kFeatureDLSS, ...) INSTEAD of the real ffxDispatch; when the route
//    is Fsr4, forward as today. A DLSS evaluation that fails must fall back to the real
//    ffxDispatch for that frame (never a broken frame) and count the fallback loudly.
// 4. VRAM: DLSS-SR's model + scratch come out of the existing budget (the same rule as FSR
//    frame generation). slDLSSGetState() reports DLSS VRAM usage — log it on the Dell run and
//    confirm the 5,233 MB effective budget still holds before calling the route ready.
