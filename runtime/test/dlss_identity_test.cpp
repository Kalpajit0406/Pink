// Host test for Pink's NGX identity (runtime/src/dlss_identity.h): the
// minted UUID, the validation, the OTA-off flags, and the env overrides.
// No Streamline DLLs, no SDK headers, no GPU.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/dlss_identity.h"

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

}  // namespace

int main() {
    // (1) Pink's UUID is a valid v4 UUID, and it is NOT the fork's UUID.
    check(dlss_uuid_valid(kPinkNgxProjectId), "Pink UUID is a valid v4 UUID");
    check(std::strcmp(kPinkNgxProjectId, kVictoryNvidiaNgxProjectId) != 0,
          "Pink UUID differs from the fork's UUID");
    check(std::strcmp(kPinkNgxProjectId, "883ab473-5e44-4a8d-93c2-943b6d903ced") == 0,
          "Pink UUID is the minted value");
    // The SDK header's own example GUID is a valid v4 UUID too.
    check(dlss_uuid_valid("a0f57b54-1daf-4934-90ae-c4035c19df04"), "SDK example GUID valid");
    // The fork's UUID is format-valid (it is a real v4 UUID) — the rule
    // is never to USE it, not that it is malformed.
    check(dlss_uuid_valid(kVictoryNvidiaNgxProjectId), "fork UUID is format-valid (never used)");

    // (2) Validation rejects non-v4 and malformed strings.
    check(!dlss_uuid_valid(nullptr), "null UUID invalid");
    check(!dlss_uuid_valid(""), "empty UUID invalid");
    check(!dlss_uuid_valid("883ab473-5e44-4a8d-93c2-943b6d903ce"), "short UUID invalid");
    check(!dlss_uuid_valid("883ab473-5e44-4a8d-93c2-943b6d903ced0"), "long UUID invalid");
    check(!dlss_uuid_valid("883ab4735e44-4a8d-93c2-943b6d903ced"), "missing hyphen invalid");
    check(!dlss_uuid_valid("883ab473-5e44-3a8d-93c2-943b6d903ced"), "version nibble 3 invalid");
    check(!dlss_uuid_valid("883ab473-5e44-4a8d-73c2-943b6d903ced"), "variant nibble 7 invalid");
    check(!dlss_uuid_valid("883ab473-5e44-4a8d-93c2-943b6d903ceg"), "non-hex invalid");

    // (3) OTA is off by construction: neither OTA bit is in the set flags,
    // and both are in the excluded set. (The Preferences DEFAULT has OTA
    // on — a caller starting from defaults must clear these bits.)
    check((kPinkSlPreferenceFlags & kSlFlagAllowOta) == 0, "eAllowOTA not set");
    check((kPinkSlPreferenceFlags & kSlFlagLoadDownloadedPlugins) == 0,
          "eLoadDownloadedPlugins not set");
    check((kPinkSlPreferenceFlagsExcluded & kSlFlagAllowOta) != 0, "eAllowOTA excluded");
    check((kPinkSlPreferenceFlagsExcluded & kSlFlagLoadDownloadedPlugins) != 0,
          "eLoadDownloadedPlugins excluded");
    check((kPinkSlPreferenceFlags & kSlFlagUseManualHooking) != 0, "manual hooking set");
    check((kPinkSlPreferenceFlags & kSlFlagUseFrameBasedResourceTagging) != 0,
          "frame-based tagging set");
    check(kSlRenderApiVulkan == 2, "RenderAPI::eVulkan is 2");
    check(kSlFeatureDlss == 0, "kFeatureDLSS is 0");
    check(kSlEngineCustom == 0, "EngineType::eCustom is 0");

    // (4) The default identity: application_id 0, Pink's UUID, "Pink 0.1".
    set_env("LEONIDA_DLSS_APPLICATION_ID", nullptr);
    set_env("LEONIDA_DLSS_PROJECT_ID", nullptr);
    set_env("LEONIDA_DLSS_ENGINE_VERSION", nullptr);
    DlssNgxIdentity id = pink_ngx_identity();
    check(id.application_id == 0, "default application_id is 0");
    check(id.project_id == kPinkNgxProjectId, "default project_id is Pink's UUID");
    check(id.engine_version == "Pink 0.1", "default engine version is Pink 0.1");
    check(dlss_ngx_identity_present(id), "default identity is present for NGX");

    // (5) Env overrides: a valid project UUID replaces Pink's; a garbage
    // value is ignored (the minted UUID stands); a real application ID
    // wins; the engine version overrides.
    set_env("LEONIDA_DLSS_PROJECT_ID", "a0f57b54-1daf-4934-90ae-c4035c19df04");
    check(pink_ngx_identity().project_id == "a0f57b54-1daf-4934-90ae-c4035c19df04",
          "valid project override replaces the UUID");
    set_env("LEONIDA_DLSS_PROJECT_ID", "not-a-uuid");
    check(pink_ngx_identity().project_id == kPinkNgxProjectId,
          "garbage project override is ignored");
    set_env("LEONIDA_DLSS_PROJECT_ID", nullptr);
    set_env("LEONIDA_DLSS_APPLICATION_ID", "12345");
    check(pink_ngx_identity().application_id == 12345, "application ID override applies");
    check(dlss_ngx_identity_present(pink_ngx_identity()), "application ID is an identity");
    set_env("LEONIDA_DLSS_APPLICATION_ID", "0");
    check(pink_ngx_identity().application_id == 0, "application ID 0 stays 0");
    set_env("LEONIDA_DLSS_ENGINE_VERSION", "Pink 0.2-test");
    check(pink_ngx_identity().engine_version == "Pink 0.2-test", "engine version overrides");

    // (6) Neither ID at all is the NGX-disabled case.
    DlssNgxIdentity none;
    none.application_id = 0;
    none.project_id = "";
    check(!dlss_ngx_identity_present(none), "no ID at all: identity absent");
    DlssNgxIdentity bad;
    bad.application_id = 0;
    bad.project_id = "not-a-uuid";
    check(!dlss_ngx_identity_present(bad), "invalid project ID: identity absent");

    set_env("LEONIDA_DLSS_APPLICATION_ID", nullptr);
    set_env("LEONIDA_DLSS_PROJECT_ID", nullptr);
    set_env("LEONIDA_DLSS_ENGINE_VERSION", nullptr);

    if (failures) {
        std::fprintf(stderr, "dlss_identity_test: %d failure(s)\n", failures);
        return EXIT_FAILURE;
    }
    std::printf("[test] dlss_identity: minted UUID, validation, OTA-off flags, overrides: ok\n");
    return EXIT_SUCCESS;
}
