// WC copy-back measurement (round 3, cluster C, item #28). Fork:
// crates/victory-gpu/src/shadow.rs:3801-3847 (wc_no_back, floor 1 MiB).
//
// The fork's rule (VICTORY_WC_NO_BACK, off by default, an experiment):
// shader writes into write-combined copies >= the floor (1 MiB in
// launchers) stay on the card -- no hash/compare/fetch/merge. Measured:
// 36 MB/frame of copy-back saved of ~360 MB/frame of WC writes. Risks,
// stated in the code: title CPU reads stale bytes; mixed pages lose shader
// bytes; without the floor, small results the title reads back (exposure)
// went stale and cutscenes went near-black.
//
// DO NOT BUILD the rule. Pink has WC windows
// (runtime/shims/d3d12_title_buffer_windows.h) and a copy-back path
// (DeviceState::write_back_titles -> ShadowPages::write_back), but no
// measurement of how much copy-back volume is WC, so the decision cannot
// be made on Pink's numbers -- only on VIctory's 36 MB/frame, which is a
// different machine, a different title build path, and a different
// shadow design. What is built here is the measurement: per-frame bytes
// copied back, split WC vs non-WC (by VirtualQuery protect
// PAGE_WRITECOMBINE at the hook site), with a size distribution and the
// share at/above the 1 MiB floor. The harness is wired into
// write_back_titles (one delimited edit) and reports on the existing
// 5-second cadence.
//
// How to run it (Dell): LEONIDA_WC_MEASURE=1, play into the world, read
// the periodic "[rt] wc_measure:" lines. The decision rule, for the
// report: build wc_no_back only if WC copy-back is a large share of the
// total AND concentrated in >=1 MiB ranges (the fork's shape); if the
// volume is small or spread across small ranges, the rule saves nothing
// and only takes the staleness risks.
//
// Env vars (Cluster E shared API):
//   LEONIDA_WC_MEASURE   =1: enable the measurement; default ON (it only
//                         counts and logs; the VirtualQuery per range runs
//                         only while it is on).
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "env_switch.h"

namespace leonida::wc_measure {

inline bool wc_measure_enabled() {
    static const bool on = leonida_env_toggled("LEONIDA_WC_MEASURE");
    return on;
}

// Size buckets for the distribution (upper bounds, bytes). The last bucket
// is open-ended. The 1 MiB boundary is bucket 4's lower edge: the fork's
// floor lives there, so the "at/above floor" share reads off directly.
inline constexpr std::uint64_t kBucketBounds[] = {64ull << 10, 256ull << 10, 1ull << 20, 16ull << 20};

struct FrameStats {
    std::uint64_t ranges = 0;       // write-back ranges this refresh
    std::uint64_t bytes_total = 0;  // all bytes copied back
    std::uint64_t bytes_wc = 0;     // of those, bytes from WC ranges
    std::uint64_t bytes_wc_ge_1mib = 0;  // of the WC bytes, in ranges >= 1 MiB
    std::uint64_t ranges_wc = 0;
    std::uint64_t ranges_wc_ge_1mib = 0;
    std::array<std::uint64_t, 5> wc_bytes_by_bucket{};  // WC bytes per size bucket
};

class Measure {
  public:
    // One write-back range, from write_back_titles. is_wc is the caller's
    // VirtualQuery verdict (protect & PAGE_WRITECOMBINE). Called once per
    // range per refresh; the caller batches ranges per refresh with refresh_end().
    void note_range(std::uint64_t bytes, bool is_wc) {
        if (bytes == 0) return;
        const std::lock_guard lock(mutex_);
        ++refresh_.ranges;
        refresh_.bytes_total += bytes;
        if (!is_wc) return;
        ++refresh_.ranges_wc;
        refresh_.bytes_wc += bytes;
        unsigned bucket = 0;
        while (bucket < 4 && bytes > kBucketBounds[bucket]) ++bucket;
        refresh_.wc_bytes_by_bucket[bucket] += bytes;
        if (bytes >= (1ull << 20)) {
            ++refresh_.ranges_wc_ge_1mib;
            refresh_.bytes_wc_ge_1mib += bytes;
        }
    }

    // End of a refresh's write-backs: fold the refresh into the totals and
    // reset. Returns the refresh just closed (for the caller's log line).
    FrameStats refresh_end() {
        const std::lock_guard lock(mutex_);
        const FrameStats closed = refresh_;
        total_ranges_ += refresh_.ranges;
        total_bytes_ += refresh_.bytes_total;
        total_bytes_wc_ += refresh_.bytes_wc;
        total_bytes_wc_ge_1mib_ += refresh_.bytes_wc_ge_1mib;
        for (unsigned i = 0; i < 5; ++i) total_wc_by_bucket_[i] += refresh_.wc_bytes_by_bucket[i];
        ++refreshes_;
        refresh_ = FrameStats{};
        return closed;
    }

    std::uint64_t refreshes() const {
        const std::lock_guard lock(mutex_);
        return refreshes_;
    }

    // Periodic summary. False when nothing was measured yet.
    bool summary(char* out, std::size_t out_size) const {
        const std::lock_guard lock(mutex_);
        if (refreshes_ == 0) return false;
        const std::uint64_t wc_share_pct = total_bytes_ ? total_bytes_wc_ * 100 / total_bytes_ : 0;
        const std::uint64_t ge_share_pct = total_bytes_wc_ ? total_bytes_wc_ge_1mib_ * 100 / total_bytes_wc_ : 0;
        std::snprintf(out, out_size,
                      "[rt] wc_measure: %llu refreshes, %llu MiB copied back total, %llu MiB WC (%llu%%), %llu MiB "
                      "of it in >=1 MiB ranges (%llu%% of WC); WC bytes by range size: <=64K %llu, <=256K %llu, "
                      "<=1M %llu, <=16M %llu, >16M %llu MiB\n",
                      static_cast<unsigned long long>(refreshes_),
                      static_cast<unsigned long long>(total_bytes_ >> 20),
                      static_cast<unsigned long long>(total_bytes_wc_ >> 20),
                      static_cast<unsigned long long>(wc_share_pct),
                      static_cast<unsigned long long>(total_bytes_wc_ge_1mib_ >> 20),
                      static_cast<unsigned long long>(ge_share_pct),
                      static_cast<unsigned long long>(total_wc_by_bucket_[0] >> 20),
                      static_cast<unsigned long long>(total_wc_by_bucket_[1] >> 20),
                      static_cast<unsigned long long>(total_wc_by_bucket_[2] >> 20),
                      static_cast<unsigned long long>(total_wc_by_bucket_[3] >> 20),
                      static_cast<unsigned long long>(total_wc_by_bucket_[4] >> 20));
        return true;
    }

  private:
    mutable std::mutex mutex_;
    FrameStats refresh_;
    std::uint64_t refreshes_ = 0, total_ranges_ = 0, total_bytes_ = 0;
    std::uint64_t total_bytes_wc_ = 0, total_bytes_wc_ge_1mib_ = 0;
    std::array<std::uint64_t, 5> total_wc_by_bucket_{};
};

}  // namespace leonida::wc_measure
