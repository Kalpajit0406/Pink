// DirectStorage weighted round-robin scheduler (runtime/src/dstorage_wrr.h):
// 10x per priority level counted against request sizes, in-flight compressed
// source capped at the staging buffer's worth (32 MiB), completion in order.
// CPU only, no Vulkan, no game data: every request below is synthetic.

#include "../src/dstorage_wrr.h"

#include <atomic>
#include <cstdio>

namespace {

using namespace leonida::dstorage_wrr;

std::atomic<int> failures = 0;
void check(bool ok, const char* what) {
    if (ok) return;
    std::printf("FAIL: %s\n", what);
    ++failures;
}

constexpr std::uint64_t kMiB = std::uint64_t{1} << 20;

Request req(std::uint64_t id, std::uint64_t bytes, bool mark = false) {
    Request r;
    r.id = id;
    r.bytes = bytes;
    r.is_mark = mark;
    return r;
}

}  // namespace

int main() {
    // Costs: 10x per level (LOW 100, NORMAL 10, HIGH 1, REALTIME 1).
    check(cost_per_byte(Priority::Low) == 100, "LOW costs 100 per byte");
    check(cost_per_byte(Priority::Normal) == 10, "NORMAL costs 10 per byte");
    check(cost_per_byte(Priority::High) == 1, "HIGH costs 1 per byte");
    check(cost_per_byte(Priority::Realtime) == 1, "REALTIME costs 1 per byte");
    check(cost_class(Priority::Low) == 0 && cost_class(Priority::Normal) == 1 &&
              cost_class(Priority::High) == 2 && cost_class(Priority::Realtime) == 2,
          "HIGH and REALTIME share the cheapest class");

    // Priority beats submission order: a HIGH request starts before a LOW one
    // submitted earlier (world-load-critical requests first).
    {
        Scheduler s;
        s.add_lane(1, Priority::Low);
        s.add_lane(2, Priority::High);
        check(s.enqueue(1, req(10, 1 * kMiB)), "enqueue LOW");
        check(s.enqueue(2, req(20, 1 * kMiB)), "enqueue HIGH");
        const auto first = s.next_to_start();
        check(first && first->first == 2 && first->second.id == 20, "HIGH starts before LOW");
        const auto second = s.next_to_start();
        check(second && second->first == 1 && second->second.id == 10, "LOW starts second");
        check(!s.next_to_start().has_value(), "nothing left to start");
    }

    // Within a class, the lane whose own clock is smallest starts next:
    // two NORMAL lanes alternate by bytes started.
    {
        Scheduler s;
        s.add_lane(1, Priority::Normal);
        s.add_lane(2, Priority::Normal);
        s.enqueue(1, req(1, 1 * kMiB));
        s.enqueue(1, req(2, 1 * kMiB));
        s.enqueue(2, req(3, 1 * kMiB));
        s.enqueue(2, req(4, 1 * kMiB));
        const auto a = s.next_to_start();
        check(a && a->first == 1 && a->second.id == 1, "first NORMAL start is lane 1 (tie: earliest id)");
        const auto b = s.next_to_start();
        check(b && b->first == 2 && b->second.id == 3, "second NORMAL start is lane 2 (smaller clock)");
        const auto c = s.next_to_start();
        check(c && c->first == 1 && c->second.id == 2, "third NORMAL start is lane 1 again");
    }

    // The staging cap (32 MiB): a second 20 MiB request cannot start while
    // the first is in flight; finishing it frees the cap.
    {
        Scheduler s;
        s.add_lane(1, Priority::Normal);
        s.enqueue(1, req(1, 20 * kMiB));
        s.enqueue(1, req(2, 20 * kMiB));
        const auto a = s.next_to_start();
        check(a && a->second.id == 1, "first 20 MiB request starts");
        check(s.staged_bytes() == 20 * kMiB, "20 MiB staged");
        check(!s.next_to_start().has_value(), "second 20 MiB request waits on the cap");
        check(s.finish_bytes(1, 1, 20 * kMiB), "first request finishes");
        check(s.staged_bytes() == 0, "cap freed");
        const auto b = s.next_to_start();
        check(b && b->second.id == 2, "second 20 MiB request starts after the finish");
    }

    // A request larger than the whole cap starts alone when nothing is in flight.
    {
        Scheduler s;
        s.add_lane(1, Priority::Normal);
        s.enqueue(1, req(1, 64 * kMiB));
        const auto a = s.next_to_start();
        check(a && a->second.id == 1, "oversize request starts alone");
    }

    // A mark (0 bytes) never waits on the staging cap.
    {
        Scheduler s;
        s.add_lane(1, Priority::Normal);
        s.enqueue(1, req(1, 32 * kMiB));
        s.enqueue(1, req(2, 0, true));
        check(s.next_to_start().has_value(), "32 MiB request starts");
        const auto mark = s.next_to_start();
        check(mark && mark->second.id == 2, "mark starts while the cap is full");
    }

    // Completion stays in order: a status entry is written once every request
    // enqueued before it on its queue has finished, with the first failure in
    // queue order.
    {
        Scheduler s;
        s.add_lane(1, Priority::Normal);
        s.enqueue(1, req(1, 1 * kMiB));
        s.enqueue(1, req(2, 1 * kMiB));
        s.enqueue(1, req(3, 1 * kMiB));
        s.next_to_start();
        s.next_to_start();
        s.next_to_start();
        s.finish_bytes(1, 2, 1 * kMiB, true, "second failed");
        Scheduler::Completion c = s.complete_up_to(1);
        check(c.ids.empty(), "nothing completes while the first is unfinished");
        s.finish_bytes(1, 1, 1 * kMiB);
        c = s.complete_up_to(1);
        check(c.ids.size() == 2 && c.failed && c.first_error == "second failed",
              "first two complete, first failure in queue order");
        s.finish_bytes(1, 3, 1 * kMiB, true, "third failed");
        c = s.complete_up_to(1);
        check(c.ids.size() == 1 && c.failed && c.first_error == "third failed",
              "third completes with its own failure");
        c = s.complete_up_to(1);
        check(c.ids.empty(), "nothing left to complete");
        check(!s.finish_bytes(1, 3, 1 * kMiB), "a finished request cannot finish twice");
    }

    // Unknown lanes and empty schedulers do nothing.
    {
        Scheduler s;
        check(!s.enqueue(9, req(1, 1)), "enqueue on an unknown lane fails");
        check(!s.next_to_start().has_value(), "empty scheduler starts nothing");
        check(!s.finish_bytes(9, 1, 1), "finish on an unknown lane fails");
        check(s.complete_up_to(9).ids.empty(), "complete on an unknown lane is empty");
    }

    if (failures) std::printf("%d failures\n", failures.load());
    return failures.load();
}
