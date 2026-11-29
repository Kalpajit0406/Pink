#pragma once
// Pagefile-growth-aware commit accounting (round3 cluster B; takeaways #23).
// Fork evidence: crates/victory-gpu/src/residency.rs:30-100 (commit_growth,
// pagefiles, available_commit). External sources:
//   * Microsoft Learn, "How to determine the appropriate page file size for
//     64-bit versions of Windows": a system-managed pagefile grows when the
//     commit charge passes 90% of the commit limit, up to 3x RAM or 4 GiB,
//     whichever is larger, limited to the volume size / 8.
//     https://learn.microsoft.com/en-us/troubleshoot/windows-client/performance/how-to-determine-the-appropriate-page-file-size-for-64-bit-versions-of-windows
//   * Microsoft Learn, "Introduction to the page file": the system commit
//     limit is the sum of physical memory and all page files combined.
//     https://learn.microsoft.com/sk-sk/troubleshoot/windows-client/performance/introduction-to-the-page-file
//   * Microsoft Learn, "Memory Performance Information": MEMORYSTATUSEX
//     ullTotalPageFile is the current commit limit, ullAvailPageFile the
//     uncommitted remainder.
//     https://learn.microsoft.com/en-us/windows/win32/memory/memory-performance-information
//   * The PagingFiles value itself is REG_MULTI_SZ under
//     HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Memory
//     Management, one "path initialMB maximumMB" entry per pagefile
//     ("C:\pagefile.sys 0 0" = system-managed).
//
// Why it exists: the fork declared "host memory pressure" with 0.9 GiB left
// to commit while 23 GiB of RAM was free, then throttled uploads to
// 16 MB/frame and swept every 1.5 s (stutter) -- because the pagefile grew
// from 7.9 to 13 GiB in the same run. Available commit is the limit of the
// moment PLUS what a system-managed pagefile can still grow by.
//
// INTERACTION (do not double-count): Pink's headroom today is
// LEONIDA_MAX_HOST_RAM_MB minus process private bytes -- a configured cap.
// This header supplies an ALTERNATIVE headroom source (system commit), not
// an addition to it. Callers take the MINIMUM of the two independent caps;
// the two headrooms are alternative views of the same commit, never summed.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace leonida::pagefile {

inline constexpr uint64_t kMiB = 1ull << 20;
inline constexpr uint64_t kGiB = 1ull << 30;

// One pagefile entry from the PagingFiles registry value.
struct PagefileEntry {
    std::string root;                    // volume root, e.g. "C:\\"
    std::optional<uint64_t> max_mb;      // largest size in MB; nullopt = system-managed
};

// Parse one PagingFiles entry: "path [initialMB maximumMB]". A "?" drive
// letter means the system drive (fork parse_pagefile test: "?:\pagefile.sys"
// on C: -> root "C:\", system-managed). "0 0" sizes also mean system-managed.
// Returns nullopt for an empty/unparseable entry.
inline std::optional<PagefileEntry> parse_pagefile_entry(const std::string& text,
                                                         const std::string& system_drive_root) {
    if (text.empty()) return std::nullopt;
    // Path is the first whitespace-delimited token.
    const size_t space = text.find_first_of(" \t");
    std::string path = space == std::string::npos ? text : text.substr(0, space);
    if (path.empty()) return std::nullopt;
    if (path.size() >= 2 && path[1] == ':' && (path[0] == '?' || path[0] == '*'))
        path[0] = system_drive_root.empty() ? 'C' : system_drive_root[0];
    // Root is "X:\" (drive letter + colon + backslash); drive letters are
    // case-insensitive on Windows, so the root is canonicalised to upper case.
    std::string root;
    if (path.size() >= 2 && path[1] == ':') {
        char drive = path[0];
        if (drive >= 'a' && drive <= 'z') drive = static_cast<char>(drive - 'a' + 'A');
        root = std::string(1, drive) + ":\\";
    } else if (!path.empty() && (path[0] == '\\')) {
        root = system_drive_root;
    } else {
        return std::nullopt;
    }
    std::optional<uint64_t> max_mb;
    if (space != std::string::npos) {
        // Tokens after the path: initialMB maximumMB.
        std::vector<std::string> tokens;
        size_t at = space;
        while (at != std::string::npos) {
            const size_t start = text.find_first_not_of(" \t", at);
            if (start == std::string::npos) break;
            const size_t end = text.find_first_of(" \t", start);
            tokens.push_back(text.substr(start, end == std::string::npos ? end : end - start));
            at = end;
        }
        if (tokens.size() >= 2) {
            char* end = nullptr;
            const unsigned long long parsed = std::strtoull(tokens[1].c_str(), &end, 10);
            if (end && end != tokens[1].c_str() && parsed != 0) max_mb = parsed;
        }
    }
    return PagefileEntry{root, max_mb};
}

// Largest size of a system-managed pagefile on this volume: 3x RAM or 4 GiB,
// whichever is larger, capped at an eighth of the volume (fork commit_growth;
// Microsoft Learn sizing table).
inline uint64_t managed_max_bytes(uint64_t total_phys_bytes, uint64_t volume_total_bytes) {
    const uint64_t cap = (std::max)(3 * total_phys_bytes, 4 * kGiB);
    return (std::min)(cap, volume_total_bytes / 8);
}

// One volume's contribution to the growth computation.
struct PagefileCap {
    std::string root;
    std::optional<uint64_t> max_bytes;  // nullopt = system-managed
    uint64_t volume_total_bytes = 0;
    uint64_t volume_free_bytes = 0;
};

// What the pagefiles can still grow by: (sum of largest sizes - size now),
// capped by the free space of their volumes less 8 GiB per distinct volume.
// size_now = commit limit less RAM (near enough: ullTotalPageFile -
// ullTotalPhys). Pure, so tests replay it with mocked values.
inline uint64_t commit_growth_bytes(uint64_t total_phys_bytes, uint64_t size_now_bytes,
                                    const std::vector<PagefileCap>& caps) {
    uint64_t most = 0;
    uint64_t room = 0;
    std::vector<std::string> roots;
    for (const PagefileCap& cap : caps) {
        most += cap.max_bytes.has_value()
                    ? *cap.max_bytes
                    : managed_max_bytes(total_phys_bytes, cap.volume_total_bytes);
        bool seen = false;
        for (const std::string& r : roots)
            if (r == cap.root) seen = true;
        if (!seen) {
            roots.push_back(cap.root);
            room += cap.volume_free_bytes > 8 * kGiB ? cap.volume_free_bytes - 8 * kGiB : 0;
        }
    }
    const uint64_t growth = most > size_now_bytes ? most - size_now_bytes : 0;
    return growth < room ? growth : room;
}

// Available commit = limit of the moment + growth (fork available_commit).
inline uint64_t available_commit_bytes(uint64_t avail_pagefile_bytes, uint64_t growth_bytes) {
    return avail_pagefile_bytes + growth_bytes;
}

// Headroom for admission decisions: the smaller of free physical RAM and
// available commit -- commit can exceed RAM (pagefile), RAM can exceed commit
// (small pagefile); the binding one is the min.
inline uint64_t headroom_bytes(uint64_t avail_phys_bytes, uint64_t avail_commit_bytes) {
    return (std::min)(avail_phys_bytes, avail_commit_bytes);
}

struct CommitSample {
    bool ok = false;
    uint64_t avail_phys = 0;
    uint64_t avail_commit = 0;  // includes pagefile growth, unless disabled
    uint64_t total_phys = 0;
    uint64_t growth = 0;
};

// LEONIDA_COMMIT_GROWTH=0 restores the old behaviour (limit of the moment
// alone, as before). Default on.
inline bool commit_growth_enabled() {
#ifdef _WIN32
    char buf[8]{};
    const DWORD n = GetEnvironmentVariableA("LEONIDA_COMMIT_GROWTH", buf, sizeof(buf));
    if (n == 0 || n >= sizeof(buf)) return true;
    return std::strcmp(buf, "0") != 0;
#else
    const char* v = std::getenv("LEONIDA_COMMIT_GROWTH");
    return !v || std::strcmp(v, "0") != 0;
#endif
}

#ifdef _WIN32
namespace detail {
// Read the PagingFiles REG_MULTI_SZ value. Empty when it cannot be read.
inline std::vector<PagefileEntry> read_pagefiles() {
    std::vector<PagefileEntry> out;
    const wchar_t* key = L"SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Memory Management";
    const wchar_t* value = L"PagingFiles";
    DWORD bytes = 0;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, nullptr, &bytes) !=
            ERROR_SUCCESS ||
        bytes == 0)
        return out;
    std::vector<wchar_t> buf(bytes / sizeof(wchar_t) + 1);
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_MULTI_SZ, nullptr, buf.data(), &bytes) !=
        ERROR_SUCCESS)
        return out;
    wchar_t drive_buf[MAX_PATH]{};
    std::string system_root = "C:\\";
    if (GetSystemDirectoryW(drive_buf, MAX_PATH) >= 2) {
        system_root = std::string(1, static_cast<char>(drive_buf[0])) + ":\\";
    }
    const wchar_t* at = buf.data();
    while (*at) {
        const std::wstring entry(at);
        std::string narrow(entry.begin(), entry.end());
        if (auto parsed = parse_pagefile_entry(narrow, system_root)) out.push_back(*parsed);
        at += entry.size() + 1;
    }
    return out;
}

inline bool volume_space(const std::string& root, uint64_t& total, uint64_t& free) {
    std::wstring wide(root.begin(), root.end());
    ULARGE_INTEGER total_bytes{}, free_bytes{};
    if (!GetDiskFreeSpaceExW(wide.c_str(), nullptr, &total_bytes, &free_bytes)) return false;
    total = total_bytes.QuadPart;
    free = free_bytes.QuadPart;
    return true;
}
}  // namespace detail
#endif

// Sample the system commit figures. The volume free space is re-read at most
// once per 5 s (fork commit_growth); the GlobalMemoryStatusEx call itself is
// cheap and runs every call. Non-Windows: ok=false (no pagefile concept;
// callers fail open).
inline CommitSample sample_available_commit() {
    CommitSample sample;
#ifdef _WIN32
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) return sample;
    sample.ok = true;
    sample.avail_phys = status.ullAvailPhys;
    sample.total_phys = status.ullTotalPhys;
    uint64_t growth = 0;
    if (commit_growth_enabled()) {
        static std::mutex mu;
        static uint64_t next_ms = 0;
        static uint64_t cached_growth = 0;
        static std::vector<PagefileEntry> files;
        static bool files_read = false;
        const uint64_t now_ms = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
        std::lock_guard lock(mu);
        if (!files_read) {
            files = detail::read_pagefiles();
            files_read = true;
        }
        if (now_ms >= next_ms) {
            next_ms = now_ms + 5000;
            const uint64_t size_now = status.ullTotalPageFile > status.ullTotalPhys
                                          ? status.ullTotalPageFile - status.ullTotalPhys
                                          : 0;
            std::vector<PagefileCap> caps;
            for (const PagefileEntry& entry : files) {
                PagefileCap cap;
                cap.root = entry.root;
                cap.max_bytes = entry.max_mb.has_value() ? std::optional<uint64_t>(*entry.max_mb * kMiB)
                                                         : std::nullopt;
                if (detail::volume_space(entry.root, cap.volume_total_bytes, cap.volume_free_bytes))
                    caps.push_back(cap);
            }
            cached_growth = caps.empty() ? 0 : commit_growth_bytes(status.ullTotalPhys, size_now, caps);
        }
        growth = cached_growth;
    }
    sample.growth = growth;
    sample.avail_commit = available_commit_bytes(status.ullAvailPageFile, growth);
#else
    (void)sample;
#endif
    return sample;
}

}  // namespace leonida::pagefile
