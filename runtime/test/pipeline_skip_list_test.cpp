// Shader skip-list (runtime/src/pipeline_skip_list.h): the shipped list is EMPTY
// (the fork's blake3 hashes cannot be identified in Pink — see the header), the
// mechanism matches by name / SHA-256 / container bytes, and the operator extras
// parse from LEONIDA_PIPELINE_SKIP_LIST_EXTRA. CPU only, no Vulkan, no game data:
// every shader name and hash below is synthetic.
//
// The flag is read once and cached (env_switch.h), so the flag-on half runs in a
// child process: main() without arguments runs the flag-off checks, then re-runs
// itself with LEONIDA_PIPELINE_SKIP_LIST=1 and --flag-on.

#include "../src/pipeline_skip_list.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

using namespace leonida;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

constexpr const char* kSha = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

void matchers_and_extras() {
    // The matchers, entry by entry (the flag gates the decision, not the match).
    const PipelineSkipEntry by_name{"name", "lib_cs_03141", "name evidence"};
    check(pipeline_skip_matches(by_name, "lib_cs_03141", kSha, ""), "name entry matches its name");
    check(!pipeline_skip_matches(by_name, "lib_cs_03142", kSha, ""), "name entry does not match another name");
    check(!pipeline_skip_matches(by_name, "", kSha, ""), "name entry does not match an empty name");

    const PipelineSkipEntry by_sha{"sha256", kSha, "sha evidence"};
    check(pipeline_skip_matches(by_sha, "lib_cs_03141", kSha, ""), "sha256 entry matches its hash");
    check(pipeline_skip_matches(by_sha, "lib_cs_03141",
                                "0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF0123456789ABCDEF", ""),
          "sha256 match is case-insensitive");
    check(!pipeline_skip_matches(by_sha, "lib_cs_03141",
                                 "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210", ""),
          "sha256 entry does not match another hash");
    check(!pipeline_skip_matches(by_sha, "lib_cs_03141", "tooshort", ""),
          "sha256 entry does not match a short hash");

    const PipelineSkipEntry by_container{"container", "CS_ScreenProbes_ActivateRays", "container evidence"};
    check(pipeline_skip_matches(by_container, "lib_cs_03141", kSha, "xxCS_ScreenProbes_ActivateRaysyy"),
          "container entry matches name bytes inside the container");
    check(!pipeline_skip_matches(by_container, "lib_cs_03141", kSha, "CS_ScreenProbes_Other"),
          "container entry does not match a different name in the container");
    check(!pipeline_skip_matches(by_container, "lib_cs_03141", kSha, ""),
          "container entry does not match an empty container");

    // The operator extras: a 64-hex token is a sha256, anything else a name.
    const auto extras = pipeline_skip_extra_entries(
        "lib_cs_03141, 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
    check(extras.size() == 2, "two extras parse");
    if (extras.size() == 2) {
        check(extras[0].kind == "name" && extras[0].pattern == "lib_cs_03141", "first extra is a name");
        check(extras[1].kind == "sha256", "second extra is a sha256");
    }
    check(pipeline_skip_extra_entries("").empty(), "empty extras parse to nothing");
    check(pipeline_skip_extra_entries(" , ").empty(), "blank extras parse to nothing");
}

}  // namespace

int main(int argc, char** argv) {
    const bool flag_on = argc > 1 && std::strcmp(argv[1], "--flag-on") == 0;

    // The shipped list is empty, deliberately: no entry can be identified with
    // certainty (the fork's hashes are blake3 over the DXBC container; Pink has
    // no blake3 and identifies shaders by name + SHA-256).
    check(pipeline_skip_list().empty(), "shipped skip list is empty");
    matchers_and_extras();

    if (flag_on) {
        check(pipeline_skip_enabled(), "flag on: enabled");
        check(pipeline_skip_decision("lib_cs_03141", kSha, "", "lib_cs_03141").has_value(),
              "flag on: a matching extra skips");
        const auto reason = pipeline_skip_decision("lib_cs_03141", kSha, "", "lib_cs_03141");
        check(reason && reason->find("operator") != std::string::npos,
              "extra skip reason names the operator entry");
        check(!pipeline_skip_decision("lib_cs_03142", kSha, "", "lib_cs_03141").has_value(),
              "flag on: a non-matching name does not skip");
        check(!pipeline_skip_decision("lib_cs_03141", kSha, "", "").has_value(),
              "flag on: no extras, empty list, nothing skips");
    } else {
        // With the flag off (the default), nothing is ever skipped — even a matching extra.
        check(!pipeline_skip_enabled(), "flag off: not enabled");
        check(!pipeline_skip_decision("lib_cs_03141", kSha, "CS_TransmissionVolumetrics_Tiled", "lib_cs_03141")
                   .has_value(),
              "flag off: a matching extra does not skip");
        // Re-run with the flag on: the env value is cached on first read, so
        // the same process cannot flip it.
        std::string command;
#ifdef _WIN32
        command = "set \"LEONIDA_PIPELINE_SKIP_LIST=1\" && \"";
        command += argv[0];
        command += "\" --flag-on";
#else
        command = "LEONIDA_PIPELINE_SKIP_LIST=1 \"";
        command += argv[0];
        command += "\" --flag-on";
#endif
        const int child = std::system(command.c_str());
        check(child == 0, "flag-on child process passes");
    }

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
