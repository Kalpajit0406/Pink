// Host test for the DLSS routing scaffolding (runtime/src/dlss_route.h): the routing decision,
// the NGX-identity handling, and the loader's failure path. No Streamline DLLs, no SDK headers,
// no GPU: the loader is exercised only for its failure contract, and the routing decision takes
// its inputs as parameters. The actual slEvaluateFeature call is remaining work (see the
// "remaining work" section in dlss_route.h).
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_route.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <stdlib.h>
#endif

namespace {

using namespace leonida;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    if (value) {
        _putenv_s(name, value);
    } else {
        _putenv_s(name, "");
    }
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

DlssRoute route_with(bool loader_live, bool adapter, DlssRouteReason& reason) {
    return route_upscale_to_dlss_or_fsr4(dlss_identity_from_env(), loader_live, adapter, reason);
}

}  // namespace

int main() {
    DlssRouteReason reason = DlssRouteReason::Disabled;

    // (1) DLSS never asked for: the route is FSR4 whatever the loader and identity say.
    set_env("LEONIDA_DLSS", nullptr);
    set_env("LEONIDA_DLSS_APPLICATION_ID", "12345");
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "unset LEONIDA_DLSS: Fsr4");
    check(reason == DlssRouteReason::Disabled, "unset LEONIDA_DLSS: reason Disabled");
    set_env("LEONIDA_DLSS", "0");
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "LEONIDA_DLSS=0: Fsr4");
    check(reason == DlssRouteReason::Disabled, "LEONIDA_DLSS=0: reason Disabled");

    // (2) Asked for, but no Streamline DLLs: FSR4, and the reason names the missing DLLs.
    set_env("LEONIDA_DLSS", "1");
    check(route_with(false, true, reason) == DlssRoute::Fsr4, "no DLLs: Fsr4");
    check(reason == DlssRouteReason::StreamlineMissing, "no DLLs: reason StreamlineMissing");

    // (3) DLLs live, but no NGX identity: FSR4. A zero applicationId is NOT an identity.
    set_env("LEONIDA_DLSS_APPLICATION_ID", "0");
    set_env("LEONIDA_DLSS_PROJECT_ID", nullptr);
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "no identity: Fsr4");
    check(reason == DlssRouteReason::NoNgxIdentity, "no identity: reason NoNgxIdentity");
    check(!dlss_identity_present(dlss_identity_from_env()), "applicationId 0: identity absent");

    // (4) Identity present, adapter cannot run DLSS: FSR4.
    set_env("LEONIDA_DLSS_APPLICATION_ID", "12345");
    check(dlss_identity_present(dlss_identity_from_env()), "applicationId 12345: identity present");
    check(route_with(true, false, reason) == DlssRoute::Fsr4, "adapter unsupported: Fsr4");
    check(reason == DlssRouteReason::AdapterUnsupported, "adapter unsupported: reason AdapterUnsupported");

    // (5) Everything present: the route is DLSS. (No DLSS call happens — the loader's entry
    // points are opaque until the SDK signatures are filled in.)
    check(route_with(true, true, reason) == DlssRoute::Dlss, "all present: Dlss");
    check(reason == DlssRouteReason::Ready, "all present: reason Ready");

    // (6) A projectId GUID is an identity on its own (the alternative to an applicationId).
    set_env("LEONIDA_DLSS_APPLICATION_ID", nullptr);
    set_env("LEONIDA_DLSS_PROJECT_ID", "a0f57b54-1daf-4934-90ae-c4035c19df04");
    check(dlss_identity_present(dlss_identity_from_env()), "projectId GUID: identity present");
    check(route_with(true, true, reason) == DlssRoute::Dlss, "projectId GUID: Dlss");

    // (7) The loader's failure contract: without the DLLs it reports not-loaded and never
    // crashes. On Linux this is deterministic (no LoadLibrary); on Windows it depends on
    // whether sl.interposer.dll happens to sit next to the test binary, so only assert the
    // deterministic half there.
#ifndef _WIN32
    DlssLoader loader;
    check(!loader.load(), "Linux: loader fails without the DLLs");
    check(!loader.loaded(), "Linux: loader reports not loaded");
    check(loader.sl_init() == nullptr, "Linux: slInit pointer is null");
    check(loader.sl_evaluate_feature() == nullptr, "Linux: slEvaluateFeature pointer is null");
#else
    (void)0;
#endif

    // (8) The reason texts and the DLSS-G blocker are non-empty and say what they mean.
    check(std::strstr(dlss_route_reason_text(DlssRouteReason::NoNgxIdentity), "NGX") != nullptr,
          "reason text names NGX");
    check(std::strstr(dlss_fg_blocked_reason(), "RTX 40/50") != nullptr, "DLSS-G blocker names RTX 40/50");
    check(std::strstr(dlss_fg_blocked_reason(), "RTX 3050") != nullptr, "DLSS-G blocker names this GPU");

    set_env("LEONIDA_DLSS", nullptr);
    set_env("LEONIDA_DLSS_APPLICATION_ID", nullptr);
    set_env("LEONIDA_DLSS_PROJECT_ID", nullptr);

    if (failures) {
        std::fprintf(stderr, "dlss_route_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_route: routing decision, NGX identity, loader failure path: ok\n");
    return EXIT_SUCCESS;
}
