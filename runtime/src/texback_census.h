// Texback census (round 3, cluster C, item #27). Fork:
// crates/victory-gpu/src/texback.rs:1-60.
//
// The fork's texback: pooled D3D12_HEAP_TYPE_READBACK buffers, 64 MiB cap
// (32 MiB on limited host RAM); a list in which shaders write a texture
// copies it into a read-back buffer on close; once the list has run, the
// texels are tiled into the texture's title memory in console layout. It
// fixed boats sinking -- the ocean height/displacement maps the title's CPU
// samples were never brought back. VIctory found the need via
// VICTORY_READ_WATCH: ~30 title reads of the two kinds.
//
// DO NOT BUILD the read-back path. Pink has no GPU->CPU texture read-back
// path (only compute-input probes), and building one before knowing the
// title reads shader-written textures on CPU would be work on an
// assumption. What is built here is the READ_WATCH-style census hook: it
// records every GPU->CPU write-back flow (DeviceState::write_back_titles,
// runtime/shims/d3d12_vulkan_device.cpp) whose range overlaps a registered
// title texture, and reports, per texture kind (width x height x format),
// how many bytes and ranges flowed back and how many distinct textures
// were touched. A texture the title never reads after shaders write it
// still shows up here -- this census measures the flow that WOULD need a
// read-back, not a proven CPU read; the report says so plainly, and the
// guard-based read-watch that proves CPU reads is documented as the
// follow-up in docs/gpu_data_paths.md (#27), not built here (it needs
// fault-handler work in xmem.cpp's physical_page_fault).
//
// How to run it (Dell): LEONIDA_TEXBACK_CENSUS=1, play into the world,
// read the periodic "[rt] texback_census:" lines. If a kind shows a large
// steady flow (like the fork's 256x256 R32_FLOAT height map), texback is
// worth building for that kind; if the flow is ~0, it is not.
//
// Env vars (Cluster E shared API):
//   LEONIDA_TEXBACK_CENSUS   =1: enable the census; default OFF.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_set>

#include "env_switch.h"

namespace leonida::texback_census {

inline bool texback_census_enabled() {
    static const bool on = leonida_env_asked_for("LEONIDA_TEXBACK_CENSUS");
    return on;
}

// One texture kind, as the fork keys it (VICTORY_TEXTURE_BACK):
// "<width>x<height>f<format>". Pink's TitleTexture carries the desc words;
// the caller formats the kind string from them.
struct KindStats {
    std::uint64_t ranges = 0;
    std::uint64_t bytes = 0;
    std::uint64_t textures = 0;  // distinct texture addresses seen
};

// The census. note_writeback is called from write_back_titles for every
// range copied back whose title range overlaps a registered title
// texture; the caller passes the texture's address and kind string.
class Census {
  public:
    void note_writeback(std::uint64_t texture_address, const std::string& kind, std::uint64_t bytes) {
        if (bytes == 0) return;
        const std::lock_guard lock(mutex_);
        KindStats& s = by_kind_[kind];
        ++s.ranges;
        s.bytes += bytes;
        if (seen_by_kind_[kind].insert(texture_address).second) ++s.textures;
        ++total_ranges_;
        total_bytes_ += bytes;
    }

    std::uint64_t total_ranges() const {
        const std::lock_guard lock(mutex_);
        return total_ranges_;
    }
    std::uint64_t total_bytes() const {
        const std::lock_guard lock(mutex_);
        return total_bytes_;
    }

    // Top kinds by bytes, for the log. Returns false when nothing was seen.
    bool summary(char* out, std::size_t out_size) const {
        const std::lock_guard lock(mutex_);
        if (total_ranges_ == 0) return false;
        // Find the largest kind (one line; the full table goes to the doc).
        const std::string* top_kind = nullptr;
        std::uint64_t top_bytes = 0;
        for (const auto& [kind, s] : by_kind_) {
            if (s.bytes > top_bytes) {
                top_bytes = s.bytes;
                top_kind = &kind;
            }
        }
        std::snprintf(out, out_size,
                      "[rt] texback_census: %llu write-back ranges, %llu MiB into title textures (%zu kinds; "
                      "largest %s: %llu MiB in %llu ranges over %llu textures) -- flow only, NOT a proven CPU "
                      "read\n",
                      static_cast<unsigned long long>(total_ranges_),
                      static_cast<unsigned long long>(total_bytes_ >> 20), by_kind_.size(),
                      top_kind ? top_kind->c_str() : "?",
                      static_cast<unsigned long long>(top_bytes >> 20),
                      static_cast<unsigned long long>(top_kind ? by_kind_.at(*top_kind).ranges : 0),
                      static_cast<unsigned long long>(top_kind ? by_kind_.at(*top_kind).textures : 0));
        return true;
    }

    // Full per-kind table, for the report. Written under the caller's lock
    // discipline (single-threaded use at shutdown / on demand).
    void report_table(std::FILE* out) const {
        const std::lock_guard lock(mutex_);
        std::fprintf(out, "texback census: %llu ranges, %llu bytes total\n",
                     static_cast<unsigned long long>(total_ranges_),
                     static_cast<unsigned long long>(total_bytes_));
        for (const auto& [kind, s] : by_kind_)
            std::fprintf(out, "  %-28s ranges %llu bytes %llu textures %llu\n", kind.c_str(),
                         static_cast<unsigned long long>(s.ranges), static_cast<unsigned long long>(s.bytes),
                         static_cast<unsigned long long>(s.textures));
    }

  private:
    mutable std::mutex mutex_;
    std::map<std::string, KindStats> by_kind_;
    std::map<std::string, std::unordered_set<std::uint64_t>> seen_by_kind_;  // kind -> texture addresses seen
    std::uint64_t total_ranges_ = 0, total_bytes_ = 0;
};

}  // namespace leonida::texback_census
