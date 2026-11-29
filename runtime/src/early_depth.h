// Early-depth translator flag (cluster E, round 3).
//
// Fork evidence: crates/victory-gpu/src/shader_cache.rs:136-142 — pixel
// programs whose console code tests depth before them get the host's early
// depth-stencil test when VICTORY_EARLY_DEPTH=1; the flag is keyed into the
// shader-cache hash, so translations cached without it are never served
// with it.
//
// Pink equivalent: LEONIDA_EARLY_DEPTH=1. Two parts:
//   (1) this header: the flag read (asked_for: off unless exactly "1") and
//       the cache-key contribution, so the gr- journal / manifest key can
//       include it exactly like the fork's shader-cache key does;
//   (2) the pipeline-emission half — emitting pipelines with early fragment
//       tests where the console shader tests depth first — which is a
//       translator + vulkan_replay pipeline-creation change and is NOT done
//       here: it needs the console shader's depth-test order out of the
//       translator (tools/rdna2spirv.py) and a VkPipelineDepthStencilState
//       with earlyFragmentTests at create_graphics time. This header is the
//       decision + keying half; the emission half is an honest remainder
//       (see research/cluster_E_report.md).
//
// How to tell whether a console pixel shader "tests depth before" its
// colour work: the translator must record, per pixel program, whether the
// first depth-affecting instruction (depth test / depth write / stencil op
// in the console program order) precedes the first colour-store
// instruction. That ordering fact is what early_depth_applies() consumes.
#pragma once

#include <cstdlib>
#include <cstring>

#include "env_switch.h"

namespace leonida::early_depth {

// Off unless exactly "1" (asked_for semantics — this changes translation,
// so it must never be on by accident).
inline bool enabled() { return leonida_env_asked_for("LEONIDA_EARLY_DEPTH"); }

// The cache-key contribution: empty when the flag is off, so existing
// journal entries keep their keys; the flag string when on, so a run with
// the flag never reads a translation cached without it (fork: shader_cache.rs).
inline const char* cache_key_fragment() {
    return enabled() ? "LEONIDA_EARLY_DEPTH=1" : "";
}

// Whether a pixel pipeline gets early fragment tests: the flag is on AND the
// console program tests depth before its first colour store. `depth_first`
// comes from the translator's per-program record (see the header comment).
inline bool early_depth_applies(bool depth_first) { return enabled() && depth_first; }

}  // namespace leonida::early_depth
