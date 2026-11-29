// Per-batch frame pipeline wait budget (LEONIDA_PIPELINE_FRAME_BUDGET_GRAPHICS_MS /
// LEONIDA_PIPELINE_FRAME_BUDGET_COMPUTE_MS, item 1): jobs past the budget are dropped — skipped
// this submission and retried on a later one — not failed. Slow fake pipelines (50 ms per build)
// with a 1 ms budget: the first job builds, the rest drop. The budgets are parsed once, so this
// binary sets them in main() before any build runs; the existing replay_pipeline_compiles_test
// (default 4000/12000 ms budgets, microsecond builds) is the "budget does not interfere" check.
// No GPU: pipelines are fakes.
#include "../src/vulkan_replay.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>
#include <vector>

namespace {
using namespace leonida;

int failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::fprintf(stderr, "FAIL: %s\n", what);
    ++failures;
}

template<class T>
T handle(std::uintptr_t n) {
    return reinterpret_cast<T>(n);
}

void run_sync(std::size_t count, const std::function<void(std::size_t)>& job) {
    for (std::size_t i = 0; i < count; ++i) job(i);
}

// A fake pipeline whose build takes 50 ms: far past the 1 ms test budget.
struct Slow {
    std::uintptr_t id = 0;
    std::atomic<int> attempts{0};

    VkPipeline build(std::uint32_t) {
        ++attempts;
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        return handle<VkPipeline>(id * 0x1000 + 1);
    }
};

GraphicsPipeline slow_graphics(Slow& slow) {
    GraphicsPipeline p{};
    p.variant = [&slow](std::uint32_t flags) { return slow.build(flags); };
    p.built = [&slow](std::uint32_t) -> VkPipeline { return VK_NULL_HANDLE; };
    return p;
}

ComputePipeline slow_compute(Slow& slow) {
    ComputePipeline p{};
    p.build = [](void* context) { return static_cast<Slow*>(context)->build(0); };
    p.build_context = &slow;
    p.built = [](void*) -> VkPipeline { return VK_NULL_HANDLE; };
    return p;
}

// Serial build: the first job builds, the rest drop; the dropped draws do not fail the
// submission, and the serial build does not stop at a dropped draw.
void serial_drops_past_budget() {
    Slow a{1}, b{2}, c{3};
    GraphicsPipeline pa = slow_graphics(a), pb = slow_graphics(b), pc = slow_graphics(c);
    PipelineCompiles compiles;
    const auto t1 = compiles.add(pa, 0);
    const auto t2 = compiles.add(pb, 0);
    const auto t3 = compiles.add(pc, 0);
    compiles.build_serial();
    check(compiles.built(t1) != VK_NULL_HANDLE, "serial: first job built");
    check(compiles.built(t2) == VK_NULL_HANDLE && compiles.dropped(t2), "serial: second job dropped, not built");
    check(compiles.built(t3) == VK_NULL_HANDLE && compiles.dropped(t3), "serial: third job dropped, not built");
    check(a.attempts == 1 && b.attempts == 0 && c.attempts == 0, "serial: only the first job was attempted");
    check(check_compiled_pipelines(compiles, ReplayResult::success) == ReplayResult::success,
          "serial: dropped draws do not fail the submission");
}

// Parallel build with a synchronous runner: same outcome, deterministically (jobs start in order).
void parallel_drops_past_budget() {
    Slow a{1}, b{2}, c{3};
    GraphicsPipeline pa = slow_graphics(a), pb = slow_graphics(b), pc = slow_graphics(c);
    PipelineCompiles compiles;
    const auto t1 = compiles.add(pa, 0);
    const auto t2 = compiles.add(pb, 0);
    const auto t3 = compiles.add(pc, 0);
    compiles.build(run_sync);
    check(compiles.built(t1) != VK_NULL_HANDLE, "parallel: first job built");
    check(compiles.built(t2) == VK_NULL_HANDLE && compiles.dropped(t2), "parallel: second job dropped, not built");
    check(compiles.built(t3) == VK_NULL_HANDLE && compiles.dropped(t3), "parallel: third job dropped, not built");
    check(a.attempts == 1 && b.attempts == 0 && c.attempts == 0, "parallel: only the first job was attempted");
    check(check_compiled_pipelines(compiles, ReplayResult::success) == ReplayResult::success,
          "parallel: dropped draws do not fail the submission");
}

// A second batch with the prior batch's outcomes does not rebuild a dropped job (it would
// defeat the drop with a fresh budget): the drop propagates, the built handle is reused.
void prior_inherits_drop() {
    Slow a{1}, b{2};
    GraphicsPipeline pa = slow_graphics(a), pb = slow_graphics(b);
    PipelineCompiles first;
    const auto t1 = first.add(pa, 0);
    const auto t2 = first.add(pb, 0);
    first.build_serial();
    check(first.built(t1) != VK_NULL_HANDLE && first.dropped(t2), "prior: first built, second dropped");
    check(a.attempts == 1 && b.attempts == 0, "prior: pass 0 attempted only the first");

    PipelineCompiles second;
    const auto s1 = second.add(pa, 0);
    const auto s2 = second.add(pb, 0);
    second.build_serial(&first);
    check(second.built(s1) == first.built(t1), "prior: built handle reused");
    check(second.dropped(s2) && second.built(s2) == VK_NULL_HANDLE, "prior: dropped job stays dropped");
    check(a.attempts == 1 && b.attempts == 0, "prior: pass 1 did not rebuild either job");
    check(check_compiled_pipelines(second, ReplayResult::success, &first) == ReplayResult::success,
          "prior: dropped job does not fail the second submission");
}

// finish_compiled_pipelines marks the commands/draws of dropped tickets skipped (not failed):
// a draw gets PreparedDraw::skipped, a dispatch gets the prepared copy's pipeline.skipped
// (the registered pipeline is untouched — the prepared copy is a value).
void finish_marks_skipped() {
    Slow g1{1}, g2{2}, c1{3};
    GraphicsPipeline pg1 = slow_graphics(g1), pg2 = slow_graphics(g2);
    ComputePipeline pc1 = slow_compute(c1);
    PipelineCompiles compiles;
    const auto tg1 = compiles.add(pg1, 0);
    const auto tg2 = compiles.add(pg2, 0);
    const auto tc1 = compiles.add(pc1, PipelineCompiles::User::dispatch);
    PreparedList list;
    detail::PreparedDraw d1{};
    d1.compile = tg1;
    list.draws.push_back(d1);
    detail::PreparedDraw d2{};
    d2.compile = tg2;
    list.draws.push_back(d2);
    list.draw_count = 2;
    detail::Prepared cmd{};
    cmd.compile = tc1;
    list.commands.push_back(cmd);
    std::vector<PreparedList> lists;
    lists.push_back(std::move(list));
    const ReplayResult result =
        build_pipelines(compiles, std::span(lists), ReplayResult::success, run_sync);
    check(result == ReplayResult::success, "finish: dropped jobs do not fail the submission");
    check(!lists[0].draws[0].skipped && lists[0].draws[0].pipeline == compiles.built(tg1),
          "finish: built draw is not skipped and has its pipeline");
    check(lists[0].draws[1].skipped && lists[0].draws[1].pipeline == VK_NULL_HANDLE,
          "finish: dropped draw is skipped with no pipeline");
    check(lists[0].commands[0].pipeline.skipped && lists[0].commands[0].pipeline.pipeline == VK_NULL_HANDLE,
          "finish: dropped dispatch is marked skipped with no pipeline");
}

}  // namespace

int main() {
    // 1 ms budgets: a 50 ms build spends the budget for every later job of its type.
#ifdef _WIN32
    _putenv_s("LEONIDA_PIPELINE_FRAME_BUDGET_GRAPHICS_MS", "1");
    _putenv_s("LEONIDA_PIPELINE_FRAME_BUDGET_COMPUTE_MS", "1");
#else
    ::setenv("LEONIDA_PIPELINE_FRAME_BUDGET_GRAPHICS_MS", "1", 1);
    ::setenv("LEONIDA_PIPELINE_FRAME_BUDGET_COMPUTE_MS", "1", 1);
#endif
    serial_drops_past_budget();
    parallel_drops_past_budget();
    prior_inherits_drop();
    finish_marks_skipped();
    if (failures) return 1;
    std::printf("replay_pipeline_frame_budget_test: passed\n");
    return 0;
}
