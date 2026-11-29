// Unit test for env_switch.h semantics (cluster E, round 3).
//
// Usage: env_switch_test <toggled|asked_for> <UNSET|value> <0|1>
// The value is installed in this process's environment before the first
// call, so each case must run as its own process (CTest registers one
// invocation per case below). Exit 0 on match, 1 on mismatch, 2 on bad args.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "env_switch.h"

static void set_value(const char* value) {
    if (std::strcmp(value, "UNSET") == 0) {
#ifdef _WIN32
        _putenv_s("LEONIDA_ENV_SWITCH_TEST", "");
        // An empty value is not the same as unset on Windows; use the
        // CRT's unset form instead.
        _putenv_s("LEONIDA_ENV_SWITCH_TEST", nullptr);
#else
        unsetenv("LEONIDA_ENV_SWITCH_TEST");
#endif
        return;
    }
#ifdef _WIN32
    _putenv_s("LEONIDA_ENV_SWITCH_TEST", value);
#else
    setenv("LEONIDA_ENV_SWITCH_TEST", value, 1);
#endif
}

int main(int argc, char** argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s <toggled|asked_for> <UNSET|value> <0|1>\n",
                     argc > 0 ? argv[0] : "env_switch_test");
        return 2;
    }
    set_value(argv[2]);
    const bool expected = std::strcmp(argv[3], "1") == 0;
    bool got = false;
    if (std::strcmp(argv[1], "toggled") == 0) {
        got = leonida::leonida_env_toggled("LEONIDA_ENV_SWITCH_TEST");
    } else if (std::strcmp(argv[1], "asked_for") == 0) {
        got = leonida::leonida_env_asked_for("LEONIDA_ENV_SWITCH_TEST");
    } else {
        std::fprintf(stderr, "unknown kind: %s\n", argv[1]);
        return 2;
    }
    // A second call must return the same (cached) value.
    const bool got2 = std::strcmp(argv[1], "toggled") == 0
                          ? leonida::leonida_env_toggled("LEONIDA_ENV_SWITCH_TEST")
                          : leonida::leonida_env_asked_for("LEONIDA_ENV_SWITCH_TEST");
    if (got != expected || got2 != expected) {
        std::fprintf(stderr, "FAIL: %s(%s) = %d (again %d), expected %d\n", argv[1], argv[2],
                     static_cast<int>(got), static_cast<int>(got2), static_cast<int>(expected));
        return 1;
    }
    std::printf("PASS: %s(%s) = %d\n", argv[1], argv[2], static_cast<int>(got));
    return 0;
}
