# FSR frame-generation shaders (vendored)

The HLSL sources for AMD FidelityFX Super Resolution 3 frame generation
(frame interpolation + optical flow + SPD), vendored verbatim from the
FidelityFX SDK so the runtime can compile its own frame-generation pipelines
instead of depending on the title's shipped FSR DLL for them.

- Source: https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK
- Version: AMD FSR SDK 2.4.0, commit `7539ae8`
- License: MIT — every file below carries AMD's MIT header verbatim; do not
  strip it. (The SDK's `3rdpartynotice.md` lists no additional terms for
  these files.)
- Files: 52 — 20 `.hlsl` passes + 25 GPU headers + 7 `api/internal/gpu`
  support headers.

## Layout (mirrors the SDK, so the `#include`s resolve unchanged)

```
runtime/shaders/ffx/
  api/internal/gpu/ffx_core*.h        # ffx_core.h + the 6 siblings it pulls in
  framegeneration/fsr3/include/gpu/
    frameinterpolation/*.h            # 14 headers (pass bodies, resources)
    opticalflow/*.h                   # 10 headers
    spd/ffx_spd.h                     # single-pass downsampler
  framegeneration/fsr3/internal/shaders/*.hlsl   # 20 passes
```

The `.hlsl` files include `frameinterpolation/...` and `opticalflow/...`
relative to `framegeneration/fsr3/include/gpu` (pass that directory as
DXC's `-I`), and the GPU headers include
`../../../../../api/internal/gpu/ffx_core.h` relative to their own location
— which lands on `runtime/shaders/ffx/api/internal/gpu/ffx_core.h` because
the SDK-relative structure is preserved. Do not flatten the tree: the
relative include breaks.

One include is deliberately unresolved: `ffx_core.h` includes
`ffx_core_glsl.h` under `#if defined(FFX_GLSL) && defined(FFX_GPU)`, and
that file does not exist in the SDK (the SDK ships HLSL only). The DXC
build defines `FFX_HLSL` + `FFX_GPU`, never `FFX_GLSL`, so the include is
never taken. If a future SDK ships the GLSL file, vendor it the same way.

## The passes (20)

Optical flow (7): `ffx_opticalflow_prepare_luma_pass`,
`ffx_opticalflow_compute_luminance_pyramid_pass`,
`ffx_opticalflow_generate_scd_histogram_pass`,
`ffx_opticalflow_compute_scd_divergence_pass`,
`ffx_opticalflow_compute_optical_flow_advanced_pass_v5`,
`ffx_opticalflow_scale_optical_flow_advanced_pass_v5`,
`ffx_opticalflow_filter_optical_flow_pass_v5`.

Frame interpolation (11): `ffx_frameinterpolation_setup_pass`,
`ffx_frameinterpolation_reconstruct_previous_depth_pass`,
`ffx_frameinterpolation_game_motion_vector_field_pass`,
`ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass`,
`ffx_frameinterpolation_optical_flow_vector_field_pass`,
`ffx_frameinterpolation_disocclusion_mask_pass`,
`ffx_frameinterpolation_reconstruct_and_dilate_pass`,
`ffx_frameinterpolation_compute_inpainting_pyramid_pass`,
`ffx_frameinterpolation_inpainting_pass`,
`ffx_frameinterpolation_pass` (the interpolation itself),
`ffx_frameinterpolation_debug_view_pass` (debug view only).

Swapchain helpers (2, vertex/pixel, not compute):
`FrameInterpolationSwapchainUiComposition`,
`FrameInterpolationSwapchainDebugPacing`.

All 18 compute passes use the entry point `CS` (`void CS(...)`); the two
swapchain helpers use `mainVS` / `mainPS`. Shader model is `cs_6_0`
(`vs_6_0` / `ps_6_0` for the helpers): the sources use SM 6.0 quad
intrinsics (`QuadReadAcrossX/Y` in `ffx_spd.h`) and no SM 6.6+ feature was
found in the tree. DXC fails loudly if a shader needs a higher model, so a
wrong model fails at build time, not at runtime.

## Building

`runtime/CMakeLists.txt` (the FSR frame-generation section, same
`find_program` pattern as the glslangValidator blocks) finds `dxc` and, when
present, defines the opt-in target `ffx_shaders_spv`:

```
cmake --build . --target ffx_shaders_spv
```

which compiles every pass to `${CMAKE_CURRENT_BINARY_DIR}/ffx_spv/*.spv`.
The target is NOT part of the default build, so a machine without DXC (this
Linux VM has none) builds exactly as before and configure prints a clear
`dxc not found` status line instead of failing. Nothing consumes the
`.spv` files yet: the backend that creates the pipelines from them (the
dispatch sequence, resource table, and present hook) is the remaining
frame-generation work — see `runtime/src/ffx_framegen.h`, which documents
the exact SDK files the port must follow.

## What is NOT vendored (deliberately)

The backend C++ that runs these shaders — `ffx_frameinterpolation.cpp`,
`ffx_opticalflow.cpp`, `ffx_provider_fsr3framegeneration.cpp` and the
Vulkan swapchain integration (`FrameInterpolationSwapchainVK.*`) — is NOT
here. That is a port job (several thousand lines, written against the
runtime's own Vulkan device and present path), not a copy job, and it cannot
be verified on a machine without DXC, a Vulkan device, and the title's FSR
DLL. Do not copy it in and call the feature done; see `ffx_framegen.h`.
