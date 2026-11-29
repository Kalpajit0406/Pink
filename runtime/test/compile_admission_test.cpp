// Compile memory admission (runtime/src/compile_admission.h): the learned cost model
// (guess 1 GB until measured, then mean/peak, clamped 256 MB..6 GB) and the pure decision
// (commit floor refuses, physical floor throttles, OOM blocks, unknown figures admit).
// CPU only, no Vulkan, no game data.

#include "../src/compile_admission.h"

#include <atomic>
#include <cstdio>

namespace {

using namespace leonida::compile_admission;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

leonida::compile_admission::Figures figures(std::uint64_t free_physical, std::uint64_t free_commit) {
    leonida::compile_admission::Figures f;
    f.physical = 24 * kGb;
    f.free_physical = free_physical;
    f.free_commit = free_commit;
    return f;
}

}  // namespace

int main() {
    // The floors: physical 1,024 MB (soft), commit 4,096 MB (hard).
    const Floors floors;
    check(floors.physical == 1024 * kMb, "physical floor defaults to 1024 MB");
    check(floors.commit == 4096 * kMb, "commit floor defaults to 4096 MB");

    // The estimator guesses 1 GB until 4 compiles are measured.
    Estimator e;
    check(e.expected() == 1 * kGb, "no samples: expected is the 1 GB guess");
    e.record(100 * kMb);
    e.record(100 * kMb);
    e.record(100 * kMb);
    check(e.expected() == 1 * kGb, "3 samples: still the 1 GB guess");
    e.record(100 * kMb);
    // 4 samples of 100 MB: mean 100 MB, peak 100 MB -> max(150, 50) = 150 MB,
    // clamped up to the 256 MB least.
    check(e.expected() == 256 * kMb, "4 samples of 100 MB: expected is the 256 MB least");
    e.record(2 * kGb);
    e.record(2 * kGb);
    e.record(2 * kGb);
    e.record(2 * kGb);
    // Mean creeps toward 2 GB (0.8/0.2), peak is 2 GB: max(mean*1.5, peak*0.5)
    // is above 1 GB and below the 6 GB most.
    const std::uint64_t big = e.expected();
    check(big > 1 * kGb && big <= 6 * kGb, "large samples: expected between 1 GB and 6 GB");
    // The peak decays: a long run of tiny samples brings the expectation down.
    Estimator decaying;
    decaying.record(6 * kGb);
    decaying.record(6 * kGb);
    decaying.record(6 * kGb);
    decaying.record(6 * kGb);
    check(decaying.expected() == 6 * kGb, "4 samples of 6 GB: expected is the 6 GB most");
    for (int i = 0; i < 40; ++i) decaying.record(10 * kMb);
    check(decaying.expected() < 6 * kGb, "tiny samples after a peak: expectation decays");

    // The decision, with figures that leave plenty of room.
    const auto roomy = figures(16 * kGb, 32 * kGb);
    check(decide(0, roomy, floors, false) == Verdict::Allow, "roomy figures: allow");
    check(decide(1 * kGb, roomy, floors, false) == Verdict::Allow, "roomy figures, one running: allow");
    check(!verdict_refuses(decide(0, roomy, floors, false)), "allow does not refuse");

    // The commit floor refuses: free commit below 4,096 MB after the running cost.
    const auto tight_commit = figures(16 * kGb, 3 * kGb);
    check(decide(0, tight_commit, floors, false) == Verdict::Commit, "commit under the floor: refuse");
    check(verdict_refuses(decide(0, tight_commit, floors, false)), "commit verdict refuses");
    // The running cost counts against the floor, too.
    const auto running_commit = figures(16 * kGb, 5 * kGb);
    check(decide(2 * kGb, running_commit, floors, false) == Verdict::Commit,
          "running cost pushes commit under the floor: refuse");

    // The physical floor throttles, never refuses: one at a time under it.
    const auto tight_physical = figures(512 * kMb, 32 * kGb);
    check(decide(0, tight_physical, floors, false) == Verdict::Throttle, "physical under the floor: throttle");
    check(!verdict_refuses(decide(0, tight_physical, floors, false)), "throttle does not refuse");
    // With nothing running and no figures at all, the gate admits.
    check(decide(0, std::nullopt, floors, false) == Verdict::Allow, "unknown figures: allow");
    check(decide(0, std::nullopt, floors, true) == Verdict::Allow, "unknown figures, just failed: allow");

    // An OOM upload refusal blocks new compiles (throttle, not a refusal).
    check(decide(0, roomy, floors, true) == Verdict::Throttle, "just failed: throttle");
    check(!verdict_refuses(decide(0, roomy, floors, true)), "just-failed throttle does not refuse");

    // Zero floors disable the gate.
    Floors off{0, 0};
    check(decide(0, tight_commit, off, false) == Verdict::Allow, "zero floors: allow even when tight");

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
