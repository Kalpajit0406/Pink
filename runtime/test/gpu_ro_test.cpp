// Host test for the GPU-read-only range bookkeeping (round 3, cluster C,
// item #6): the live registry shape as xmem.cpp uses it -- record RO
// ranges at allocation (classify + insert), clear them on re-commit /
// re-protect, remove them on release, and answer the two queries the
// runtime needs: overlap_bytes (the CHECK census) and subtract (the clip
// that stays OFF). The bit classification itself is tested in
// card_buffers_test.cpp; this file tests the registry behaviour on top of
// leonida::ranges::IntervalSet (runtime/src/card_buffers.h). No GPU, no
// Windows API.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/card_buffers.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using namespace leonida;
using namespace leonida::gpu_ro;
using ranges::IntervalSet;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

// The registry, exactly as xmem.cpp holds it: one IntervalSet plus the
// classify step. (xmem.cpp is Windows-only, so the test re-implements the
// two-line glue -- record/remove -- and tests the behaviour, not the
// Windows call sites.)
struct RoRegistry {
    IntervalSet ro;
    void record(std::uint64_t base, std::uint64_t size, std::uint32_t protect) {
        if (size == 0) return;
        switch (classify_gpu_protection(protect)) {
            case Protection::kReadOnly: ro.insert(base, base + size); break;
            case Protection::kClear: ro.remove(base, base + size); break;
            case Protection::kKeep: break;
        }
    }
    void release(std::uint64_t base, std::uint64_t size) {
        if (size) ro.remove(base, base + size);
    }
    // CHECK-mode query: bytes of [base, base+size) that are RO.
    std::uint64_t check_overlap(std::uint64_t base, std::uint64_t size) const {
        return ro.overlap_bytes(base, base + size);
    }
};

void test_registry() {
    RoRegistry r;
    // The fork's case: a 174 MiB heap whose 27 MiB prefix is GPU-read-only.
    const std::uint64_t heap = 0x10000000ull;
    r.record(heap, 174ull << 20, 0x04 /* PAGE_READWRITE, no GPU bits */);
    check(r.ro.empty(), "plain READWRITE records nothing");
    r.record(heap, 27ull << 20, kPageGraphicsReadonly);
    check(r.ro.total_bytes() == (27ull << 20), "RO prefix recorded");
    check(r.check_overlap(heap, 174ull << 20) == (27ull << 20), "CHECK sees the 27 MiB overlap");
    check(r.check_overlap(heap + (27ull << 20), 147ull << 20) == 0, "writable tail overlaps nothing");
    // A declared write of the whole heap: the clip (OFF in production)
    // would keep only the writable tail.
    auto kept = clip_writable(r.ro, heap, heap + (174ull << 20));
    check(kept.size() == 1 && kept[0].first == heap + (27ull << 20), "clip keeps the writable tail");
    // Re-commit with plain READWRITE clears the RO tracking (stale RO
    // must not survive a re-protect).
    r.record(heap, 27ull << 20, 0x04);
    check(r.ro.empty(), "re-commit as plain READWRITE clears RO");
    check(r.check_overlap(heap, 174ull << 20) == 0, "CHECK is quiet after the clear");
    // NOACCESS placeholder reservations keep whatever was recorded.
    r.record(heap, 27ull << 20, kPageGraphicsReadonly);
    r.record(heap, 27ull << 20, 0x01 | kPageGraphicsNoaccess);
    check(r.ro.total_bytes() == (27ull << 20), "NOACCESS placeholder keeps RO");
    // Release removes the range.
    r.release(heap, 174ull << 20);
    check(r.ro.empty(), "release removes the RO range");
    // Partial release leaves the rest.
    r.record(heap, 27ull << 20, kPageGraphicsReadonly);
    r.release(heap, 10ull << 20);
    check(r.ro.total_bytes() == (17ull << 20), "partial release leaves the tail");
    // Two heaps, disjoint, both tracked; overlap query is per-range.
    RoRegistry two;
    two.record(0x1000, 0x1000, kPageGraphicsExecuteRead);
    two.record(0x8000, 0x2000, kPageGraphicsExecute);
    check(two.ro.spans.size() == 2, "two disjoint RO ranges");
    check(two.check_overlap(0x0, 0x10000) == 0x3000, "overlap sums both ranges");
    // Adjacent RO allocations merge into one span.
    RoRegistry adj;
    adj.record(0x1000, 0x1000, kPageGraphicsReadonly);
    adj.record(0x2000, 0x1000, kPageGraphicsReadonly);
    check(adj.ro.spans.size() == 1, "adjacent RO ranges merge");
}

void test_check_mode_expectation() {
    // The CHECK mode's contract: a run that declares no GPU writes into
    // RO ranges must report 0 warnings. The registry answers the query;
    // the runtime logs when overlap > 0. Here: a declared write fully
    // inside the writable tail reports 0.
    RoRegistry r;
    const std::uint64_t heap = 0x10000000ull;
    r.record(heap, 27ull << 20, kPageGraphicsReadonly);
    check(r.check_overlap(heap + (27ull << 20), 64ull << 10) == 0, "writable-tail write: 0 RO bytes (expect 0 warnings)");
    check(r.check_overlap(heap, 64ull << 10) == (64ull << 10), "RO-prefix write: full overlap (CHECK must warn)");
}

}  // namespace

int main() {
    test_registry();
    test_check_mode_expectation();
    if (failures) {
        std::fprintf(stderr, "gpu_ro_test: %d FAILURES\n", failures);
        return 1;
    }
    std::fprintf(stderr, "gpu_ro_test: all checks passed\n");
    return 0;
}
