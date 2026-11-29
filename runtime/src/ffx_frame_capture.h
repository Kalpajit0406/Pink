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
        latest_.sequence = ++upscale_dispatches_;
        has_latest_ = true;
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
