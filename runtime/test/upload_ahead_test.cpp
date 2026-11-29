// Host test for upload-ahead (runtime/src/upload_ahead.h): the picker's
// freshness window, the never-asked rule, the batch and in-flight caps,
// and the finish accounting. No GPU, no Vulkan device: the transfer-queue
// submit is the coordinator's follow-up (see docs/gpu_data_paths.md #10).
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/upload_ahead.h"

#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

using namespace leonida::upload_ahead;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

Candidate cand(std::uint64_t address, std::uint64_t created_ms, std::uint64_t size_bytes,
               bool common = true) {
    Candidate c;
    c.address = address;
    c.created_ms = created_ms;
    c.size_bytes = size_bytes;
    c.common_state = common;
    return c;
}

void test_freshness_and_asked() {
    Picker p;
    const std::uint64_t now = 100000;
    std::vector<Candidate> snap = {
        cand(0x1000, now - 500, 1ull << 20),    // fresh: picked
        cand(0x2000, now - 1500, 1ull << 20),   // stale (>1 s): not picked
        cand(0x3000, now - 100, 1ull << 20),    // fresh: picked
        cand(0x4000, now - 100, 0),             // empty: not picked
        cand(0x5000, now - 100, 1ull << 20, false),  // not common state: not picked
    };
    auto picked = p.pick(snap, now);
    check(picked.size() == 2 && picked[0] == 0x1000 && picked[1] == 0x3000,
          "only fresh, common, non-empty, never-asked textures are picked");
    check(p.in_flight_bytes() == (2ull << 20), "picked bytes count as in flight");
    // A second pick of the same snapshot picks nothing: all are asked now.
    auto picked2 = p.pick(snap, now);
    check(picked2.empty(), "picked textures are never picked twice");
    // The normal path asking for an upload also removes a candidate.
    Picker q;
    q.note_upload_asked(0x1000);
    auto picked3 = q.pick(snap, now);
    check(picked3.size() == 1 && picked3[0] == 0x3000, "normal-path ask removes the candidate");
    check(q.was_asked(0x1000), "normal-path ask recorded");
}

void test_caps() {
    // Small caps so the test does not need 96 MiB of fixtures.
    Caps caps;
    caps.most_bytes = 4ull << 20;
    caps.batch_bytes = 2ull << 20;
    caps.batch_textures = 2;
    Picker p(caps);
    const std::uint64_t now = 5000;
    std::vector<Candidate> snap;
    for (int i = 0; i < 5; ++i) snap.push_back(cand(0x1000 + i * 0x1000, now - 10, 1ull << 20));
    auto picked = p.pick(snap, now);
    check(picked.size() == 2, "batch texture cap (2) binds first");
    check(p.in_flight_bytes() == (2ull << 20), "batch bytes counted");
    // The batch byte cap binds even with texture slots free: 3 x 1 MiB
    // would exceed the 2 MiB batch cap, so a second pick this pass takes
    // the next 2 (the batch cap is per pick call).
    auto picked2 = p.pick(snap, now);
    check(picked2.size() == 2, "second pick takes the next two");
    check(p.in_flight_bytes() == (4ull << 20), "in flight now at the 4 MiB cap");
    auto picked3 = p.pick(snap, now);
    check(picked3.empty(), "in-flight cap blocks further picks");
    // Finishing one upload frees its bytes.
    p.note_finished(1ull << 20);
    check(p.in_flight_bytes() == (3ull << 20), "finish releases in-flight bytes");
    auto picked4 = p.pick(snap, now);
    check(picked4.size() == 1, "one more fits after the finish");
    // Over-finishing saturates at zero, never wraps.
    p.note_finished(1ull << 30);
    check(p.in_flight_bytes() == 0, "over-finish saturates at zero");
    char line[512];
    check(p.summary(line, sizeof(line)), "summary prints after picks");
    Picker fresh;
    check(!fresh.summary(line, sizeof(line)), "fresh picker prints nothing");
}

void test_batch_byte_cap() {
    Caps caps;
    caps.most_bytes = 96ull << 20;
    caps.batch_bytes = 16ull << 20;
    caps.batch_textures = 64;
    Picker p(caps);
    const std::uint64_t now = 9000;
    // 20 MiB texture: over the 16 MiB batch cap, skipped, and the smaller
    // ones after it are still picked (the cap skips, not stops).
    std::vector<Candidate> snap = {cand(0x1000, now - 10, 20ull << 20), cand(0x2000, now - 10, 1ull << 20),
                                   cand(0x3000, now - 10, 1ull << 20)};
    auto picked = p.pick(snap, now);
    check(picked.size() == 2 && picked[0] == 0x2000 && picked[1] == 0x3000,
          "oversize texture is skipped, smaller ones still picked");
    check(p.picked_total() == 2 && p.picked_bytes_total() == (2ull << 20), "pick totals");
}

void test_caps_from_env_defaults() {
    Caps caps = caps_from_env();
    check(caps.most_bytes == (96ull << 20) && caps.batch_bytes == (16ull << 20) && caps.batch_textures == 64,
          "default caps are the fork's 96MiB / 16MiB / 64");
}

}  // namespace

int main() {
    test_freshness_and_asked();
    test_caps();
    test_batch_byte_cap();
    test_caps_from_env_defaults();
    if (failures) {
        std::fprintf(stderr, "upload_ahead_test: %d FAILURES\n", failures);
        return 1;
    }
    std::fprintf(stderr, "upload_ahead_test: all checks passed\n");
    return 0;
}
