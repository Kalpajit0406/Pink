// Indirect argument-clamp batching + quiet waits, MODE 1 only (round 3,
// cluster C, item #9). Fork: crates/victory-gpu/src/draw.rs:507-574
// (batches(), quiet_waits()), crates/victory-gpu/src/indirect.rs.
//
// The fork's numbers: a frame of gameplay has 4,809 indirect executions
// (3,523 mesh draws, 948 dispatches, 338 draws); each was clamped
// separately (2,355 clamps, each a dispatch between two full waits, with
// the scratch buffer moved twice). Batching opens one clamp pass at the
// first execution after a point where arguments may have changed; all
// executions up to the next such point read from it. Measured on a
// replayed frame: 84.6 ms -> 75.3 ms with clamps in 133 passes (vs 77.7 ms
// in 980). Separately, VICTORY_QUIET_WAITS=1 skips a full wait when nothing
// that writes was recorded since the last one.
//
// Pink's equivalent: runtime/src/vulkan_indirect_clamp.h already clamps
// every ExecuteIndirect call with its own compute pass (indirect_clamp.comp,
// one pass per call, emitted from vulkan_replay.h prepare/emit at
// :4320-4330, :4527-4548, :5514, :5710). This header is the MODE 1 batching
// state machine and the quiet-wait tracker that sit on top of it. The
// Vulkan equivalent of a fork "batch": one clamp pass whose scratch holds
// the records of every execution in the batch, each execution reading
// exactly the record it asks for.
//
// MODE 1 (this file, default): a batch ends at the next execution after
// any dispatch, any draw whose shaders store to buffers, or any title wait
// (a barrier / pipeline sync / barrier group). Between two executions of a
// batch there is no wait of ours: nothing between them can have changed the
// arguments. Modes 2/3 (a dispatch does not end the batch before the title
// waits; only ranges shaders were declared to write end it) depend on
// knowing ALL title wait paths, which Pink has not mapped -- they are
// documented as future work in docs/gpu_data_paths.md, not built here.
//
// STATUS (honest): the state machines are built and host-tested here. The
// wiring into the replay -- replacing the per-call prepare/emit at the four
// vulkan_replay.h sites with one pass per batch -- is NOT built: those
// sites live in vulkan_replay.h, which is outside this cluster's files.
// The integration is specified exactly in docs/gpu_data_paths.md (#9) for
// the coordinator. What IS wired here: the batcher and the quiet-wait
// tracker are header-only and the replay's existing per-call clamp is
// untouched, so this change cannot regress the current behaviour.
//
// Env vars (Cluster E shared API):
//   LEONIDA_INDIRECT_BATCH   0 = per-call clamp as today (default until
//                            the replay wiring lands); 1 = MODE 1 batching;
//                            2/3 = reserved, treated as 1 with a loud log
//                            (modes 2/3 are not built).
//   LEONIDA_INDIRECT_QUIET_WAITS  =1: skip a full wait when nothing that
//                            writes was recorded since the last one; default
//                            OFF (the fork's default too).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>

#include "env_switch.h"

namespace leonida::indirect_batch {

// What an indirect execution is, for batching purposes. The replay already
// knows all of these at prepare time (vulkan_replay.h).
enum class ExecKind : std::uint8_t { kDraw, kDrawIndexed, kDispatch, kMeshDispatch };

// Why a batch ended. Counted for the periodic log.
enum class BatchEnd : std::uint8_t { kNone, kDispatch, kStoringDraw, kTitleWait, kListEnd };

// MODE 1 batcher: accumulates executions into one clamp pass. The caller
// (the replay's prepare path) feeds every indirect execution in order and
// asks, per execution, whether a new clamp pass must open before it.
class Batcher {
  public:
    void reset() {
        open_ = false;
        executions_ = 0;
        passes_ = 0;
        batches_ = 0;
        ended_by_dispatch_ = 0;
        ended_by_storing_draw_ = 0;
        ended_by_title_wait_ = 0;
    }

    // Call before recording an execution. Returns true when a new clamp
    // pass must open before this execution (first execution of a batch).
    // MODE 1 rule: a dispatch, a draw whose shaders store to buffers, or
    // a title wait ends the current batch, so the NEXT execution opens a
    // new pass; executions in between share the open pass.
    bool execution_needs_new_pass(ExecKind /*kind*/, bool /*stores_to_buffers*/) {
        // MODE 1: whether a new pass opens depends only on whether one is
        // already open. The kind and the storing flag matter at record
        // time (execution_recorded), not here; the parameters stay so the
        // replay's prepare call site passes one shape for both calls.
        ++executions_;
        if (!open_) {
            open_ = true;
            ++passes_;
            ++batches_;
            return true;
        }
        return false;  // inside a batch: the open pass covers this record
    }

    // Call after recording an execution. Marks whether the batch must end
    // here (the next execution opens a new pass). MODE 1: dispatches and
    // storing draws end the batch; a title wait ends it too.
    BatchEnd execution_recorded(ExecKind kind, bool stores_to_buffers) {
        if (!open_) return BatchEnd::kNone;  // no open batch: nothing to end (caller bug; do not count it)
        if (kind == ExecKind::kDispatch || kind == ExecKind::kMeshDispatch) {
            open_ = false;
            ++ended_by_dispatch_;
            return BatchEnd::kDispatch;
        }
        if (stores_to_buffers) {
            open_ = false;
            ++ended_by_storing_draw_;
            return BatchEnd::kStoringDraw;
        }
        return BatchEnd::kNone;
    }

    // The title waited (barrier / pipeline sync / barrier group): the
    // batch ends, because arguments may have changed across the wait.
    BatchEnd title_wait() {
        if (!open_) return BatchEnd::kNone;
        open_ = false;
        ++ended_by_title_wait_;
        return BatchEnd::kTitleWait;
    }

    void list_end() {
        if (open_) open_ = false;
    }

    bool batch_open() const { return open_; }
    std::uint64_t executions() const { return executions_; }
    std::uint64_t passes() const { return passes_; }
    std::uint64_t batches() const { return batches_; }
    std::uint64_t ended_by_dispatch() const { return ended_by_dispatch_; }
    std::uint64_t ended_by_storing_draw() const { return ended_by_storing_draw_; }
    std::uint64_t ended_by_title_wait() const { return ended_by_title_wait_; }

    // One-line summary. False when nothing was executed (caller logs nothing).
    bool summary(char* out, std::size_t out_size) const {
        if (executions_ == 0) return false;
        std::snprintf(out, out_size,
                      "[rt] indirect batch: %llu executions in %llu clamp passes (%llu batches; ended by "
                      "dispatch %llu, storing draw %llu, title wait %llu)\n",
                      static_cast<unsigned long long>(executions_), static_cast<unsigned long long>(passes_),
                      static_cast<unsigned long long>(batches_),
                      static_cast<unsigned long long>(ended_by_dispatch_),
                      static_cast<unsigned long long>(ended_by_storing_draw_),
                      static_cast<unsigned long long>(ended_by_title_wait_));
        return true;
    }

  private:
    bool open_ = false;
    std::uint64_t executions_ = 0, passes_ = 0, batches_ = 0;
    std::uint64_t ended_by_dispatch_ = 0, ended_by_storing_draw_ = 0, ended_by_title_wait_ = 0;
};

// Batching mode, read once. Default 0 until the replay wiring lands (the
// Batcher/QuietWaits have no callers yet): a default-on mode would claim
// behaviour nothing reads. 2/3 are not built: they fall back to 1 with a
// loud log, so a stale boot.ps1 line can never silently enable an
// unimplemented mode.
inline unsigned batch_mode() {
    static const unsigned mode = [] {
        const char* v = std::getenv("LEONIDA_INDIRECT_BATCH");
        if (!v || !*v) return 0u;
        const unsigned m = static_cast<unsigned>(std::strtoul(v, nullptr, 10));
        if (m == 0 || m == 1) return m;
        std::fprintf(stderr,
                     "[rt] indirect batch: LEONIDA_INDIRECT_BATCH=%u is not built (modes 2/3 depend on knowing "
                     "all title wait paths); using MODE 1\n",
                     m);
        return 1u;
    }();
    return mode;
}

inline bool batching_enabled() { return batch_mode() != 0; }

// ---------------------------------------------------------------------------
// Quiet waits: skip a full wait (a barrier-group / clamp-pass drain, a
// vkCmdPipelineBarrier that drains the queue) when nothing that writes was
// recorded since the last one. The fork's rule (draw.rs quiet_waits()):
// what writes is dispatches, draws whose shaders store to buffers or
// textures, copies, clears and resolves. Draws that only write render
// targets and depth are NOT waited for by these (their textures move state
// at use). The first wait in each host list is always kept.
// ---------------------------------------------------------------------------
class QuietWaits {
  public:
    void list_begin() {
        writes_since_wait_ = 0;
        waits_ = 0;
        waits_skipped_ = 0;
        first_wait_kept_ = false;
    }

    // Record something that writes (dispatch, storing draw, copy, clear,
    // resolve). Render-target/depth-only draws must NOT call this.
    void note_write() { ++writes_since_wait_; }

    // Ask whether a full wait may be skipped. Returns true when skipping is
    // safe: quiet waits are enabled, this is not the first wait in the
    // list, and nothing wrote since the last wait. The first wait is
    // always kept (it drains work from before the list started).
    bool may_skip_wait() {
        if (!quiet_waits_enabled()) return false;
        if (!first_wait_kept_) return false;  // first wait always kept
        return writes_since_wait_ == 0;
    }

    // Record the outcome: the caller skipped the wait, or performed it.
    void note_wait_skipped() { ++waits_skipped_; }
    void note_wait_performed() {
        ++waits_;
        first_wait_kept_ = true;
        writes_since_wait_ = 0;
    }

    std::uint64_t waits() const { return waits_; }
    std::uint64_t waits_skipped() const { return waits_skipped_; }

    bool summary(char* out, std::size_t out_size) const {
        if (waits_ == 0 && waits_skipped_ == 0) return false;
        std::snprintf(out, out_size,
                      "[rt] indirect quiet waits: %llu full waits performed, %llu skipped (nothing wrote since "
                      "the last one)\n",
                      static_cast<unsigned long long>(waits_), static_cast<unsigned long long>(waits_skipped_));
        return true;
    }

  private:
    static bool quiet_waits_enabled() {
        static const bool on = leonida_env_asked_for("LEONIDA_INDIRECT_QUIET_WAITS");
        return on;
    }
    std::uint64_t writes_since_wait_ = 0, waits_ = 0, waits_skipped_ = 0;
    bool first_wait_kept_ = false;
};

}  // namespace leonida::indirect_batch
