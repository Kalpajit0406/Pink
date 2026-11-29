// Frame generation paused in movies (cluster E, round 3).
//
// Fork evidence: crates/victory-gpu/src/host/menu.rs:240
// (VICTORY_MOVIE_GATE, "FRAME GEN PAUSED IN MOVIES"). FG during cutscenes /
// movies is where generated-frame artefacts are most visible and least
// useful. The fork notes the gate must read the title's movie/cutscene state,
// not a timer: in the world the title works a Bink movie about every frame,
// so a naive "movie flag set" check would leave FG off for the whole game —
// the state to gate on is the title's cutscene/movie playback state. No
// such state exists in the presenter yet (see runtime/src/ffx_framegen.h):
// the presenter side (set_movie_playing) has no caller, so the gate reads
// "not playing" until that lands.
//
// Pink wiring (not done here — the FG stage lives in ffx_framegen.h, owned
// by another cluster this round): the presenter calls
// leonida::fg_movie_gate::set_movie_playing(bool) when the title's
// movie/cutscene state changes, and the frame-generation submit path calls
// should_generate_frames() before generating. Default is ON (gate active):
// LEONIDA_MOVIE_GATE=0 disables the gate entirely.
#pragma once

#include <atomic>
#include <cstdlib>
#include <cstring>

#include "env_switch.h"

namespace leonida::fg_movie_gate {

inline std::atomic<bool>& movie_playing_slot() {
    static std::atomic<bool> playing{false};
    return playing;
}

// Called by the presenter when the title's movie/cutscene state changes.
inline void set_movie_playing(bool playing) {
    movie_playing_slot().store(playing, std::memory_order_relaxed);
}

inline bool movie_playing() { return movie_playing_slot().load(std::memory_order_relaxed); }

// True when frame generation may run this frame. The gate is on unless
// LEONIDA_MOVIE_GATE is exactly "0" (toggled semantics).
inline bool should_generate_frames() {
    if (!leonida_env_toggled("LEONIDA_MOVIE_GATE")) return true;
    return !movie_playing();
}

}  // namespace leonida::fg_movie_gate
