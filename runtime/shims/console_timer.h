#pragma once

// High-resolution waitable timer for the runtime's audio sleeps (item 8).
//
// `timeBeginPeriod(1)` is already process-wide (main.cpp), so every audio wait already runs at
// 1 ms timer resolution — "finer waits" can only mean sub-millisecond. The Windows mechanism for
// that is a high-resolution waitable timer: CreateWaitableTimerExW with
// CREATE_WAITABLE_TIMER_HIGH_RESOLUTION (~0.5 ms on Win10 1803+), SetWaitableTimer with a relative
// due time in 100 ns units, and WaitForMultipleObjects alongside the stop/wake event so the thread
// still wakes immediately on it. This exact pattern already exists in the tree three times
// (gameinput.cpp:2111-2118, d3d12_xs_device.cpp:2424-2445, d3d12_xs_list_values.h:544/587-588) —
// this helper is the shared form of it, modelled on mmcss.h (RAII, Windows-only, no-op elsewhere).
//
// LEONIDA_CONSOLE_TIMERS (1/true/on) enables it; default OFF — the mechanism is new, its benefit
// is unmeasured (no oversleep evidence yet; both call sites now count max oversleep, so the Dell
// run can A/B it), and it must be validated before it becomes the default. When the high-res timer
// cannot be created, the constructor falls back to a plain waitable timer, then to no timer at all
// (wait_for degrades to WaitForSingleObject on the event); timeBeginPeriod(1) stays everywhere —
// the console timer does not replace it. No numeric tuning: the intervals stay 2 ms (XMA pump) and
// 10 ms (silent-audio clock); only the wake precision changes.

#ifdef _WIN32
#include <windows.h>
#endif

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <thread>

namespace leonida {

// Env-flag parser for this default-OFF feature: only "1", "true", "on" (any case) enable.
// A first-letter match is NOT enough: "off" starts with 'o' and used to enable the timer it
// names (review F2). Anything else — "0", "false", "off", unset, garbage — leaves it off.
inline bool console_timer_env_on(const char* v) {
    if (!v || !*v) return false;
    if (v[0] == '1' && v[1] == '\0') return true;
    auto ci_eq = [](const char* a, const char* b) {
        for (; *a && *b; ++a, ++b) {
            const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + ('a' - 'A')) : *a;
            const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + ('a' - 'A')) : *b;
            if (ca != cb) return false;
        }
        return *a == *b;
    };
    return ci_eq(v, "true") || ci_eq(v, "on");
}

class ConsoleTimer {
public:
    ConsoleTimer() {
#ifdef _WIN32
        const char* v = std::getenv("LEONIDA_CONSOLE_TIMERS");
        const bool enabled = console_timer_env_on(v);
        if (!enabled) return;
        timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                        TIMER_ALL_ACCESS);
        if (!timer_) timer_ = CreateWaitableTimerW(nullptr, FALSE, nullptr);
        if (!timer_) {
            std::fprintf(stderr, "[rt] console_timer: high-resolution timer unavailable, "
                                 "audio waits stay on the system tick\n");
        }
#endif
    }
    ~ConsoleTimer() {
#ifdef _WIN32
        if (timer_) CloseHandle(timer_);
#endif
    }
    ConsoleTimer(const ConsoleTimer&) = delete;
    ConsoleTimer& operator=(const ConsoleTimer&) = delete;
    bool enabled() const {
#ifdef _WIN32
        return timer_ != nullptr;
#else
        return false;
#endif
    }

    // Wait up to `ms` (fractional allowed) for `event` to be set; returns true if the event was
    // set, false on timeout. `event` may be a stop event (silent audio: true means stop) or a wake
    // event (XMA pump: true means work arrived) — the caller decides what the signal means. Never
    // waits on the timer alone: a thread that must observe its stop event always waits on both.
    bool wait_for(
#ifdef _WIN32
        HANDLE event,
#else
        void* event,
#endif
        double ms) {
#ifdef _WIN32
        if (ms <= 0.0) return WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
        if (!timer_) return WaitForSingleObject(event, static_cast<DWORD>(ms)) == WAIT_OBJECT_0;
        LARGE_INTEGER due{};
        // Relative due time, negative, in 100 ns units; at least 1 (100 ns) so a zero due never
        // becomes an absolute time.
        due.QuadPart = -static_cast<LONGLONG>(ms * 10000.0);
        if (due.QuadPart > -1) due.QuadPart = -1;
        if (!SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) {
            return WaitForSingleObject(event, static_cast<DWORD>(ms)) == WAIT_OBJECT_0;
        }
        const HANDLE handles[2] = {event, timer_};
        const DWORD r = WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        return r == WAIT_OBJECT_0;
#else
        (void)event;
        std::this_thread::sleep_for(std::chrono::duration<double, std::milli>(ms));
        return false;
#endif
    }

private:
#ifdef _WIN32
    HANDLE timer_ = nullptr;
#endif
};

}  // namespace leonida
