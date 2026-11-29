// Host test for the DLSS SR evaluate path (runtime/src/dlss_sr.h): the
// NGX failure latch, the per-dispatch decision gate order, the backend
// seam, and the operational-details constants. No SDK, no DLLs, no GPU.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_sr.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {

using namespace leonida;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

DlssSrDecision decide_all(bool requested, bool loader, bool identity, bool adapter,
                          bool backend, bool given_up, bool mode,
                          DlssSrDecisionReason& reason) {
    DlssSrFailureLatch latch;
    if (given_up) {
        for (int i = 0; i < 100; ++i) latch.record_evaluation(false);
    }
    return dlss_sr_decide(requested, loader, identity, adapter, backend, latch, mode, reason);
}

}  // namespace

int main() {
    DlssSrDecisionReason reason = DlssSrDecisionReason::Ready;

    // (1) The failure latch: 90 failures at >=90% trips it; fewer, or a
    // lower rate, does not.
    DlssSrFailureLatch latch;
    for (int i = 0; i < 89; ++i) latch.record_evaluation(false);
    check(!latch.given_up(), "89 failures: not given up");
    check(latch.failed() == 89 && latch.evaluated() == 89, "latch counts");
    latch.record_evaluation(false);
    check(latch.given_up(), "90 failures at 100%: given up");
    check(latch.failed() == 90 && latch.evaluated() == 90, "latch counts at trip");
    // 90 failures out of 180 evaluations is 50%: not given up. The latch
    // is checked on each failure against the counters at that moment
    // (fork streamline.rs dlss_failing), so the failures must be
    // interleaved with successes — 90 failures in a row trips it at the
    // 90th, whatever comes after.
    DlssSrFailureLatch mixed;
    for (int i = 0; i < 90; ++i) {
        mixed.record_evaluation(false);
        mixed.record_evaluation(true);
    }
    check(!mixed.given_up(), "90 failures at 50%: not given up");
    check(mixed.failed() == 90 && mixed.evaluated() == 180, "mixed latch counts");
    // 90 failures out of 100 is 90%: trips exactly at the boundary.
    DlssSrFailureLatch boundary;
    for (int i = 0; i < 10; ++i) boundary.record_evaluation(true);
    for (int i = 0; i < 90; ++i) boundary.record_evaluation(false);
    check(boundary.given_up(), "90 failures at exactly 90%: given up");
    // A tripped latch stays tripped; reset clears it.
    boundary.record_evaluation(true);
    check(boundary.given_up(), "tripped latch stays tripped");
    boundary.reset();
    check(!boundary.given_up() && boundary.failed() == 0 && boundary.evaluated() == 0,
          "reset clears the latch");

    // (2) The decision gate order: each failing gate forwards to FSR4
    // with its own reason; all gates passing takes DLSS.
    check(decide_all(false, true, true, true, true, false, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "disabled: FSR4");
    check(reason == DlssSrDecisionReason::Disabled, "disabled: reason Disabled");
    check(decide_all(true, false, true, true, true, false, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "loader missing: FSR4");
    check(reason == DlssSrDecisionReason::StreamlineMissing, "loader missing: reason");
    check(decide_all(true, true, false, true, true, false, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "no identity: FSR4");
    check(reason == DlssSrDecisionReason::NoNgxIdentity, "no identity: reason");
    check(decide_all(true, true, true, false, true, false, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "adapter unsupported: FSR4");
    check(reason == DlssSrDecisionReason::AdapterUnsupported, "adapter unsupported: reason");
    check(decide_all(true, true, true, true, false, false, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "backend not wired: FSR4");
    check(reason == DlssSrDecisionReason::BackendNotWired, "backend not wired: reason");
    check(decide_all(true, true, true, true, true, true, true, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "latch tripped: FSR4");
    check(reason == DlssSrDecisionReason::NgxGivenUp, "latch tripped: reason");
    check(decide_all(true, true, true, true, true, false, false, reason) ==
              DlssSrDecision::ForwardToFsr4,
          "no mode: FSR4");
    check(reason == DlssSrDecisionReason::NoModeForRenderSize, "no mode: reason");
    check(decide_all(true, true, true, true, true, false, true, reason) ==
              DlssSrDecision::TakeDlss,
          "all gates pass: DLSS");
    check(reason == DlssSrDecisionReason::Ready, "all gates pass: reason Ready");
    check(std::strstr(dlss_sr_decision_reason_text(DlssSrDecisionReason::NgxGivenUp), "given up") !=
              nullptr,
          "reason text names the give-up");

    // (3) The backend seam: empty is not ready; all twelve pointers is.
    DlssSrBackend empty;
    check(!dlss_sr_backend_ready(empty), "empty backend is not ready");
    DlssSrBackend full;
    void* p = reinterpret_cast<void*>(0x1000);
    full.sl_init = p;
    full.sl_shutdown = p;
    full.sl_is_feature_supported = p;
    full.sl_set_vulkan_info = p;
    full.sl_get_feature_function = p;
    full.sl_set_tag_for_frame = p;
    full.sl_set_constants = p;
    full.sl_dlss_get_optimal_settings = p;
    full.sl_dlss_set_options = p;
    full.sl_dlss_get_state = p;
    full.sl_evaluate_feature = p;
    full.sl_get_new_frame_token = p;
    check(dlss_sr_backend_ready(full), "full backend is ready");
    full.sl_evaluate_feature = nullptr;
    check(!dlss_sr_backend_ready(full), "one missing pointer is not ready");

    // (4) Operational details: FG VRAM funding, Reflex, present wiring.
    check(kDlssFgVramMb1440p == 489, "FG VRAM at 1440p is 489 MB (guide table)");
    check(kDlssFgVramMb1080p == 272, "FG VRAM at 1080p is 272 MB (guide table)");
    check(kDlssFgVramMb4k == 725, "FG VRAM at 4K is 725 MB (guide table)");
    check(kDlssFgVramMb720pEstimateMin == 200 && kDlssFgVramMb720pEstimateMax == 250,
          "FG VRAM at 720p is a 200-250 MB estimate, not a guide figure");
    check(!dlss_sr_reflex_sleep_called(), "slReflexSleep is not called");
    check(std::strcmp(dlss_present_wiring_name(DlssPresentWiring::NotWired), "not wired") == 0,
          "present wiring name");
    // Buffer-type values, verified against sl_core_types.h (the guide's
    // kBufferTypeMvec name does not exist in the headers — see dlss_sr.h).
    check(kSlBufferDepth == 0 && kSlBufferMotionVectors == 1 &&
              kSlBufferScalingInputColor == 3 && kSlBufferScalingOutputColor == 4 &&
              kSlBufferExposure == 13,
          "buffer-type values match sl_core_types.h");
    check(kSlLifecycleOnlyValidNow == 0 && kSlLifecycleValidUntilPresent == 1 &&
              kSlLifecycleValidUntilEvaluate == 2,
          "lifecycle values match sl_core_types.h");

    // (5) The Vulkan handover: all three handles, or it is incomplete.
    DlssSrVulkanHandover handover;
    check(!dlss_sr_handover_complete(handover), "empty handover is incomplete");
    handover.device = p;
    handover.instance = p;
    check(!dlss_sr_handover_complete(handover), "two handles is incomplete");
    handover.physical_device = p;
    check(dlss_sr_handover_complete(handover), "three handles is complete");

    if (failures) {
        std::fprintf(stderr, "dlss_sr_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_sr: latch, decision gates, backend seam, FG VRAM: ok\n");
    return EXIT_SUCCESS;
}
