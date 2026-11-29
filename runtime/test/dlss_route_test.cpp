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

// LEONIDA_DLSS is read through leonida_env_asked_for, which caches the first
// read — so the cases below drive it through the A/B lookup (the one live-flip
// path env_switch.h allows), not setenv. The lookup claims only LEONIDA_DLSS;
// every other variable is still read fresh from the environment.
bool g_dlss_wanted = false;
bool dlss_test_lookup(const char* name, bool* out) {
    if (std::strcmp(name, "LEONIDA_DLSS") != 0) return false;
    *out = g_dlss_wanted;
    return true;
}
void set_dlss(bool wanted) {
    g_dlss_wanted = wanted;
    set_env("LEONIDA_DLSS", wanted ? "1" : "0");
}

}  // namespace

int main() {
    DlssRouteReason reason = DlssRouteReason::Disabled;

    // (0) Strict table, read from the environment: LEONIDA_DLSS="yes" does NOT
    // request DLSS (asked_for: "1" only). This case MUST stay first and MUST
    // run before the A/B lookup below is registered: it is the only case that
    // reads LEONIDA_DLSS from the environment, and the value caches on first
    // read — after that the lookup decides it.
    set_env("LEONIDA_DLSS", "yes");
    set_env("LEONIDA_DLSS_APPLICATION_ID", "12345");
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "LEONIDA_DLSS=yes: Fsr4");
    check(reason == DlssRouteReason::Disabled, "LEONIDA_DLSS=yes: reason Disabled");
    leonida_env_set_ab_lookup(&dlss_test_lookup);

    // (1) DLSS never asked for: the route is FSR4 whatever the loader and identity say.
    set_dlss(false);
    set_env("LEONIDA_DLSS_APPLICATION_ID", "12345");
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "unset LEONIDA_DLSS: Fsr4");
    check(reason == DlssRouteReason::Disabled, "unset LEONIDA_DLSS: reason Disabled");
    set_dlss(false);
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "LEONIDA_DLSS=0: Fsr4");
    check(reason == DlssRouteReason::Disabled, "LEONIDA_DLSS=0: reason Disabled");

    // (2) Asked for, but no Streamline DLLs: FSR4, and the reason names the missing DLLs.
    set_dlss(true);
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

    // (7) A garbage projectId is NOT an identity (review fix F9): only a valid
    // v4 UUID counts, so the route is FSR4 with NoNgxIdentity.
    set_env("LEONIDA_DLSS_APPLICATION_ID", nullptr);
    set_env("LEONIDA_DLSS_PROJECT_ID", "not-a-uuid");
    check(!dlss_identity_present(dlss_identity_from_env()), "garbage projectId: identity absent");
    check(route_with(true, true, reason) == DlssRoute::Fsr4, "garbage projectId: Fsr4");
    check(reason == DlssRouteReason::NoNgxIdentity, "garbage projectId: reason NoNgxIdentity");

    // (8) The loader's failure contract: without the DLLs it reports not-loaded and never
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

    // (9) The reason texts and the DLSS-G blocker are non-empty and say what they mean.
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
