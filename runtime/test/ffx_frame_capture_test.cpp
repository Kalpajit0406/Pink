// Host test for the ffxDispatch capture (Phase 5, FSR frame generation): the wrapper captures
// an upscale dispatch descriptor and forwards it to the real ffxDispatch, a non-upscale
// descriptor only advances the counters, and the latest/previous pair is the two most recent
// upscale frames. No DLL, no device, no title: the "real" dispatch is a fake.
//
// The layout guard below is the cross-check against the FidelityFX SDK 2.4.0 headers: the
// production header's DispatchDescUpscale must place `output` at byte 312 and be 432 bytes
// (Header 16 + commandList 8 + 7 Resources of 48 + the tail fields, natural alignment, no
// packing) — if a future edit moves a field, this fails here instead of the capture silently
// reading the wrong words out of the title's descriptor on the Dell.
#include <cstddef>
#include <cstdint>
#include <cstdio>

#include "../src/ffx_frame_capture.h"

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[test] ffx_frame_capture: FAIL: %s\n", what);
    }
}

leonida::ffx::DispatchDescUpscale make_upscale(void* color, void* depth, void* mv, void* output, bool reset) {
    leonida::ffx::DispatchDescUpscale desc{};
    desc.header.type = leonida::ffx::DISPATCH_DESC_TYPE_UPSCALE;
    desc.header.pNext = nullptr;
    desc.commandList = reinterpret_cast<void*>(0x1111);
    desc.color.resource = color;
    desc.color.description.width = 1280;
    desc.color.description.height = 720;
    desc.depth.resource = depth;
    desc.motionVectors.resource = mv;
    desc.output.resource = output;
    desc.jitterOffset = {0.25f, -0.5f};
    desc.motionVectorScale = {1.0f, 1.0f};
    desc.renderSize = {1280, 720};
    desc.upscaleSize = {1920, 1080};
    desc.enableSharpening = true;
    desc.sharpness = 0.5f;
    desc.frameTimeDelta = 16.7f;
    desc.preExposure = 1.0f;
    desc.reset = reset;
    desc.cameraNear = 0.1f;
    desc.cameraFar = 1000.0f;
    desc.cameraFovAngleVertical = 1.2f;
    desc.viewSpaceToMetersFactor = 1.0f;
    desc.flags = 0;
    return desc;
}

int fake_calls = 0;
const void* fake_last_context = nullptr;
const void* fake_last_desc = nullptr;
leonida::ffx::ReturnCode fake_real(leonida::ffx::Context* context, const leonida::ffx::Header* desc) {
    ++fake_calls;
    fake_last_context = context;
    fake_last_desc = desc;
    return leonida::ffx::RETURN_OK;
}

}  // namespace

int main() {
    // Layout guard: the production header must match the SDK 2.4.0 struct layout.
    static_assert(sizeof(leonida::ffx::Resource) == 48, "FfxApiResource is 48 bytes (8 + 32 + 4, padded)");
    static_assert(offsetof(leonida::ffx::DispatchDescUpscale, output) == 312, "output at byte 312");
    static_assert(sizeof(leonida::ffx::DispatchDescUpscale) == 432, "DispatchDescUpscale is 432 bytes");

    // 1. A local capture: one upscale dispatch records the frame and the counters.
    {
        leonida::FfxFrameCapture capture;
        check(!capture.has_latest() && !capture.has_previous(), "fresh capture has no frames");
        auto desc = make_upscale(reinterpret_cast<void*>(0x100), reinterpret_cast<void*>(0x200),
                                 reinterpret_cast<void*>(0x300), reinterpret_cast<void*>(0x400), false);
        capture.note_dispatch(&desc.header);
        leonida::FfxUpscaleFrame frame{};
        check(capture.has_latest() && capture.latest(frame), "latest present after one upscale dispatch");
        check(frame.color == reinterpret_cast<void*>(0x100) && frame.depth == reinterpret_cast<void*>(0x200) &&
                  frame.motion_vectors == reinterpret_cast<void*>(0x300) &&
                  frame.output == reinterpret_cast<void*>(0x400),
              "latest holds the four resource pointers");
        check(frame.render_width == 1280 && frame.render_height == 720 && frame.upscale_width == 1920 &&
                  frame.upscale_height == 1080,
              "latest holds the render/upscale sizes");
        check(frame.jitter_x == 0.25f && frame.jitter_y == -0.5f && frame.mv_scale_x == 1.0f &&
                  frame.mv_scale_y == 1.0f,
              "latest holds jitter and motion-vector scale");
        check(!frame.reset && frame.frame_time_delta_ms == 16.7f && frame.camera_near == 0.1f &&
                  frame.camera_far == 1000.0f && frame.camera_fov_angle_vertical == 1.2f,
              "latest holds reset/camera/frame-time");
        check(frame.sequence == 1, "first upscale dispatch is sequence 1");
        check(capture.dispatches() == 1 && capture.upscale_dispatches() == 1 && capture.other_dispatches() == 0,
              "counters after one upscale dispatch");
        check(!capture.previous(frame), "no previous frame after one dispatch");

        // 2. A second upscale dispatch (reset): previous is the first, latest is the second.
        auto desc2 = make_upscale(reinterpret_cast<void*>(0x500), reinterpret_cast<void*>(0x600),
                                  reinterpret_cast<void*>(0x700), reinterpret_cast<void*>(0x800), true);
        desc2.renderSize = {1280, 720};
        capture.note_dispatch(&desc2.header);
        leonida::FfxUpscaleFrame prev{};
        check(capture.has_previous() && capture.previous(prev), "previous present after two dispatches");
        check(prev.color == reinterpret_cast<void*>(0x100) && prev.sequence == 1, "previous is the first frame");
        check(capture.latest(frame) && frame.color == reinterpret_cast<void*>(0x500) && frame.reset &&
                  frame.sequence == 2,
              "latest is the second frame (reset)");
        check(capture.dispatches() == 2 && capture.upscale_dispatches() == 2, "counters after two dispatches");

        // 3. A non-upscale dispatch only advances the counters; the frames are untouched.
        leonida::ffx::Header other{};
        other.type = 0x9999;
        other.pNext = nullptr;
        capture.note_dispatch(&other);
        check(capture.dispatches() == 3 && capture.upscale_dispatches() == 2 && capture.other_dispatches() == 1 &&
                  capture.last_other_type() == 0x9999,
              "non-upscale dispatch counted, frames untouched");
        check(capture.latest(frame) && frame.sequence == 2, "latest still the second frame");

        // 4. A null descriptor is a no-op (no crash, no counters).
        capture.note_dispatch(nullptr);
        check(capture.dispatches() == 3, "null descriptor changes nothing");
    }

    // 5. The global wrapper: captures and forwards to the real dispatch.
    {
        leonida::ffx_frame_capture().reset();
        fake_calls = 0;
        fake_last_context = nullptr;
        fake_last_desc = nullptr;
        leonida::ffx_frame_capture().set_real_dispatch(&fake_real);
        auto desc = make_upscale(reinterpret_cast<void*>(0x100), reinterpret_cast<void*>(0x200),
                                 reinterpret_cast<void*>(0x300), reinterpret_cast<void*>(0x400), false);
        leonida::ffx::Context* ctx = reinterpret_cast<leonida::ffx::Context*>(0xABCD);
        const auto rc = leonida::ffx_dispatch_wrapper(ctx, &desc.header);
        check(rc == leonida::ffx::RETURN_OK, "wrapper returns the real dispatch's code");
        check(fake_calls == 1 && fake_last_context == ctx && fake_last_desc == &desc.header,
              "wrapper forwarded once, same context and descriptor");
        leonida::FfxUpscaleFrame frame{};
        check(leonida::ffx_frame_capture().latest(frame) && frame.sequence == 1 &&
                  frame.color == reinterpret_cast<void*>(0x100),
              "wrapper captured the dispatch");
        leonida::ffx_frame_capture().reset();
    }

    // 6. The wrapper with no real dispatch set: returns RETURN_ERROR, does not crash.
    {
        leonida::ffx_frame_capture().reset();
        auto desc = make_upscale(reinterpret_cast<void*>(0x100), nullptr, nullptr, nullptr, false);
        const auto rc = leonida::ffx_dispatch_wrapper(nullptr, &desc.header);
        check(rc == leonida::ffx::RETURN_ERROR, "wrapper without a real dispatch returns RETURN_ERROR");
        check(leonida::ffx_frame_capture().real_dispatch() == nullptr, "real dispatch is null after reset");
        leonida::ffx_frame_capture().reset();
    }

    if (failures) {
        std::fprintf(stderr, "[test] ffx_frame_capture: %d failure(s)\n", failures);
        return 1;
    }
    std::printf("[test] ffx_frame_capture: capture, forward, latest/previous, counters: ok\n");
    return 0;
}
