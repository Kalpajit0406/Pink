# DLSS Super Resolution

Round 3, cluster A. Status: **design FINAL** (2026-11-29, on the forwarded Streamline/NGX
deep research plus verification against the fetched Streamline 2.14.16 headers).
**Implementation: scaffolding + pure logic DONE; the typed Streamline call layer and the
runtime wiring are DRAFT (designed, not built — section 11).** DLSS is hardware-unproven
until a Dell run: nothing here claims a working DLSS path.

## 1. Where DLSS fits

The title upscales with AMD FSR 4 through `ffxDispatch` from `amd_fidelityfx_loader_xbox.dll`.
Pink's route (`runtime/src/dlss_route.h`, round 2) decides per dispatch whether to keep the
title's FSR4 or take the upscale dispatch over with DLSS Super Resolution. The route is
**FSR4 by default** (`LEONIDA_DLSS` is `"0"` in `scripts/windows-boot/boot.ps1`); DLSS only
runs when asked for, and only when every gate in section 4 passes — a refused or failed DLSS
dispatch falls back to the title's own upscaling for that frame, never a broken frame.

Budget is hard: 6 GB VRAM / 24 GB RAM, 5,233 MB effective. DLSS-SR's model + scratch come out
of the existing budget, the same rule as FSR frame generation. `slDLSSGetState()` reports DLSS
VRAM usage — log it on the Dell run and confirm the budget still holds before calling the
route ready (section 10).

## 2. NGX identity — SOLVED

The round-2 blocker is gone. `slInit` takes an `applicationId` (a uint32 issued by NVIDIA)
**or** a `projectId` GUID plus engine type and version; with neither, NGX logs "Please provide
correct application id when calling slInit — NGX based features will be disabled" and DLSS
does not run ("Missing NGX context"). The projectId + custom-engine route is the
**documented** path for a developer without an NVIDIA ID, not fork folklore:

- `Preferences` in the SDK headers: applicationId is "Optional — Id provided by NVIDIA, if
  not specified then engine type and version are required"; engine is "Optional — … if not
  specified then applicationId is required"; projectId is an optional GUID.
- DLSS Programming Guide (310.6.0, §2.2): "If your NVIDIA contact did not provide you an ID
  for this purpose, use ProjectDesc with NVSDK_NGX_ENGINE_TYPE_CUSTOM."
- NVIDIA developer forum, thread 369143: "You need either applicationId or projectId, engine
  type and version."

Pink therefore uses **application_id 0 + its own minted project UUID + ENGINE_CUSTOM
(`sl::EngineType::eCustom` = 0) + engine version "Pink 0.1"**, implemented in
`runtime/src/dlss_identity.h` (`pink_ngx_identity()`). The UUID was minted fresh on
2026-11-29 (v4):

```
883ab473-5e44-4a8d-93c2-943b6d903ced
```

**Never the fork's UUID.** The VIctory-NVIDIA fork's project UUID (`6f0d7b2e-3a41-4c1e-9b57-2d8e4f1a9c30`)
belongs to that project; copying it would impersonate it. It is listed in `dlss_identity.h`
only so a grep can prove Pink's code never contains it as the active identity, and
`dlss_identity_test.cpp` asserts Pink's UUID differs from it.

**The cost, stated honestly (NVIDIA DLSS SR checklist, item 1):** "Future hardware support,
bug fixes, and over-the-air updates for DLSS Super Resolution may not work in the absence of
[a game-specific application ID]." A self-generated UUID buys DLSS today at the price of no
NVIDIA-issued application ID: no OTA model updates, no per-title tuning from NVIDIA, and no
guarantee a future Streamline version accepts a self-generated project UUID (section 12 flags
this as unverified per version). If NVIDIA ever issues Pink an application ID, set
`LEONIDA_DLSS_APPLICATION_ID` and it wins over the UUID.

Environment overrides (read fresh from `getenv` by `pink_ngx_identity()`, so a test can set
them between calls):

| Variable | Meaning |
|---|---|
| `LEONIDA_DLSS_APPLICATION_ID` | A real NVIDIA-issued application ID (decimal). `0` or unset means none. |
| `LEONIDA_DLSS_PROJECT_ID` | A project UUID. Only a valid v4 UUID is accepted; garbage is ignored and Pink's minted UUID stands. |
| `LEONIDA_DLSS_ENGINE_VERSION` | Engine version string (default `"Pink 0.1"`). |

`dlss_route.h`'s stale comment (projectId + custom-engine "unproven", "user obtains ID from
NVIDIA") was corrected in round 3 to point here; its behaviour is unchanged, and its test
still asserts empty env → `NoNgxIdentity` (the route itself is fed Pink's UUID at wiring
time instead of treating "no env" as "no identity" — section 11).

## 3. API verification — Streamline 2.14.16 headers

Verified 2026-11-29 against the SDK fetched into the research cache (release zip
`streamline-sdk-v2.14.16.zip`, 276,016,170 bytes, from
`github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/`). Every name below was read
from the headers, not from memory or secondary sources:

| Item | Verified value |
|---|---|
| `slInit(pref, sdkVersion)` / `slShutdown` | `sl_core_api.h`; `sdkVersion` is `kSDKVersion` (2.14.16) |
| `Preferences::renderAPI` | default `eD3D12`; Pink sets `eVulkan` (= 2, `sl_device_wrappers.h`) |
| `Preferences::flags` default | `eDisableCLStateTracking \| eAllowOTA \| eLoadDownloadedPlugins` — **OTA is ON by default** |
| `eAllowOTA` / `eLoadDownloadedPlugins` | bits 1<<3 / 1<<6; Pink clears **both** (OTA off — see below) |
| `eUseManualHooking` | 1<<2; Pink sets it (manual hooking, no interposer DLL swap) |
| `eUseFrameBasedResourceTagging` | 1<<7; Pink sets it |
| `eUseDXGIFactoryProxy` | 1<<5; not used (Vulkan title, no DXGI factory) |
| `EngineType::eCustom` | 0 (`sl_appidentity.h`); `eUnreal`, `eUnity` are the others |
| `slSetVulkanInfo(const VulkanInfo&)` | `sl_helpers_vk.h:218-256`; `VulkanInfo` = VkDevice, VkInstance, VkPhysicalDevice, compute/graphics/optical-flow queue family + index, `useNativeOpticalFlowMode` |
| `slSetVulkanInfo` mandatory? | Only if `vkCreateInstance`/`vkCreateDevice` are NOT handled by SL. Pink handles them itself, so Pink calls it with its own native handles. |
| `slIsFeatureSupported` | by adapter LUID; gate before loading DLSS |
| `slDLSSGetOptimalSettings` / `slDLSSSetOptions` | per-mode optimal/min/max render sizes; `DLSSOptimalSettings` |
| `slEvaluateFeature(kFeatureDLSS, frameToken, inputs, count, cmdList)` | the per-frame evaluate; `kFeatureDLSS` = 0, `kFeatureDLSS_G` = 1000 |
| `slSetTagForFrame` | the current tagging call (`slSetTag` is deprecated) |
| `slGetNewFrameToken` | per-frame token for evaluate |
| `DLSSMode` | eOff=0, eMaxPerformance=1, eBalanced=2, eMaxQuality=3, eUltraPerformance=4, eUltraQuality=5, eDLAA=6 (`sl_dlss.h`) |
| `DLSSPreset` | eDefault=0, E=5, F=6, J=10, K=11 (default for DLAA/Balanced/Quality), L=12 (UltraPerformance default), M=13 (Performance default) |
| `DLSSState::estimatedVRAMUsageInBytes` | the VRAM figure to log on the Dell run |
| Buffer types (`sl_core_types.h`) | depth=0, **motion vectors=1**, scaling input colour=3, scaling output colour=4, exposure=13, bias current colour hint=29 |
| Lifecycles | eOnlyValidNow=0, eValidUntilPresent=1, eValidUntilEvaluate=2 |
| Resource state (Vulkan) | `VkImageLayout`, "MANDATORY and needs to be correct when tagged resources are actually used" |

**Corrections found by reading the headers (secondary sources were wrong):**

- **Motion-vector buffer type:** the DLSS guide's sample code uses `kBufferTypeMvec`. That name
  does **not exist** anywhere in the 2.14.16 headers. The canonical name is
  `kBufferTypeMotionVectors` (= 1). Pink uses the header name (`dlss_sr.h`).
- **DLSS Vulkan resource formats are UNVERIFIED from primary sources.** Neither
  `ProgrammingGuideDLSS.md` nor `sl_dlss.h` states required formats. The secondary claim
  (colour R16G16B16A16_SFLOAT, motion vectors R16G16/R32G32_SFLOAT, depth D24/D32) is **not
  asserted here** — confirm from the title's own images plus the NGX log on the Dell run.

**OTA.** Pink clears both `eAllowOTA` and `eLoadDownloadedPlugins` and ships the local
production `nvngx_dlss.dll` (the documented distribution, checklist item 8). That DLSS SR
then "evaluates normally" is a high-confidence **inference, not a verbatim fact** — no
statement to that effect was found in the docs. Flagged, not asserted.

**Licence split, read verbatim from the fetched files (not secondary-sourced):** the SDK root
`license.txt` **is** the MIT licence text (Copyright (c) 2023 NVIDIA); `bin/x64/nvngx_dlss.license.txt`
is the proprietary "NVIDIA RTX SDKs LICENSE" (non-transferable, distribution requirements
including material additional functionality, no standalone distribution). The fetcher ships
both licence files beside the DLLs.

**Init order is non-negotiable:** `slInit` runs **very early, before any Vulkan API call**,
with `renderAPI = eVulkan`. That means DLSS init must be hoisted to process start, ahead of
the runtime's Vulkan init (section 11). Pink uses manual hooking + `slSetVulkanInfo` with its
own native handles — **not** the guide's "load `sl.interposer.dll` instead of `vulkan-1.dll`"
interposer path, which conflicts with Pink's own Vulkan loader.

**Per-frame sequence** (once wired): `slDLSSGetOptimalSettings` → `slDLSSSetOptions` → tag
resources → `slSetConstants` → `slEvaluateFeature(kFeatureDLSS, frameToken, inputs, count,
cmdList)`. Tagged resources: scaling input/output colour, depth, motion vectors, optional
1×1 exposure. For Vulkan each `sl::Resource` must carry `VkImage`/`VkBuffer` (native),
`vkDeviceMemory` (memory), `VkImageView`/`VkBufferView` (view), `VkImageLayout` (state).

## 4. The FFX dispatch takeover

The title imports `ffxCreateContext` / `ffxDestroyContext` / `ffxConfigure` / `ffxQuery` /
`ffxDispatch` from `amd_fidelityfx_loader_xbox.dll`; the fork binds those imports and takes
only upscale `ffxDispatch` (type `0x10001`), calling the title's DLL for everything else.
Pink already has a caller-IAT hook for the same import (`runtime/src/ffx_frame_capture.h`,
`ffx_framegen.h`) — the takeover builds on it.

**Dispatch offsets** (`runtime/src/dlss_ffx.h`, static-asserted against `ffx_api.h`'s
`DispatchDescUpscale` — a layout drift fails the build, not the game):

| Field | Offset | Field | Offset |
|---|---|---|---|
| list | `0x10` | render_size | `0x178` |
| resources | `0x18` | upscale_size | `0x180` |
| jitter | `0x168` | frame_time_delta | `0x190` |
| camera_near | `0x19c` | reset | `0x198` |
| camera_far | `0x1a0` | flags | `0x1ac` |
| camera_fov | `0x1a4` | dispatch type (upscale) | `0x10001` |

The create-descriptor half is verified two ways: the fork's unit tests pin flags `0x10`,
maxRender `0x14`, maxUpscale `0x1c` (sizeof `0x30`), and the AMD FSR 3.1 integration
overview struct order (header, flags, maxRenderSize, maxUpscaleSize, fpMessage) agrees.
(Direct fetch of `ffx_upscale.h` from GPUOpen 404'd on every tried path, so the create half
rests on the fork + AMD doc, not on the SDK header.)

**Shipping-FSR4 context clamp.** The title's FSR4 only accepts 1280×720 in / 1920×1080 out.
`dlss_ffx_clamp_create_upscale()` rewrites the title's create descriptor to those sizes and
returns the sizes the title actually asked for; `dlss_ffx_restore_create_upscale()` puts them
back. DLSS gets the real sizes; the title's context is created at the clamped sizes.

**Constants** (`runtime/src/dlss_constants.h`, a port of the fork's `plan.rs`): the projection
from FOV + aspect + depth range, inverted depth near 10000 / far 0.15, identity
clip-to-prev-clip and clip-to-lens-clip. Two traps are handled in code, not comments:

- **Far-first planes.** The title names its planes far-first (near 10000, far 0.15). Built
  as named, the projection is an endless range from 10000. `planes_in_order()` swaps them
  first; Pink applies it on **every** constants path, where the fork reorders only on its FG
  path and builds SR constants as-named. Reordering is a no-op when already ordered.
- **Display-resolution motion vectors.** When the dispatch flags say so, the MV scale divides
  by the output size, not the render size.

**Modes and presets** (`runtime/src/dlss_modes.h`, `sl` values verified against `sl_dlss.h`):

- Modes: DLAA, UltraQuality (scale 1/1.3 — the fork's enum lacks it though its query list
  includes it), Quality (2/3), Balanced (0.58), Performance (1/2), UltraPerformance (1/3).
- **Mode from actual render size:** `dlss_pick_mode()` asks `slDLSSGetOptimalSettings` per
  mode and takes the smallest optimal size that covers the scene without exceeding the
  output (ties: first smallest wins, i.e. DLAA). A size larger than the output, or no
  optimal answer, means no mode → FSR4.
- **Series S:** DLAA becomes Quality, and UltraQuality becomes Quality too — UltraQuality
  renders 1476×830 for a 1080p output, above the title's own 1280×720 scene. (The fork
  never addresses UltraQuality on console; the downgrade is Pink's, from the render-size
  arithmetic, and is pinned by `dlss_modes_test.cpp`.)
- **Driver-override range fallback:** when every mode reports the same optimal size (the
  driver override case), `dlss_one_size_for_all()` detects it and `dlss_range_offer()` offers
  the mode's maximum when the range holds the scene, else the optimal.
- **Presets:** `K`=11 is the default model for DLAA/Balanced/Quality, `L`=12 for
  UltraPerformance, `M`=13 for Performance; `default` is preset 0; `auto` resolves per mode;
  a named model is handed over as-is.

**Evaluate path and failure latch** (`runtime/src/dlss_sr.h`): `dlss_sr_decide()` gates each
dispatch in order — requested, loader present, NGX identity present, adapter supported,
backend wired, latch not tripped, mode found — and any failing gate forwards to FSR4 with
its own reason. The latch gives up after **90 failures at ≥90%** of evaluations
(`DlssSrFailureLatch`, same predicate as the fork's `dlss_failing`: `failed >= 90 &&
failed * 10 >= evaluated * 9`, checked on each failure, sticky once tripped). A refused
dispatch falls back to the title's own upscaling for that frame.

## 5. Present and Reflex

- **`slReflexSleep` is NOT called.** The fork measured ~7% fps cost for it on an RTX 4080
  (25.0 vs 26.8 fps at 4K). Pink SR-only loads only `kFeatureDLSS` (no `kFeatureReflex`),
  so there is no Reflex to sleep on. Revisit if DLSS-G ever lands — impossible on the RTX
  3050, which has no optical-flow accelerator.
- **Presents must reach Streamline.** The manual-hooking guide: `presentCommon` must be
  called every frame or memory grows; recommended via `slUpgradeInterface` on the
  presentation interface right after creation. The fork wires presents through Streamline's
  proxy swap chain so its common plugin sees them (retired DLSS memory is otherwise never
  freed). Which of the two Pink uses — proxy swap chain vs `slUpgradeInterface` on Pink's
  own `VkSwapchainKHR` — is the one remaining **DRAFT** design point (section 11).

## 6. The fetcher

`scripts/get-streamline-sdk.ps1` (+ `scripts/get-streamline-sdk.cmd` wrapper, which runs it
and pauses). Run once, from the repo root:

```powershell
scripts\get-streamline-sdk.ps1            # asks first, then downloads
scripts\get-streamline-sdk.ps1 -Accept     # no ask (scripts)
```

- **Source:** Streamline **2.14.16** (verified latest on 2026-11-29), release zip from
  NVIDIA's GitHub (`github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip`).
  As of SL 2.7.32 the binaries are **not** in the repo — the release zip is the acquisition path.
- **Range extraction first:** HEAD, read the 2 MB tail for the central directory, range-GET
  only the 8 DLLs + licence files (~70 MB, not the 263 MB zip). Falls back to the full
  download + `Expand-Archive` when range extraction fails.
- **Destination:** `nvidia-sdk\Streamline\bin\x64\` (default), git-ignored, outside the repo
  contents. The DLSS loader resolves the DLLs by absolute path from there — **no PATH
  prepend at boot**, and no DLL is ever copied next to the executable or vendored in the tree.
- **Verification before use, both ways:** Authenticode signature from NVIDIA (a failing file
  is deleted), then SHA-256 against the pinned hashes. The pins are **self-measured** from
  the 2.14.16 release zip on 2026-11-29 (NVIDIA publishes no hashes); Authenticode is the
  authenticity check, SHA-256 the exact-version check:

  | DLL | SHA-256 |
  |---|---|
  | `sl.interposer.dll` | `b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf` |
  | `sl.common.dll` | `38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75` |
  | `sl.dlss.dll` | `18871eea87c90345da97d8109faa81ea7d5840e8d99b51b55b0e46cfa177f84e` |
  | `sl.dlss_g.dll` | `3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f` |
  | `sl.reflex.dll` | `443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122` |
  | `sl.pcl.dll` | `5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770` |
  | `nvngx_dlss.dll` | `d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e` |
  | `nvngx_dlssg.dll` | `8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7` |

  A mismatch deletes the file and fails the fetch rather than silently accepting different
  bytes. If NVIDIA re-ships the 2.14.16 zip or the tag moves, re-measure the pins from a fresh
  download, record the date, and update the script (or bump `$StreamlineTag`).
- **First-start ask:** the script asks before downloading unless `-Accept` is passed; a
  declined answer aborts, and a non-interactive run without `-Accept` fails with
  instructions instead of hanging.
- **Licences shipped beside the DLLs:** `nvidia-sdk\Streamline\license.txt` (Streamline,
  MIT) and the `*.license.txt` files in `bin\x64` (DLSS/Reflex, proprietary NVIDIA RTX SDKs
  licence). Read them; the NGX DLLs are not standalone-distributable.
- **Correction to the takeaways:** the fork's `get-nvidia-sdks.ps1` has **no** SHA-256
  pinning (only Authenticode); SHA-256 pinning exists in the fork's `get-amd-fsr.ps1`. The
  takeaways' "checked against the tested SHA-256" is inaccurate for the NVIDIA script —
  Pink's fetcher adds it (mirroring the AMD script's `Get-FileHash` pattern).

Note for the coordinator: `.gitignore` has `*.dll` but **no `nvidia-sdk/` line** — the DLLs
are covered by the `*.dll` rule but the licence files and headers under `nvidia-sdk/` are
not. Add `nvidia-sdk/` to `.gitignore` (not a cluster A file).

## 7. Environment variables

All DLSS flags. `LEONIDA_DLSS` is the master switch; the rest only matter when it is on.

| Variable | Default (boot.ps1) | Meaning |
|---|---|---|
| `LEONIDA_DLSS` | `"0"` | Master switch. Off by default. See note below on `dlss_requested()`. |
| `LEONIDA_DLSS_MODE` | `""` (auto) | Requested mode name (`dlaa`, `ultra-quality`, `quality`, `balanced`, `performance`, `ultra-performance`). Empty = auto: the mode is picked from the actual render size. |
| `LEONIDA_DLSS_PRESET` | `"default"` | Preset name (`default`, `e`, `f`, `j`, `k`, `l`, `m`, `auto`). `auto` resolves per mode (M/L/K). |
| `LEONIDA_DLSS_RANGE` | `"1"` | Driver-override range fallback on. |
| `LEONIDA_DLSS_JITTER` | `"1,1"` | Jitter multipliers, `x,y` — exactly two finite floats, else `1,1`. |
| `LEONIDA_DLSS_MVEC` | `"1,1"` | Motion-vector multipliers, `x,y` — same parsing. |
| `LEONIDA_DLSS_APPLICATION_ID` | unset | Real NVIDIA-issued application ID (section 2). |
| `LEONIDA_DLSS_PROJECT_ID` | unset | Project UUID override (section 2). |
| `LEONIDA_DLSS_ENGINE_VERSION` | unset (`"Pink 0.1"`) | Engine version string (section 2). |

Flags are read through Cluster E's `runtime/src/env_switch.h` (`leonida_env_toggled` /
`leonida_env_asked_for`, cached, read once) via the single binding point
`runtime/src/dlss_env.h`; the identity overrides in `dlss_identity.h` read `getenv` fresh.
**Reconciliation (done in the round-3 review fixes, F9):** `dlss_route.h`'s `dlss_requested()`
is now `dlss_env_asked_for("LEONIDA_DLSS")` — `"1"` only. The route test drives it through
the A/B lookup (the value is cached after the first read), and its first case pins that
`"yes"` does not request DLSS.

## 8. VRAM — the FG funding number (for Cluster B)

DLSS-G VRAM from the fetched `ProgrammingGuideDLSS_G.md` (RTX 4090 table): 1080p 272 MB,
1440p 489 MB, 4K 725 MB. At 720p the figure is a **scaled estimate, 200–250 MB**, not a
guide figure (`dlss_sr.h`: `kDlssFgVramMb720pEstimateMin/Max`). Cluster B reserves room
against that number; DLSS-G itself is not shipped (no optical-flow accelerator on the
RTX 3050) and the FG backend in `DlssSrBackend` is a scaffold. For comparison, FSR 3.1.4
FG is ~111 MB at 1080p (~100 MB at 720p) — DLSS-G costs roughly twice the VRAM of FSR3 FG
at the same resolution.

## 9. Files

| File | What it is |
|---|---|
| `runtime/src/dlss_identity.h` | Pink's UUID, NGX identity, OTA-off flags, env overrides, `dlss_uuid_valid()` |
| `runtime/src/dlss_env.h` | Single binding to Cluster E's `env_switch.h` (+ identical-semantics fallback until it landed; now present) |
| `runtime/src/dlss_ffx.h` | Dispatch offsets (static-asserted), shipping clamp, rewrite/restore, dispatch-type check |
| `runtime/src/dlss_constants.h` | Projection, 4×4 inverse, planes-in-order, `DlssConstants`, pair parsing |
| `runtime/src/dlss_modes.h` | Modes, scales, `sl` values, pick/from-size, Series S rule, range fallback, presets |
| `runtime/src/dlss_sr.h` | Failure latch, decision gates, `DlssSrBackend` seam, tagging contract, FG VRAM, Reflex/present notes |
| `runtime/src/dlss_route.h` | **Comment-only edit** (round 3): the stale NGX-identity paragraph + remaining-work items 1–2 corrected; behaviour unchanged |
| `runtime/test/dlss_identity_test.cpp` | UUID, identity, OTA flags, env overrides |
| `runtime/test/dlss_ffx_test.cpp` | Dispatch type, shipping clamp, rewrite/restore |
| `runtime/test/dlss_constants_test.cpp` | Projection, inverse, planes, constants, pairs (mirrors fork `plan.rs` tests) |
| `runtime/test/dlss_modes_test.cpp` | Scales, pick, Series S, override, presets, range (mirrors fork `plan.rs` tests) |
| `runtime/test/dlss_sr_test.cpp` | Latch, decision gates, backend seam, FG VRAM |
| `runtime/CMakeLists.txt` | One `# --- round3 cluster A ---` block: the 5 test targets |
| `scripts/windows-boot/boot.ps1` | One `# --- round3 cluster A ---` block in `$defaults`: the 6 flags |
| `scripts/get-streamline-sdk.ps1` + `.cmd` | The fetcher (section 6) |

## 10. Validation plan

**Host (done, 2026-11-29):** all five unit tests build with `g++ -std=c++17 -Wall -Wextra`
and pass (see `research/cluster_A_report.md` for the exact commands and output). The
`dlss_route_test.cpp` still passes after the comment-only edit. The `env_switch.h` binding
was verified both against a stub (fallback branch) and against Cluster E's landed header
(cached, read-once — first read wins per process). The `.ps1` fetcher could not be
parse-checked on this VM (no PowerShell); it is a close mirror of the fork's script with
the hash table + prompt added, and needs a Windows parse run before first use.

**Dell run (owed — DLSS is hardware-unproven until this happens):**

1. Run `scripts\get-streamline-sdk.cmd`, confirm 8 DLLs + licences land in
   `nvidia-sdk\Streamline\bin\x64\`, signatures valid, hashes match.
2. Boot with `LEONIDA_DLSS=1`, `LEONIDA_DLSS_MODE` unset (auto). In the NGX/Streamline
   log, look for successful `slInit` (no "Please provide correct application id" line)
   and a DLSS feature load on the RTX 3050 adapter.
3. Confirm the title's own images' formats against the tagged resources (section 3:
   formats are the one primary-unverified item) and that `slDLSSGetState()`'s
   `estimatedVRAMUsageInBytes` fits the 5,233 MB effective budget.
4. Watch the present path: Streamline's common plugin must see presents (section 5), or
   memory grows frame over frame.
5. Force failures (e.g. point the loader at a missing DLL) and confirm the dispatch
   falls back to FSR4 with the fallback counted, and that 90 failures at ≥90% latches
   DLSS off for the run.

## 11. Pending — designed, not built

- **Typed Streamline call layer.** `DlssSrBackend` (`dlss_sr.h`) is the seam: twelve
  opaque `void*` slots with the exact signatures quoted from the verified headers
  (`slInit`, `slShutdown`, `slIsFeatureSupported`, `slSetVulkanInfo`,
  `slGetFeatureFunction`, `slSetTagForFrame`, `slSetConstants`,
  `slDLSSGetOptimalSettings`, `slDLSSSetOptions`, `slDLSSGetState`,
  `slEvaluateFeature`, `slGetNewFrameToken`). Fill them from `sl.interposer.dll` /
  `sl.dlss.dll` via `GetProcAddress`; until then `dlss_sr_backend_ready()` is false and
  every dispatch stays FSR4 by construction.
- **`slInit` hoisting.** `slInit` must run before any Vulkan API call, so the init must
  move to process start, ahead of the runtime's Vulkan init.
- **Present wiring (DRAFT — the one open design point).** Proxy swap chain (fork's way)
  vs `slUpgradeInterface` on Pink's own `VkSwapchainKHR`. Decide by which one the
  runtime's present path can actually hand over; either way, Streamline must see every
  present or its memory grows.
- **Resource-tagging mapping.** The D3D12-resource → `sl::Resource` mapping, using the
  runtime's `resource_id()` / `resolve()`, with `VkImage`/`VkBuffer`, `vkDeviceMemory`,
  view, and the correct `VkImageLayout` per tagged resource.
- **Create-context interposition.** Pink has only the dispatch IAT hook; the shipping
  clamp needs a `ffxCreateContext` interposition point (the clamp functions exist and
  are tested; the hook that calls them does not).
- **Dispatch chain-walking.** `dlss_ffx_is_upscale_dispatch()` checks the head only;
  walking a chained dispatch list is follow-up work.
- **Feed the route Pink's UUID.** `dlss_route.h` still treats "no env" as "no identity";
  wire `pink_ngx_identity()` in when no env override is set, and reconcile the
  `dlss_requested()` vs `asked_for` parsing note (section 7).
- **`slDLSSGetState()` VRAM logging** on the Dell run (section 10, step 3).
- **`runtime/README.md:385-387`** still says the projectId + custom-engine route is
  "unproven" — one-line doc correction for the coordinator (README is not a cluster A file).

## 12. Unverified — do not state as fact

- Runtime acceptance of a self-generated project UUID **per Streamline version** (accepted
  by the documented path and by the fork on 2.14.16; a future version may differ).
- Verbatim "OTA-off evaluates normally" (inference from the distribution checklist, not a
  quoted statement).
- DLSS Vulkan resource formats from primary sources (section 3).
- DLL SHA-256 pins are self-measured, not vendor-published (section 6).
- The `.ps1` fetcher has not been parse-run on Windows (section 10).

## 13. Sources

- NVIDIA Streamline repo + releases: <https://github.com/NVIDIA-RTX/Streamline>
  and <https://github.com/NVIDIA-RTX/Streamline/releases> (2.14.16 latest, 2026-11-29).
- Streamline general integration guide: <https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuide.md>
- DLSS SR programming guide (310.6.0): <https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS.md>
- DLSS-G programming guide: <https://github.com/NVIDIA-RTX/Streamline/blob/main/docs/ProgrammingGuideDLSS_G.md>
- Streamline get-started: <https://developer.nvidia.com/rtx/streamline/get-started>
- NGX identity forum thread: <https://forums.developer.nvidia.com/t/need-ngx-dlss-applicationid-for-custom-vulkan-streamline-integration/369143>
- DeepWiki Streamline guides (secondary — used only where the headers were silent):
  <https://deepwiki.com/NVIDIA-RTX/Streamline/5.1-general-integration-guide>,
  <https://deepwiki.com/NVIDIA-RTX/Streamline/5.2-dlss-super-resolution-integration>
- Fork evidence (read-only): `trustno1-coder/VIctory-NVIDIA`, HEAD 829188e969ff —
  `crates/victory-gpu/src/streamline.rs` (identity, latch, evaluate), `streamline/plan.rs`
  (constants, modes, presets), `streamline/fidelityfx.rs` (interpose, clamp, takeover),
  `scripts/get-nvidia-sdks.ps1` (fetcher pattern), `docs/dlss.md` (Reflex measurement,
  FG VRAM), `docs/upscaler-validation.md` (15/15 SR passes, RTX 5090, Streamline 2.14.16).
- AMD FSR 3.1 integration overview (create-descriptor struct order):
  GPUOpen FidelityFX documentation.
- Pink spec: `~/workspace/gta6/VICTORY_NVIDIA_TAKEAWAYS.md` (§0, §1.2, #33, #36).
- Forwarded deep research: `~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md`
  (Topic 2 + Sources) — the research the design-finalization hold waited for.
