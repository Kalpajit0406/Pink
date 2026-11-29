// Host test for the texback census (runtime/src/texback_census.h) and the
// WC copy-back measurement (runtime/src/wc_measure.h). Both are counters
// over ranges the runtime feeds them; the tests drive the counters.
// No GPU, no Vulkan device.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/texback_census.h"
#include "../src/wc_measure.h"

#include <cstdio>

namespace {

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

void test_texback_census() {
    using namespace leonida::texback_census;
    Census c;
    char line[1024];
    check(!c.summary(line, sizeof(line)), "empty census prints nothing");
    c.note_writeback(0x1000, "256x256fR32_FLOAT", 1ull << 20);
    c.note_writeback(0x1000, "256x256fR32_FLOAT", 1ull << 20);  // same texture again
    c.note_writeback(0x2000, "256x256fR32_FLOAT", 1ull << 20);  // second texture, same kind
    c.note_writeback(0x3000, "128x128fR32G32_FLOAT", 512ull << 10);
    c.note_writeback(0x4000, "128x128fR32G32_FLOAT", 0);  // zero bytes: ignored
    check(c.total_ranges() == 4, "four ranges recorded (zero-byte ignored)");
    check(c.total_bytes() == (3ull << 20) + (512ull << 10), "total bytes");
    check(c.summary(line, sizeof(line)), "summary prints once fed");
    // The same address under a different kind counts as a distinct
    // texture for that kind (a texture can be viewed in two kinds).
    c.note_writeback(0x1000, "128x128fR32G32_FLOAT", 64ull << 10);
    check(c.total_ranges() == 5, "cross-kind note counts");
}

void test_wc_measure() {
    using namespace leonida::wc_measure;
    Measure m;
    char line[1024];
    check(!m.summary(line, sizeof(line)), "empty measure prints nothing");
    // Frame 1: 100 MiB total, 60 MiB WC (40 in >=1 MiB ranges, 20 small).
    m.note_range(40ull << 20, false);
    m.note_range(36ull << 20, true);   // >=1 MiB WC
    m.note_range(4ull << 20, true);    // >=1 MiB WC
    m.note_range(20ull << 20, true);   // >=1 MiB WC
    auto f1 = m.refresh_end();
    check(f1.ranges == 4 && f1.bytes_total == (100ull << 20), "frame 1 totals");
    check(f1.bytes_wc == (60ull << 20), "frame 1 WC bytes");
    check(f1.bytes_wc_ge_1mib == (60ull << 20), "frame 1 WC >=1MiB (all three WC ranges are large)");
    check(f1.ranges_wc == 3 && f1.ranges_wc_ge_1mib == 3, "frame 1 WC range counts");
    // Frame 2: small WC ranges only -- the floor matters.
    m.note_range(10ull << 20, false);
    m.note_range(512ull << 10, true);  // <1 MiB
    m.note_range(256ull << 10, true);  // <1 MiB
    m.note_range(64ull << 10, true);   // exactly 64 KiB: bucket 0 edge
    auto f2 = m.refresh_end();
    check(f2.bytes_wc == (832ull << 10), "frame 2 WC bytes are the small ones");
    check(f2.bytes_wc_ge_1mib == 0 && f2.ranges_wc_ge_1mib == 0, "frame 2 has nothing above the floor");
    check(f2.wc_bytes_by_bucket[0] == (64ull << 10), "64 KiB lands in bucket 0 (<=64K)");
    check(f2.wc_bytes_by_bucket[1] == (256ull << 10), "256 KiB lands in bucket 1 (<=256K)");
    check(f2.wc_bytes_by_bucket[2] == (512ull << 10), "512 KiB lands in bucket 2 (<=1M)");
    check(m.refreshes() == 2, "two refreshes folded");
    check(m.summary(line, sizeof(line)), "summary prints after frames");
    // Zero-byte ranges are ignored.
    m.note_range(0, true);
    auto f3 = m.refresh_end();
    check(f3.ranges == 0, "zero-byte range ignored");
}

}  // namespace

int main() {
    test_texback_census();
    test_wc_measure();
    if (failures) {
        std::fprintf(stderr, "cluster_c_census_test: %d FAILURES\n", failures);
        return 1;
    }
    std::fprintf(stderr, "cluster_c_census_test: all checks passed\n");
    return 0;
}
