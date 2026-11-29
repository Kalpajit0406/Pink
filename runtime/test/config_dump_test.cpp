// Unit tests for config_dump.h precedence (cluster E, round 3).
// Precedence: settings file > process env (incl. launcher profile) >
// built-in defaults. Explicit overrides arrive inside the env layer.
#include <cstdio>
#include <string>

#include "config_dump.h"

int main() {
    using namespace leonida::config_dump;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        } else {
            std::printf("PASS: %s\n", what);
        }
    };

    const Table settings{{"LEONIDA_MAX_VRAM_MB", "6144"}, {"LEONIDA_FSR", "1"}};
    check(resolve_key("LEONIDA_MAX_VRAM_MB", "8192", settings, "4096") == "6144",
          "settings file wins over env");
    check(resolve_key("LEONIDA_FSR", "", settings, "0") == "1",
          "settings file wins over default when env unset");
    check(resolve_key("LEONIDA_AMBIENT", "0.8", settings, "0") == "0.8",
          "env wins over default when settings silent");
    check(resolve_key("LEONIDA_NOPE", "", settings, "dflt") == "dflt",
          "default when all layers silent");

    const Table env{{"LEONIDA_MAX_VRAM_MB", "8192"}, {"LEONIDA_AMBIENT", "0.8"}};
    const Table defaults{{"LEONIDA_MAX_VRAM_MB", "4096"}, {"LEONIDA_FSR", "0"},
                         {"LEONIDA_AMBIENT", "0"}};
    const Table resolved = resolve_all(settings, env, defaults);
    check(lookup(resolved, "LEONIDA_MAX_VRAM_MB") == "6144", "merged: settings wins");
    check(lookup(resolved, "LEONIDA_AMBIENT") == "0.8", "merged: env fills settings gap");
    check(lookup(resolved, "LEONIDA_FSR") == "1", "merged: settings kept");
    check(resolved.size() == 3, "merged: no duplicates");

    std::fprintf(stderr, "%s\n",
                 failures == 0 ? "ALL CONFIG-DUMP TESTS PASSED" : "CONFIG-DUMP TESTS FAILED");
    return failures == 0 ? 0 : 1;
}
