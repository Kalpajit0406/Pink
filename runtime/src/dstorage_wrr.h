// DirectStorage weighted round-robin scheduling (round 3, cluster D;
// takeaway #19).
//
// Fork evidence: trustno1-coder/VIctory-NVIDIA,
// crates/victory-hle/src/modules/dstorage.rs:1-20 (module doc) and :796-833
// (`COST`, `STAGING`, `Lanes`). Submitted requests of every queue run on one
// worker pool, in parallel, started in queue order, queues served by weighted
// round robin over priorities — about 10x per level, counted against request
// sizes (`COST = [100, 10, 1]` per class; virtual time = bytes x cost;
// round-robin among lanes of a class by bytes started). In-flight compressed
// source is capped at the staging buffer's worth (32 MiB, the console
// default). Completion stays in order: a status entry is written once every
// request enqueued before it on its queue has finished, with the first failure
// in queue order.
//
// Pink today (round 2, B2): the staging queue cap is count-based FIFO
// (`LEONIDA_TITLE_FILL_QUEUE_MAX`, 1024, runtime/shims/d3d12_vulkan_device.cpp
// :16178) and each DirectStorage queue runs its own worker thread
// (runtime/shims/dstorage.cpp). WRR adds priority (world-load-critical
// requests first) plus a byte-based in-flight cap. It is about ORDERING, not
// bounding: Pink's per-frame byte budget already bounds fills per pass.
//
// What this file is: the scheduler itself — lanes, virtual-time WRR, the
// staging cap, in-order completion — as pure logic with no thread, no file,
// no Vulkan. What it is NOT (yet): the wiring. Pink's queues each own a
// worker thread today, so there is no single pool for the scheduler to
// schedule over; wiring it in means replacing the per-queue workers with one
// shared pool, which is a dstorage.cpp change outside this cluster's files.
// The scheduler is built and tested here; the pool refactor is the deferred
// wiring step, named in docs/pipelines_round3.md §5 with the exact seam
// (each queue's `worker_` + `run()` in dstorage.cpp).
//
// Priority classes (the console's four, folded onto the fork's three costs):
//   realtime -> cost 1, high -> cost 10, normal -> cost 10? No — the fork's
//   COST is [100, 10, 1] over three classes (low, normal, high+realtime).
//   Pink's DSTORAGE_PRIORITY is LOW / NORMAL / HIGH / REALTIME. The mapping
//   keeps the fork's ~10x-per-level shape: LOW 100, NORMAL 10, HIGH 1,
//   REALTIME 1 (realtime and high share the cheapest class; realtime wins
//   ties by submission order, and by the lane clock within the class).
// A lane is one queue. Virtual time per class advances by bytes x cost on
// each start; the next start goes to the lane whose class clock is smallest
// (on a tie the cheaper class first, so a HIGH request submitted after a LOW
// one still starts before it), and within a class to the lane whose own clock
// is smallest (fewest bytes started). Ties break by submission sequence, so
// queue order is preserved inside a lane and start order is deterministic.
//
// In-flight cap: compressed source bytes held by running requests may not
// exceed `staging_bytes` (default 32 MiB, the console default). A start that
// would exceed it waits for a finish; a single request larger than the whole
// cap is still started alone (otherwise it could never run).
//
// In-order completion: each lane tracks, per request, whether it finished
// and its failure (if any). `complete_up_to(lane)` returns the requests
// whose status entries may now be written: the longest finished prefix of
// the lane, carrying the first failure in queue order (or success when the
// prefix has none). A status entry is written only for that prefix — never
// for a later request while an earlier one is still running.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <optional>
#include <string>
#include <vector>

namespace leonida::dstorage_wrr {

// Priority weights per class, as the console's: about 10x per level,
// counted against request sizes (fork COST = [100, 10, 1]).
inline constexpr std::uint64_t kCostLow = 100;
inline constexpr std::uint64_t kCostNormal = 10;
inline constexpr std::uint64_t kCostHigh = 1;
inline constexpr std::uint64_t kCostRealtime = 1;

// The console's default staging buffer: the in-flight compressed-source cap.
inline constexpr std::uint64_t kStagingBytesDefault = std::uint64_t{32} << 20;

enum class Priority : std::uint8_t { Low = 0, Normal = 1, High = 2, Realtime = 3 };

// The cost class a priority belongs to (0 = dearest, 2 = cheapest).
inline unsigned cost_class(Priority p) {
    switch (p) {
        case Priority::Low: return 0;
        case Priority::Normal: return 1;
        case Priority::High:
        case Priority::Realtime: return 2;
    }
    return 1;
}

inline std::uint64_t cost_per_byte(Priority p) {
    switch (cost_class(p)) {
        case 0: return kCostLow;
        case 1: return kCostNormal;
        default: return kCostHigh;
    }
}

// One submitted request, as the scheduler sees it. `id` is the queue's own
// sequence (submission order); `bytes` is the compressed source size (0 for
// a status entry / fence signal / event — a mark, not a read).
struct Request {
    std::uint64_t id = 0;
    Priority priority = Priority::Normal;
    std::uint64_t bytes = 0;
    bool is_mark = false;  // status entry, fence signal, event: no bytes, no staging
};

// A lane is one queue: its requests in submission order, and how many bytes
// it has started (its own round-robin clock within its class).
struct Lane {
    std::uint64_t queue_id = 0;
    Priority priority = Priority::Normal;
    std::deque<Request> unsubmitted;  // enqueued, not yet started
    // Submitted, in sequence order: whether each finished, and its failure.
    struct Submitted {
        std::uint64_t id = 0;
        bool finished = false;
        bool failed = false;
        std::string error;
    };
    std::deque<Submitted> submitted;
    std::uint64_t bytes_started = 0;  // this lane's clock within its class
    std::uint64_t running_bytes = 0;  // compressed source currently in flight
};

// The scheduler: lanes, per-class virtual time, the staging cap.
class Scheduler {
public:
    explicit Scheduler(std::uint64_t staging_bytes = kStagingBytesDefault)
        : staging_bytes_(staging_bytes) {}

    std::uint64_t staging_bytes() const { return staging_bytes_; }
    std::uint64_t staged_bytes() const { return staged_; }

    void add_lane(std::uint64_t queue_id, Priority priority) {
        lanes_.push_back(Lane{queue_id, priority, {}, {}, 0, 0});
    }

    Lane* lane(std::uint64_t queue_id) {
        for (Lane& l : lanes_)
            if (l.queue_id == queue_id) return &l;
        return nullptr;
    }

    // Enqueues a request on its lane (submission order preserved).
    bool enqueue(std::uint64_t queue_id, const Request& request) {
        Lane* l = lane(queue_id);
        if (!l) return false;
        l->unsubmitted.push_back(request);
        return true;
    }

    // The next request to start, or nothing when no lane may start (all
    // empty, or the staging cap is full). Picks the lane whose class clock
    // is smallest; within a class the lane whose own clock is smallest;
    // ties by the earliest submission sequence. A mark (0 bytes) never
    // waits on the staging cap. A request larger than the whole cap starts
    // alone when nothing else is in flight.
    std::optional<std::pair<std::uint64_t, Request>> next_to_start() {
        const Lane* best = nullptr;
        for (const Lane& l : lanes_) {
            if (l.unsubmitted.empty()) continue;
            const Request& r = l.unsubmitted.front();
            if (!can_start(l, r)) continue;
            if (!best || precedes(l, *best)) best = &l;
        }
        if (!best) return std::nullopt;
        Lane& l = *lane(best->queue_id);
        Request r = l.unsubmitted.front();
        l.unsubmitted.pop_front();
        l.submitted.push_back({r.id, false, false, {}});
        l.bytes_started += r.bytes;
        class_clock_[cost_class(l.priority)] += r.bytes * cost_per_byte(l.priority);
        lane_clock_[cost_class(l.priority)] = l.bytes_started;
        if (!r.is_mark) {
            staged_ += r.bytes;
            l.running_bytes += r.bytes;
        }
        return std::pair<std::uint64_t, Request>{l.queue_id, r};
    }

    // Marks a request finished and releases its in-flight bytes.
    bool finish_bytes(std::uint64_t queue_id, std::uint64_t id, std::uint64_t bytes, bool failed = false,
                      const std::string& error = {}) {
        Lane* l = lane(queue_id);
        if (!l) return false;
        for (Lane::Submitted& s : l->submitted) {
            if (s.id != id || s.finished) continue;
            s.finished = true;
            s.failed = failed;
            s.error = error;
            staged_ -= std::min(staged_, bytes);
            l->running_bytes -= std::min(l->running_bytes, bytes);
            return true;
        }
        return false;
    }

    // The requests whose status entries may now be written on this lane:
    // the longest finished prefix, in order, with the first failure in
    // queue order (empty error when the prefix has none). The prefix is
    // consumed (removed from the lane) when `consume` is true.
    struct Completion {
        std::vector<std::uint64_t> ids;
        bool failed = false;
        std::string first_error;
    };

    Completion complete_up_to(std::uint64_t queue_id, bool consume = true) {
        Completion out;
        Lane* l = lane(queue_id);
        if (!l) return out;
        std::size_t n = 0;
        for (const Lane::Submitted& s : l->submitted) {
            if (!s.finished) break;
            out.ids.push_back(s.id);
            if (s.failed && !out.failed) {
                out.failed = true;
                out.first_error = s.error;
            }
            ++n;
        }
        if (consume && n) l->submitted.erase(l->submitted.begin(), l->submitted.begin() + static_cast<std::ptrdiff_t>(n));
        return out;
    }

    std::uint64_t class_clock(unsigned cls) const { return class_clock_[cls]; }

private:
    bool can_start(const Lane&, const Request& r) const {
        if (r.is_mark || r.bytes == 0) return true;
        if (staged_ + r.bytes <= staging_bytes_) return true;
        // Larger than the whole cap: starts alone, never waits forever.
        return staged_ == 0 && r.bytes > staging_bytes_;
    }

    // Whether lane `a` precedes lane `b` for the next start: smallest class
    // clock first; on a tie the cheaper class first (a HIGH request submitted
    // after a LOW one still starts before it — otherwise priority would only
    // matter after the first start); then smallest lane clock within the
    // class; then the earliest front-request id (submission order).
    bool precedes(const Lane& a, const Lane& b) const {
        const unsigned ca = cost_class(a.priority);
        const unsigned cb = cost_class(b.priority);
        if (class_clock_[ca] != class_clock_[cb]) return class_clock_[ca] < class_clock_[cb];
        if (ca != cb) return ca > cb;
        if (a.bytes_started != b.bytes_started) return a.bytes_started < b.bytes_started;
        return a.unsubmitted.front().id < b.unsubmitted.front().id;
    }

    std::vector<Lane> lanes_;
    std::uint64_t staging_bytes_;
    std::uint64_t staged_ = 0;
    // Virtual time per cost class (bytes x cost), and the lane clock of the
    // last start in each class (kept for diagnostics; precedes() uses the
    // lanes' own bytes_started within a class).
    std::uint64_t class_clock_[3] = {0, 0, 0};
    std::uint64_t lane_clock_[3] = {0, 0, 0};
};

}  // namespace leonida::dstorage_wrr
