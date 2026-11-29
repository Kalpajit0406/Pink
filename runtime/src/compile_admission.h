// Compile memory admission with a learned cost model (round 3, cluster D;
// takeaway #17).
//
// Fork evidence: trustno1-coder/VIctory-NVIDIA,
// crates/victory-gpu/src/compilemem.rs (whole file) and src/memguard.rs.
// The problem: the driver compiles shaders inside the process and a big
// program takes gigabytes; a dozen workers compiling together once ended the
// process (`ptxas fatal: Memory allocation failure`), and a failed allocation
// inside a driver library cannot be caught — so a compile must not START
// unless the memory is there. Pink drops pipelines past a TIME budget
// (LEONIDA_PIPELINE_FRAME_BUDGET_*_MS, round 2 item 1) but has no MEMORY
// admission; the NVIDIA Vulkan pipeline compiler can OOM the process just as
// uncatchably at world load.
//
// The rule (fork, kept exactly):
//   - A compile starts only when (commit the PC can still promise − expected
//     cost of compiles already running) stays above a hard commit floor of
//     4,096 MB (`LEONIDA_COMPILE_COMMIT_FLOOR_MB`; 0 turns that check off).
//   - Free-physical floor 1,024 MB (`LEONIDA_COMPILE_MEMORY_FLOOR_MB`; 0 off)
//     is SOFT: under it compiles go one at a time, never zero — at least one
//     always runs, so loading progresses.
//   - The expected cost is LEARNED: each compile's private-bytes cost is
//     measured (sampled 4x/s while any compile runs, so the peak is seen, not
//     the figure after the compiler freed its scratch), shared among the
//     compiles that overlapped it. Guess is 1 GB until 4 are measured.
//   - A compile not let start is DEFERRED, not refused — retried after 1 s,
//     never recorded as refused. (The commit-floor refusal is the one
//     exception: with nothing running there is nothing whose end would free
//     memory, so the caller defers it and tries again later; it is still not
//     a pipeline refusal — the pipeline is made again, not dropped.)
//   - An OOM upload refusal blocks new compiles for 0.5 s (while others run,
//     a second compile waits; with none running one always starts).
//   - `LEONIDA_COMPILE_MEMORY=0` leaves admission out (compiles are still
//     measured and logged).
//
// Wiring (NOT in this header — the call sites live in
// runtime/shims/d3d12_vulkan_device.cpp, owned by the coordinator merge):
// hold a `CompilePermit` across each `vkCreateGraphicsPipelines` /
// `vkCreateComputePipelines` call that can compile — compute at
// build_compute_pipeline (~:11439/:11454), graphics at the gr- create
// (~:13286). The permit's destructor measures the compile and releases the
// gate. When `try_begin()` returns nothing, the caller defers the pipeline
// (builds it again on its next use, at most 1 s later) and counts it as
// deferred, never as refused or dropped.
//
// Headroom source: this header reads the system itself
// (`GlobalMemoryStatusEx` + `GetProcessMemoryInfo` on Windows). Cluster B's
// pagefile-growth-aware commit accounting (#23) is the convergence point:
// when it lands, `CompileGate` should take its headroom figure instead of
// reading `ullAvailPageFile` directly, so the two do not double-count the
// pagefile growth. Until then the direct read is the source, and the
// commit floor (4 GiB) is large against any one compile, which covers the
// race where two threads ask together (fork memguard.rs, "shortcut").
//
// Pure stdlib apart from the Windows figures reader; the gate itself is
// portable and unit-tested (compile_admission_test). The sampler thread is
// started lazily by the first gate use.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "env_switch.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace leonida::compile_admission {

inline constexpr std::uint64_t kMb = std::uint64_t{1} << 20;
inline constexpr std::uint64_t kGb = std::uint64_t{1} << 30;

// What a compile is expected to take before any is measured (fork FIRST_GUESS).
inline constexpr std::uint64_t kFirstGuessBytes = 1 * kGb;
// The learned figure stays between these (fork LEAST / MOST).
inline constexpr std::uint64_t kLeastExpectedBytes = 256 * kMb;
inline constexpr std::uint64_t kMostExpectedBytes = 6 * kGb;
// Compiles measured before the guess gives way to the measured figure.
inline constexpr std::uint64_t kTrustedAfter = 4;
// How often the process's memory is sampled while compiles run (fork SAMPLE_MS).
inline constexpr std::uint64_t kSampleMs = 250;
// An OOM upload refusal blocks new compiles this long (fork: 0.5 s).
inline constexpr std::uint64_t kOomBlockMs = 500;
// A deferred compile is retried after this long, never recorded as refused.
inline constexpr std::uint64_t kRetryAfterMs = 1000;

// The floors (fork memguard.rs). Read fresh from the env on every floors()
// call: a test must be able to change them, and they are read at most once
// per admission decision.
struct Floors {
    std::uint64_t physical = 1024 * kMb;  // soft: one at a time under it
    std::uint64_t commit = 4096 * kMb;    // hard: nothing starts under it
};

inline std::uint64_t env_mb(const char* name, std::uint64_t dflt) {
    const char* v = std::getenv(name);
    if (!v || !*v) return dflt;
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v) return dflt;
    return static_cast<std::uint64_t>(n) * kMb;
}

inline Floors floors() {
    return {env_mb("LEONIDA_COMPILE_MEMORY_FLOOR_MB", 1024),
            env_mb("LEONIDA_COMPILE_COMMIT_FLOOR_MB", 4096)};
}

inline bool admission_enabled() { return leonida_env_toggled("LEONIDA_COMPILE_MEMORY"); }

// What the system says is free (fork memguard::Figures).
struct Figures {
    std::uint64_t physical = 0;       // the PC's physical memory
    std::uint64_t free_physical = 0;  // physical memory available now
    std::uint64_t free_commit = 0;    // commit that can still be promised
};

// The process's memory: private bytes (committed, ours alone).
struct ProcessMemory {
    std::uint64_t private_bytes = 0;
};

#ifdef _WIN32
inline std::optional<Figures> read_system_figures() {
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof(status);
    if (!GlobalMemoryStatusEx(&status)) return std::nullopt;
    return Figures{status.ullTotalPhys, status.ullAvailPhys, status.ullAvailPageFile};
}

inline ProcessMemory read_process_memory() {
    PROCESS_MEMORY_COUNTERS_EX counters{};
    counters.cb = sizeof(counters);
    if (!GetProcessMemoryInfo(GetCurrentProcess(),
                              reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), counters.cb))
        return {};
    return {counters.PrivateUsage};
}
#else
// No figures on Linux: the fork admits everything when the figures are
// unknown (admit(None, ...) == Allow), and Pink does the same — a compile
// is never refused for want of a reading.
inline std::optional<Figures> read_system_figures() { return std::nullopt; }

inline ProcessMemory read_process_memory() {
    // /proc/self/status VmSize is virtual, not private; PrivateUsage has no
    // cheap Linux equivalent here. The gate measures cost from the sampler's
    // readings, which are 0 without a reader — so on Linux the learned cost
    // stays at the first guess and admission keys off the floors alone.
    return {};
}
#endif

// The answer for one compile (fork memguard::Verdict).
enum class Verdict { Allow, Throttle, Commit };

// Whether `refuses()` — only the commit floor refuses; a throttle waits.
inline bool verdict_refuses(Verdict v) { return v == Verdict::Commit; }

// The pure decision: one more compile may start when the free figures, less
// the expected cost of `running` compiles already running, stay above the
// floors. `just_failed`: an allocation failed a moment ago — while others
// run, wait (Throttle, not a refusal). Unknown figures admit.
inline Verdict decide(std::uint64_t running_cost, const std::optional<Figures>& figures, const Floors& floors,
                      bool just_failed) {
    if (!figures) return Verdict::Allow;
    const std::uint64_t free_physical =
        figures->free_physical > running_cost ? figures->free_physical - running_cost : 0;
    const std::uint64_t free_commit =
        figures->free_commit > running_cost ? figures->free_commit - running_cost : 0;
    Verdict verdict = Verdict::Allow;
    if (floors.commit != 0 && free_commit < floors.commit) verdict = Verdict::Commit;
    if (verdict == Verdict::Allow && floors.physical != 0 && free_physical < floors.physical)
        verdict = Verdict::Throttle;
    if (verdict == Verdict::Allow && just_failed) verdict = Verdict::Throttle;
    return verdict;
}

// What compiles are expected to take, from what they took (fork Estimator).
// mean: running average, 0.8/0.2; peak: biggest lately, decaying 5% a sample.
struct Estimator {
    std::uint64_t samples = 0;
    double mean = 0;
    double peak = 0;

    void record(std::uint64_t bytes) {
        const double b = static_cast<double>(bytes);
        ++samples;
        mean = samples == 1 ? b : mean * 0.8 + b * 0.2;
        peak = std::max(peak * 0.95, b);
    }

    std::uint64_t expected() const {
        if (samples < kTrustedAfter) {
            const std::uint64_t guess = std::max(kFirstGuessBytes, static_cast<std::uint64_t>(peak));
            return std::min(guess, kMostExpectedBytes);
        }
        const auto v = static_cast<std::uint64_t>(std::max(mean * 1.5, peak * 0.5));
        return std::clamp(v, kLeastExpectedBytes, kMostExpectedBytes);
    }
};

// One compile in progress: its private bytes at start, its peak since, and
// how many compiles ran with it (itself included) — the measured cost is
// shared among the overlapping compiles.
struct RunningCompile {
    std::uint64_t id = 0;
    std::string name;
    std::uint64_t private_at_start = 0;
    std::uint64_t peak_private = 0;
    std::uint64_t overlap = 1;
};

// The gate. Owns the estimator, the running set, the OOM block, and the
// sampler thread (4x/s while any compile runs). A permit is held for the
// compile's length; dropping it measures the compile and wakes a waiter.
class CompileGate {
public:
    CompileGate() = default;
    CompileGate(const CompileGate&) = delete;
    CompileGate& operator=(const CompileGate&) = delete;

    // The outcome of asking to start. `permit_id` is valid only when admitted.
    struct Ask {
        Verdict verdict = Verdict::Allow;
        std::uint64_t permit_id = 0;
    };

    // Asks to start a compile of `name`. With no figures, or admission off,
    // always admitted. The soft physical floor never refuses on its own: with
    // nothing running the compile is let start (loading must progress).
    Ask try_begin(const std::string& name, const std::optional<Figures>& figures, const Floors& fl,
                  std::uint64_t private_now, bool gated) {
        std::lock_guard lock(mutex_);
        start_sampler_locked();
        const bool just_failed = oom_blocked_locked();
        Verdict verdict = Verdict::Allow;
        if (gated) {
            const std::uint64_t running_cost =
                static_cast<std::uint64_t>(running_.size()) * estimator_.expected();
            verdict = decide(running_cost, figures, fl, just_failed && !running_.empty());
            // Soft floor: Throttle with nothing running still starts.
            if (verdict == Verdict::Throttle && running_.empty()) verdict = Verdict::Allow;
            // OOM block: a second compile waits for the ones running.
            if (verdict == Verdict::Allow && just_failed && !running_.empty()) verdict = Verdict::Throttle;
        }
        Ask ask{verdict, 0};
        if (verdict == Verdict::Allow) {
            ask.permit_id = next_id_++;
            ++started_;
            running_.push_back(
                {ask.permit_id, name, private_now, private_now, 1});
            const auto n = static_cast<std::uint64_t>(running_.size());
            most_at_once_ = std::max(most_at_once_, n);
            for (RunningCompile& r : running_) r.overlap = std::max(r.overlap, n);
        } else {
            ++deferred_;
        }
        return ask;
    }

    // A compile ended: what it took is measured and learned. Returns the
    // measured cost, or nothing when the id is unknown (a permit dropped twice).
    std::optional<std::uint64_t> finish(std::uint64_t id, std::uint64_t private_now) {
        std::lock_guard lock(mutex_);
        for (std::size_t i = 0; i < running_.size(); ++i) {
            if (running_[i].id != id) continue;
            RunningCompile r = running_[i];
            running_.erase(running_.begin() + static_cast<std::ptrdiff_t>(i));
            ++finished_;
            const std::uint64_t peak = std::max(r.peak_private, private_now);
            const std::uint64_t took = (peak > r.private_at_start ? peak - r.private_at_start : 0) /
                                       std::max<std::uint64_t>(r.overlap, 1);
            estimator_.record(took);
            biggest_.push_back({took, r.name});
            std::sort(biggest_.begin(), biggest_.end(),
                      [](const auto& a, const auto& b) { return a.first > b.first; });
            if (biggest_.size() > 3) biggest_.resize(3);
            changed_.notify_all();
            return took;
        }
        return std::nullopt;
    }

    // The sampler's tick: fold a fresh private-bytes reading into every
    // running compile's peak.
    void sample(std::uint64_t private_now) {
        std::lock_guard lock(mutex_);
        for (RunningCompile& r : running_) r.peak_private = std::max(r.peak_private, private_now);
    }

    // An upload just failed with out-of-memory: no second compile starts
    // for 0.5 s (fork residency::upload_refused).
    void note_oom_refusal() {
        std::lock_guard lock(mutex_);
        oom_refused_at_ = std::chrono::steady_clock::now();
    }

    bool oom_blocked() {
        std::lock_guard lock(mutex_);
        return oom_blocked_locked();
    }

    std::uint64_t expected_cost() {
        std::lock_guard lock(mutex_);
        return estimator_.expected();
    }

    struct Stats {
        std::uint64_t started = 0;
        std::uint64_t finished = 0;
        std::uint64_t deferred = 0;
        std::uint64_t running = 0;
        std::uint64_t most_at_once = 0;
        std::uint64_t samples = 0;
    };

    Stats stats() {
        std::lock_guard lock(mutex_);
        return {started_, finished_, deferred_, static_cast<std::uint64_t>(running_.size()), most_at_once_,
                estimator_.samples};
    }

    // Waits (at most `wait`) for a running compile to finish. The caller
    // re-asks after the wait; a compile that waited out its patience is
    // deferred by the caller, never refused.
    void wait_for_finish(std::chrono::milliseconds wait) {
        std::unique_lock lock(mutex_);
        changed_.wait_for(lock, wait);
    }

private:
    void start_sampler_locked() {
        if (sampler_started_) return;
        sampler_started_ = true;
        std::thread([this] {
            for (;;) {
                std::this_thread::sleep_for(std::chrono::milliseconds(kSampleMs));
                sample(read_process_memory().private_bytes);
            }
        }).detach();
    }

    bool oom_blocked_locked() const {
        if (oom_refused_at_ == std::chrono::steady_clock::time_point{}) return false;
        return std::chrono::steady_clock::now() - oom_refused_at_ <
               std::chrono::milliseconds(kOomBlockMs);
    }

    std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<RunningCompile> running_;
    Estimator estimator_;
    std::uint64_t next_id_ = 1;
    std::uint64_t started_ = 0;
    std::uint64_t finished_ = 0;
    std::uint64_t deferred_ = 0;
    std::uint64_t most_at_once_ = 0;
    std::vector<std::pair<std::uint64_t, std::string>> biggest_;
    std::chrono::steady_clock::time_point oom_refused_at_{};
    bool sampler_started_ = false;
};

// The process-wide gate (one per process; the driver compiles in-process).
inline CompileGate& compile_gate() {
    static CompileGate gate;
    return gate;
}

// A compile that may run; dropping it (the compile is over, made or not)
// measures it and lets a waiting one start. Move-only; a moved-from permit
// measures nothing.
class CompilePermit {
public:
    CompilePermit() = default;
    explicit CompilePermit(std::uint64_t id) : id_(id) {}
    CompilePermit(const CompilePermit&) = delete;
    CompilePermit& operator=(const CompilePermit&) = delete;
    CompilePermit(CompilePermit&& other) noexcept : id_(other.id_) { other.id_ = 0; }
    CompilePermit& operator=(CompilePermit&& other) noexcept {
        if (this != &other) {
            release();
            id_ = other.id_;
            other.id_ = 0;
        }
        return *this;
    }
    ~CompilePermit() { release(); }

    bool held() const { return id_ != 0; }

    void release() {
        if (!id_) return;
        compile_gate().finish(id_, read_process_memory().private_bytes);
        id_ = 0;
    }

private:
    std::uint64_t id_ = 0;
};

// Asks to start a driver compile of the program `name` (its hash, or its
// journal key). Returns a permit when the compile may run; nothing when it
// must wait — the caller defers the pipeline and makes it again ~1 s later
// (kRetryAfterMs), and counts it as deferred, never as refused. A worker
// thread waits up to 10 s for a running compile to finish before deferring;
// any other thread waits at most 1 s.
inline std::optional<CompilePermit> compile_begin(const std::string& name, bool worker_thread) {
    CompileGate& gate = compile_gate();
    const Floors fl = floors();
    const bool gated = admission_enabled();
    const auto patience =
        worker_thread ? std::chrono::seconds(10) : std::chrono::seconds(1);
    const auto began = std::chrono::steady_clock::now();
    for (;;) {
        const auto figures = read_system_figures();
        const std::uint64_t private_now = read_process_memory().private_bytes;
        CompileGate::Ask ask = gate.try_begin(name, figures, fl, private_now, gated);
        if (ask.verdict == Verdict::Allow) return CompilePermit(ask.permit_id);
        // Commit-floor refusal with nothing running frees nothing by waiting:
        // defer at once. Otherwise wait for a finish, up to the patience.
        if (ask.verdict == Verdict::Commit || std::chrono::steady_clock::now() - began >= patience) {
            std::fprintf(stderr,
                         "[rt] compile-admission: deferring %s (%s; expected %llu MB/compile, %llu deferred "
                         "so far); retried in %llu ms, never refused\n",
                         name.c_str(), ask.verdict == Verdict::Commit ? "commit floor" : "waited out",
                         static_cast<unsigned long long>(gate.expected_cost() >> 20),
                         static_cast<unsigned long long>(gate.stats().deferred),
                         static_cast<unsigned long long>(kRetryAfterMs));
            return std::nullopt;
        }
        gate.wait_for_finish(std::chrono::milliseconds(200));
    }
}

}  // namespace leonida::compile_admission
