// Unit tests for ab_harness.h pure logic (cluster E, round 3). No env, no
// threads: parse rules, phase-bit cycling, frame summary, phase-end lines.
#include <cassert>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "ab_harness.h"

int main() {
    using namespace leonida::ab;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        } else {
            std::printf("PASS: %s\n", what);
        }
    };

    Config cfg;
    check(parse_config("10,LEONIDA_A,LEONIDA_B", cfg) && cfg.seconds == 10.0 &&
              cfg.switches.size() == 2 && cfg.switches[0] == "LEONIDA_A",
          "parse 10s two switches");
    check(!parse_config("10", cfg), "parse rejects no switches");
    check(!parse_config("x,LEONIDA_A", cfg), "parse rejects bad seconds");
    check(!parse_config("0,LEONIDA_A", cfg), "parse rejects seconds <= 1");
    check(!parse_config("1,LEONIDA_A", cfg), "parse rejects seconds == 1");
    check(!parse_config("10,LEONIDA_A,LEONIDA_B,LEONIDA_C,LEONIDA_D,LEONIDA_E,LEONIDA_F,"
                        "LEONIDA_G,LEONIDA_H,LEONIDA_I",
                        cfg),
          "parse rejects > 8 switches");
    check(parse_config("10, LEONIDA_A , LEONIDA_B ", cfg) && cfg.switches[0] == "LEONIDA_A",
          "parse trims spaces");

    // All combinations cycle: 2 switches -> phases 0..3 are 00,01,10,11, then repeat.
    check(phase_bits(0, 2) == 0 && phase_bits(1, 2) == 1 && phase_bits(2, 2) == 2 &&
              phase_bits(3, 2) == 3 && phase_bits(4, 2) == 0 && phase_bits(5, 2) == 1,
          "phase bits cycle all combinations");
    check(bit_on(2, 1) && !bit_on(2, 0) && !bit_on(2, 2), "bit_on");

    std::vector<float> frames{30.0f, 10.0f, 20.0f};
    float mean = 0, median = 0, p90 = 0;
    summarize_frames(frames, mean, median, p90);
    check(mean == 20.0f && median == 20.0f && p90 == 30.0f, "summary mean/median/p90");
    frames.clear();
    summarize_frames(frames, mean, median, p90);
    check(mean == 0.0f && median == 0.0f && p90 == 0.0f, "summary empty");

    // Harness: first present starts phase 0; bit lookups follow the phase.
    Config two;
    parse_config("60,LEONIDA_X,LEONIDA_Y", two);
    Harness harness(two);
    check(harness.bit_for("LEONIDA_X") == 0 && harness.bit_for("LEONIDA_Y") == 1 &&
              harness.bit_for("LEONIDA_NOPE") == -1,
          "harness bit_for");
    check(harness.note_presented(100).empty(), "first present starts phase, no line");
    check(!harness.switch_on_now("LEONIDA_X") && !harness.switch_on_now("LEONIDA_Y"),
          "phase 0 has both switches off");

    std::fprintf(stderr, "%s\n", failures == 0 ? "ALL AB TESTS PASSED" : "AB TESTS FAILED");
    return failures == 0 ? 0 : 1;
}
