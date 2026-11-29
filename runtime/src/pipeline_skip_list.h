// The runtime pipeline skip-list (round 3, cluster D; takeaway #7).
//
// At pipeline creation, a named shader is refused (the pipeline is left out,
// with a reason) instead of compiled and dispatched. Fork evidence:
// trustno1-coder/VIctory-NVIDIA, crates/victory-gpu/src/pipeline/make.rs:245-290
// (`left_out()`), menu.rs:274-275.
//
//   - water light: two compute shaders by blake3 container hash
//     (`5dc3b25986622949`, `6f225b641c5b0708` — `CS_TransmissionVolumetrics_Tiled`
//     / `_Tiled_LocalLights`), skipped on 32-lane hosts when `VICTORY_WATER_LIGHT=0`;
//     measured RTX 5070, 2026-11-26: 25 fps with them, 30 without (~15 ms/frame).
//   - RT resolve: `CS_RaytracingResolve` skipped when the BVH builder is off
//     (~1,000 shaders that shade no hits while clogging the cold compiler queue).
//   - activate rays: `CS_ScreenProbes_ActivateRays` skipped when
//     `VICTORY_ACTIVATE_RAYS=0` (bisected: magenta/violet cast, no fps gain).
//   - general hash list `VICTORY_LEAVE_OUT`.
//
// IDENTIFICATION VERDICT (verified against this tree, 2026-11-29 — see
// docs/pipelines_round3.md §1): the fork's list CANNOT be trusted as-is in Pink,
// so the shipped list is EMPTY and the mechanism is gated OFF. The three reasons:
//
//   1. The fork identifies the water-light pair by BLAKE3 of the shader CONTAINER
//      bytes. Pink has no blake3 anywhere; Pink identifies shaders by SHA-256 of
//      the FSSM blob (`fssm_sha256`) or the FSPX code bytes (`fspx_code_sha256`)
//      (runtime/src/shader_library.h:841-847). A blake3(container) hash does not
//      map onto a SHA-256(FSSM) hash. Mapping them needs both hashes computed over
//      the same container bytes from a corpus run — no such mapping exists in-tree.
//   2. The fork identifies the RT-resolve / activate-rays shaders by NAME — but
//      its `named()` (make.rs:88-92) matches the literal name bytes INSIDE the
//      DXBC container (`s.container.windows(name.len())`), not a name field.
//      Pink's `ShaderEntry::name` is the translator index stem (`lib_cs_03141`,
//      `fspx/<name>`, `library/<name>` — shader_library.h:1235), NOT the title's
//      `CS_*` program name. No code in Pink searches container bytes for a name,
//      and no in-tree evidence shows the `CS_*` strings occur in the DXBC bytes
//      Pink receives at `create_graphics` / `create_compute`.
//   3. The water-light shaders are title-specific (same title, same 1.0.2.1), so
//      they exist in Pink's stream too — but existence is not identification.
//
// What this file IS: the mechanism (a skip-list consulted at pipeline creation,
// with an env kill-switch), with the list empty and gated off, plus the three
// matchers the proof needs once it exists: exact entry-name match, content
// SHA-256 match, and container-byte substring match (the fork's `named()`).
// What it is NOT: a translator rule. It must never touch tools/rdna2spirv.py
// or any translator rule (AGENTS.md: "fix, don't disable" — a shader the
// translator rejects gets a rule, not a skip list). This is a deliberate RUNTIME
// policy at pipeline creation, and every entry added later must carry its
// evidence (hash + measurement) in docs/pipelines_round3.md.
//
// Proof still needed before ANY entry ships (see the report): a corpus census
// run that logs, per compute entry, the index name, `fssm_sha256` /
// `fspx_code_sha256`, and whether the raw DXBC bytes handed to D3D12 contain
// the `CS_*` name bytes. Only a census row that ties a fork hash or a fork name
// to a Pink identity authorises a list entry.
//
// Flags (runtime/src/env_switch.h):
//   LEONIDA_PIPELINE_SKIP_LIST   "1" to enable the list (default off).
//   LEONIDA_PIPELINE_SKIP_LIST_EXTRA  comma-separated operator additions
//     (entry names or 64-hex SHA-256 hashes); empty by default. An operator
//     addition is policy, not evidence — it is logged, never silent.
//
// Pure stdlib; no Windows, no Vulkan. Tested by pipeline_skip_list_test.
#pragma once

#include <cstdlib>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "env_switch.h"

namespace leonida {

// One skip-list entry: how a shader is identified, and why it is left out.
// `kind` is "name" (exact ShaderEntry::name), "sha256" (64 lowercase hex of
// fssm_sha256 / fspx_code_sha256), or "container" (a byte substring of the raw
// DXBC container — the fork's named() mechanism, make.rs:88-92).
struct PipelineSkipEntry {
    std::string kind;
    std::string pattern;
    std::string reason;  // logged when it fires; must name the evidence
};

// The shipped list: EMPTY, deliberately. Entries are added only with the
// identification proof in the header comment above (a census row tying the
// fork's hash or name to a Pink identity). The water-light hashes
// 5dc3b25986622949 / 6f225b641c5b0708 are NOT here: they are blake3(container)
// hashes and Pink cannot identify a shader by them today.
inline const std::vector<PipelineSkipEntry>& pipeline_skip_list() {
    static const std::vector<PipelineSkipEntry> empty;
    return empty;
}

// Whether the mechanism is enabled at all. Off by default: the list is empty,
// and an empty enabled list changes nothing — but the gate stays explicit so
// a future populated list cannot turn itself on.
inline bool pipeline_skip_enabled() { return leonida_env_asked_for("LEONIDA_PIPELINE_SKIP_LIST"); }

// The operator's extra entries, parsed from LEONIDA_PIPELINE_SKIP_LIST_EXTRA
// (comma-separated; a 64-hex word is a "sha256" entry, anything else a "name"
// entry). Read fresh on every call: the operator may change it between runs,
// and a test must be able to set it. Empty entries and whitespace are skipped.
inline std::vector<PipelineSkipEntry> pipeline_skip_extra_entries(const char* text) {
    std::vector<PipelineSkipEntry> out;
    if (!text) return out;
    std::string_view rest(text);
    const auto is_hex64 = [](std::string_view s) {
        if (s.size() != 64) return false;
        for (const char c : s)
            if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return false;
        return true;
    };
    while (!rest.empty()) {
        const std::size_t comma = rest.find(',');
        std::string_view item = rest.substr(0, comma);
        rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        while (!item.empty() && (item.front() == ' ' || item.front() == '\t')) item.remove_prefix(1);
        while (!item.empty() && (item.back() == ' ' || item.back() == '\t')) item.remove_suffix(1);
        if (item.empty()) continue;
        if (is_hex64(item))
            out.push_back({"sha256", std::string(item), "operator addition (LEONIDA_PIPELINE_SKIP_LIST_EXTRA)"});
        else
            out.push_back({"name", std::string(item), "operator addition (LEONIDA_PIPELINE_SKIP_LIST_EXTRA)"});
    }
    return out;
}

// Whether one entry matches this shader. `name` is the ShaderEntry::name,
// `sha256` its fssm_sha256 (or fspx_code_sha256 when there is no FSSM hash),
// `container` the raw DXBC container bytes when the caller has them (empty
// when it does not — a "container" entry never matches without bytes).
inline bool pipeline_skip_matches(const PipelineSkipEntry& entry, std::string_view name,
                                  std::string_view sha256, std::string_view container) {
    if (entry.kind == "name") return !entry.pattern.empty() && name == entry.pattern;
    if (entry.kind == "sha256") {
        if (sha256.size() != 64 || entry.pattern.size() != 64) return false;
        for (std::size_t i = 0; i < 64; ++i) {
            const char a = sha256[i];
            const char b = entry.pattern[i];
            const auto lower = [](char c) { return (c >= 'A' && c <= 'F') ? char(c - 'A' + 'a') : c; };
            if (lower(a) != lower(b)) return false;
        }
        return true;
    }
    if (entry.kind == "container") {
        // The fork's named(): the name bytes occur anywhere in the container.
        return !entry.pattern.empty() && !container.empty() &&
               container.find(entry.pattern) != std::string_view::npos;
    }
    return false;
}

// The decision for one shader at pipeline creation: the reason it is left out,
// or nothing when it compiles. The built-in list is consulted first, then the
// operator extras. Disabled (the default) means nothing is ever skipped.
inline std::optional<std::string> pipeline_skip_decision(std::string_view name, std::string_view sha256,
                                                         std::string_view container,
                                                         const char* extra_text = nullptr) {
    if (!pipeline_skip_enabled()) return std::nullopt;
    for (const PipelineSkipEntry& entry : pipeline_skip_list())
        if (pipeline_skip_matches(entry, name, sha256, container)) return entry.reason;
    const char* extra = extra_text;
    if (!extra) {
        const char* env = std::getenv("LEONIDA_PIPELINE_SKIP_LIST_EXTRA");
        extra = env ? env : "";
    }
    for (const PipelineSkipEntry& entry : pipeline_skip_extra_entries(extra))
        if (pipeline_skip_matches(entry, name, sha256, container)) return entry.reason;
    return std::nullopt;
}

}  // namespace leonida
