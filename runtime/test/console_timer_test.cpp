// Console timer (item 8): the header-only helper in runtime/shims/console_timer.h. On Linux the
// helper is a no-op stub (the audio shims are Windows-only), so this test checks the fallback
// contract: enabled() is false, and wait_for sleeps approximately the requested time and returns
// false (no event can be set). The Windows behaviour (high-resolution waitable timer, event wake)
// is verified on the Dell run from the oversleep counters, not here.
#include <cassert>
#include <chrono>
#include <cstdio>

#include "../shims/console_timer.h"

int main() {
    leonida::ConsoleTimer timer;
#ifndef _WIN32
    assert(!timer.enabled());
    // wait_for with no timer sleeps for the requested duration and reports "not set".
    const auto t0 = std::chrono::steady_clock::now();
    assert(!timer.wait_for(nullptr, 5.0));
    const auto waited_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    assert(waited_ms >= 4 && waited_ms < 500);
    // A zero wait returns immediately.
    const auto z0 = std::chrono::steady_clock::now();
    assert(!timer.wait_for(nullptr, 0.0));
    assert(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - z0)
               .count() < 500);
#else
    // On Windows the timer exists only with LEONIDA_CONSOLE_TIMERS=1/true/on; without it, enabled()
    // is false and wait_for still waits on the event (the plain-wait fallback). Either way the call
    // must not crash and must return within the requested time plus slack.
    (void)timer;
    std::printf("[test] console timer: Windows build, no Linux fallback assertions apply\n");
#endif
    std::printf("[test] console timer passed\n");
    return 0;
}
