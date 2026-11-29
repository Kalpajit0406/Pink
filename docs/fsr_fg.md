# FSR 3 frame generation via the AMD FidelityFX SDK (round 3, cluster D)

Status: **integration scaffolding, NOT a working frame-generation path.** The SDK API
surface is verified from the 2.4.0 headers, the loader and per-frame flow are written
(`runtime/src/fsr_fg.h`), the stage gate is wired (`runtime/src/ffx_framegen.h`), and
the camera-vector feed is recorded (`runtime/src/ffx_frame_capture.h`). What is NOT
done: the swapchain-context wiring (replacing `vkQueuePresentKHR` via the SDK's
replacement functions), the camera feed itself, and any Dell run. FG stays OFF by
default (`LEONIDA_FSR_FRAMEGEN`, asked-for "1"). Do not claim a working FG path until
a Dell run proves one.

## 1. The SDK

- Source: GitHub `GPUOpen-LibrariesAndSDKs/FidelityFX-SDK`, tag `v2.4.0`
  ("Redstone"), pinned commit `7539ae8b6568ad29ed78a753404351daf3b5cca7`.
  Release page: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/releases/tag/v2.4.0
- Minimal package ~200 MiB with signed DLLs; MIT. The three Vulkan DLLs Pink needs
  (about 73 MB) live in the repo at `Kits/FidelityFX/signedbin/`:
  `amd_fidelityfx_loader_vk.dll`, `amd_fidelityfx_framegeneration_vk.dll`,
  `amd_fidelityfx_upscaler_vk.dll`.
- SHA-256 of each DLL at the pinned commit, measured by the implementer from the
  raw download on 2026-11-29 (AMD publishes no hashes; the Authenticode signature
  is the authenticity check, the SHA-256 the exact-version check):

  | DLL | SHA-256 |
  | --- | --- |
  | `amd_fidelityfx_loader_vk.dll` | `38a56a01fb3565c0757d9f5c1e4e69de4b65e5f2e5769b323b200dc1f142bab9` |
  | `amd_fidelityfx_framegeneration_vk.dll` | `d002dabff8c5e71eaa715fc99438cd4dc81230262a7897b16bc402efec3498b4` |
  | `amd_fidelityfx_upscaler_vk.dll` | `4a7e895af6e0b615d40a84d59eb8c2b1054ad91cdd0c739567940270d51bdab7` |

- Fetch: `scripts/get-fidelityfx-sdk.ps1` (`.cmd` runs it). It downloads the three
  DLLs into `amd-sdk\FidelityFX\bin\x64` (git-ignored), checks each one's
  Authenticode signature (must be valid, signed by AMD) and SHA-256 against the
  pins above, and deletes anything that fails either check. Copy the three DLLs
  beside the exe when packaging a run.
- Distribution: NO AMD statement requires the end user to fetch the DLLs —
  shipping the pre-built, signed AMD DLLs is the documented path ("Use of
  pre-built, signed AMD FSR API DLLs is required", GPUOpen). Pink still does NOT
  vendor them in the repo: the fetcher is how a person gets them, and at runtime
  they live beside the exe (user-fetched), which AMD's docs permit. They are
  never committed. That is the whole distinction: permitted at runtime, not
  carried in the tree.
- API verified from the headers at the pinned commit (kept in the research cache,
  `research/fidelityfx-sdk/headers/`): `ffx_framegeneration.h` (299 lines),
  `ffx_api.h`, `ffx_api_types.h`, `ffx_api_vk.h`. Manual:
  https://gpuopen.com/manuals/fsr_sdk/techniques/frame-interpolation-api/
  and https://gpuopen.com/amd-fsr-framegeneration/.

## 2. Three corrections to the brief and the takeaways file

The brief and the takeaways file had three wrong claims about the SDK. The
research (2026-11-29) wins; the corrected names are used everywhere in code and
docs, and the wrong names appear nowhere.

1. **The takeaways file's claimed HUDLESS create flag does NOT exist** in SDK 2.4.0 (no hit
   in the full header, nor in the GPUOpen 3.1 docs). The real HUD-less
   mechanisms are:
   - (a) `ffxConfigureDescFrameGeneration::HUDLessColor` per frame — "The
     hudless back buffer image to use for UI extraction from backbuffer
     resource. May be empty." (if `allowAsyncWorkloads` is true the app must
     double-buffer it);
   - (b) the optional creation-time linked struct
     `ffxCreateContextDescFrameGenerationHudless` (type
     `FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_HUDLESS`, 0x09) — it
     only sets `hudlessBackBufferFormat`.
   The fork's `CREATE_FRAMEGENERATION_HUDLESS = 0x0002_0009` is that struct's
   TYPE id, misnamed in the takeaways as a create flag.
2. **Wait-for-presents is NOT per-frame.** It is
   `ffxDispatchDescFrameGenerationSwapChainWaitForPresentsVK` — a dispatch on
   the swapchain context used BEFORE recreating the swapchain context, and on
   shutdown (disabling FG via `ffxConfigure` with `frameGenerationEnabled =
   false` internally calls `waitForPresents()`, flushing interpolation and UI
   composition GPU work, then `ffxDestroyContext`). Its numeric struct-type id
   is UNVERIFIED — no public header at tag v2.4.0 was found carrying it. The
   constant in `fsr_fg.h` (`0x00040007`, derived from the swapchain-VK effect
   `0x00040000` + the fork's DX12 sub-id `0x07`) is marked as such, and
   `wait_for_presents()` refuses to run while it is unverified. Confirm it
   against the SDK's swapchain backend header before wiring the shutdown path.
3. **Exposure is NOT a FG Prepare input.**
   `ffxDispatchDescFrameGenerationPrepareV2` has no exposure field; exposure
   lives in the upscaler dispatch (`ffxDispatchDescUpscale`, optional 1x1
   `exposure`/`preExposure`).

## 3. Per-frame flow

Two contexts: the FG context and the frame-interpolation swapchain context
(`ffxCreateContextDescFrameGenerationSwapChainVK`; replacement
`vkQueuePresentKHR` etc. via `ffxQueryDescSwapchainReplacementFunctionsVK`).
Each frame:

1. `ffxConfigure` with `ffxConfigureDescFrameGeneration` — `frameID` increments
   by exactly 1 each frame or FG logic resets. The counter is owned by
   `FsrFgSdk::frame()`; nothing outside sets it.
2. `ffxDispatch` with `ffxDispatchDescFrameGenerationPrepareV2` — depth, motion
   vectors, jitter, `frameTimeDelta`, camera position/up/right/forward,
   near/far/FOV. Each present is told the last upscaling's depth/MVs by this
   dispatch, NOT at present time. Camera vectors are REQUIRED (GPUOpen:
   "Failing to specify these fields or providing incorrect/low-precision values
   may result in incorrect rendering"). Use PrepareV2 — the older Prepare /
   PrepareCameraInfo are deprecated. `FsrFgSdk::frame()` refuses to dispatch
   when the camera vectors are missing.
3. `ffxDispatch` with `ffxDispatchDescFrameGeneration` — `presentColor`,
   outputs. 2x only: one generated frame per real frame.

FG context creation: `ffxCreateContext` with
`ffxCreateContextDescFrameGeneration` + backend desc (`ffxCreateBackendVKDesc`:
`VkDeviceContext { vkDevice; vkPhysicalDevice; vkDeviceProcAddr; }`); since SDK
2.1 also link `ffxCreateContextDescFrameGenerationVersion { version =
FFX_FRAMEGENERATION_VERSION }` in `header.pNext` (4.0.2). Create flags:
`FFX_FRAMEGENERATION_ENABLE_ASYNC_WORKLOAD_SUPPORT (1<<0)`,
`ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS (1<<1)`,
`ENABLE_MOTION_VECTORS_JITTER_CANCELLATION (1<<2)`, `ENABLE_DEPTH_INVERTED
(1<<3)`, `ENABLE_DEPTH_INFINITE (1<<4)`, `ENABLE_HIGH_DYNAMIC_RANGE (1<<5)`,
`ENABLE_DEBUG_CHECKING (1<<6)`.

Backend: `amd_fidelityfx_framegeneration_vk.dll` via
`amd_fidelityfx_loader_vk.dll`. API: `ffxCreateContext`, `ffxDestroyContext`,
`ffxDispatch`, `ffxQuery`, `ffxConfigure`. The loader resolves all five at
runtime (`FsrFgSdk::load()`); a missing DLL or function leaves FG off and the
game runs as before.

## 4. The upscaler behind FG

FG runs independently of AMD FSR Upscaling since 3.1.0 and is "compatible with
third-party upscalers, as long as render-resolution motion vectors and depth in
supported formats are provided". **DLSS Super Resolution CAN be the upscaler**:
the app supplies the Prepare inputs itself (DLSS does not hand them to FG);
FG can also run with no upscaler at all. The capture (`ffx_frame_capture.h`)
records the depth / motion vectors / jitter / sizes from the latest upscale
dispatch, whichever upscaler produced it.

## 5. Cost and hardware

Fund **~100-150 MB at 720p**, NOT the ~200-250 MB DLSS-FG estimate in the
original brief. FSR 3.1.4 manual (RX 7900 XTX, DX12, excl. swapchain): 1080p
Quality upscaler 78.93 MB + FG 71.92 MB = 150.85 MB total. FG 4.0.2 at 1080p
~111 MB (RX 9070 XT). Do NOT quote the 1440p Quality FG cell (1496.42 MB vs
265.54 MB total — internally inconsistent). Version distinction: FG 3.1.6
(analytical, the "FSR 3" version) vs FG 4.0.2 (ML) are distinct versions in the
same SDK 2.4.0 — their numbers are not interchangeable. Hardware: ML FG needs
RX 9000+; the analytical fallback needs SM 6.2+ (the RTX 3050 qualifies);
Vulkan 1.2; best at >=60 fps pre-interpolation, sub-30 fps "should be
absolutely avoided".

## 6. Wiring and the two remaining gaps

- Flag: `LEONIDA_FSR_FRAMEGEN`, asked-for ("1" only), OFF by default.
  `fsr_framegen_enabled()` in `fsr_fg.h`.
- Stage gate: `FfxFramegen::decide()` returns Generate when `shaders_ready_ ||
  sdk_ready_` (`ffx_framegen.h`). `set_sdk_ready(true)` is called by the
  presenter once the SDK FG context exists. The `FsrFgSdk` instance is owned
  by the presenter that wires the swapchain context, not by the stage — the
  flag is the only coupling.
- Gap 1 — camera feed: the vectors are recorded (`FfxUpscaleFrame.camera_*`,
  `FfxFrameCapture::note_camera()`), but no feed exists yet. Until one reads
  the title's camera once per frame, `camera_valid` stays false and the SDK
  stage stays off. That is a wiring gap, not a bug in the capture.
- Gap 2 — swapchain context: Pink's presenter owns the swapchain. Replacing
  `vkQueuePresentKHR` via `ffxQueryDescSwapchainReplacementFunctionsVK` is
  the remaining integration. Until it exists, `frame()` dispatches against
  the FG context and the frame presents through Pink's own swapchain.

## 7. Validation

`runtime/test/fsr_fg_test.cpp` is game-free: it injects a fake five-function
API into `FsrFgSdk` and checks the flag gating, the frameID +1 sequence, the
camera-valid refusal, the PrepareV2 field mapping (no exposure anywhere), and
that `wait_for_presents()` refuses while its type id is unverified. It does
not prove a working FG path — only a Dell run does that.
