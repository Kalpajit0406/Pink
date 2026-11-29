// A bounded pool that compiles the pipelines of one submission side by side (docs/d3d12_vulkan.md, "Pipeline creation").
//
// run() is a blocking parallel loop: the calling thread works on its own batch beside the workers, so a batch completes
// even with no worker left (no thread could be started, or stop() was called), and nothing outlives the call. Several
// threads may call run() at once; they share the workers. The workers are started by the first batch that can use them,
// so a device that never compiles at draw time has none. They are plain std::threads: a driver's compiler needs the 8 MB
// of stack the loader's header gives those (docs/pipeline_check.md, "Stack reserve").
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cwchar>
#include <deque>
#include <exception>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <utility>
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
#endif

namespace leonida {

class PipelineWorkers {
public:
    static constexpr unsigned kMaxThreads = 64;

    // What the pool has done: batches handed to the workers, the jobs in them, and the jobs running now.
    struct Stats {
        unsigned threads = 0;     // the most workers the pool starts
        std::size_t started = 0;  // the workers it has started
        std::uint64_t batches = 0;
        std::uint64_t jobs = 0;
        std::size_t running = 0;
    };

    explicit PipelineWorkers(unsigned threads, unsigned screens = 0)
        : limit_(std::min(threads, kMaxThreads)), screens_(std::min(screens, kMaxThreads)) {}
    ~PipelineWorkers() { stop(); }
    PipelineWorkers(const PipelineWorkers&) = delete;
    PipelineWorkers& operator=(const PipelineWorkers&) = delete;

    unsigned threads() const { return limit_; }
    unsigned screens() const { return screens_; }

    // Pipelines that took this long before are "slow": a worker making one is
    // held on the fast cores while it compiles (fork LONG_MS, make.rs).
    static constexpr std::uint64_t kSlowMs = 10'000;

    // Records a finished compile's wall time under its journal key (called by
    // the build site, which knows the time — build_compute_pipeline /
    // the gr- build). A key at or past kSlowMs joins the slow list.
    void note_compile_ms(const std::string& key, std::uint64_t ms) {
        if (ms < kSlowMs || key.empty()) return;
        std::lock_guard lock(slow_mutex_);
        slow_keys_.insert(key);
    }

    bool is_slow(const std::string& key) const {
        if (key.empty()) return false;
        std::lock_guard lock(slow_mutex_);
        return slow_keys_.find(key) != slow_keys_.end();
    }

    // The CPU sets the frame threads are NOT on (the "rest" half). Set once
    // by the owner that places the process on half its cores; empty (the
    // default) means no placement exists and workers are left alone. Pink
    // has no frame-core placement yet (no cores.rs equivalent), so this is
    // dormant until a caller supplies the sets — the mechanism is implemented
    // and the call shape is tested, not the placement itself.
    static void set_non_frame_cpu_sets(std::vector<std::uint32_t> sets) {
        std::lock_guard lock(cpu_sets_mutex_);
        non_frame_cpu_sets_ = std::move(sets);
    }

    // The fast-core CPU sets (logical processors from
    // LEONIDA_PIPELINE_FAST_CORES on). Same dormancy note as above.
    static void set_fast_cpu_sets(std::vector<std::uint32_t> sets) {
        std::lock_guard lock(cpu_sets_mutex_);
        fast_cpu_sets_ = std::move(sets);
    }

    // Calls job(0) .. job(count - 1) and returns when every call has returned. When calls threw, rethrows what the
    // lowest of them threw, after the last has returned. With no workers or a single job the calls are made in order on
    // this thread, and the first exception ends them.
    void run(std::size_t count, const std::function<void(std::size_t)>& job) {
        run_impl(count, job, false, nullptr);
    }

    // The same, for a batch a draw waits on: the batch jumps the queue for
    // the screens workers, and the general workers are boosted to normal
    // priority while it is pending (fork `boost`, make.rs:884).
    void run_waited(std::size_t count, const std::function<void(std::size_t)>& job) {
        run_impl(count, job, true, nullptr);
    }

    // The same, with the journal key of each job (keys[i] is job i's key, or
    // "" when unknown): a job whose key is on the slow list is held on the
    // fast cores while it compiles. `urgent` marks the batch waited-on.
    void run_with_keys(std::size_t count, const std::function<void(std::size_t)>& job,
                       const std::vector<std::string>& keys, bool urgent = false) {
        run_impl(count, job, urgent, &keys);
    }

    void run_impl(std::size_t count, const std::function<void(std::size_t)>& job, bool urgent,
                  const std::vector<std::string>* keys) {
        if (!limit_ || count < 2) {
            for (std::size_t i = 0; i < count; ++i) job(i);
            return;
        }
        Batch batch{&job, count, urgent, keys};
        std::unique_lock lock(mutex_);
        queue_.push_back(&batch);
        if (urgent) ++waiting_;
        ++batches_;
        jobs_ += count;
        start(count - 1);
        work_.notify_all();
        while (batch.next < batch.count) step(batch, lock);
        batch.done.wait(lock, [&] { return !batch.running; });
        if (urgent) --waiting_;
        lock.unlock();
        if (batch.error) std::rethrow_exception(batch.error);
    }

    // Starts the saver thread: saves the pipeline library every `seconds`
    // (LEONIDA_PIPELINE_LIBRARY_SAVE_TIMER_S, 5..3600; 0 = off, the default).
    // The workers save only after a pipeline is made, and the save when the
    // queue runs dry is skipped inside the window of the one before, so the
    // last pipelines of a burst wait for the next pipeline to be saved; with
    // none made before the process ends without an exit save, they are lost.
    // A save with nothing added writes nothing (fork save_timer, make.rs).
    // `save` is the owner's library-save callback. No-op when seconds is 0.
    void start_saver(std::function<void()> save, unsigned seconds) {
        if (!save || seconds == 0) return;
        std::lock_guard lock(saver_mutex_);
        if (saver_.joinable()) return;
        saver_ = std::thread([this, save = std::move(save), seconds] {
            for (;;) {
                for (unsigned i = 0; i < seconds * 10; ++i) {
                    if (saver_stop_.load(std::memory_order_relaxed)) return;
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                }
                if (saver_stop_.load(std::memory_order_relaxed)) return;
                try {
                    save();
                } catch (...) {
                    // A failed save must not kill the saver thread.
                }
            }
        });
    }

    // Ends the workers once each has finished the job it is in. A run() in progress on another thread finishes its
    // remaining jobs itself, and so does every later one.
    void stop() {
        std::vector<std::thread> threads;
        {
            std::lock_guard lock(mutex_);
            stopping_ = true;
            threads.swap(threads_);
        }
        work_.notify_all();
        for (std::thread& thread : threads) thread.join();
        saver_stop_.store(true, std::memory_order_relaxed);
        std::lock_guard saver_lock(saver_mutex_);
        if (saver_.joinable()) saver_.join();
    }

    Stats stats() {
        std::lock_guard lock(mutex_);
        return {limit_, started_, batches_, jobs_, running_};
    }

private:
    struct Batch {  // on the stack of the run() that made it; guarded by mutex_
        const std::function<void(std::size_t)>* job;
        std::size_t count;
        bool urgent = false;  // a draw waits on this batch
        // The journal key of each job, or null when the caller has none.
        // Borrowed from the run_*() caller: the batch outlives no run.
        const std::vector<std::string>* keys = nullptr;
        std::size_t next = 0;
        std::size_t running = 0;
        std::exception_ptr error{};
        std::size_t error_index = 0;
        std::condition_variable done{};
    };

    // With mutex_ held: enough workers for `wanted` more jobs, within the limit.
    // General workers first, then the screens workers (they never run at the
    // lowest priority: a worker for what draws wait on alone is never at the
    // lowest — fork make.rs, workers()).
    void start(std::size_t wanted) {
        const std::size_t general = std::min<std::size_t>(wanted, limit_);
        while (!stopping_ && !exhausted_ && threads_.size() < general) {
            try {
                threads_.emplace_back([this] { work(false); });
                ++started_;
            } catch (const std::system_error&) {
                exhausted_ = true;  // the workers there are, and the callers, do it all
            }
        }
        const std::size_t screens_wanted =
            std::min<std::size_t>(screens_, wanted > general ? wanted - general : 0);
        std::size_t screens_spawned = 0;
        while (!stopping_ && !exhausted_ && screens_spawned < screens_wanted) {
            try {
                threads_.emplace_back([this] { work(true); });
                ++started_;
                ++screens_spawned;
            } catch (const std::system_error&) {
                exhausted_ = true;
            }
        }
    }

#ifdef _WIN32
    // The base priority of a worker: below the title's own threads (fork:
    // "below the title's own threads (loading, recording), and the streaming
    // one"). A screens worker is never at the lowest: its base is normal.
    static int base_priority(bool screens_only) {
        return screens_only ? THREAD_PRIORITY_NORMAL : THREAD_PRIORITY_BELOW_NORMAL;
    }

    static void set_priority(int priority) { SetThreadPriority(GetCurrentThread(), priority); }

    // Keeps the calling thread off the frame threads' CPU sets (fork
    // keep_off_the_frames_cores, cores.rs:336-352, via SetThreadSelectedCpuSets).
    // No-op when no sets were configured.
    static void keep_off_frame_cores() {
        std::lock_guard lock(cpu_sets_mutex_);
        if (non_frame_cpu_sets_.empty()) return;
        SetThreadSelectedCpuSets(GetCurrentThread(), non_frame_cpu_sets_.data(),
                                 static_cast<ULONG>(non_frame_cpu_sets_.size()));
    }

    // Holds the calling thread on the fast-core sets (fork
    // hold_long_on_fast_cores, cores.rs). Restores the non-frame sets after,
    // or clears the selection when none were configured.
    static void hold_on_fast_cores(bool hold) {
        std::lock_guard lock(cpu_sets_mutex_);
        if (hold) {
            if (fast_cpu_sets_.empty()) return;
            SetThreadSelectedCpuSets(GetCurrentThread(), fast_cpu_sets_.data(),
                                     static_cast<ULONG>(fast_cpu_sets_.size()));
        } else if (!non_frame_cpu_sets_.empty()) {
            SetThreadSelectedCpuSets(GetCurrentThread(), non_frame_cpu_sets_.data(),
                                     static_cast<ULONG>(non_frame_cpu_sets_.size()));
        } else {
            SetThreadSelectedCpuSets(GetCurrentThread(), nullptr, 0);
        }
    }

    static void name_thread(const wchar_t* name) { SetThreadDescription(GetCurrentThread(), name); }
#else
    static int base_priority(bool) { return 0; }
    static void set_priority(int) {}
    static void keep_off_frame_cores() {}
    static void hold_on_fast_cores(bool) {}
    static void name_thread(const wchar_t*) {}
#endif

    void work(bool screens_only) {
        if (!screens_only) keep_off_frame_cores();
        {
            // A name for the Dell log; the number is a process-wide counter,
            // not the worker's index (the index is not handed to the thread).
            static std::atomic<unsigned> named{0};
            const unsigned n = named.fetch_add(1, std::memory_order_relaxed);
            wchar_t name[64];
            if (screens_only)
                std::swprintf(name, 64, L"leonida-pipelines-screens-%u", n);
            else
                std::swprintf(name, 64, L"leonida-pipelines-%u", n);
            name_thread(name);
        }
        std::unique_lock lock(mutex_);
        for (;;) {
            work_.wait(lock, [this, screens_only] {
                return stopping_ || (!queue_.empty() && (!screens_only || has_urgent_locked()));
            });
            if (stopping_) return;
            Batch* batch = screens_only ? first_urgent_locked() : queue_.front();
            if (!batch) continue;
            step(*batch, lock, screens_only);
        }
    }

    bool has_urgent_locked() const {
        for (const Batch* b : queue_)
            if (b->urgent) return true;
        return false;
    }

    Batch* first_urgent_locked() {
        for (Batch* b : queue_)
            if (b->urgent) return b;
        return nullptr;
    }

    // Takes the next job of `batch` (there is one), runs it unlocked, and returns locked. The batch leaves the queue
    // with its last job, so no worker can reach it once run() has seen nothing left and nothing running.
    void step(Batch& batch, std::unique_lock<std::mutex>& lock, bool screens_only = false) {
        const std::size_t index = batch.next++;
        if (batch.next == batch.count) std::erase(queue_, &batch);
        ++batch.running;
        ++running_;
        // The priority for this job, set at every pipeline: a waiting draw may
        // have raised this thread during the last one (fork make.rs, workers()).
        // General workers run below the title's threads but are BOOSTED to
        // normal while a draw waits on a pipeline; screens workers never run
        // at the lowest priority. A slow-list job is also held on the fast
        // cores while it compiles.
        const bool waited = waiting_.load(std::memory_order_relaxed) > 0;
        const bool slow = batch.keys && index < batch.keys->size() && is_slow((*batch.keys)[index]);
        const int base = base_priority(screens_only);
        if (waited || slow)
            set_boosted_priority();
        else
            set_priority(base);
        if (slow) hold_on_fast_cores(true);
        lock.unlock();
        std::exception_ptr error;
        try {
            (*batch.job)(index);
        } catch (...) {
            error = std::current_exception();
        }
        lock.lock();
        if (slow) hold_on_fast_cores(false);
        if (waited || slow) set_priority(base);
        --running_;
        if (error && (!batch.error || index < batch.error_index)) {
            batch.error = std::move(error);
            batch.error_index = index;
        }
        // Notified with the mutex held: run() cannot return, and end the batch, before this has.
        if (!--batch.running && batch.next == batch.count) batch.done.notify_all();
    }

#ifdef _WIN32
    static void set_boosted_priority() { SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_NORMAL); }
#else
    static void set_boosted_priority() {}
#endif

    const unsigned limit_;
    const unsigned screens_;
    std::mutex mutex_;
    std::condition_variable work_;
    std::deque<Batch*> queue_;  // batches with jobs nobody has taken yet
    std::vector<std::thread> threads_;
    bool stopping_ = false;
    bool exhausted_ = false;
    std::size_t started_ = 0;
    std::uint64_t batches_ = 0;
    std::uint64_t jobs_ = 0;
    std::size_t running_ = 0;
    std::atomic<std::size_t> waiting_{0};  // run_waited() batches in flight
    mutable std::mutex slow_mutex_;
    std::unordered_set<std::string> slow_keys_;
    std::mutex saver_mutex_;
    std::thread saver_;
    std::atomic<bool> saver_stop_{false};
    static inline std::mutex cpu_sets_mutex_;
    static inline std::vector<std::uint32_t> non_frame_cpu_sets_;
    static inline std::vector<std::uint32_t> fast_cpu_sets_;
};

// LEONIDA_PIPELINE_THREADS: how many workers, 0 for none (pipelines compile on the thread that submits, as before).
// Unset or empty: half the logical processors and at most 8, past which the compiles of one submission gained little
// (docs/d3d12_vulkan.md). `valid` is false for text that is not a number, which counts as unset.
struct PipelineThreads {
    unsigned count = 0;
    bool valid = true;
};

inline PipelineThreads pipeline_threads(const char* text, unsigned logical_processors) {
    const unsigned automatic = std::min(8u, logical_processors / 2);
    if (!text || !*text) return {automatic, true};
    unsigned value = 0;
    for (const char* c = text; *c; ++c) {
        if (*c < '0' || *c > '9') return {automatic, false};
        value = std::min(PipelineWorkers::kMaxThreads, value * 10 + unsigned(*c - '0'));
    }
    return {value, true};
}

// How many pipeline workers the fork runs (make.rs, worker_count_for): two
// thirds of the logical processors, clamped 2..16; on limited RAM (<= 32 GiB
// of host RAM — the Dell's 24 GiB counts) three quarters clamped 2..8.
// The asked value is LEONIDA_PIPELINE_THREADS (1..64), read by the call
// site. Wired at d3d12_vulkan_device.cpp:15108 (review fix F5), next to the
// pipeline_threads() call kept for the invalid-input warning. On the Dell
// (16 logical processors, 24 GiB) the limited-RAM formula gives 16*3/4 = 12
// clamped to 8, the same 8 pipeline_threads() gives — the count does NOT
// change on the Dell; the 10 (16*2/3) applies only to an unlimited 16-core
// host. limited_ram is computed by the call site from host RAM
// (commit_gates::limited_host_ram over GlobalMemoryStatusEx).
inline unsigned pipeline_worker_count(const char* asked_text, unsigned logical_processors, bool limited_ram) {
    if (asked_text) {
        unsigned asked = 0;
        for (const char* p = asked_text; *p >= '0' && *p <= '9'; ++p) asked = asked * 10u + static_cast<unsigned>(*p - '0');
        if (asked) return std::clamp(asked, 1u, 64u);
    }
    if (logical_processors < 2) return 2;
    if (limited_ram) return std::clamp(logical_processors * 3u / 4u, 2u, 8u);
    return std::clamp(logical_processors * 2u / 3u, 2u, 16u);
}

// The saver timer in seconds (LEONIDA_PIPELINE_LIBRARY_SAVE_TIMER_S): 0 or
// unparseable = off; otherwise clamped 5..3600 (fork save_timer, make.rs).
inline unsigned pipeline_library_save_timer_seconds(const char* text) {
    if (!text || !*text) return 0;
    unsigned seconds = 0;
    for (const char* p = text; *p >= '0' && *p <= '9'; ++p) seconds = seconds * 10u + static_cast<unsigned>(*p - '0');
    if (seconds == 0) return 0;
    return std::clamp(seconds, 5u, 3600u);
}

// The first fast logical processor (LEONIDA_PIPELINE_FAST_CORES=n): pipelines
// that took >= 10 s before are held on cores n..end while they compile
// (fork VICTORY_PIPELINE_FAST_CORES, cores.rs hold_long_on_fast_cores).
inline std::optional<unsigned> pipeline_fast_cores_from(const char* text) {
    if (!text || !*text) return std::nullopt;
    unsigned from = 0;
    for (const char* p = text; *p >= '0' && *p <= '9'; ++p) from = from * 10u + static_cast<unsigned>(*p - '0');
    if (from == 0) return std::nullopt;
    return from;
}

#ifdef _WIN32
// The CPU set ids of logical processors >= `from` (the fast cores), from
// GetSystemCpuSetInformation. Empty on failure. The caller hands the result
// to PipelineWorkers::set_fast_cpu_sets().
inline std::vector<std::uint32_t> fast_cpu_sets_from(unsigned from) {
    std::vector<std::uint32_t> ids;
    ULONG size = 0;
    if (GetSystemCpuSetInformation(nullptr, 0, &size, GetCurrentProcess(), 0) || size == 0) return ids;
    std::vector<std::uint8_t> buffer(size);
    if (!GetSystemCpuSetInformation(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), size, &size,
                                    GetCurrentProcess(), 0))
        return ids;
    for (ULONG offset = 0; offset + sizeof(SYSTEM_CPU_SET_INFORMATION) <= size;) {
        auto* info = reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data() + offset);
        if (info->Type == CpuSetInformation && info->CpuSet.Id >= from)
            ids.push_back(info->CpuSet.Id);
        if (info->Size == 0) break;
        offset += info->Size;
    }
    return ids;
}
#else
inline std::vector<std::uint32_t> fast_cpu_sets_from(unsigned) { return {}; }
#endif

}  // namespace leonida
