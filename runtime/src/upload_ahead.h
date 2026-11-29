// Upload-ahead on a dedicated copy queue (round 3, cluster C, item #10).
// Fork: crates/victory-gpu/src/texture/ahead.rs:1-50 (MOST, BATCH, on()),
// 480 lines.
//
// The fork's method: first uploads of textures picked by index, before any
// frame needs them. A texture made in the last second, in the common state,
// never asked for an upload before, is read, detiled and copied by worker
// threads on a copy queue of its own, as soon as the texture pass has made
// it. Caps: 96 MiB of title memory in flight at most, 16 MiB / 64 textures
// per submission; past the cap, uploads go into the lists as before.
// Directly attacks the black/grey-texture frames at world load.
//
// Pink's equivalent: a dedicated transfer queue family already exists in
// the picker (runtime/src/queue_families.h picks a transfer-only family
// when one exists, falling back to graphics) and the staging worker
// (TitleFiller, runtime/shims/d3d12_vulkan_device.cpp) already detiles and
// fills on a worker thread. This header is the picker + caps + per-
// submission batching, as a second, speculative queue alongside the
// existing staging worker -- not a new subsystem. The Vulkan model it
// relies on: a transfer-only queue family (VK_QUEUE_TRANSFER_BIT without
// GRAPHICS/COMPUTE) is a DMA engine whose copies overlap graphics/compute;
// work handed to it needs an explicit ownership/fence handoff before the
// graphics queue samples the image
// (https://docs.vulkan.org/tutorial/latest/Synchronization/Transfer_Queues_Streaming/02_non_blocking_uploads.html,
// https://docs.vulkan.org/guide/latest/queues.html).
//
// STATUS (honest): the picker, the caps and the submission batching are
// built and host-tested here, and wired to the title-texture registry
// (DeviceState::refresh_title_textures consults the picker; a texture the
// normal path asks for is marked asked, so it is never picked twice).
// The speculative submit itself -- recording the detile+copy on the
// transfer queue and showing the descriptor once the transfer fence
// signals -- is NOT built: it needs a transfer command pool + queue
// handle plumbed through vulkan_backend.h, which is outside this cluster's
// files. The integration point is specified in docs/gpu_data_paths.md
// (#10). Until it lands, the picker only logs what it WOULD have uploaded
// ahead (LEONIDA_UPLOAD_AHEAD=1), so the Dell run can measure the pick
// rate and the cap pressure before any speculative copy exists.
//
// Env vars (Cluster E shared API):
//   LEONIDA_UPLOAD_AHEAD        =1: enable the picker (log-only until the
//                               transfer-queue submit lands); default OFF.
//   LEONIDA_UPLOAD_AHEAD_MOST_MB   in-flight cap, default 96.
//   LEONIDA_UPLOAD_AHEAD_BATCH_MB  per-submission byte cap, default 16.
//   LEONIDA_UPLOAD_AHEAD_BATCH_N   per-submission texture cap, default 64.
// The "created <1 s ago" window is the fork's; the picker takes the age
// in milliseconds so the test can drive it without sleeping.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "env_switch.h"

namespace leonida::upload_ahead {

// Fork caps, verbatim (ahead.rs: MOST, BATCH).
inline constexpr std::uint64_t kMostBytesDefault = 96ull << 20;
inline constexpr std::uint64_t kBatchBytesDefault = 16ull << 20;
inline constexpr std::size_t kBatchTexturesDefault = 64;
// The picker's age window: made in the last second (ahead.rs doc).
inline constexpr std::uint64_t kFreshWindowMs = 1000;

inline bool upload_ahead_enabled() {
    static const bool on = leonida_env_asked_for("LEONIDA_UPLOAD_AHEAD");
    return on;
}

struct Caps {
    std::uint64_t most_bytes = kMostBytesDefault;      // in flight at most
    std::uint64_t batch_bytes = kBatchBytesDefault;    // per submission
    std::size_t batch_textures = kBatchTexturesDefault;
};

inline Caps caps_from_env() {
    Caps caps;
    const auto read = [](const char* name, std::uint64_t fallback) {
        const char* v = std::getenv(name);
        if (!v || !*v) return fallback;
        char* end = nullptr;
        const unsigned long long n = std::strtoull(v, &end, 10);
        return (end != v && n > 0) ? static_cast<std::uint64_t>(n) : fallback;
    };
    caps.most_bytes = read("LEONIDA_UPLOAD_AHEAD_MOST_MB", kMostBytesDefault >> 20) << 20;
    caps.batch_bytes = read("LEONIDA_UPLOAD_AHEAD_BATCH_MB", kBatchBytesDefault >> 20) << 20;
    caps.batch_textures = static_cast<std::size_t>(read("LEONIDA_UPLOAD_AHEAD_BATCH_N", kBatchTexturesDefault));
    return caps;
}

// One candidate texture, as the picker sees it. The registry fills this in
// (DeviceState::refresh_title_textures): created_ms is the steady-clock
// millisecond the texture was registered, size_bytes is its title-memory
// size, common_state is whether it is in the common state (a copy queue's
// copies leave it there, so only common-state textures are picked).
struct Candidate {
    std::uint64_t address = 0;
    std::uint64_t created_ms = 0;
    std::uint64_t size_bytes = 0;
    bool common_state = true;
};

// The picker. State: which textures were already asked for an upload
// (normal path or ahead), and how many title-memory bytes are in flight.
// All methods take the caller-supplied "now" in steady-clock ms so the
// logic is testable without sleeping.
class Picker {
  public:
    explicit Picker(Caps caps = Caps{}) : caps_(caps) {}

    // The normal path asked for an upload of this texture (queue_title_fill
    // or a synchronous fill): it is never an ahead candidate again.
    void note_upload_asked(std::uint64_t address) {
        const std::lock_guard lock(mutex_);
        asked_.insert(address);
    }

    bool was_asked(std::uint64_t address) const {
        const std::lock_guard lock(mutex_);
        return asked_.count(address) != 0;
    }

    // Pick ahead candidates from the registry snapshot, in registry order,
    // until the batch cap (bytes + count) or the in-flight cap is hit.
    // Picked textures are marked asked (a second pass will not pick them)
    // and their bytes count as in flight. Returns the picked addresses.
    // A texture is picked only when: created <1 s ago, in the common
    // state, never asked for an upload before, and non-empty.
    std::vector<std::uint64_t> pick(const std::vector<Candidate>& snapshot, std::uint64_t now_ms) {
        std::vector<std::uint64_t> out;
        const std::lock_guard lock(mutex_);
        std::uint64_t batch_bytes = 0;
        for (const Candidate& c : snapshot) {
            if (out.size() >= caps_.batch_textures) break;
            if (c.size_bytes == 0 || !c.common_state) continue;
            if (now_ms < c.created_ms || now_ms - c.created_ms >= kFreshWindowMs) continue;  // not fresh
            if (asked_.count(c.address)) continue;                                            // already asked
            if (batch_bytes + c.size_bytes > caps_.batch_bytes) continue;                     // batch byte cap
            if (in_flight_bytes_ + batch_bytes + c.size_bytes > caps_.most_bytes) continue;  // in-flight cap
            out.push_back(c.address);
            asked_.insert(c.address);
            batch_bytes += c.size_bytes;
            ++picked_total_;
        }
        in_flight_bytes_ += batch_bytes;
        picked_bytes_total_ += batch_bytes;
        return out;
    }

    // A picked upload's transfer fence signalled (or the upload was
    // abandoned): its bytes leave the in-flight count.
    void note_finished(std::uint64_t bytes) {
        const std::lock_guard lock(mutex_);
        in_flight_bytes_ = bytes >= in_flight_bytes_ ? 0 : in_flight_bytes_ - bytes;
    }

    std::uint64_t in_flight_bytes() const {
        const std::lock_guard lock(mutex_);
        return in_flight_bytes_;
    }
    std::uint64_t picked_total() const {
        const std::lock_guard lock(mutex_);
        return picked_total_;
    }
    std::uint64_t picked_bytes_total() const {
        const std::lock_guard lock(mutex_);
        return picked_bytes_total_;
    }

    bool summary(char* out, std::size_t out_size) const {
        const std::lock_guard lock(mutex_);
        if (picked_total_ == 0) return false;
        std::snprintf(out, out_size,
                      "[rt] upload_ahead: %llu textures picked (%llu MiB), %llu MiB in flight (cap %llu MiB, "
                      "batch %llu MiB / %zu)\n",
                      static_cast<unsigned long long>(picked_total_),
                      static_cast<unsigned long long>(picked_bytes_total_ >> 20),
                      static_cast<unsigned long long>(in_flight_bytes_ >> 20),
                      static_cast<unsigned long long>(caps_.most_bytes >> 20),
                      static_cast<unsigned long long>(caps_.batch_bytes >> 20), caps_.batch_textures);
        return true;
    }

  private:
    const Caps caps_;
    mutable std::mutex mutex_;
    std::unordered_set<std::uint64_t> asked_;
    std::uint64_t in_flight_bytes_ = 0;
    std::uint64_t picked_total_ = 0, picked_bytes_total_ = 0;
};

}  // namespace leonida::upload_ahead
