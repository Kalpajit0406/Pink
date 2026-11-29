#pragma once
// GPU decompression: the plumbing, the eligibility, and the fallback skeleton.
//
// P0 — this file is the whole of P0. It routes ZERO chunks initially: no kernel is registered,
// the mask defaults to 0, and the GPU context is unset. What is real here: the environment
// variables, the eligibility predicate, the per-stage allowlist, the consecutive-failure
// latch, the statistics, and the fallback contract (a failed or declined GPU attempt leaves
// the compressed input untouched and the CPU decode runs — the CPU path is the default and
// the fallback, always). The host test (runtime/test/dstorage_gpu_decode_test.cpp) exercises
// all of it with injected fake kernels, because the real kernels are GPU dispatches.
//
// The stage order is the real one (runtime/shims/dstorage.cpp decode_stages(), :1315):
// zlib -> BCPack -> swizzle. Each stage's output is the next stage's input, so a GPU attempt
// only proceeds when EVERY required stage is both allowed by the mask AND has a registered
// kernel; otherwise the attempt is DECLINED (counted separately from a failure) and the CPU
// does the whole request. A partial GPU run would need the intermediate buffers managed
// across two devices' worth of staging, which is a follow-up, not this file.
//
// Memory: the GPU decode staging is 2 slots x 16 MiB = 32 MiB of VRAM (one slot in flight,
// one being filled; 16 MiB is the staging cap — can_prepare() in dstorage.cpp:990 budgets
// one transform at 16 MiB). That 32 MiB comes OUT OF the existing budget, from the upload
// ring: LEONIDA_MEM_RING_MB 128 -> 96 when GPU decode is on (see sotm_budget.h,
// gpu_decode_reserve_bytes / effective_ring_bytes()). It does NOT come from the RT reserve
// (accounting only, not allocated — cutting it frees nothing) and it is NOT a new heap.
// NOTE on the overlap with FSR frame generation: the FG funding proposal also names the
// ring (128 -> 96). The ring can fund only one of them. The resolution is: the ring funds
// GPU decode staging (decode staging IS staging, the ring's purpose); the FG history
// (~60-90 MB) is funded by the arena cut (1024 -> ~950 MiB) alone. See ffx_framegen.h.
// Until the Dell run enables GPU decode, the reserve is 0 and the ring is unchanged.
//
// The GPU context (device + queue) is set by the backend once it exists; the command pool is
// a P1 concern (the replay layer holds no VkCommandPool the decode could borrow —
// d3d12_vulkan_device.cpp has none — so the backend creates its own pool from the device when
// the first kernel lands). The call site is device creation
// (runtime/shims/d3d12_vulkan_device.cpp, ~:23609, where owned.device and the compute queue
// are in hand): set_gpu_decode_context(device, queue). Until then has_context() is false and
// nothing is eligible.
//
// Env vars (all read fresh on every call — the route is decided at most once per request, and
// a test must be able to change them; the mask is parsed with a "0b" prefix accepted, since
// the natural way to write it is 0b001):
//   LEONIDA_DSTORAGE_GPU_DECODE       1/true/on to enable the GPU route; default 0 (CPU).
//   LEONIDA_DSTORAGE_GPU_DECODE_MASK  per-stage allowlist, default 0 (routes zero chunks):
//                                     bit 0 = swizzle, bit 1 = BCPack, bit 2 = zlib.
//   LEONIDA_DSTORAGE_GPU_DECODE_MIN_BYTES  minimum decoded size for the GPU route,
//                                     default 64 KiB (a GPU launch costs more than a small
//                                     CPU decode; the Dell LEONIDA_DSTORAGE_TRACE=1 run
//                                     decides the real number — see the report).
//   LEONIDA_DSTORAGE_GPU_DECODE_RESERVE_MB (sotm_budget.h)  VRAM reserved from the ring
//                                     for the decode staging, default 0 (no reservation
//                                     until GPU decode is turned on; the Dell run sets 32).

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <vector>

namespace leonida::dstorage {

// The per-stage allowlist bits (LEONIDA_DSTORAGE_GPU_DECODE_MASK).
inline constexpr unsigned kGpuDecodeSwizzle = 1u << 0;
inline constexpr unsigned kGpuDecodeBcpack = 1u << 1;
inline constexpr unsigned kGpuDecodeZlib = 1u << 2;

// The GPU route is capped at the staging scale: a request whose decoded size exceeds this
// goes CPU (the staging ring budgets one transform at 16 MiB; a larger request would need a
// second slot, which does not exist yet).
inline constexpr std::uint64_t kGpuDecodeMaxBytes = 16ull << 20;
// Below this decoded size the GPU launch costs more than the CPU decode. A starting guess
// from the corpus (median request is a few KiB); the Dell trace decides the real number.
inline constexpr std::uint64_t kGpuDecodeMinBytesDefault = 64ull << 10;
// After this many consecutive kernel failures the GPU route latches off process-wide (a loud
// log says so). The CPU path is the safe default; re-enabling a failing GPU path automatically
// would be wrong. The operator re-enables it by restarting with the mask fixed.
inline constexpr unsigned kGpuDecodeMaxConsecutiveFailures = 8;

inline bool gpu_decode_enabled() {
    const char* v = std::getenv("LEONIDA_DSTORAGE_GPU_DECODE");
    if (!v || !*v) return false;
    return !(v[0] == '0' && v[1] == '\0') && std::strcmp(v, "false") != 0 &&
           std::strcmp(v, "off") != 0;
}

inline unsigned gpu_decode_mask() {
    const char* v = std::getenv("LEONIDA_DSTORAGE_GPU_DECODE_MASK");
    if (!v || !*v) return 0;
    // strtoul base 0 handles 0x and decimal but not 0b; accept a 0b prefix by hand.
    if (v[0] == '0' && (v[1] == 'b' || v[1] == 'B')) return static_cast<unsigned>(std::strtoul(v + 2, nullptr, 2));
    return static_cast<unsigned>(std::strtoul(v, nullptr, 0));
}

inline std::uint64_t gpu_decode_min_bytes() {
    const char* v = std::getenv("LEONIDA_DSTORAGE_GPU_DECODE_MIN_BYTES");
    if (!v || !*v) return kGpuDecodeMinBytesDefault;
    return std::strtoull(v, nullptr, 0);
}

// What the GPU route needs to know about a request. Extracted from the DSTORAGE_REQUEST by
// the caller (dstorage.cpp), so this header takes no ABI dependency and stays testable.
struct GpuDecodeRequest {
    bool has_zlib = false;
    unsigned bc_codec = 0;  // 0 = no BCPack; 1..7 = the codec (dsx::options bits 1-4)
    unsigned sw_mode = 0;   // 0 = no swizzle; 1..4 = the swizzle mode
    std::uint64_t source_size = 0;
    std::uint64_t intermediate_size = 0;  // zlib output when BCPack follows, else unused
    std::uint64_t destination_size = 0;
    bool file_backed = false;  // false = memory-source request (already-decoded title memory)
    bool has_pages = false;    // source or destination page lists (title-memory copies)
};

inline bool gpu_decode_request_needs_gpu(const GpuDecodeRequest& r) {
    return r.has_zlib || r.bc_codec != 0 || r.sw_mode != 0;
}

// The GPU context, set once by the backend (see the header comment). Opaque void* handles:
// the decode module must not drag Vulkan headers into the dstorage shim, and P0 creates no
// pipelines. A null device or queue means "no context".
struct GpuDecodeContext {
    void* device = nullptr;
    void* queue = nullptr;
};

inline GpuDecodeContext& gpu_decode_context() {
    static GpuDecodeContext context;
    return context;
}

inline void set_gpu_decode_context(void* device, void* queue) {
    gpu_decode_context().device = device;
    gpu_decode_context().queue = queue;
}

inline bool gpu_decode_has_context() {
    const GpuDecodeContext& c = gpu_decode_context();
    return c.device != nullptr && c.queue != nullptr;
}

// Eligibility: every condition must hold. The kernel registry is checked separately by
// try_gpu_decode (a request can be eligible yet declined for want of a kernel).
inline bool gpu_decode_eligible(const GpuDecodeRequest& r) {
    if (!gpu_decode_enabled()) return false;
    if (!gpu_decode_has_context()) return false;
    if (!r.file_backed) return false;  // memory-source requests are already-decoded memory
    if (r.has_pages) return false;     // page-list requests are title-memory copies
    if (!gpu_decode_request_needs_gpu(r)) return false;  // nothing to decode
    if (r.destination_size < gpu_decode_min_bytes()) return false;  // launch costs more than CPU
    if (r.destination_size > kGpuDecodeMaxBytes) return false;       // needs a second slot
    if (r.source_size > kGpuDecodeMaxBytes) return false;
    if (r.bc_codec != 0 && r.bc_codec > 7) return false;
    if (r.sw_mode != 0 && (r.sw_mode < 1 || r.sw_mode > 4)) return false;
    // A BCPack request whose zlib stage feeds it needs the intermediate size to be sane.
    if (r.has_zlib && r.bc_codec != 0 && (r.intermediate_size == 0 || r.intermediate_size > kGpuDecodeMaxBytes))
        return false;
    return true;
}

// The kernels. Each takes (input, output) and returns true on success. Production kernels
// are GPU dispatches; tests inject the CPU mirrors (the swizzle mirror is
// runtime/src/dstorage_swizzle_mirror.h). A null kernel means "not implemented" — the stage
// is never GPU-routed, and a request that needs it is declined, not failed.
struct GpuDecodeKernels {
    // Swizzle: input is the BCPack/zlib output (destination_size bytes), output the same size.
    // The mode travels in the request; the kernel reads it from the call site.
    std::function<bool(std::span<const std::uint8_t>, std::span<std::uint8_t>)> swizzle;
    // BCPack: input is the zlib output (intermediate_size bytes, or source_size when no zlib),
    // output is destination_size bytes. The codec and the history (previous 64 KiB of decoded
    // output, or zeros for the first request in a file) are the call site's job — see the P2
    // notes in the report; no kernel is registered in P0.
    std::function<bool(std::span<const std::uint8_t>, std::span<std::uint8_t>)> bcpack;
    // zlib: input is source_size bytes, output is (bc ? intermediate_size : destination_size).
    // Single-work-item reference only (DEFLATE is serial); never the default. See the P3 notes.
    std::function<bool(std::span<const std::uint8_t>, std::span<std::uint8_t>)> zlib;
};

// Outcome counters. failures latch the route off (see kGpuDecodeMaxConsecutiveFailures);
// declines do not (a decline is the route working as designed — the request simply was not
// GPU-shaped).
struct GpuDecodeStats {
    std::atomic<std::uint64_t> attempts{0};
    std::atomic<std::uint64_t> declines{0};
    std::atomic<std::uint64_t> successes{0};
    std::atomic<std::uint64_t> fallbacks{0};
    std::atomic<unsigned> consecutive_failures{0};
    std::atomic<bool> disabled{false};
};

inline GpuDecodeStats& gpu_decode_stats() {
    static GpuDecodeStats stats;
    return stats;
}

inline void gpu_decode_reset_stats() {
    GpuDecodeStats& s = gpu_decode_stats();
    s.attempts.store(0, std::memory_order_relaxed);
    s.declines.store(0, std::memory_order_relaxed);
    s.successes.store(0, std::memory_order_relaxed);
    s.fallbacks.store(0, std::memory_order_relaxed);
    s.consecutive_failures.store(0, std::memory_order_relaxed);
    s.disabled.store(false, std::memory_order_relaxed);
}

// The attempt. Returns true when the GPU decode produced `decoded` (destination_size bytes)
// and the CPU decode must be skipped; false when the CPU decode must run (decline or kernel
// failure — in both cases `input` is untouched and `decoded` is not written). The stages run
// in the real order (zlib -> BCPack -> swizzle) through two scratch buffers, so no stage
// overwrites the input the fallback needs. `kernels` is the registry (empty in P0: every
// attempt declines). Never throws: a kernel that throws is a failure, not a crash.
inline bool try_gpu_decode(const GpuDecodeRequest& r, std::span<const std::uint8_t> input,
                           std::span<std::uint8_t> decoded, const GpuDecodeKernels& kernels,
                           std::vector<std::uint8_t>& scratch_a, std::vector<std::uint8_t>& scratch_b) {
    GpuDecodeStats& stats = gpu_decode_stats();
    stats.attempts.fetch_add(1, std::memory_order_relaxed);
    if (stats.disabled.load(std::memory_order_relaxed)) {
        stats.declines.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    const unsigned mask = gpu_decode_mask();
    // Every required stage must be both allowed by the mask AND have a kernel; otherwise the
    // attempt is declined and the CPU does the whole request.
    if (r.has_zlib && (!(mask & kGpuDecodeZlib) || !kernels.zlib)) {
        stats.declines.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (r.bc_codec != 0 && (!(mask & kGpuDecodeBcpack) || !kernels.bcpack)) {
        stats.declines.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    if (r.sw_mode != 0 && (!(mask & kGpuDecodeSwizzle) || !kernels.swizzle)) {
        stats.declines.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // The scratch buffers hold the intermediate stages; the input span is never written.
    // A scratch buffer too small to hold its stage is a decline, not a failure (the caller
    // sizes them; the CPU path runs).
    const std::uint64_t mid_size = r.has_zlib && r.bc_codec != 0 ? r.intermediate_size
                                 : r.destination_size;
    if (scratch_a.size() < mid_size || scratch_b.size() < r.destination_size) {
        stats.declines.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    std::span<const std::uint8_t> current = input;
    auto run = [&](const std::function<bool(std::span<const std::uint8_t>, std::span<std::uint8_t>)>& kernel,
                   std::span<const std::uint8_t> in, std::span<std::uint8_t> out) -> bool {
        try {
            return kernel(in, out);
        } catch (...) {
            return false;
        }
    };
    if (r.has_zlib) {
        if (!run(kernels.zlib, current, std::span<std::uint8_t>(scratch_a.data(), static_cast<std::size_t>(mid_size)))) {
            stats.fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (stats.consecutive_failures.fetch_add(1, std::memory_order_relaxed) + 1 >=
                kGpuDecodeMaxConsecutiveFailures) {
                stats.disabled.store(true, std::memory_order_relaxed);
                std::fprintf(stderr,
                             "[rt] ds-gpu-decode: %u consecutive kernel failures; the GPU route is latched "
                             "off for this process (CPU decode continues)\n",
                             kGpuDecodeMaxConsecutiveFailures);
            }
            return false;
        }
        current = std::span<const std::uint8_t>(scratch_a.data(), static_cast<std::size_t>(mid_size));
    }
    if (r.bc_codec != 0) {
        // The BCPack output goes to scratch_b when zlib ran (scratch_a holds its input), else
        // to scratch_a. Either way the next stage reads the buffer just written.
        std::span<std::uint8_t> out = r.has_zlib ? std::span<std::uint8_t>(scratch_b.data(), static_cast<std::size_t>(r.destination_size))
                                                 : std::span<std::uint8_t>(scratch_a.data(), static_cast<std::size_t>(r.destination_size));
        if (!run(kernels.bcpack, current, out)) {
            stats.fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (stats.consecutive_failures.fetch_add(1, std::memory_order_relaxed) + 1 >=
                kGpuDecodeMaxConsecutiveFailures) {
                stats.disabled.store(true, std::memory_order_relaxed);
                std::fprintf(stderr,
                             "[rt] ds-gpu-decode: %u consecutive kernel failures; the GPU route is latched "
                             "off for this process (CPU decode continues)\n",
                             kGpuDecodeMaxConsecutiveFailures);
            }
            return false;
        }
        current = std::span<const std::uint8_t>(out.data(), static_cast<std::size_t>(r.destination_size));
    }
    if (r.sw_mode != 0) {
        // The swizzle output is the final output: write it straight into `decoded` (the
        // caller's destination-sized buffer), never into a scratch.
        if (!run(kernels.swizzle, current, decoded)) {
            stats.fallbacks.fetch_add(1, std::memory_order_relaxed);
            if (stats.consecutive_failures.fetch_add(1, std::memory_order_relaxed) + 1 >=
                kGpuDecodeMaxConsecutiveFailures) {
                stats.disabled.store(true, std::memory_order_relaxed);
                std::fprintf(stderr,
                             "[rt] ds-gpu-decode: %u consecutive kernel failures; the GPU route is latched "
                             "off for this process (CPU decode continues)\n",
                             kGpuDecodeMaxConsecutiveFailures);
            }
            return false;
        }
    } else {
        // No swizzle: the last stage's output is in `current` (a scratch buffer) — copy it to
        // the caller's buffer. (A memcpy, not a second kernel: the copy is one pass over data
        // the CPU would have copied anyway in publish().)
        std::memcpy(decoded.data(), current.data(), static_cast<std::size_t>(r.destination_size));
    }
    stats.successes.fetch_add(1, std::memory_order_relaxed);
    stats.consecutive_failures.store(0, std::memory_order_relaxed);
    return true;
}

}  // namespace leonida::dstorage
