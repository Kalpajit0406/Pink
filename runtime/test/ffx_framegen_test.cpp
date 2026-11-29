// Host test for the FSR frame-generation stage (runtime/src/ffx_framegen.h): the gate order
// (history -> reset -> pressure -> shaders) and the counters. The interpolation itself is not
// implemented (see the "remaining work" section in ffx_framegen.h), so the test asserts the
// gating decisions, never a generated frame. No DLL, no device, no DXC: the capture is fed by a
// fake real dispatch, exactly like ffx_frame_capture_test.cpp.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/ffx_framegen.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace {

using namespace leonida;
using namespace leonida::ffx;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

ReturnCode fake_real(Context* /*context*/, const Header* /*desc*/) { return RETURN_OK; }

DispatchDescUpscale make_desc(void* color, void* output, bool reset, std::uint64_t /*seq*/) {
    DispatchDescUpscale dd{};
    dd.header.type = DISPATCH_DESC_TYPE_UPSCALE;
    dd.color.resource = color;
    dd.color.description.width = 1280;
    dd.color.description.height = 720;
    dd.depth.resource = reinterpret_cast<void*>(0x3000);
    dd.motionVectors.resource = reinterpret_cast<void*>(0x4000);
    dd.output.resource = output;
    dd.output.description.width = 1920;
    dd.output.description.height = 1080;
    dd.renderSize = {1280, 720};
    dd.upscaleSize = {1920, 1080};
    dd.reset = reset;
    dd.frameTimeDelta = 16.7f;
    return dd;
}

void dispatch_upscale(FfxFrameCapture& capture, void* color, void* output, bool reset = false) {
    Context* ctx = reinterpret_cast<Context*>(0xABCD);
    DispatchDescUpscale dd = make_desc(color, output, reset, 0);
    const ReturnCode rc = capture.dispatch(ctx, &dd.header);
    check(rc == RETURN_OK, "dispatch returns RETURN_OK");
}

}  // namespace

int main() {
    FfxFrameCapture capture;
    capture.set_real_dispatch(&fake_real);
    FfxFramegen stage(capture);

    // (1) Empty capture: no history at all.
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::NoHistory, "empty: NoHistory");
    check(stage.try_generate(sotm::PressureTier::Normal) == FfxFramegen::Decision::NoHistory,
          "empty: try_generate NoHistory");
    check(!stage.history_ready(), "empty: history not ready");

    // (2) One upscale dispatch: a latest with no previous is not a pair.
    dispatch_upscale(capture, reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000));
    check(!stage.history_ready(), "one frame: history not ready");
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::NoHistory, "one frame: NoHistory");

    // (3) Two consecutive dispatches: the gates pass, but there are no compiled shaders.
    dispatch_upscale(capture, reinterpret_cast<void*>(0x1001), reinterpret_cast<void*>(0x2001));
    check(stage.history_ready(), "two frames: history ready");
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::ShadersMissing,
          "two frames: ShadersMissing");
    check(stage.decide(sotm::PressureTier::Elevated) == FfxFramegen::Decision::ShadersMissing,
          "two frames + Elevated: ShadersMissing (pressure gate passes)");

    // (4) Pressure: the same history under Critical / OverBudget is skipped, not generated.
    check(stage.decide(sotm::PressureTier::Critical) == FfxFramegen::Decision::Pressure,
          "two frames + Critical: Pressure");
    check(stage.decide(sotm::PressureTier::OverBudget) == FfxFramegen::Decision::Pressure,
          "two frames + OverBudget: Pressure");

    // (5) A reset latest poisons the pair even though both records exist.
    dispatch_upscale(capture, reinterpret_cast<void*>(0x1002), reinterpret_cast<void*>(0x2002),
                     /*reset=*/true);
    check(!stage.history_ready(), "reset latest: history not ready");
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::Reset, "reset latest: Reset");

    // (6) A non-upscale dispatch between two upscales does not break the pair: it advances no
    // sequence, so the two upscales stay consecutive.
    {
        Header other{};
        other.type = 0x9999;
        Context* ctx = reinterpret_cast<Context*>(0xABCD);
        capture.dispatch(ctx, &other);
    }
    dispatch_upscale(capture, reinterpret_cast<void*>(0x1003), reinterpret_cast<void*>(0x2003));
    check(stage.history_ready(), "other dispatch between upscales: history still ready");
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::ShadersMissing,
          "other dispatch between upscales: ShadersMissing");

    // (7) With compiled pipelines registered, the same history generates.
    stage.set_shaders_ready(true);
    check(stage.shaders_ready(), "set_shaders_ready sticks");
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::Generate,
          "shaders ready: Generate");
    check(stage.decide(sotm::PressureTier::Critical) == FfxFramegen::Decision::Pressure,
          "shaders ready + Critical: still Pressure (pressure beats shaders)");
    stage.set_shaders_ready(false);
    check(stage.decide(sotm::PressureTier::Normal) == FfxFramegen::Decision::ShadersMissing,
          "shaders unregistered: back to ShadersMissing");

    // (8) Counters: one of each decision, then the totals.
    {
        FfxFrameCapture c2;
        c2.set_real_dispatch(&fake_real);
        FfxFramegen s2(c2);
        s2.try_generate(sotm::PressureTier::Normal);  // NoHistory
        dispatch_upscale(c2, reinterpret_cast<void*>(0x1000), reinterpret_cast<void*>(0x2000));
        s2.try_generate(sotm::PressureTier::Normal);  // NoHistory (one frame)
        dispatch_upscale(c2, reinterpret_cast<void*>(0x1001), reinterpret_cast<void*>(0x2001));
        s2.try_generate(sotm::PressureTier::Critical);  // Pressure
        s2.try_generate(sotm::PressureTier::Normal);    // ShadersMissing
        dispatch_upscale(c2, reinterpret_cast<void*>(0x1002), reinterpret_cast<void*>(0x2002),
                         /*reset=*/true);
        s2.try_generate(sotm::PressureTier::Normal);  // Reset
        s2.set_shaders_ready(true);
        dispatch_upscale(c2, reinterpret_cast<void*>(0x1003), reinterpret_cast<void*>(0x2003));
        s2.try_generate(sotm::PressureTier::Normal);  // Generate
        const FfxFramegen::Counters counts = s2.counters();
        check(counts.skipped_no_history == 2, "counters: skipped_no_history == 2");
        check(counts.skipped_pressure == 1, "counters: skipped_pressure == 1");
        check(counts.skipped_shaders == 1, "counters: skipped_shaders == 1");
        check(counts.skipped_reset == 1, "counters: skipped_reset == 1");
        check(counts.generated == 1, "counters: generated == 1");
        check(s2.skipped_total() == 5, "counters: skipped_total == 5");
    }

    if (failures) {
        std::fprintf(stderr, "ffx_framegen_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] ffx_framegen: gate order, pressure, reset, counters: ok\n");
    return EXIT_SUCCESS;
}
