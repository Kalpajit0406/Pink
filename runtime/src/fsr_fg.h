// FSR 3 frame generation via the AMD FidelityFX SDK (round 3, cluster D;
// takeaway #8, CORRECTED by the 2026-11-29 deep research).
//
// Instead of hand-writing Pink's 18-pass interpolation backend from vendored
// HLSL (Phase 5, runtime/src/ffx_framegen.h "remaining work"), load AMD's
// FidelityFX SDK DLLs at runtime and use the SDK's frame interpolation +
// frame-interpolation swapchain: every present is told the depth and motion
// vectors of the last upscaling by the Prepare dispatch, NOT at present time.
//
// Fork evidence: trustno1-coder/VIctory-NVIDIA,
// crates/victory-gpu/src/streamline/fsr.rs (1,347 lines — the DX12 side of
// the same integration; Pink uses the Vulkan backend instead).
//
// SDK verified from AMD's GitHub at the pinned commit
// 7539ae8b6568ad29ed78a753404351daf3b5cca7 (tag v2.4.0, "Redstone"):
//   - research/fidelityfx-sdk/headers/ffx_framegeneration.h (299 lines),
//     ffx_api.h, ffx_api_types.h, ffx_api_vk.h — read in full by this agent.
//   - GPUOpen frame-interpolation API manual,
//     https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-api/
//   - GPUOpen FSR Frame Generation page, https://gpuopen.com/amd-fsr-framegeneration/
//   - Release page, https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases
//
// THREE CORRECTIONS to the brief / takeaways file, applied everywhere here
// (the research wins where it conflicts):
//
//   1. The brief's and the takeaways file's claimed HUDLESS create flag DOES
//      NOT EXIST in SDK 2.4.0 (no hit in the full header, nor in the GPUOpen
//      3.1 docs). That name appears nowhere in this file. The real HUD-less
//      (a) `ffxConfigureDescFrameGeneration::HUDLessColor` per frame — "The
//          hudless back buffer image to use for UI extraction from backbuffer
//          resource. May be empty." (if `allowAsyncWorkloads` is true the app
//          must double-buffer it);
//      (b) the optional creation-time linked struct
//          `ffxCreateContextDescFrameGenerationHudless` (type
//          `FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS`, 0x09)
//          — only sets `hudlessBackBufferFormat`.
//      (The fork's `CREATE_FRAMEGENERATION_HUDLESS = 0x0002_0009` is that
//      struct's TYPE id, misnamed in the takeaways as a create flag.)
//   2. Wait-for-presents is NOT per-frame. It is
//      `ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK` — a dispatch
//      on the swapchain context used BEFORE recreating the swapchain context,
//      and on shutdown (disabling FG via `ffxConfigure` with
//      `frameGenerationEnabled = false` internally calls `waitForPresents()`,
//      flushing interpolation and UI composition GPU work, then
//      `ffxDestroyContext`). Its numeric struct-type id is NOT in any public
//      header fetched at tag v2.4.0 (the swapchain API types live in the
//      backend implementation); the constant below is DERIVED
//      (swapchain-VK effect 0x00040000 + the fork's DX12 sub-id 0x07) and is
//      marked UNVERIFIED — confirm it against the SDK's swapchain backend
//      header before wiring the shutdown path.
//   3. Exposure is NOT a FG Prepare input. `ffxDispatchDescFrameGenerationPrepareV2`
//      has no exposure field; exposure lives in the upscaler dispatch
//      (`ffxDispatchDescUpscale`, optional 1x1 `exposure`/`preExposure`).
//      There is no exposure field anywhere in this file.
//
// Per-frame flow (GPUOpen manual + header, verified):
//   two contexts — FG context + frame-interpolation swapchain context
//   (`ffxCreateContextDescFrameGenerationSwapChainVK`; replacement
//   `vkQueuePresentKHR` etc. via `ffxQueryDescSwapchainReplacementFunctionsVK`).
//   Each frame: `ffxConfigure` with `ffxConfigureDescFrameGeneration`
//   (frameID increments by exactly 1 each frame or FG logic resets) ->
//   `ffxDispatch` with `ffxDispatchDescFrameGenerationPrepareV2` (depth,
//   motion vectors, jitter, frameTimeDelta, camera pos/up/right/forward,
//   near/far/FOV) -> `ffxDispatch` with `ffxDispatchDescFrameGeneration`
//   (presentColor, outputs). Camera vectors are REQUIRED (GPUOpen: "Failing
//   to specify these fields or providing incorrect/low-precision values may
//   result in incorrect rendering"). Use PrepareV2 — the older Prepare /
//   PrepareCameraInfo are deprecated.
//
// FG context creation: `ffxCreateContext` with
// `ffxCreateContextDescFrameGeneration` + backend desc
// (`ffxCreateBackendVKDesc`: `VkDeviceContext { vkDevice; vkPhysicalDevice;
// vkDeviceProcAddr; }`); since SDK 2.1 also link
// `ffxCreateContextDescFrameGenerationVersion { version =
// FFX_FRAMEGENERATION_VERSION }` in `header.pNext`.
//
// Upscaler: FG runs independently of AMD FSR Upscaling since 3.1.0 and is
// "compatible with third-party upscalers, as long as render-resolution motion
// vectors and depth in supported formats are provided". DLSS Super Resolution
// CAN be the upscaler: the app supplies the Prepare inputs itself (DLSS does
// not hand them to FG); FG can also run with no upscaler at all.
//
// Cost (GPUOpen, NOT the brief's DLSS-FG estimate): FSR 3.1.4 manual
// (RX 7900 XTX, DX12, excl. swapchain): 1080p Quality upscaler 78.93 MB +
// FG 71.92 MB = 150.85 MB total. FG 4.0.2 at 1080p ~111 MB (RX 9070 XT).
// Fund ~100-150 MB at 720p. Version distinction: FG 3.1.6 (analytical, the
// "FSR 3" version) vs FG 4.0.2 (ML) are distinct versions in the same SDK
// 2.4.0 — their numbers are not interchangeable. Hardware: ML FG needs
// RX 9000+; analytical fallback needs SM 6.2+ (the RTX 3050 qualifies);
// Vulkan 1.2; best at >=60 fps pre-interpolation, sub-30 fps "should be
// absolutely avoided".
//
// Distribution: official distribution is GitHub
// `GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, tag `v2.4.0`; minimal package
// ~200 MiB with signed DLLs; MIT. NO AMD statement requires the end user to
// fetch the DLLs — shipping the pre-built, signed AMD DLLs is the documented
// path ("Use of pre-built, signed AMD FSR API DLLs is required"). Pink's rule
// STANDS anyway (never vendor DLLs/SDK binaries IN THE TREE; the user fetches
// via scripts/get-fidelityfx-sdk.ps1, SHA-256 + Authenticode checked, DLLs
// beside the exe at runtime, never committed). The distinction is recorded
// in docs/fsr_fg.md.
//
// Status: integration scaffolding + API-verified struct layouts + a
// game-free validation harness (fsr_fg_test). NOT a working FG path: no Dell
// run, no swapchain-context wiring (Pink's presenter owns the swapchain;
// replacing `vkQueuePresentKHR` via the SDK's replacement functions is the
// remaining integration), no camera-vector feed yet (see
// ffx_frame_capture.h — the vectors are recorded there once a feed exists).
// Flag OFF by default (`LEONIDA_FSR_FRAMEGEN`, asked-for "1").
//
// The struct layouts below are copied field-for-field from the verified
// 2.4.0 headers (ffx_api.h / ffx_api_types.h / ffx_framegeneration.h /
// ffx_api_vk.h). Resources, devices and command lists are void* so this
// header needs no Vulkan headers and no SDK headers — the loader resolves
// the five API functions from amd_fidelityfx_loader_vk.dll at runtime.
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "env_switch.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace leonida::fsr_fg {

// ---- SDK identity (verified from the 2.4.0 header at 7539ae8) -------------
inline constexpr const char* kSdkRepo = "GPUOpen-LibrariesAndSDKs/FidelityFX-SDK";
inline constexpr const char* kSdkTag = "v2.4.0";
inline constexpr const char* kSdkCommit = "7539ae8b6568ad29ed78a753404351daf3b5cca7";
inline constexpr const char* kLoaderDll = "amd_fidelityfx_loader_vk.dll";
inline constexpr const char* kFramegenDll = "amd_fidelityfx_framegeneration_vk.dll";
inline constexpr const char* kUpscalerDll = "amd_fidelityfx_upscaler_vk.dll";
// SHA-256 of the signed DLLs at the pinned commit, verified by this agent
// against the release (research/fidelityfx-sdk/dlls/). Authenticode is
// checked by the fetcher on Windows at fetch time, not here.
inline constexpr const char* kLoaderDllSha256 =
    "38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9";
inline constexpr const char* kFramegenDllSha256 =
    "d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4";
inline constexpr const char* kUpscalerDllSha256 =
    "4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7";

// FFX_FRAMEGENERATION_VERSION 4.0.2 (MAKE_VERSION: major<<22 | minor<<12 | patch).
inline constexpr std::uint32_t kFramegenerationVersion = (4u << 22) | (0u << 12) | 2u;

// Struct-type ids (FFX_API_MAKE_EFFECT_SUB_ID(effect, sub); effect
// FRAMEGENERATION = 0x00020000, FRAMEGENERATIONSWAPCHAIN = 0x00030000,
// FRAMEGENERATIONSWAPCHAIN_VK = 0x00040000 — ffx_api.h:161-165).
inline constexpr std::uint32_t kCreateFramegenerationType = 0x00020001u;
inline constexpr std::uint32_t kConfigureFramegenerationType = 0x00020002u;
inline constexpr std::uint32_t kDispatchFramegenerationType = 0x00020003u;
inline constexpr std::uint32_t kDispatchPrepareV2Type = 0x0002000cu;
inline constexpr std::uint32_t kCreateFramegenerationVersionType = 0x0002000eu;
// The HUD-less linked struct's type (0x09). NOTE: this is a STRUCT TYPE, not
// a create flag. There is no HUDLESS create flag — do not invent one
// (see the header comment, correction 1).
inline constexpr std::uint32_t kCreateFramegenerationHudlessType = 0x00020009u;
// Wait-for-presents dispatch type on the swapchain context — UNVERIFIED
// numeric id (see the header comment, correction 2): the struct NAME
// (ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK) is verified from
// the GPUOpen manual, but no public header at tag v2.4.0 was found carrying
// its type id. Derived as swapchain-VK effect 0x00040000 + the fork's DX12
// sub-id 0x07 (VIctory-NVIDIA fsr.rs: DISPATCH_WAIT_FOR_PRESENTS_DX12 =
// 0x0003_0007). Confirm against the SDK's swapchain backend header before
// wiring the shutdown path; the wait path refuses to run while this is
// unverified (see FsrFgSdk::wait_for_presents()).
inline constexpr std::uint32_t kDispatchSwapChainWaitForPresentsVkType = 0x00040007u;
inline constexpr bool kWaitForPresentsTypeVerified = false;

// Create flags (FfxApiCreateContextFramegenerationFlags, header :42-48).
enum : std::uint32_t {
    kEnableAsyncWorkloadSupport = 1u << 0,
    kEnableDisplayResolutionMotionVectors = 1u << 1,
    kEnableMotionVectorsJitterCancellation = 1u << 2,
    kEnableDepthInverted = 1u << 3,
    kEnableDepthInfinite = 1u << 4,
    kEnableHighDynamicRange = 1u << 5,
    kEnableDebugChecking = 1u << 6,
};

// FG 3.1.6 (analytical) vs FG 4.0.2 (ML): distinct versions in SDK 2.4.0.
// The Dell's RTX 3050 cannot run ML FG (RX 9000+); it takes the analytical
// path (SM 6.2+). The version is selected by the Version struct at context
// creation; 4.0.2 is the SDK's FFX_FRAMEGENERATION_VERSION.
inline constexpr std::uint32_t kAnalyticalVersion = (3u << 22) | (1u << 12) | 6u;

// 2x only: the SDK interpolates one generated frame per real frame.
inline constexpr unsigned kGeneratedFramesPerReal = 1;

// ---- Minimal ABI structs (field order from the verified headers) ----------
// ffxApiHeader: { type: u64, pNext: * }. All desc headers start with it.
struct ApiHeader {
    std::uint64_t type = 0;
    ApiHeader* pNext = nullptr;
};

struct Dimensions2D {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
};

struct FloatCoords2D {
    float x = 0;
    float y = 0;
};

struct Rect2D {
    std::int32_t left = 0;
    std::int32_t top = 0;
    std::int32_t width = 0;
    std::int32_t height = 0;
};

// FfxApiResourceDescription (ffx_api_types.h:173-195) + FfxApiResource (:199).
struct ResourceDescription {
    std::uint32_t type = 0;    // FfxApiResourceType (0 = unknown)
    std::uint32_t format = 0;  // FfxApiSurfaceFormat (0 = unknown)
    std::uint32_t width = 0;   // or buffer size
    std::uint32_t height = 0;  // or buffer stride
    std::uint32_t depth = 0;   // or buffer alignment
    std::uint32_t mipCount = 0;
    std::uint32_t flags = 0;
    std::uint32_t usage = 0;
};

struct Resource {
    void* resource = nullptr;
    ResourceDescription description{};
    std::uint32_t state = 0;
};

// ffxCreateContextDescFrameGenerationVersion (header :266-271).
struct CreateVersion {
    ApiHeader header{};
    std::uint32_t version = 0;
};

// ffxCreateContextDescFrameGenerationHudless (header :183-188): ONLY sets
// hudlessBackBufferFormat. Linked in header.pNext at FG context creation.
struct CreateHudless {
    ApiHeader header{};
    std::uint32_t hudlessBackBufferFormat = 0;
};

// ffxCreateContextDescFrameGeneration (header :68-76).
struct CreateDesc {
    ApiHeader header{};
    std::uint32_t flags = 0;
    Dimensions2D displaySize{};
    Dimensions2D maxRenderSize{};
    std::uint32_t backBufferFormat = 0;
};

// VkDeviceContext (ffx_api_vk.h:51-55) + ffxCreateBackendVKDesc (:57-61).
// vkDeviceProcAddr is a function pointer; kept as void* here (no Vulkan headers).
struct VkDeviceContext {
    void* vkDevice = nullptr;
    void* vkPhysicalDevice = nullptr;
    void* vkDeviceProcAddr = nullptr;
};

struct CreateBackendVkDesc {
    ApiHeader header{};
    VkDeviceContext deviceContext{};
};

// ffxConfigureDescFrameGeneration (header :110-125). NOTE the per-frame
// HUDLessColor member — the HUD-less mechanism (correction 1a). No exposure.
struct ConfigureDesc {
    ApiHeader header{};
    void* swapChain = nullptr;  // VkSwapchainKHR on Vulkan
    void* presentCallback = nullptr;
    void* presentCallbackUserContext = nullptr;
    void* frameGenerationCallback = nullptr;
    void* frameGenerationCallbackUserContext = nullptr;
    bool frameGenerationEnabled = false;
    bool allowAsyncWorkloads = false;
    Resource HUDLessColor{};  // may be empty
    std::uint32_t flags = 0;
    bool onlyPresentGenerated = false;
    Rect2D generationRect{};
    std::uint64_t frameID = 0;
};

// ffxDispatchDescFrameGenerationPrepareV2 (header :225-252). Camera vectors
// REQUIRED. NO exposure field (correction 3).
struct PrepareV2Desc {
    ApiHeader header{};
    std::uint64_t frameID = 0;
    std::uint32_t flags = 0;
    void* commandList = nullptr;  // VkCommandBuffer
    Dimensions2D renderSize{};
    FloatCoords2D jitterOffset{};
    FloatCoords2D motionVectorScale{};
    float frameTimeDelta = 0;  // ms
    bool reset = false;
    float cameraNear = 0;
    float cameraFar = 0;
    float cameraFovAngleVertical = 0;  // radians
    float viewSpaceToMetersFactor = 0;
    Resource depth{};
    Resource motionVectors{};
    float cameraPosition[3] = {0, 0, 0};
    float cameraUp[3] = {0, 0, 0};
    float cameraRight[3] = {0, 0, 0};
    float cameraForward[3] = {0, 0, 0};
};

// ffxDispatchDescFrameGeneration (header :92-104).
struct GenerateDesc {
    ApiHeader header{};
    void* commandList = nullptr;  // VkCommandBuffer
    Resource presentColor{};
    Resource outputs[4]{};
    std::uint32_t numGeneratedFrames = kGeneratedFramesPerReal;
    bool reset = false;
    std::uint32_t backbufferTransferFunction = 0;
    float minMaxLuminance[2] = {0, 0};
    Rect2D generationRect{};
    std::uint64_t frameID = 0;
};

// ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK: a dispatch on the
// swapchain context, header only (correction 2). Used BEFORE recreating the
// swapchain context and on shutdown — NOT per frame.
struct WaitForPresentsVkDesc {
    ApiHeader header{};
};

// The five API functions (ffx_api.h:134-140 and dispatch/query/configure).
// Contexts are void* (ffxContext); return codes are uint32 (0 = OK).
using PfnCreateContext = std::uint32_t (*)(void** context, ApiHeader* desc, const void* memCb);
using PfnDestroyContext = std::uint32_t (*)(void** context, const void* memCb);
using PfnDispatch = std::uint32_t (*)(void* context, ApiHeader* desc);
using PfnQuery = std::uint32_t (*)(void* context, ApiHeader* desc);
using PfnConfigure = std::uint32_t (*)(void* context, ApiHeader* desc);

// ---- Flag gating ----------------------------------------------------------
inline bool fsr_framegen_enabled() { return leonida_env_asked_for("LEONIDA_FSR_FRAMEGEN"); }

// ---- Per-frame inputs, from the capture + the camera feed -----------------
// Everything PrepareV2 needs that the ffxDispatch hook does NOT carry: the
// camera vectors come from the title camera (ffx_frame_capture.h records
// them on the latest frame once a feed exists); the depth / motion vectors /
// jitter / sizes come from the latest upscale dispatch. `camera_valid` is
// false until a feed has supplied non-zero vectors — PrepareV2 must not run
// without them.
struct FrameInputs {
    // From the latest FfxUpscaleFrame (ffx_frame_capture.h).
    void* depth = nullptr;
    void* motion_vectors = nullptr;
    void* present_color = nullptr;  // the upscaled output, at display size
    void* hudless_color = nullptr;  // may be null (HUDLessColor may be empty)
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    std::uint32_t display_width = 0;
    std::uint32_t display_height = 0;
    float jitter_x = 0;
    float jitter_y = 0;
    float mv_scale_x = 1;
    float mv_scale_y = 1;
    float frame_time_delta_ms = 0;
    bool reset = false;
    float camera_near = 0;
    float camera_far = 0;
    float camera_fov_angle_vertical = 0;
    // From the camera feed (required).
    bool camera_valid = false;
    float camera_position[3] = {0, 0, 0};
    float camera_up[3] = {0, 0, 0};
    float camera_right[3] = {0, 0, 0};
    float camera_forward[3] = {0, 0, 0};
};

// ---- The SDK integration --------------------------------------------------
// Owns the loader + the FG context. The swapchain context is NOT owned here
// yet: Pink's presenter owns the swapchain, and replacing vkQueuePresentKHR
// via ffxQueryDescSwapchainReplacementFunctionsVK is the remaining
// integration (see docs/fsr_fg.md). Until it exists, configure/prepare/
// generate dispatch against the FG context and the frame presents through
// Pink's own swapchain — which is why this is scaffolding, not a working
// path, and why fsr_framegen_enabled() is OFF by default.
//
// Threading: the SDK contexts are not thread-safe (GPUOpen manual,
// "Thread safety"); all methods here must be called from one thread (the
// present thread), externally mutex-guarded with the present path.
// Function pointers are injected for tests (a fake loader); production loads
// them from amd_fidelityfx_loader_vk.dll with LoadLibrary/GetProcAddress.
class FsrFgSdk {
public:
    struct Api {
        PfnCreateContext create = nullptr;
        PfnDestroyContext destroy = nullptr;
        PfnDispatch dispatch = nullptr;
        PfnQuery query = nullptr;
        PfnConfigure configure = nullptr;
    };

    enum class State { Unloaded, Loaded, ContextReady, Failed };

    FsrFgSdk() = default;
    FsrFgSdk(const FsrFgSdk&) = delete;
    FsrFgSdk& operator=(const FsrFgSdk&) = delete;

    // Injects resolved API functions (tests; production uses load()).
    void set_api(const Api& api) {
        api_ = api;
        state_ = api_.create && api_.destroy && api_.dispatch && api_.query && api_.configure
                     ? State::Loaded
                     : State::Failed;
    }

    State state() const { return state_; }
    bool loaded() const { return state_ == State::Loaded || state_ == State::ContextReady; }
    bool context_ready() const { return state_ == State::ContextReady; }
    void* context() const { return context_; }
    std::uint64_t frame_id() const { return frame_id_; }

#ifdef _WIN32
    // Loads amd_fidelityfx_loader_vk.dll from `dir` (beside the exe; the
    // user-fetched SDK — never from the repo) and resolves the five API
    // functions. False when the DLL or any function is missing: FG stays off
    // and the game runs as before, with a log line naming what is missing.
    bool load(const char* dir) {
        if (state_ == State::ContextReady || state_ == State::Loaded) return true;
        char path[MAX_PATH];
        std::snprintf(path, sizeof(path), "%s\\%s", dir ? dir : ".", kLoaderDll);
        HMODULE module = LoadLibraryA(path);
        if (!module) {
            state_ = State::Failed;
            return false;
        }
        module_ = module;
        const auto proc = [&](const char* name) {
            return reinterpret_cast<void*>(GetProcAddress(module, name));
        };
        api_.create = reinterpret_cast<PfnCreateContext>(proc("ffxCreateContext"));
        api_.destroy = reinterpret_cast<PfnDestroyContext>(proc("ffxDestroyContext"));
        api_.dispatch = reinterpret_cast<PfnDispatch>(proc("ffxDispatch"));
        api_.query = reinterpret_cast<PfnQuery>(proc("ffxQuery"));
        api_.configure = reinterpret_cast<PfnConfigure>(proc("ffxConfigure"));
        state_ = api_.create && api_.destroy && api_.dispatch && api_.query && api_.configure
                     ? State::Loaded
                     : State::Failed;
        return state_ == State::Loaded;
    }
#endif

    // Creates the FG context: ffxCreateContextDescFrameGeneration (+ the
    // Version struct in header.pNext, required since SDK 2.1) + the Vulkan
    // backend desc. `back_buffer_format` is a FfxApiSurfaceFormat value;
    // `hudless_format` (0 = unknown) links the optional Hudless struct.
    // Returns false (state Failed) when the loader is not loaded or the
    // create fails.
    bool create_context(const VkDeviceContext& device, std::uint32_t display_width,
                        std::uint32_t display_height, std::uint32_t max_render_width,
                        std::uint32_t max_render_height, std::uint32_t create_flags,
                        std::uint32_t back_buffer_format, std::uint32_t hudless_format = 0) {
        if (state_ != State::Loaded) return false;
        CreateVersion version{};
        version.header.type = kCreateFramegenerationVersionType;
        version.version = kFramegenerationVersion;
        CreateHudless hudless{};
        CreateDesc desc{};
        desc.header.type = kCreateFramegenerationType;
        desc.header.pNext = &version.header;
        desc.flags = create_flags;
        desc.displaySize = {display_width, display_height};
        desc.maxRenderSize = {max_render_width, max_render_height};
        desc.backBufferFormat = back_buffer_format;
        if (hudless_format != 0) {
            hudless.header.type = kCreateFramegenerationHudlessType;
            hudless.hudlessBackBufferFormat = hudless_format;
            version.header.pNext = &hudless.header;
        }
        CreateBackendVkDesc backend{};
        backend.header.type = 0x01000003u;  // CREATE_CONTEXT_DESC_TYPE_BACKEND_VK
        // = MAKE_BACKEND_SUB_ID(BACKEND_ID_VK 0x01000000, 0x03) (ffx_api_vk.h:57).
        backend.deviceContext = device;
        // The backend desc is the second pNext link of the create desc in
        // the SDK's C++ helpers (CreateContext takes desc + backend as
        // separate chained arguments through the header chain); the loader
        // reads it from desc.header.pNext's chain end.
        ApiHeader* tail = desc.header.pNext;
        while (tail->pNext) tail = tail->pNext;
        tail->pNext = &backend.header;
        void* context = nullptr;
        const std::uint32_t code = api_.create(&context, &desc.header, nullptr);
        if (code != 0 || !context) {
            state_ = State::Failed;
            return false;
        }
        context_ = context;
        frame_id_ = 0;
        state_ = State::ContextReady;
        return true;
    }

    // One frame: ffxConfigure (frameID increments by exactly 1 — owned here,
    // seeded at 1 on the first frame; any other step resets FG logic, so the
    // counter is never set from outside), then PrepareV2, then Generate.
    // Returns false without dispatching anything when the context is not
    // ready, the camera vectors are missing, or any call fails.
    bool frame(const FrameInputs& in, void* swapchain, void* command_list, void* generated_output) {
        if (state_ != State::ContextReady || !in.camera_valid) return false;
        if (!in.depth || !in.motion_vectors || !in.present_color) return false;
        ++frame_id_;
        ConfigureDesc cfg{};
        cfg.header.type = kConfigureFramegenerationType;
        cfg.swapChain = swapchain;
        cfg.frameGenerationEnabled = true;
        cfg.allowAsyncWorkloads = false;
        cfg.HUDLessColor.resource = in.hudless_color;
        cfg.frameID = frame_id_;
        if (api_.configure(context_, &cfg.header) != 0) return false;
        PrepareV2Desc prep{};
        prep.header.type = kDispatchPrepareV2Type;
        prep.frameID = frame_id_;
        prep.commandList = command_list;
        prep.renderSize = {in.render_width, in.render_height};
        prep.jitterOffset = {in.jitter_x, in.jitter_y};
        prep.motionVectorScale = {in.mv_scale_x, in.mv_scale_y};
        prep.frameTimeDelta = in.frame_time_delta_ms;
        prep.reset = in.reset;
        prep.cameraNear = in.camera_near;
        prep.cameraFar = in.camera_far;
        prep.cameraFovAngleVertical = in.camera_fov_angle_vertical;
        prep.depth.resource = in.depth;
        prep.motionVectors.resource = in.motion_vectors;
        std::memcpy(prep.cameraPosition, in.camera_position, sizeof(prep.cameraPosition));
        std::memcpy(prep.cameraUp, in.camera_up, sizeof(prep.cameraUp));
        std::memcpy(prep.cameraRight, in.camera_right, sizeof(prep.cameraRight));
        std::memcpy(prep.cameraForward, in.camera_forward, sizeof(prep.cameraForward));
        if (api_.dispatch(context_, &prep.header) != 0) return false;
        GenerateDesc gen{};
        gen.header.type = kDispatchFramegenerationType;
        gen.commandList = command_list;
        gen.presentColor.resource = in.present_color;
        gen.outputs[0].resource = generated_output;
        gen.numGeneratedFrames = kGeneratedFramesPerReal;
        gen.reset = in.reset;
        gen.frameID = frame_id_;
        if (api_.dispatch(context_, &gen.header) != 0) return false;
        ++frames_generated_;
        return true;
    }

    // Shutdown / swapchain-recreate flush (correction 2): dispatch
    // WaitForPresents on the SWAPCHAIN context, then destroy the FG context.
    // Refuses to run while the wait type id is unverified
    // (kWaitForPresentsTypeVerified == false): the FG context is destroyed
    // WITHOUT the flush and the caller is told, so a wrong type id can never
    // be dispatched to the driver. `swapchain_context` is the swapchain
    // context (null until the swapchain integration exists).
    bool wait_for_presents(void* swapchain_context) {
        if (!kWaitForPresentsTypeVerified) return false;
        if (!swapchain_context || !api_.dispatch) return false;
        WaitForPresentsVkDesc desc{};
        desc.header.type = kDispatchSwapChainWaitForPresentsVkType;
        return api_.dispatch(swapchain_context, &desc.header) == 0;
    }

    // Disables FG via ffxConfigure (frameGenerationEnabled = false — which
    // internally flushes presents), then destroys the FG context. The
    // swapchain-context wait above is the explicit path; this is the
    // SDK-documented shutdown order.
    void shutdown() {
        if (context_ && api_.configure) {
            ConfigureDesc cfg{};
            cfg.header.type = kConfigureFramegenerationType;
            cfg.frameGenerationEnabled = false;
            cfg.frameID = frame_id_;
            api_.configure(context_, &cfg.header);
        }
        if (context_ && api_.destroy) api_.destroy(&context_, nullptr);
        context_ = nullptr;
        state_ = State::Unloaded;
    }

    std::uint64_t frames_generated() const { return frames_generated_; }

private:
    Api api_{};
    State state_ = State::Unloaded;
    void* context_ = nullptr;
    std::uint64_t frame_id_ = 0;
    std::uint64_t frames_generated_ = 0;
#ifdef _WIN32
    void* module_ = nullptr;
#endif
};

}  // namespace leonida::fsr_fg
