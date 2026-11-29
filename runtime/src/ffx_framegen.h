#pragma once
// FSR frame generation: the stage that turns two consecutive upscaled frames into a generated
// frame between them.
//
// SCAFFOLDING, not a working frame generator. What exists here is everything that can be
// decided and tested without the compiled shaders and the backend port: history readiness from
// the capture, the pressure gate, the counters the HUD shows, and the exact gate order a
// generated frame must pass. The interpolation itself — the 18-pass dispatch — is NOT
// implemented, and this file says so in every place it matters. `try_generate()` returns
// `ShadersMissing` once the other gates pass, until the backend registers compiled pipelines.
//
// The gate order is deliberate: history first (a generated frame from a stale or reset history
// is a wrong frame, not a skipped one), then pressure (a generated frame is never worth pushing
// a Critical machine over budget), then the movie gate (no generated frames during a cutscene),
// then shaders. A frame that fails any gate is SKIPPED, never approximated: the real frame presents on its own, and the next real frame is the next chance.
//
// Memory: the history the interpolation needs is ~60-90 MB of frame-sized buffers (the previous
// color/depth/motion-vector pair plus the optical-flow pyramid). That memory does NOT come from
// anywhere new: it must come OUT OF the existing budget (the proposal is arena 1024 -> ~950 MiB
// plus ring 128 -> 96 MiB, ~106 MB — see the report; NOT applied, the arena cut re-risks title
// windows). Until the backend allocates that history, the pressure gate IS the funding
// mechanism: FG runs only on Normal/Elevated, never Critical/OverBudget, so it cannot be the
// thing that tips the machine over. The backend port must allocate the history from the
// arena/ring cut and must not allocate when the tier is Critical.
//
// The capture this stage reads is leonida::ffx_frame_capture() (runtime/src/ffx_frame_capture.h),
// fed by the ffxDispatch hook in pe_loader.cpp. The stage never touches the FSR DLL itself.

#include <atomic>
#include <cstdint>

#include "ffx_frame_capture.h"
#include "fg_movie_gate.h"
#include "sotm_budget.h"

namespace leonida {

// The frame-generation stage. Owns no GPU resources and allocates nothing; it decides, counts,
// and (once the backend exists) drives the interpolation. One instance per process, on the
// present path — the counters are atomics because the HUD reads them from its own thread.
class FfxFramegen {
public:
    enum class Decision { Generate, NoHistory, Reset, Pressure, ShadersMissing, Movie };

    explicit FfxFramegen(FfxFrameCapture& capture = ffx_frame_capture()) : capture_(capture) {}

    FfxFramegen(const FfxFramegen&) = delete;
    FfxFramegen& operator=(const FfxFramegen&) = delete;

    // The history is usable when the capture holds two consecutive upscale dispatches and the
    // latest is not a reset. A reset frame has no valid previous frame (the title's own FSR
    // state was just rebuilt), so the pair is unusable even though both records exist.
    bool history_ready() const {
        FfxUpscaleFrame latest, previous;
        if (!capture_.latest(latest) || !capture_.previous(previous)) return false;
        if (latest.reset) return false;
        return latest.sequence == previous.sequence + 1;
    }

    // The gates, in order. ShadersMissing is the terminal state until the backend registers
    // compiled pipelines with set_shaders_ready(true) — or the FidelityFX SDK backend registers
    // its context with set_sdk_ready(true) (round 3, cluster D, #8: the SDK route replaces the
    // hand-written 18-pass backend, so either backend satisfies the gate). A stage that
    // returned Generate without either would be lying about the feature.
    Decision decide(sotm::PressureTier tier) const {
        FfxUpscaleFrame latest;
        if (!capture_.latest(latest)) return Decision::NoHistory;
        if (latest.reset) return Decision::Reset;
        if (!history_ready()) return Decision::NoHistory;
        if (tier == sotm::PressureTier::Critical || tier == sotm::PressureTier::OverBudget) return Decision::Pressure;
        // Round 3, cluster E: no generated frames while a movie/cutscene plays (LEONIDA_MOVIE_GATE=0
        // disables the gate). The presenter side (set_movie_playing) is NOT wired yet: no movie/cutscene
        // state exists in the presenter to call it from, so the gate reads "not playing" until that lands.
        if (!leonida::fg_movie_gate::should_generate_frames()) return Decision::Movie;
        if (!shaders_ready_.load(std::memory_order_relaxed) && !sdk_ready_.load(std::memory_order_relaxed))
            return Decision::ShadersMissing;
        return Decision::Generate;
    }

    // Decide and count. When the backend exists, the Generate arm runs the interpolation and
    // counts the generated frame; until then it is unreachable (shaders_ready_ is false).
    Decision try_generate(sotm::PressureTier tier) {
        const Decision decision = decide(tier);
        switch (decision) {
            case Decision::Generate: generated_.fetch_add(1, std::memory_order_relaxed); break;
            case Decision::NoHistory: skipped_no_history_.fetch_add(1, std::memory_order_relaxed); break;
            case Decision::Reset: skipped_reset_.fetch_add(1, std::memory_order_relaxed); break;
            case Decision::Pressure: skipped_pressure_.fetch_add(1, std::memory_order_relaxed); break;
            case Decision::Movie: skipped_movie_.fetch_add(1, std::memory_order_relaxed); break;
            case Decision::ShadersMissing: skipped_shaders_.fetch_add(1, std::memory_order_relaxed); break;
        }
        return decision;
    }

    // Called by the backend port once its pipelines are compiled and its history buffers are
    // allocated (from the existing budget — see the header comment). Until then false.
    void set_shaders_ready(bool ready) { shaders_ready_.store(ready, std::memory_order_relaxed); }
    bool shaders_ready() const { return shaders_ready_.load(std::memory_order_relaxed); }

    // Called by the SDK integration (runtime/src/fsr_fg.h, FsrFgSdk) once its FG context is
    // created and its first PrepareV2 inputs are valid. The FsrFgSdk instance itself is owned
    // by the presenter that wires the swapchain context, not by this stage — this flag is the
    // only coupling, so the stage never dispatches against a context it does not own. Until
    // the swapchain-context wiring exists, set_sdk_ready(true) is never called and the SDK
    // path stays off even with LEONIDA_FSR_FRAMEGEN=1. Defaults false.
    void set_sdk_ready(bool ready) { sdk_ready_.store(ready, std::memory_order_relaxed); }
    bool sdk_ready() const { return sdk_ready_.load(std::memory_order_relaxed); }

    struct Counters {
        std::uint64_t generated = 0;
        std::uint64_t skipped_no_history = 0;
        std::uint64_t skipped_reset = 0;
        std::uint64_t skipped_pressure = 0;
        std::uint64_t skipped_movie = 0;
        std::uint64_t skipped_shaders = 0;
    };

    Counters counters() const {
        Counters out;
        out.generated = generated_.load(std::memory_order_relaxed);
        out.skipped_no_history = skipped_no_history_.load(std::memory_order_relaxed);
        out.skipped_reset = skipped_reset_.load(std::memory_order_relaxed);
        out.skipped_pressure = skipped_pressure_.load(std::memory_order_relaxed);
        out.skipped_movie = skipped_movie_.load(std::memory_order_relaxed);
        out.skipped_shaders = skipped_shaders_.load(std::memory_order_relaxed);
        return out;
    }

    std::uint64_t skipped_total() const {
        const Counters c = counters();
        return c.skipped_no_history + c.skipped_reset + c.skipped_pressure + c.skipped_movie + c.skipped_shaders;
    }

private:
    FfxFrameCapture& capture_;
    std::atomic<bool> shaders_ready_{false};
    std::atomic<bool> sdk_ready_{false};  // round 3 #8: the SDK FG context is ready
    std::atomic<std::uint64_t> generated_{0};
    std::atomic<std::uint64_t> skipped_no_history_{0};
    std::atomic<std::uint64_t> skipped_reset_{0};
    std::atomic<std::uint64_t> skipped_pressure_{0};
    std::atomic<std::uint64_t> skipped_movie_{0};
    std::atomic<std::uint64_t> skipped_shaders_{0};
};

// The production instance, one per process even across TUs (same pattern as ffx_frame_capture()).
inline FfxFramegen& ffx_framegen() {
    static FfxFramegen instance;
    return instance;
}

}  // namespace leonida

// ---------------------------------------------------------------------------
// REMAINING WORK — the interpolation itself (not implemented, not faked)
// ---------------------------------------------------------------------------
// The backend port must follow these SDK files (FidelityFX SDK 2.4.0, commit 7539ae8,
// vendored shaders in runtime/shaders/ffx/):
//
//   Dispatch order — Kits/FidelityFX/framegeneration/fsr3/internal/ffx_frameinterpolation.cpp,
//   ffxFrameInterpolationDispatch() (line ~995). Per generated frame, in order:
//     1. pipelineFiSetup (setup pass, render size)
//     2. Data preparation, only when no reset was triggered:
//        pipelineFiReconstructPreviousDepth, pipelineFiGameMotionVectorField, the
//        game-vector-field inpainting pyramid (SPD downsample chain),
//        pipelineFiOpticalFlowVectorField, pipelineFiDisocclusionMask
//     3. pipelineFiScfi — the interpolation itself, at display size
//     4. The inpainting pyramid (SPD downsample + pipelineInpaintingPyramid)
//     5. pipelineInpainting (display size)
//     6. The game-vector-field inpainting pyramid again
//     7. pipelineDebugView (debug view only)
//     8. Store the current buffer (the history swap for the next frame)
//   Optical flow runs inside that dispatch —
//   Kits/FidelityFX/framegeneration/fsr3/internal/ffx_opticalflow.cpp, in order:
//   pipelinePrepareLuma, pipelineComputeLuminancePyramid, pipelineGenerateSCDHistogram,
//   pipelineComputeSCDDivergence, pipelineComputeOpticalFlowAdvancedV5,
//   pipelineFilterOpticalFlowV5, pipelineScaleOpticalFlowAdvancedV5.
//
//   Resource table — Kits/FidelityFX/framegeneration/fsr3/include/gpu/frameinterpolation/
//   ffx_frameinterpolation_resources.h (the history buffers, the optical-flow pyramid, the
//   inpainting pyramid) and .../opticalflow/ffx_opticalflow_resources.h. The history must be
//   allocated from the existing budget (see the header comment), not on top of it.
//
//   Pipeline creation — ffx_frameinterpolation.cpp, createPipeline() (~line 297): the
//   permutation flags come from getPipelinePermutationFlags() (FP16 support, wave64,
//   LUT use) and the shader comes from frameInterpolationGetPermutationBlobByIndex().
//   The port creates VkPipelines from the vendored SPIR-V (target ffx_shaders_spv) with
//   the same permutation logic, against the runtime's own Vulkan device — do not copy
//   the SDK's Vulkan backend (FrameInterpolationSwapchainVK.*) wholesale; it wraps a
//   swapchain the runtime does not own.
//
//   Present — the generated frame has no pacer token. The decided insertion is a plain
//   Vulkan present of the interpolated image through presenter_->present_planes
//   (runtime/src/vulkan_present.h:369), below the token layer: it just presents an image
//   on the next vblank and FIFO queues it. The pacer does not need to know; the HUD
//   counts real vs generated presents separately (TitleHud::note_framegen).
//
//   HUD — TitleHud::note_framegen(bool generated) is the counter channel; the present
//   path calls it for every generated frame and every skipped one, and the title bar
//   shows "FG <generated>/<skipped>".
//
// Do NOT write the dispatch sequence from memory: read ffxFrameInterpolationDispatch()
// and the resource headers, and port them pass by pass. The shaders compile on the Dell
// (target ffx_shaders_spv); the backend cannot be verified on this Linux VM (no DXC,
// no Vulkan device, no FSR DLL here), so the Dell build + a run with the hook installed
// is the verification for every step of it.
