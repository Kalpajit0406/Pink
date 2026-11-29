// The ffxDispatch hook's capture side (Phase 5, FSR frame generation).
//
// The title calls the FSR DLL's ffxDispatch export directly; the runtime otherwise only ever
// sees opaque compute dispatches (a pipeline id + 32 root dwords), so the named frame-generation
// inputs (color/depth/motion-vectors/output, render/upscale sizes, jitter, reset, camera) exist
// in exactly one place: the dispatch descriptor the title hands to ffxDispatch. The loader
// patches the caller's import address table (IAT) at load time (pe_loader.cpp,
// maybe_hook_ffx_dispatch, same pattern as the patch_xbox_* functions) so that IAT slot resolves
// to ffx_dispatch_wrapper below, which captures the descriptor and forwards to the real
// ffxDispatch. (NOT the DLL's export table: EAT entries are RVAs relative to the DLL's own
// base, and the wrapper lives in gta6rt's image — a foreign address cannot be written as an
// RVA into the DLL's EAT. Review F7 corrected this comment.)
//
// What this file does NOT do: interpolate anything. The interpolation needs the FidelityFX
// frame-interpolation + optical-flow passes (HLSL, compiled to SPIR-V with DXC on the Dell —
// see runtime/shaders/ffx/ and the FG stage in ffx_framegen.h); until those pipelines exist
// the capture is the whole feature, and it is also the diagnostic that settles whether the
// title's FSR4 dispatches even happen, at what sizes, and whether reset fires.
//
// Threading: the wrapper runs on the title's render thread (wherever the title calls
// ffxDispatch); readers (the FG stage, the HUD) run on the present thread. One mutex guards the
// records; the copy is ~200 bytes, the lock uncontended in practice. Nothing here allocates.
// The resource pointers are stored as void* (ID3D12Resource*): the FG stage resolves them to
// ResourceIds via rt::d3d12::resource_id() at use time, where a freed backing resolves to
// nothing and FG skips the frame.
#pragma once

#include <array>
#include <cstdint>
#include <mutex>

#include "ffx_api.h"

namespace leonida {

// One upscale dispatch, as the title described it. The resource pointers are the title's
// ID3D12Resource* values (the FSR DLL's backend resolves them through the proxied device);
// `sequence` counts upscale dispatches (1-based), so the FG stage can tell a repeated record
// from a new frame.
struct FfxUpscaleFrame {
    void* color = nullptr;
    void* depth = nullptr;
    void* motion_vectors = nullptr;
    void* output = nullptr;
    std::uint32_t render_width = 0;
    std::uint32_t render_height = 0;
    std::uint32_t upscale_width = 0;
    std::uint32_t upscale_height = 0;
    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    bool reset = false;
    float frame_time_delta_ms = 0.0f;
    float camera_near = 0.0f;
    float camera_far = 0.0f;
    float camera_fov_angle_vertical = 0.0f;
    // Round 3 (#8): the title camera vectors, REQUIRED by
    // ffxDispatchDescFrameGenerationPrepareV2 (GPUOpen: "Failing to specify
    // these fields or providing incorrect/low-precision values may result in
    // incorrect rendering"). The upscale dispatch does NOT carry them — they
    // come from a separate feed (note_camera(), below), recorded alongside
    // the latest upscale frame. `camera_valid` is false until the feed has
    // supplied non-zero vectors; the SDK FG stage refuses to dispatch
    // PrepareV2 while it is false. The vectors are in the title's world
    // space, same units as the depth buffer's view-space conversion.
    bool camera_valid = false;
    std::array<float, 3> camera_position{};
    std::array<float, 3> camera_up{};
    std::array<float, 3> camera_right{};
    std::array<float, 3> camera_forward{};
    std::uint64_t sequence = 0;
};

// The capture: the latest upscale frame, the one before it (the pair frame generation
// interpolates between), and counters. Constructible directly for tests; production uses the
// single global from ffx_frame_capture().
class FfxFrameCapture {
public:
    // The real ffxDispatch, saved by the loader patch before the export is overwritten. Null
    // until set: dispatch() then returns RETURN_ERROR instead of calling through a null pointer.
    void set_real_dispatch(ffx::PfnDispatch real) {
        std::lock_guard lock(mutex_);
        real_ = real;
    }
    ffx::PfnDispatch real_dispatch() const {
        std::lock_guard lock(mutex_);
        return real_;
    }

    // Captures the descriptor (when it is an upscale dispatch) and forwards to the real
    // ffxDispatch. A null desc is forwarded without capture (the real function decides what
    // that means — faithful forwarding, not a behaviour change).
    ffx::ReturnCode dispatch(ffx::Context* context, const ffx::Header* desc) {
        if (desc) note_dispatch(desc);
        ffx::PfnDispatch real = nullptr;
        {
            std::lock_guard lock(mutex_);
            real = real_;
        }
        if (!real) return ffx::RETURN_ERROR;
        return real(context, desc);
    }

    // Records one dispatch descriptor. Null-safe. Only DISPATCH_DESC_TYPE_UPSCALE produces a
    // frame record (previous = latest, latest = new); every other type only advances the
    // counters, so an unexpected dispatch kind cannot poison the history.
    void note_dispatch(const ffx::Header* desc) {
        if (!desc) return;
        std::lock_guard lock(mutex_);
        ++dispatches_;
        if (desc->type != ffx::DISPATCH_DESC_TYPE_UPSCALE) {
            ++other_dispatches_;
            last_other_type_ = desc->type;
            return;
        }
        const auto* upscale = reinterpret_cast<const ffx::DispatchDescUpscale*>(desc);
        previous_ = latest_;
        has_previous_ = has_latest_;
        latest_.color = upscale->color.resource;
        latest_.depth = upscale->depth.resource;
        latest_.motion_vectors = upscale->motionVectors.resource;
        latest_.output = upscale->output.resource;
        latest_.render_width = upscale->renderSize.width;
        latest_.render_height = upscale->renderSize.height;
        latest_.upscale_width = upscale->upscaleSize.width;
        latest_.upscale_height = upscale->upscaleSize.height;
        latest_.jitter_x = upscale->jitterOffset.x;
        latest_.jitter_y = upscale->jitterOffset.y;
        latest_.mv_scale_x = upscale->motionVectorScale.x;
        latest_.mv_scale_y = upscale->motionVectorScale.y;
        latest_.reset = upscale->reset;
        latest_.frame_time_delta_ms = upscale->frameTimeDelta;
        latest_.camera_near = upscale->cameraNear;
        latest_.camera_far = upscale->cameraFar;
        latest_.camera_fov_angle_vertical = upscale->cameraFovAngleVertical;
        // The camera feed's latest vectors, recorded with the frame. The
        // feed updates between dispatches; the vectors are copied at the
        // upscale dispatch so a frame and its camera cannot drift apart.
        latest_.camera_valid = pending_camera_valid_;
        latest_.camera_position = pending_camera_position_;
        latest_.camera_up = pending_camera_up_;
        latest_.camera_right = pending_camera_right_;
        latest_.camera_forward = pending_camera_forward_;
        latest_.sequence = ++upscale_dispatches_;
        has_latest_ = true;
    }

    // Records the title camera vectors for the NEXT upscale frame (round 3,
    // #8). Called by the camera feed — the wiring that reads the title's
    // camera (a live readout, not in this file) — once per frame, before the
    // upscale dispatch. All-zero vectors are refused (they would poison the
    // record: PrepareV2 with a zero camera is worse than no camera). Until
    // any feed exists, camera_valid stays false and the SDK FG stage stays
    // off — that is the wiring gap, not a bug in the capture.
    void note_camera(const std::array<float, 3>& position, const std::array<float, 3>& up,
                     const std::array<float, 3>& right, const std::array<float, 3>& forward) {
        if (position == std::array<float, 3>{} && up == std::array<float, 3>{} &&
            right == std::array<float, 3>{} && forward == std::array<float, 3>{})
            return;
        std::lock_guard lock(mutex_);
        pending_camera_position_ = position;
        pending_camera_up_ = up;
        pending_camera_right_ = right;
        pending_camera_forward_ = forward;
        pending_camera_valid_ = true;
    }

    bool latest(FfxUpscaleFrame& out) const {
        std::lock_guard lock(mutex_);
        if (!has_latest_) return false;
        out = latest_;
        return true;
    }
    bool previous(FfxUpscaleFrame& out) const {
        std::lock_guard lock(mutex_);
        if (!has_previous_) return false;
        out = previous_;
        return true;
    }
    bool has_latest() const {
        std::lock_guard lock(mutex_);
        return has_latest_;
    }
    bool has_previous() const {
        std::lock_guard lock(mutex_);
        return has_previous_;
    }
    std::uint64_t dispatches() const {
        std::lock_guard lock(mutex_);
        return dispatches_;
    }
    std::uint64_t upscale_dispatches() const {
        std::lock_guard lock(mutex_);
        return upscale_dispatches_;
    }
    std::uint64_t other_dispatches() const {
        std::lock_guard lock(mutex_);
        return other_dispatches_;
    }
    ffx::StructType last_other_type() const {
        std::lock_guard lock(mutex_);
        return last_other_type_;
    }

    // Tests only: clears the records and counters (and the real pointer) to a fresh state.
    void reset() {
        std::lock_guard lock(mutex_);
        latest_ = FfxUpscaleFrame{};
        previous_ = FfxUpscaleFrame{};
        has_latest_ = false;
        has_previous_ = false;
        dispatches_ = 0;
        upscale_dispatches_ = 0;
        other_dispatches_ = 0;
        last_other_type_ = 0;
        real_ = nullptr;
        pending_camera_valid_ = false;
        pending_camera_position_ = {};
        pending_camera_up_ = {};
        pending_camera_right_ = {};
        pending_camera_forward_ = {};
    }

private:
    mutable std::mutex mutex_;
    FfxUpscaleFrame latest_{};
    FfxUpscaleFrame previous_{};
    bool has_latest_ = false;
    bool has_previous_ = false;
    std::uint64_t dispatches_ = 0;
    std::uint64_t upscale_dispatches_ = 0;
    std::uint64_t other_dispatches_ = 0;
    ffx::StructType last_other_type_ = 0;
    ffx::PfnDispatch real_ = nullptr;
    // Round 3 (#8): the camera feed's latest vectors, copied into the next
    // upscale frame by note_dispatch(). See note_camera().
    bool pending_camera_valid_ = false;
    std::array<float, 3> pending_camera_position_{};
    std::array<float, 3> pending_camera_up_{};
    std::array<float, 3> pending_camera_right_{};
    std::array<float, 3> pending_camera_forward_{};
};

// The production capture instance (one per process; the inline function-local static is a
// single instance even when several translation units include this header).
inline FfxFrameCapture& ffx_frame_capture() {
    static FfxFrameCapture capture;
    return capture;
}

// The wrapper the loader writes into the caller's IAT slot for ffxDispatch (review F7: not
// the DLL's export table — see the header comment above). Same
// signature as the DLL's export (x64: the first two arguments in rcx/rdx, the standard
// calling convention — a free C++ function matches the C export). Captures, then forwards.
inline ffx::ReturnCode ffx_dispatch_wrapper(ffx::Context* context, const ffx::Header* desc) {
    return ffx_frame_capture().dispatch(context, desc);
}

}  // namespace leonida
