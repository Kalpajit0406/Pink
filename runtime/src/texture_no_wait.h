// Texture-no-wait refresh decision (cluster E, round 3).
//
// Fork evidence: crates/victory-gpu/src/texture.rs:554, draw.rs:3347,
// host.rs:13907 — texture refreshes proceed without waiting for title memory
// to hold still (accepting a possibly-stale fill, retried next pass), counted
// per frame as "texture refreshes that did not wait".
//
// VERIFICATION (done, see research/cluster_E_report.md): Pink's fill path
// DOES wait. runtime/src/vulkan_backend.h:1691 sets
// kTitleWriteWaitNs = 250 ms, and :1706/:1728 call
// wait_submitted_locked(kTitleWriteWaitNs, "vkWaitSemaphores (title texture
// upload)" / "(title staging)") — the refresh waits up to 250 ms for
// submitted work before writing, and on timeout the write is skipped this
// time (the texture stays stale for a later refresh pass, round-2 report
// §A3). That is the same quiescence wait the fork removed.
//
// This header is the flag + the decision function. The one-line call-site
// change lives in vulkan_backend.h, which another cluster owns this round,
// so it is NOT applied here — the exact edit is:
//
//   // in the title-texture refresh path, next to the wait_submitted_locked
//   // calls (vulkan_backend.h:1706, :1728):
//   const std::uint64_t wait_ns = leonida::texture_no_wait::enabled()
//       ? 0 : kTitleWriteWaitNs;  // 0 = do not wait for title memory to hold still
//
// A 0 ns wait must keep the existing timeout behaviour (skip this time,
// texture stays stale, retried next pass) — the only change is that the
// wait is skipped, never the skip itself.
#pragma once

#include "env_switch.h"

namespace leonida::texture_no_wait {

// Off unless exactly "1": skipping the quiescence wait trades a possibly
// stale fill for no stall, so it must never be on by accident.
inline bool enabled() { return leonida_env_asked_for("LEONIDA_TEXTURE_NO_WAIT"); }

}  // namespace leonida::texture_no_wait
