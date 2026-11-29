// Host test for indirect clamp batching + quiet waits, MODE 1
// (runtime/src/indirect_clamp.h). No GPU, no Vulkan device: the state
// machines are pure logic; the replay wiring is the coordinator's
// follow-up (see docs/gpu_data_paths.md #9).
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/indirect_clamp.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#ifdef _WIN32
#include <stdlib.h>
#endif

namespace {

using namespace leonida::indirect_batch;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void test_batcher_mode1() {
    Batcher b;
    // First execution opens a pass.
    check(b.execution_needs_new_pass(ExecKind::kDraw, false), "first draw opens a pass");
    check(!b.execution_needs_new_pass(ExecKind::kDrawIndexed, false), "second draw shares the pass");
    check(!b.execution_needs_new_pass(ExecKind::kDraw, false), "third draw shares the pass");
    check(b.passes() == 1 && b.executions() == 3, "three executions, one pass");
    // A dispatch ends the batch: the next execution opens a new pass.
    check(b.execution_recorded(ExecKind::kDispatch, false) == BatchEnd::kDispatch, "dispatch ends the batch");
    check(b.execution_needs_new_pass(ExecKind::kDispatch, false), "execution after a dispatch opens a new pass");
    check(b.passes() == 2, "two passes now");
    // A storing draw ends the batch too.
    check(b.execution_recorded(ExecKind::kDraw, true) == BatchEnd::kStoringDraw, "storing draw ends the batch");
    check(b.execution_needs_new_pass(ExecKind::kDraw, false), "execution after a storing draw opens a new pass");
    // A non-storing draw does not end the batch.
    check(b.execution_recorded(ExecKind::kDraw, false) == BatchEnd::kNone, "plain draw does not end the batch");
    check(!b.execution_needs_new_pass(ExecKind::kDrawIndexed, false), "still in the same batch");
    // A title wait ends the batch.
    check(b.title_wait() == BatchEnd::kTitleWait, "title wait ends the batch");
    check(b.execution_needs_new_pass(ExecKind::kMeshDispatch, false), "execution after a wait opens a new pass");
    // A mesh dispatch is a dispatch: it ends the batch after itself.
    check(b.execution_recorded(ExecKind::kMeshDispatch, false) == BatchEnd::kDispatch,
          "mesh dispatch ends the batch");
    // list_end closes an open batch; a wait with nothing open is a no-op.
    b.list_end();
    check(!b.batch_open(), "list_end closes the batch");
    check(b.title_wait() == BatchEnd::kNone, "wait with no open batch is a no-op");
    check(b.ended_by_dispatch() == 2 && b.ended_by_storing_draw() == 1 && b.ended_by_title_wait() == 1,
          "end counters: 2 dispatch, 1 storing draw, 1 title wait");
    char line[512];
    check(b.summary(line, sizeof(line)), "summary prints when executions happened");
    Batcher empty;
    check(!empty.summary(line, sizeof(line)), "empty batcher prints nothing");
    // The fork's shape: 4,809 executions collapse toward one pass per
    // change-point, not one pass per execution. 100 plain draws = 1 pass.
    Batcher flood;
    for (int i = 0; i < 100; ++i) {
        flood.execution_needs_new_pass(ExecKind::kDraw, false);
        flood.execution_recorded(ExecKind::kDraw, false);
    }
    check(flood.passes() == 1 && flood.executions() == 100, "100 plain draws share one pass");
}

void test_batch_mode_env() {
    // batch_mode() is read once; this process sets the env first.
    // (Default is tested by the unconfigured path: mode 0.)
    check(batch_mode() == 0, "default batch mode is 0");
}

void test_quiet_waits() {
    // LEONIDA_INDIRECT_QUIET_WAITS is set to 1 before main's tests run
    // (see main), so the tracker is enabled in this process.
    QuietWaits q;
    q.list_begin();
    // The first wait is always kept, even with nothing written.
    check(!q.may_skip_wait(), "first wait is never skipped");
    q.note_wait_performed();
    // Nothing wrote since: the next wait may be skipped.
    check(q.may_skip_wait(), "wait with nothing written since may be skipped");
    q.note_wait_skipped();
    check(q.waits_skipped() == 1, "skip counted");
    // A dispatch writes: the next wait must be performed.
    q.note_write();
    check(!q.may_skip_wait(), "wait after a write must be performed");
    q.note_wait_performed();
    check(q.waits() == 2, "two waits performed");
    // A render-target-only draw must NOT call note_write (the test
    // proves the state machine; the call-site rule is in the header).
    // Copies/clears/resolves also write.
    q.note_write();
    q.note_write();
    check(!q.may_skip_wait(), "two writes still block the skip");
    q.note_wait_performed();
    check(q.may_skip_wait(), "after the wait the slate is clean again");
    char line[512];
    check(q.summary(line, sizeof(line)), "summary prints");
    QuietWaits fresh;
    fresh.list_begin();
    check(!fresh.summary(line, sizeof(line)), "fresh tracker prints nothing");
}

}  // namespace

int main(int argc, char** argv) {
    (void)argc;
    (void)argv;
    // Quiet waits default OFF; enable for this process before any use.
    set_env("LEONIDA_INDIRECT_QUIET_WAITS", "1");
    test_batcher_mode1();
    test_batch_mode_env();
    test_quiet_waits();
    if (failures) {
        std::fprintf(stderr, "indirect_clamp_batch_test: %d FAILURES\n", failures);
        return 1;
    }
    std::fprintf(stderr, "indirect_clamp_batch_test: all checks passed\n");
    return 0;
}
