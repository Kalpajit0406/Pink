#pragma once
// Environment switches for the DLSS cluster (round 3, cluster A).
//
// Cluster E owns `runtime/src/env_switch.h` with exactly this API:
//   bool leonida_env_toggled(const char* name);    // on unless value is exactly "0"
//   bool leonida_env_asked_for(const char* name);  // on only when value is exactly "1"
// Values are cached, read once. Use it for every DLSS env flag, so a value
// like "off" can never enable a feature (the round-2 review caught two
// parsers with exactly that bug).
//
// This header is the single place that binds to it: it forwards to
// `env_switch.h` directly. (The `#else` fallback that kept the DLSS headers
// compilable before Cluster E landed was deleted in the round-3 review
// fixes — env_switch.h is in the tree now.)
//
// SPDX-License-Identifier: MIT

#include <cstdlib>
#include <cstring>

#include "env_switch.h"

namespace leonida {

// Forward to Cluster E's cached helpers (unqualified lookup finds them
// whether they live in namespace leonida or at global scope).
inline bool dlss_env_toggled(const char* name) { return leonida_env_toggled(name); }
inline bool dlss_env_asked_for(const char* name) { return leonida_env_asked_for(name); }

// Raw string value of a switch (nullptr when unset/empty). For the mode /
// preset names, which are parsed by dlss_modes.h, not booleans.
inline const char* dlss_env_value(const char* name) {
    const char* v = std::getenv(name);
    return (v && *v) ? v : nullptr;
}

}  // namespace leonida
