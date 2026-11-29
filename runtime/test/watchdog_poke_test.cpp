// Unit tests for watchdog_poke.h parsing (cluster E, round 3). The thread
// itself is Windows-only and is not exercised here.
#include <cstdio>
#include <vector>

#include "watchdog_poke.h"

int main() {
    using namespace leonida::watchdog_poke;
    int failures = 0;
    auto check = [&](bool ok, const char* what) {
        if (!ok) {
            std::fprintf(stderr, "FAIL: %s\n", what);
            ++failures;
        } else {
            std::printf("PASS: %s\n", what);
        }
    };

    std::vector<Poke> pokes = parse_pokes("0x2215c35:0x1,0x100:0xAB", 0x3000000);
    check(pokes.size() == 2 && pokes[0].rva == 0x2215c35 && pokes[0].byte == 0x01 &&
              pokes[1].rva == 0x100 && pokes[1].byte == 0xAB,
          "parse two pokes");
    pokes = parse_pokes("2215c35:1", 0x3000000);
    check(pokes.size() == 1 && pokes[0].rva == 0x2215c35, "parse without 0x prefix");
    pokes = parse_pokes("0x4000000:0x1", 0x3000000);
    check(pokes.empty(), "RVA outside image dropped");
    pokes = parse_pokes("0x100:0x100", 0x3000000);
    check(pokes.empty(), "byte over 0xFF dropped");
    pokes = parse_pokes("nonsense", 0x3000000);
    check(pokes.empty(), "malformed entry dropped");
    pokes = parse_pokes(nullptr, 0x3000000);
    check(pokes.empty(), "unset is empty");
    pokes = parse_pokes("", 0x3000000);
    check(pokes.empty(), "empty is empty");

    std::fprintf(stderr, "%s\n",
                 failures == 0 ? "ALL POKE TESTS PASSED" : "POKE TESTS FAILED");
    return failures == 0 ? 0 : 1;
}
