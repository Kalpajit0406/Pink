#pragma once
// Pink's NGX identity for Streamline / DLSS (round 3, cluster A).
//
// FINAL, not a draft: the forwarded Streamline/NGX deep research
// (~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md,
// Topic 2) confirms this is the DOCUMENTED no-NVIDIA-ID path, not just fork
// practice. `sl::Preferences` (Streamline 2.14.16, include/sl_core_types.h,
// verified against the fetched SDK headers):
//   applicationId — "Optional - Id provided by NVIDIA, if not specified
//                    then engine type and version are required"
//   engine        — "Optional - Type of the rendering engine used, if not
//                    specified then applicationId is required"
//                    (default EngineType::eCustom)
//   projectId     — "Optional - GUID (like for example
//                    'a0f57b54-1daf-4934-90ae-c4035c19df04')"
// and the DLSS Programming Guide (310.6.0 §2.2): "If your NVIDIA contact
// did not provide you an ID for this purpose, use ProjectDesc with
// NVSDK_NGX_ENGINE_TYPE_CUSTOM." So: application_id = 0 + a self-generated
// project UUID + ENGINE_CUSTOM + an engine version. What breaks with
// NEITHER is the familiar pair: "Please provide correct application id
// when calling slInit - NGX based features will be disabled" /
// "Missing NGX context - DLSSContext cannot run".
//
// THE UUID BELOW IS PINK'S OWN. It was minted fresh (python uuid4,
// 2026-11-29) for this project. NEVER copy the VIctory-NVIDIA fork's UUID
// (6f0d7b2e-3a41-4c1e-9b57-2d8e4f1a9c30, streamline.rs:56-57) — that UUID
// belongs to that project; using it would impersonate its project
// identity. The two UUIDs differ in every group; the test pins Pink's.
//
// THE COST, stated honestly (NVIDIA DLSS SR checklist item 1,
// https://developer.nvidia.com/rtx/streamline/get-started): "Future
// hardware support, bug fixes, and over-the-air updates for DLSS Super
// Resolution may not work in the absence of [a game-specific application
// ID]." A self-generated UUID buys DLSS evaluation today; it does not buy
// the per-title OTA / future-hardware path. If NVIDIA ever issues Pink a
// real application ID, set LEONIDA_DLSS_APPLICATION_ID and the UUID stops
// mattering (applicationId wins over projectId in the identity check).
//
// OTA is OFF: the Preferences default initializer has OTA ON
// (flags = eDisableCLStateTracking | eAllowOTA | eLoadDownloadedPlugins,
// sl_core_types.h), so both eAllowOTA (1<<3) and eLoadDownloadedPlugins
// (1<<6) must be explicitly cleared before slInit. With OTA off and the
// local production nvngx_dlss.dll present, DLSS SR is EXPECTED to
// evaluate normally (shipping the DLL is the documented distribution,
// checklist item 8) — but no source states that verbatim, so treat it as
// high-confidence inference, not a quoted fact (see docs/dlss.md).
//
// UNVERIFIED (kept as flags, not facts): runtime acceptance of a
// self-generated project UUID per Streamline version — no Dell run has
// called slInit with this identity yet. The first Dell run with
// LEONIDA_DLSS=1 settles it from the Streamline log.
//
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#include "dlss_env.h"

namespace leonida {

// Pink's own NGX project UUID, minted 2026-11-29 (python uuid4). v4:
// version nibble '4' (third group), variant nibble '9' (fourth group).
inline constexpr const char* kPinkNgxProjectId = "883ab473-5e44-4a8d-93c2-943b6d903ced";

// The fork's UUID, listed here ONLY so a reviewer can grep that Pink never
// uses it. Do not pass this to slInit.
inline constexpr const char* kVictoryNvidiaNgxProjectId = "6f0d7b2e-3a41-4c1e-9b57-2d8e4f1a9c30";

// Engine version handed to slInit alongside ENGINE_CUSTOM.
inline constexpr const char* kPinkNgxEngineVersion = "Pink 0.1";

// sl::PreferenceFlags values (sl_core_types.h, Streamline 2.14.16),
// as plain integers so this header needs no SDK header.
inline constexpr std::uint64_t kSlFlagDisableClStateTracking = 1ull << 0;
inline constexpr std::uint64_t kSlFlagDisableDebugText = 1ull << 1;
inline constexpr std::uint64_t kSlFlagUseManualHooking = 1ull << 2;
inline constexpr std::uint64_t kSlFlagAllowOta = 1ull << 3;
inline constexpr std::uint64_t kSlFlagBypassOsVersionCheck = 1ull << 4;
inline constexpr std::uint64_t kSlFlagUseDxgiFactoryProxy = 1ull << 5;
inline constexpr std::uint64_t kSlFlagLoadDownloadedPlugins = 1ull << 6;
inline constexpr std::uint64_t kSlFlagUseFrameBasedResourceTagging = 1ull << 7;

// The flags Pink sets in Preferences.flags before slInit: manual hooking
// (the runtime already proxies D3D12/Vulkan itself), frame-based tagging
// (slSetTagForFrame), no debug text, no command-list state tracking.
// NOTE: eAllowOTA and eLoadDownloadedPlugins are NOT in this set — OTA is
// off by omission, and the exclusion is asserted by the test. The
// Preferences DEFAULT is eDisableCLStateTracking | eAllowOTA |
// eLoadDownloadedPlugins, so a caller that starts from a default-built
// Preferences must clear the two OTA bits, not just add these.
inline constexpr std::uint64_t kPinkSlPreferenceFlags =
    kSlFlagDisableClStateTracking | kSlFlagDisableDebugText | kSlFlagUseManualHooking |
    kSlFlagUseFrameBasedResourceTagging;

// Flags that must be CLEAR in Preferences.flags (OTA off).
inline constexpr std::uint64_t kPinkSlPreferenceFlagsExcluded =
    kSlFlagAllowOta | kSlFlagLoadDownloadedPlugins;

// sl::RenderAPI::eVulkan (sl_device_wrappers.h: eD3D11=0, eD3D12=1,
// eVulkan=2). Preferences.renderAPI defaults to eD3D12; Pink sets eVulkan.
inline constexpr std::uint32_t kSlRenderApiVulkan = 2;
// sl::kFeatureDLSS (sl_core_types.h).
inline constexpr std::uint32_t kSlFeatureDlss = 0;
// sl::EngineType::eCustom (sl_appidentity.h: eCustom=0).
inline constexpr std::uint32_t kSlEngineCustom = 0;

// Strict v4 UUID check: 8-4-4-4-12 hex, hyphens at 8/13/18/23, version
// nibble '4', variant nibble in 8/9/a/b. The example GUID in the SDK
// header ('a0f57b54-1daf-4934-90ae-c4035c19df04') passes; a non-v4 GUID
// or a truncated string does not.
inline bool dlss_uuid_valid(const char* id) {
    if (!id) return false;
    if (std::strlen(id) != 36) return false;
    for (int i = 0; i < 36; ++i) {
        const char c = id[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != '-') return false;
        } else if (i == 14) {
            if (c != '4') return false;  // version nibble
        } else if (i == 19) {
            if (!(c == '8' || c == '9' || c == 'a' || c == 'b' || c == 'A' || c == 'B'))
                return false;  // variant nibble
        } else {
            const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
                             (c >= 'A' && c <= 'F');
            if (!hex) return false;
        }
    }
    return true;
}

// The NGX identity Pink hands to slInit.
struct DlssNgxIdentity {
    std::uint32_t application_id = 0;  // 0 = none (no NVIDIA-issued ID)
    std::string project_id;            // Pink's own UUID, unless overridden
    std::string engine_version;        // e.g. "Pink 0.1"
};

// Pink's identity: application_id 0, engine CUSTOM, project_id Pink's own
// UUID. Env overrides exist for testing only: LEONIDA_DLSS_PROJECT_ID
// replaces the UUID (a garbage value is ignored — the minted UUID stands),
// LEONIDA_DLSS_APPLICATION_ID replaces the 0 (a real NVIDIA-issued ID
// wins over the project UUID in the presence check), and
// LEONIDA_DLSS_ENGINE_VERSION replaces "Pink 0.1".
inline DlssNgxIdentity pink_ngx_identity() {
    DlssNgxIdentity out;
    out.application_id = 0;
    out.project_id = kPinkNgxProjectId;
    out.engine_version = kPinkNgxEngineVersion;
    const char* app = std::getenv("LEONIDA_DLSS_APPLICATION_ID");
    if (app && *app) out.application_id = static_cast<std::uint32_t>(std::strtoul(app, nullptr, 0));
    const char* proj = std::getenv("LEONIDA_DLSS_PROJECT_ID");
    if (proj && *proj && dlss_uuid_valid(proj)) out.project_id = proj;
    const char* ver = std::getenv("LEONIDA_DLSS_ENGINE_VERSION");
    if (ver && *ver) out.engine_version = ver;
    return out;
}

// Present for NGX: a non-zero applicationId, or a valid project UUID.
// application_id 0 with an empty/invalid projectId is the neither-ID case
// NGX disables itself for.
inline bool dlss_ngx_identity_present(const DlssNgxIdentity& id) {
    return id.application_id != 0 || dlss_uuid_valid(id.project_id.c_str());
}

// NOTE: "DLSS requested" is decided by dlss_requested() in dlss_route.h,
// which reads LEONIDA_DLSS through dlss_env_asked_for() ("1" only —
// migrated in the round-3 review fixes, F9). It is NOT re-decided here:
// two truth tables for one flag would be a bug farm. boot.ps1 sets
// LEONIDA_DLSS="0" and a user enables it with "1".

}  // namespace leonida
