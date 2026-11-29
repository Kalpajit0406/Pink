// Pipeline worker scheduling, round 3 (runtime/src/pipeline_workers.h): the fork's
// worker-count formula, the saver timer, the fast-core parsing, the slow list, and
// the waited / keyed runs (screens workers + fast-core hold). CPU only, no Vulkan.
// The existing pipeline_workers_test.cpp pins pipeline_threads() and the basic
// run() contract; this file tests only the round-3 additions.

#include "../src/pipeline_workers.h"

#include <atomic>
#include <cstdio>
#include <string>
#include <vector>

namespace {

using namespace leonida;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

}  // namespace

int main() {
    // The worker count: two thirds of the logical processors, clamped 2..16;
    // on limited RAM three quarters clamped 2..8; LEONIDA_PIPELINE_THREADS
    // overrides (1..64). The Dell (16 logical, 24 GiB = limited) gets 8 by
    // the limited formula — the same as pipeline_threads() — while an
    // unlimited 16-core host gets 10.
    check(pipeline_worker_count(nullptr, 16, true) == 8, "16 logical, limited RAM: 8 workers");
    check(pipeline_worker_count(nullptr, 16, false) == 10, "16 logical, unlimited RAM: 10 workers");
    check(pipeline_worker_count(nullptr, 24, false) == 16, "24 logical: clamped to 16");
    check(pipeline_worker_count(nullptr, 24, true) == 8, "24 logical, limited RAM: clamped to 8");
    check(pipeline_worker_count(nullptr, 4, true) == 3, "4 logical, limited RAM: 3 workers");
    check(pipeline_worker_count(nullptr, 2, false) == 2, "2 logical: clamped to 2");
    check(pipeline_worker_count(nullptr, 1, false) == 2, "1 logical: clamped to 2");
    check(pipeline_worker_count("3", 16, false) == 3, "asked 3: 3 workers");
    check(pipeline_worker_count("100", 16, false) == 64, "asked 100: clamped to 64");
    check(pipeline_worker_count("0", 16, false) == 10, "asked 0: falls back to the formula");
    check(pipeline_worker_count("abc", 16, false) == 10, "unparseable: falls back to the formula");
    // pipeline_threads() is UNCHANGED (its own test pins it).
    check(pipeline_threads(nullptr, 16).count == 8, "pipeline_threads() still gives 8 on 16 cores");

    // The saver timer: 0 or unparseable is off; otherwise clamped 5..3600.
    check(pipeline_library_save_timer_seconds(nullptr) == 0, "saver timer unset: off");
    check(pipeline_library_save_timer_seconds("") == 0, "saver timer empty: off");
    check(pipeline_library_save_timer_seconds("0") == 0, "saver timer 0: off");
    check(pipeline_library_save_timer_seconds("3") == 5, "saver timer 3: clamped to 5");
    check(pipeline_library_save_timer_seconds("100") == 100, "saver timer 100: 100");
    check(pipeline_library_save_timer_seconds("99999") == 3600, "saver timer 99999: clamped to 3600");

    // The fast-core parsing: the first fast logical processor, or nothing.
    check(!pipeline_fast_cores_from(nullptr).has_value(), "fast cores unset: nothing");
    check(!pipeline_fast_cores_from("").has_value(), "fast cores empty: nothing");
    check(!pipeline_fast_cores_from("0").has_value(), "fast cores 0: nothing");
    check(pipeline_fast_cores_from("8").value_or(0) == 8, "fast cores 8: 8");
    check(fast_cpu_sets_from(8).empty(), "no fast CPU sets on Linux (Windows-only enumeration)");

    // The slow list: a compile at or past 10 s joins it; anything under does not.
    {
        PipelineWorkers workers(2);
        check(!workers.is_slow("key-a"), "unknown key is not slow");
        workers.note_compile_ms("key-a", 9'999);
        check(!workers.is_slow("key-a"), "9,999 ms is not slow");
        workers.note_compile_ms("key-a", 10'000);
        check(workers.is_slow("key-a"), "10,000 ms is slow");
        workers.note_compile_ms("key-b", 60'000);
        check(workers.is_slow("key-b"), "60,000 ms is slow");
        check(!workers.is_slow(""), "an empty key is never slow");
        workers.note_compile_ms("", 60'000);
        check(!workers.is_slow(""), "an empty key cannot join the slow list");
    }

    // A waited run and a keyed run both run every job once, on the workers
    // and on the caller, and return when every job has returned.
    {
        PipelineWorkers workers(2, 1);
        check(workers.threads() == 2 && workers.screens() == 1, "2 general + 1 screens worker");
        std::atomic<int> waited_calls{0};
        workers.run_waited(4, [&](std::size_t) { ++waited_calls; });
        check(waited_calls == 4, "run_waited runs every job once");
        std::atomic<int> keyed_calls{0};
        const std::vector<std::string> keys{"key-a", "key-b", "key-c", "key-d"};
        workers.note_compile_ms("key-b", 15'000);
        workers.run_with_keys(4, [&](std::size_t) { ++keyed_calls; }, keys);
        check(keyed_calls == 4, "run_with_keys runs every job once (one key slow)");
        std::atomic<int> urgent_calls{0};
        workers.run_with_keys(2, [&](std::size_t) { ++urgent_calls; }, keys, true);
        check(urgent_calls == 2, "urgent keyed run runs every job once");
    }

    // The saver with a 0-second timer is a no-op; with a timer it calls the
    // save callback (a 5 s timer is the minimum, so this only checks it
    // starts and stops cleanly — the callback is not expected to fire).
    {
        PipelineWorkers workers(1);
        std::atomic<int> saves{0};
        workers.start_saver([&] { ++saves; }, 0);
        check(saves == 0, "saver with 0 seconds never saves");
        workers.start_saver([&] { ++saves; }, 5);
        workers.stop();
        check(true, "saver with a timer starts and stops cleanly");
    }

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
