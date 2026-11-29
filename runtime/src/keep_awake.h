// Keep-awake for the whole run (cluster E, round 3).
//
// Fork evidence: crates/victory-hle/src/awake.rs:11-15,
// crates/victory-hle/src/modules/gameinput.rs:2356,2509.
//   SetThreadExecutionState(ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED).
// The title's pad input arrives through GameInput's synthetic pad, which
// Windows' activity timer never counts, so Windows turns the display off
// mid-session on its timeout. A display+sleep request is held for the whole
// run (LEONIDA_KEEP_AWAKE=0 opts out).
//
// Wiring: construct one leonida::KeepAwake at process start (main.cpp, next
// to the other one-shot process setup) and keep it alive until exit; the
// destructor clears the request. Windows-only; a no-op elsewhere.
#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "env_switch.h"

namespace leonida {

class KeepAwake {
  public:
    KeepAwake() {
        // Opt-out on exactly "0" (toggled semantics), through the shared
        // env_switch API (review fix F9), not a local getenv parser.
        if (!leonida_env_toggled("LEONIDA_KEEP_AWAKE")) return;
        previous_ = SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED |
                                            ES_SYSTEM_REQUIRED);
        active_ = true;
    }

    ~KeepAwake() {
        if (active_) SetThreadExecutionState(ES_CONTINUOUS);
    }

    KeepAwake(const KeepAwake&) = delete;
    KeepAwake& operator=(const KeepAwake&) = delete;

    bool active() const { return active_; }

  private:
    EXECUTION_STATE previous_ = 0;
    bool active_ = false;
};

}  // namespace leonida

#else

namespace leonida {
class KeepAwake {
  public:
    KeepAwake() = default;
    bool active() const { return false; }
};
}  // namespace leonida

#endif
