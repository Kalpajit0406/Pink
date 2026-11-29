// xapu.dll: the console's audio processing unit (APU) command queue. No PC has one, so this keeps the queue the title
// talks to - one result per accepted command, in command order, with the console's error codes. With
// runtime/opus_decoder built (LEONIDA_HAVE_OPUS_DECODER) a process command decodes its Opus packet to PCM; without
// it the result carries the frame count its table-of-contents byte gives and silence in its output.
//
// Read from the executable's call sites (counts in docs/runtime_imports.md, shapes in docs/audio_hal_exe_calls.md),
// statically, never run:
//   XApuConnect(input24*, out16*, handle*)    1 site; success is SUCCEEDED(hr). The first qword of the 16-byte
//                                             output is read later as the base of a CPU-visible buffer: per-stream
//                                             input at base + slot * 0x280 and output at base + 0x14000 +
//                                             slot * 0x1E00. The first argument is a 24-byte global of the title
//                                             that other title code also addresses.
//   XApuEnqueueCommand(handle, cmd*, 0)       4 sites; the return value is never read. cmd's first dword is a type
//                                             (1, 2 and 3 seen), the second a stream slot.
//   XApuGetResultCount(handle, 0)             1 site; 0 skips the loop that dequeues.
//   XApuDequeueResult(handle, out*)           1 site, called count times into a zeroed 0x50-byte local; a negative
//                                             HRESULT skips that result. The loop reads a type at +0, a stream slot
//                                             at +4 and a dword at +0x34. Its per-slot state machine takes a type 1
//                                             result as "opened" and returns the slot to the title's free list only
//                                             on a type 2 result, after the title enqueued a type 2 command.
//   XApuDisconnect(handle, 0x20)              1 site; the return value is never read.
//
// Where the layouts come from. The signatures, structure layouts, command kinds, option bits and error codes below
// are facts recorded by Marvisak/VIctory (GPL-3.0-or-later, crates/victory-hle/src/modules/apu.rs at commit ffe310e),
// whose runtime runs the retail executable through these calls; see docs/related_projects.md. Nothing of its code is
// copied; this file is written from those facts. They agree with every shape above: the first argument of
// XApuConnect is an input, the dword the title reads at +0x34 of a result is its output byte count, and a type 1
// (activate) or type 2 (deactivate) command gives a result of the same kind for the same stream.
//   HRESULT XApuConnect(const ConnectInput*, ConnectOutput*, Connection** out)
//   HRESULT XApuDisconnect(Connection*, uint32_t)          the second argument is not read
//   HRESULT XApuEnqueueCommand(Connection*, const void* command, uint32_t* accepted_so_far)   may be null
//   HRESULT XApuDequeueResult(Connection*, Result* out)    0x8AC81001 while no result is ready
//   uint32_t XApuGetResultCount(Connection*, uint32_t* dequeued_so_far)   may be null; returns the results ready
// A connection is for one kind of processing; kind 1 is Opus decoding to 32-bit float PCM at 48 kHz, and any other
// kind is E_NOTIMPL. Every command starts with the 24-byte CommandId. A command refused at once (unknown kind,
// stream out of range, or the stream already holding `commands_per_stream` results not dequeued) gives no result;
// every other command gives one, with its error, if any, in the result.
//
// Without runtime/opus_decoder a process command's frame count comes from the Opus packet's table-of-contents byte
// (RFC 6716, section 3.1), clipped from first_frame, to frame_count and to what output_bytes holds, and that output
// range is written with zeros, so the title sees streams advance at the right rate and the audio stays silent. With
// the crate, fill() decodes the packet and writes its PCM instead.
#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <new>
#include <set>
#include <string>
#include <thread>
#include <vector>

#if defined(LEONIDA_HAVE_OPUS_DECODER)
#include "leonida_opus_decoder.h"
#endif

#include "mmcss.h"
#include "shims.h"
#include "startup_trace.h"

namespace {

constexpr HRESULT kNotImpl = static_cast<HRESULT>(rt::shims::kENotImpl);
constexpr HRESULT kQueueFull = static_cast<HRESULT>(0x8AC81000u);
constexpr HRESULT kNoResult = static_cast<HRESULT>(0x8AC81001u);
constexpr HRESULT kInvalidCommand = static_cast<HRESULT>(0x8AC81002u);
constexpr HRESULT kInvalidStream = static_cast<HRESULT>(0x8AC81003u);
constexpr HRESULT kAlreadyActive = static_cast<HRESULT>(0x8AC81005u);
constexpr HRESULT kBadPacket = static_cast<HRESULT>(0x8AC81008u);

constexpr uint32_t kDecodeOpus = 1;  // ConnectInput::processing

constexpr uint32_t kActivate = 1;  // CommandId::kind
constexpr uint32_t kDeactivate = 2;
constexpr uint32_t kProcess = 3;
constexpr uint32_t kReset = 5;  // 4 is notify; neither carries anything to do while nothing is decoded

constexpr uint32_t kSignalWhenDone = 0x1;  // CommandId::options: set the result event when the result is ready
constexpr uint32_t kResultEvent = 0x8;     // ConnectInput::options: create an auto-reset event and hand it out
constexpr uint32_t kDeinterleavedOutput = 0x4;  // ConnectInput::options: split stereo into two planes
constexpr uint32_t kOpusSampleRate = 48000;

constexpr uint32_t kMaxStreams = 500;
constexpr uint32_t kMaxCommandsPerStream = 16;
constexpr uint32_t kMaxFrames = 5760;  // 120 ms at 48 kHz, the longest Opus packet (RFC 6716, section 3.2.5)

#pragma pack(push, 1)
struct ConnectInput {
    uint32_t processing;
    uint32_t streams;
    uint32_t commands_per_stream;
    uint32_t memory_bytes;
    uint32_t frames_per_output;  // 0 for decoding
    uint32_t options;
};
struct ConnectOutput {
    void* memory;  // zeroed, for the title's packets and output
    HANDLE result_event;
};
struct CommandId {
    uint32_t kind;
    uint32_t stream;
    uint32_t sequence;
    uint32_t options;
    uint64_t context;
};
struct ActivateCommand {
    CommandId id;
    uint32_t channels;  // 1 or 2
    uint32_t init_bytes;
    const void* init;
    float start_pitch;
    uint32_t processing_bytes;
    void* processing;
};
struct ProcessCommand {
    CommandId id;
    float pitch_ramp;
    float target_pitch;
    uint32_t first_frame;
    uint32_t frame_count;
    uint32_t input_bytes;
    const uint8_t* input;
    uint32_t output_bytes;
    uint8_t* output;
};
struct Result {
    CommandId id;
    uint32_t state;
    uint64_t state_data;
    uint64_t usec;
    HRESULT error;
    uint32_t frames;
    uint32_t output_bytes;
    uint8_t* output;
    float pitch;
    uint32_t input_bytes;
    const uint8_t* input;
};
#pragma pack(pop)
static_assert(sizeof(ConnectInput) == 24, "six dwords");
static_assert(sizeof(ConnectOutput) == 16, "memory and event");
static_assert(sizeof(CommandId) == 24, "kind, stream, sequence, options, context");
static_assert(sizeof(ActivateCommand) == 56, "CommandId and the activate fields");
static_assert(sizeof(ProcessCommand) == 64, "CommandId and the process fields");
static_assert(sizeof(Result) == 0x50, "the result the title dequeues");
static_assert(offsetof(Result, state) == 0x18 && offsetof(Result, error) == 0x2C &&
                  offsetof(Result, output_bytes) == 0x34 && offsetof(Result, pitch) == 0x40 &&
                  offsetof(Result, input) == 0x48,
              "the offsets the title and the layout agree on");

struct Stream {
    bool active = false;
    uint32_t channels = 0;
    uint32_t pending = 0;  // results queued and not dequeued
    // (6) Async decode: jobs accepted but not yet completed for this stream. Deactivate/Reset drain
    // on it (see drain_stream) before touching the decoder, so the worker never decodes on a decoder
    // the title thread is destroying or resetting. `draining` refuses new kProcess enqueues while a
    // drain is in progress (they get a kInvalidStream result, as if the stream were already inactive).
    uint32_t inflight = 0;
    bool draining = false;
#if defined(LEONIDA_HAVE_OPUS_DECODER)
    LeonidaOpusDecoder* decoder = nullptr;
#endif
    // (4.2) Reused decode scratch: fill() used to allocate a fresh vector (kMaxFrames * channels floats,
    // ~45 KiB stereo) on every packet, a heap allocation on the title's audio thread. The scratch is sized
    // once and reused; fill() runs under the connection mutex, so no two fills share it. (6) The async
    // worker owns its own scratch; the stream scratch is now only used by the synchronous fallback path.
    // It is NOT decoder-guarded: fill() takes the scratch unconditionally and the sync call site passes
    // stream.pcm in every build (the no-decoder path ignores it).
    std::vector<float> pcm;
};

// One accepted kProcess command waiting for (or being decoded by) the worker. The packet bytes are
// COPIED at enqueue: the input buffer is title-owned and the title may reuse the slot after enqueue
// returns (on real hardware the APU owns its copy; here we must make one). The output pointer is kept
// as-is — the PCM lands in the title's output buffer, exactly as the synchronous fill() does, and the
// result is delivered before the title reads it (the title dequeues the result first).
struct Job {
    ProcessCommand cmd;
    std::vector<uint8_t> packet;
    uint32_t sequence = 0;  // Connection::accepted at enqueue; completions must be monotonic in it
};

struct Connection {
    void* memory = nullptr;
    HANDLE event = nullptr;
    uint32_t commands_per_stream = 0;
    bool deinterleaved = false;
    std::mutex mutex;
    std::vector<Stream> streams;
    std::deque<Result> results;
    uint32_t accepted = 0;
    uint32_t dequeued = 0;
    // (6) Async decode worker: one jthread per connection, a FIFO job queue, and the drain condition
    // variable. Single FIFO worker preserves global result order for free (per-stream ordering would
    // otherwise need sharding; Opus is predictive, so packets for one stream must decode in order).
    // The worker takes `mutex` only to pop a job and to push its result; the decode itself runs with
    // no lock held, so the title thread is never blocked on a decode. `stopping` is set by
    // XApuDisconnect before the join; jobs still queued then are dropped (their inflight counts are
    // still decremented, so a concurrent drain does not wait forever) and no results are delivered —
    // the title is tearing the connection down.
    std::deque<Job> jobs;
    std::condition_variable jobs_cv;
    std::condition_variable drain_cv;
    std::jthread worker;
    bool worker_started = false;
    bool stopping = false;
    uint32_t inflight_total = 0;  // jobs accepted, not yet completed, all streams
    uint32_t last_completed_sequence = 0;
    // Decode timing (both paths, measured around leonida_opus_decode_packet only): the unmeasured
    // "sub-ms packet decode" claim, logged once at disconnect. Mean/max over the connection.
    std::atomic<uint64_t> decode_us_total{0};
    std::atomic<uint64_t> decode_us_max{0};
    std::atomic<uint64_t> decode_count{0};
};

// gta6rt --trace FILE: the first call of each function and the first XApuEnqueueCommand of each command kind, with
// the caller, so the first boot shows what the title sends without a line per call. (6) The thread id is
// recorded too: whether the enqueue caller is the title's audio thread is unproven (no thread logging
// existed), and the Dell run compares this tid against the AcpHal command thread and the silent-audio
// thread before the async worker becomes the default.
void note(const char* api, uint64_t value, const void* caller) {
    if (!rt::startup_trace::enabled()) return;
    static std::mutex mutex;
    static std::set<std::pair<std::string, uint64_t>> seen;
    {
        const std::lock_guard lock(mutex);
        if (!seen.insert({api, value}).second) return;
    }
    rt::startup_trace::event(
        "audio_queue", std::string("\"api\":") + rt::startup_trace::quote(api) +
                           ",\"value\":" + rt::startup_trace::quote(rt::startup_trace::hex(value)) + ",\"caller\":" +
                           rt::startup_trace::quote(rt::startup_trace::where(reinterpret_cast<uint64_t>(caller))) +
                           ",\"tid\":" + std::to_string(GetCurrentThreadId()));
}

// Samples per channel at 48 kHz in one Opus packet, from its table-of-contents byte and frame count code (RFC 6716,
// section 3.1); 0 for a packet that is not valid. The no-decoder path counts frames this way.
uint32_t opus_packet_frames(const uint8_t* packet, uint32_t bytes) {
    if (!packet || bytes == 0) return 0;
    static constexpr uint32_t kSilk[4] = {480, 960, 1920, 2880};  // 10, 20, 40, 60 ms
    static constexpr uint32_t kHybrid[2] = {480, 960};            // 10, 20 ms
    static constexpr uint32_t kCelt[4] = {120, 240, 480, 960};    // 2.5, 5, 10, 20 ms
    const uint32_t config = packet[0] >> 3;
    const uint32_t per_frame = config < 12 ? kSilk[config & 3] : config < 16 ? kHybrid[config & 1] : kCelt[config & 3];
    uint32_t count = 0;
    switch (packet[0] & 3) {
        case 0: count = 1; break;
        case 1:
        case 2: count = 2; break;
        default:
            if (bytes < 2) return 0;
            count = packet[1] & 0x3F;
            break;
    }
    if (count == 0 || count * per_frame > kMaxFrames) return 0;
    return count * per_frame;
}

// Fills a process command's result: the packet's PCM when runtime/opus_decoder is built, silence (with the frame
// count from the table-of-contents byte) otherwise. `pcm` is the caller-owned decode scratch, sized to
// kMaxFrames * channels by the caller: the stream's scratch on the synchronous path, the worker's own
// scratch on the async path (6) — fill() itself must not allocate per packet, and the two paths must
// never share a scratch (the worker decodes with no lock held).
void fill(Connection& connection, Stream& stream, const ProcessCommand& c, Result& r,
         std::vector<float>& pcm) {
    r.input = c.input;
    r.input_bytes = c.input_bytes;
    r.output = c.output;
    if (!c.input || !c.output || c.input_bytes == 0) {
        r.error = E_INVALIDARG;
        return;
    }
    const uint32_t packet_frames = opus_packet_frames(c.input, c.input_bytes);
    if (packet_frames == 0) {
        r.error = kBadPacket;
        return;
    }
#if defined(LEONIDA_HAVE_OPUS_DECODER)
    if (stream.decoder) {
        const uint32_t channels = leonida_opus_decoder_channels(stream.decoder);
        if (channels == 0) {
            r.error = kInvalidStream;
            return;
        }
        // Reuse the caller-owned scratch instead of allocating per packet (see fill()'s contract).
        try {
            pcm.resize(size_t(kMaxFrames) * channels);
        } catch (...) {
            r.error = E_OUTOFMEMORY;
            return;
        }
        uint32_t decoded = 0;
        // (6) Decode timing: the unmeasured "sub-ms" claim, mean/max over the connection, logged once
        // at disconnect. Only the decode call is timed, not the PCM copy.
        const auto t0 = std::chrono::steady_clock::now();
        const int32_t status =
            leonida_opus_decode_packet(stream.decoder, c.input, c.input_bytes, pcm.data(), kMaxFrames, &decoded);
        const uint64_t us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        connection.decode_count.fetch_add(1, std::memory_order_relaxed);
        connection.decode_us_total.fetch_add(us, std::memory_order_relaxed);
        uint64_t prev = connection.decode_us_max.load(std::memory_order_relaxed);
        while (us > prev &&
               !connection.decode_us_max.compare_exchange_weak(prev, us, std::memory_order_relaxed)) {
        }
        if (status != LEONIDA_OPUS_OK) {
            r.error = kBadPacket;
            return;
        }
        const uint32_t first = c.first_frame < decoded ? c.first_frame : decoded;
        uint32_t frames = decoded - first;
        if (frames > c.frame_count) frames = c.frame_count;
        const uint32_t room = c.output_bytes / (4 * channels);
        if (frames > room) frames = room;
        const uint32_t bytes = frames * channels * 4;
        if (connection.deinterleaved && channels == 2) {
            float* out = reinterpret_cast<float*>(c.output);
            for (uint32_t i = 0; i < frames; ++i) {
                out[i] = pcm[(first + i) * 2];
                out[frames + i] = pcm[(first + i) * 2 + 1];
            }
        } else if (bytes != 0) {
            std::memcpy(c.output, pcm.data() + first * channels, bytes);
        }
        r.frames = frames;
        r.output_bytes = bytes;
        return;
    }
#endif
    const uint32_t decoded = packet_frames;
    const uint32_t first = c.first_frame < decoded ? c.first_frame : decoded;
    uint32_t frames = decoded - first;
    if (frames > c.frame_count) frames = c.frame_count;
    const uint32_t room = c.output_bytes / (4 * stream.channels);
    if (frames > room) frames = room;
    const uint32_t bytes = frames * stream.channels * 4;
    std::memset(c.output, 0, bytes);  // interleaved or not, silence is zeros
    r.frames = frames;
    r.output_bytes = bytes;
}

// Env-flag parser for default-OFF features: only "1", "true", "on" (any case) enable.
// A first-letter match is NOT enough: "off" starts with 'o' and used to enable the feature
// it names (review F2). Anything else — "0", "false", "off", unset, garbage — leaves it off.
static bool env_flag_on(const char* v) {
    if (!v || !*v) return false;
    if (v[0] == '1' && v[1] == '\0') return true;
    auto ci_eq = [](const char* a, const char* b) {
        for (; *a && *b; ++a, ++b) {
            const char ca = (*a >= 'A' && *a <= 'Z') ? static_cast<char>(*a + ('a' - 'A')) : *a;
            const char cb = (*b >= 'A' && *b <= 'Z') ? static_cast<char>(*b + ('a' - 'A')) : *b;
            if (ca != cb) return false;
        }
        return *a == *b;
    };
    return ci_eq(v, "true") || ci_eq(v, "on");
}

// (6) Async decode: LEONIDA_XAPU_ASYNC=1 moves kProcess decoding off the title thread onto one worker
// per connection. Default OFF until the Dell run validates it (thread identity §1.2 is unproven, decode
// cost unmeasured): the mechanism is complete and A/B'd with the variable, it is not the default yet.
// Accepted values: 1/true/on. Parsed once, like the other LEONIDA_ flags.
bool xapu_async_enabled() {
#if defined(LEONIDA_HAVE_OPUS_DECODER)
    static const bool enabled = env_flag_on(std::getenv("LEONIDA_XAPU_ASYNC"));
    return enabled;
#else
    return false;  // no decoder: the silence path is a memset, no thread needed
#endif
}

// Global in-flight cap: the per-stream cap (kMaxCommandsPerStream = 16) bounds each stream, but with
// up to kMaxStreams = 500 streams the theoretical total is 8000 jobs (~54 KiB worst case each:
// packet copy + 5760 x 2 x 4 B PCM). LEONIDA_XAPU_PENDING_MAX, default 512 (~28 MB worst case),
// is the second fence; 0 disables it. Enqueue refuses with kQueueFull past it, exactly as today.
uint32_t xapu_pending_max() {
    static const uint32_t max = [] {
        const char* v = std::getenv("LEONIDA_XAPU_PENDING_MAX");
        if (!v) return 512u;
        const long n = std::strtol(v, nullptr, 10);
        return n <= 0 ? 0u : static_cast<uint32_t>(n);
    }();
    return max;
}

// (6) Drain a stream's in-flight jobs before Deactivate destroys its decoder or Reset resets it.
// Called with `mutex` held (as a unique_lock — the wait releases it so the worker can take it to push
// results). Do NOT destroy/reset a decoder while the worker may be inside leonida_opus_decode_packet
// on it (the Rust contract is "do not destroy concurrently"). The caller sets active = false first
// (Deactivate) so no new kProcess can arrive mid-drain; Reset relies on `draining` refusing them.
void drain_stream(Connection& c, Stream& stream, std::unique_lock<std::mutex>& lock) {
    if (stream.inflight == 0) return;
    stream.draining = true;
    c.drain_cv.wait(lock, [&] { return stream.inflight == 0; });
    stream.draining = false;
}

// (6) The async worker: one FIFO, so completion order is enqueue order by construction and the
// existing results deque IS the completion queue (XApuDequeueResult is unchanged). The decode runs
// with no lock held; only the pop and the result push take `mutex`. The stream reference is safe
// across the decode: streams is never resized after XApuConnect, and the drain above guarantees the
// decoder stays alive while this job is in flight.
void xapu_worker_loop(Connection* c, std::stop_token stop) {
    const leonida::MmcssAudioThread mmcss;  // audio priority boost, same as the XMA pump
    std::vector<float> pcm;
    pcm.reserve(size_t(kMaxFrames) * 2);  // sized once; fill()'s resize stays within capacity
    bool warned_order = false;
    for (;;) {
        Job job;
        {
            std::unique_lock lock(c->mutex);
            c->jobs_cv.wait(lock, stop, [c] { return c->stopping || !c->jobs.empty(); });
            if (stop.stop_requested() || c->stopping) {
                // Disconnect: drop what is queued. Their inflight counts are still decremented so a
                // concurrent drain does not wait forever; no results are delivered (the title is
                // tearing the connection down and will not dequeue them).
                for (const Job& j : c->jobs) {
                    --c->streams[j.cmd.id.stream].inflight;
                    --c->inflight_total;
                }
                c->jobs.clear();
                c->drain_cv.notify_all();
                return;
            }
            job = std::move(c->jobs.front());
            c->jobs.pop_front();
        }
        Stream& stream = c->streams[job.cmd.id.stream];
        Result r{};
        r.id = job.cmd.id;
        r.pitch = 1.0f;
        ProcessCommand p = job.cmd;
        p.input = job.packet.data();  // the copied packet; the title may have reused its slot by now
        p.input_bytes = static_cast<uint32_t>(job.packet.size());
        fill(*c, stream, p, r, pcm);
        {
            const std::lock_guard lock(c->mutex);
            // Monotonicity is structural (single FIFO worker), but cheap insurance: a violation would
            // mean the queue ordering broke, and the title reads results in enqueue order.
            if (job.sequence < c->last_completed_sequence && !warned_order) {
                warned_order = true;
                std::fprintf(stderr, "[rt] xapu: WARNING: out-of-order completion (seq %u after %u)\n",
                             job.sequence, c->last_completed_sequence);
            }
            c->last_completed_sequence = job.sequence;
            try {
                c->results.push_back(r);
            } catch (...) {
                // Out of memory pushing the result: the job is still completed (inflight counts must
                // fall) even though the title never sees it; nothing may unwind into the title.
                --stream.inflight;
                --c->inflight_total;
                c->drain_cv.notify_all();
                continue;
            }
            --stream.inflight;
            --c->inflight_total;
            c->drain_cv.notify_all();
            if ((job.cmd.id.options & kSignalWhenDone) && c->event) SetEvent(c->event);
        }
    }
}

// (6) Queue a kProcess command on the worker. Called with `mutex` held, after the active/draining
// checks. Copies the packet bytes (the input buffer is title-owned), bumps pending/inflight, sets
// accepted_so_far, and returns S_OK — the result is delivered by the worker, so the caller must NOT
// run the common push_back tail (it returns this HRESULT directly). E_OUTOFMEMORY refuses the command
// with no result, the existing OOM pattern. Only called for sane packet sizes (<= 64 KiB — a real
// Opus packet is ~1 KiB and the per-stream input slot is 0x280 bytes); larger inputs take the
// synchronous path, which handles them as today.
HRESULT enqueue_process_async(Connection& c, Stream& stream, const ProcessCommand& p,
                              const CommandId& id, uint32_t* accepted_so_far) {
    // Called with c->mutex held. Never queue a job after Disconnect set stopping: the worker
    // has exited (or is exiting) and would never deliver it, so its inflight count would never
    // be decremented and a later drain_stream would wait forever (review F5). The sync path
    // needs no such check — it decodes inline and delivers before returning.
    if (c.stopping) return kInvalidStream;
    Job job;
    job.cmd = p;
    job.sequence = c.accepted + 1;
    try {
        job.packet.assign(p.input, p.input + p.input_bytes);
    } catch (...) {
        return E_OUTOFMEMORY;
    }
    c.jobs.push_back(std::move(job));
    ++stream.pending;
    ++stream.inflight;
    ++c.inflight_total;
    ++c.accepted;
    if (accepted_so_far) *accepted_so_far = c.accepted;
    c.jobs_cv.notify_one();
    return S_OK;
}

HRESULT __stdcall XApuConnect(const ConnectInput* input, ConnectOutput* output, Connection** out) {
    note("XApuConnect", input ? input->processing : ~0ull, _ReturnAddress());
    if (!input || !output || !out) return E_INVALIDARG;
    *out = nullptr;
    ConnectInput in;
    std::memcpy(&in, input, sizeof(in));
    if (in.streams == 0 || in.streams > kMaxStreams || in.commands_per_stream == 0 ||
        in.commands_per_stream > kMaxCommandsPerStream || in.memory_bytes == 0)
        return E_INVALIDARG;
    if (in.processing != kDecodeOpus) {
        std::fprintf(stderr, "[rt] xapu: XApuConnect for processing kind %u: only Opus decoding (1); E_NOTIMPL\n",
                     in.processing);
        return kNotImpl;
    }
    if (in.frames_per_output != 0) return E_INVALIDARG;

    auto* c = new (std::nothrow) Connection;  // a throwing new would unwind into the title
    if (!c) return E_OUTOFMEMORY;
    try {
        c->streams.resize(in.streams);
    } catch (...) {
        delete c;
        return E_OUTOFMEMORY;
    }
    c->memory = VirtualAlloc(nullptr, in.memory_bytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);  // zeroed
    if (!c->memory) {
        delete c;
        return E_OUTOFMEMORY;
    }
    if (in.options & kResultEvent) {
        c->event = CreateEventW(nullptr, FALSE, FALSE, nullptr);  // auto-reset
        if (!c->event) {
            const HRESULT hr = HRESULT_FROM_WIN32(GetLastError());
            VirtualFree(c->memory, 0, MEM_RELEASE);
            delete c;
            return hr;
        }
    }
    c->commands_per_stream = in.commands_per_stream;
    c->deinterleaved = (in.options & kDeinterleavedOutput) != 0;
    const ConnectOutput o{c->memory, c->event};
    std::memcpy(output, &o, sizeof(o));
    *out = c;
#if defined(LEONIDA_HAVE_OPUS_DECODER)
    // (6) Start the async worker with the connection (not lazily on first kProcess): no lazy-start
    // race in the enqueue path, and the thread idles on jobs_cv when the title never sends kProcess.
    // If thread creation fails, decoding stays synchronous — the enqueue path checks worker_started.
    if (xapu_async_enabled()) {
        try {
            c->worker = std::jthread([c](std::stop_token stop) { xapu_worker_loop(c, stop); });
            c->worker_started = true;
        } catch (...) {
            std::fprintf(stderr, "[rt] xapu: async worker failed to start; decoding stays synchronous\n");
        }
    }
    std::fprintf(stderr, "[rt] xapu: connected for Opus decoding, %u streams; packets decoded%s\n", in.streams,
                 c->worker_started ? " (async worker)" : "");
#else
    std::fprintf(stderr, "[rt] xapu: connected for Opus decoding, %u streams; packets counted, not decoded\n",
                 in.streams);
#endif
    return S_OK;
}

HRESULT __stdcall XApuDisconnect(Connection* c, uint32_t /*0x20 at the measured site*/) {
    note("XApuDisconnect", 0, _ReturnAddress());
    if (!c) return E_INVALIDARG;
    // (6) Stop and join the worker BEFORE destroying any decoder: the worker may be inside
    // leonida_opus_decode_packet on one. request_stop wakes its jobs_cv wait; setting stopping first
    // (under the mutex) makes it drop queued jobs on the way out.
    if (c->worker.joinable()) {
        {
            const std::lock_guard lock(c->mutex);
            c->stopping = true;
        }
        c->worker.request_stop();
        c->jobs_cv.notify_all();
        c->worker.join();
    }
    // (6) Decode timing, once per connection: the evidence for whether one worker is enough.
    const uint64_t n = c->decode_count.load(std::memory_order_relaxed);
    if (n != 0) {
        const uint64_t total = c->decode_us_total.load(std::memory_order_relaxed);
        const uint64_t max = c->decode_us_max.load(std::memory_order_relaxed);
        std::fprintf(stderr, "[rt] xapu: decoded %llu packets, mean %.1f us, max %llu us\n",
                     static_cast<unsigned long long>(n),
                     static_cast<double>(total) / static_cast<double>(n),
                     static_cast<unsigned long long>(max));
    }
#if defined(LEONIDA_HAVE_OPUS_DECODER)
    for (Stream& s : c->streams)
        if (s.decoder) leonida_opus_decoder_destroy(s.decoder);
#endif
    if (c->event) CloseHandle(c->event);
    VirtualFree(c->memory, 0, MEM_RELEASE);
    delete c;
    return S_OK;
}

HRESULT __stdcall XApuEnqueueCommand(Connection* c, const void* command, uint32_t* accepted_so_far) {
    if (!c || !command) return E_INVALIDARG;
    CommandId id;
    std::memcpy(&id, command, sizeof(id));
    note("XApuEnqueueCommand", id.kind, _ReturnAddress());
    if (id.kind < kActivate || id.kind > kReset) return kInvalidCommand;

    std::unique_lock lock(c->mutex);  // unique_lock, not lock_guard: drain_stream waits on it
    if (id.stream >= c->streams.size()) return kInvalidStream;
    Stream& stream = c->streams[id.stream];
    if (stream.pending >= c->commands_per_stream) return kQueueFull;
    // (6) Global in-flight cap (LEONIDA_XAPU_PENDING_MAX, default 512): the per-stream cap above
    // bounds each stream, this bounds the total. Refusal gives no result, as today.
    const uint32_t pending_max = xapu_pending_max();
    if (pending_max != 0 && c->inflight_total >= pending_max) return kQueueFull;

    Result r{};
    r.id = id;
    r.pitch = 1.0f;
    if (id.kind == kActivate) {
        ActivateCommand a;
        std::memcpy(&a, command, sizeof(a));
        if (stream.active) {
            r.error = kAlreadyActive;
        } else if (a.channels < 1 || a.channels > 2) {
            r.error = E_INVALIDARG;
        } else {
            stream.active = true;
            stream.channels = a.channels;
#if defined(LEONIDA_HAVE_OPUS_DECODER)
            if (leonida_opus_decoder_create(kOpusSampleRate, a.channels, &stream.decoder) != LEONIDA_OPUS_OK) {
                stream.active = false;
                stream.channels = 0;
                r.error = E_INVALIDARG;
            }
#endif
        }
    } else if (id.kind == kDeactivate) {
        // (6) Deactivate first (new kProcess enqueues now see an inactive stream), then drain the
        // in-flight decodes, then destroy the decoder — never while the worker may be inside it.
        stream.active = false;
        drain_stream(*c, stream, lock);
#if defined(LEONIDA_HAVE_OPUS_DECODER)
        if (stream.decoder) {
            leonida_opus_decoder_destroy(stream.decoder);
            stream.decoder = nullptr;
        }
#endif
    } else if (id.kind == kReset) {
        // (6) Drain before resetting: the reset must not run while the worker decodes on this decoder.
        // `draining` refuses racing kProcess enqueues (kInvalidStream, as if inactive) until it lands.
        drain_stream(*c, stream, lock);
#if defined(LEONIDA_HAVE_OPUS_DECODER)
        if (stream.decoder) leonida_opus_decoder_reset(stream.decoder);
#endif
    } else if (id.kind == kProcess) {
        ProcessCommand p;
        std::memcpy(&p, command, sizeof(p));
        if (!stream.active || stream.draining) {
            r.error = kInvalidStream;
        } else if (xapu_async_enabled() && c->worker_started && p.input && p.output && p.input_bytes != 0 &&
                   p.input_bytes <= 64 * 1024) {
            // (6) Async path: the worker delivers the result, so return here — the common push_back
            // tail below must NOT run (it would deliver an empty result now and double-count pending).
            return enqueue_process_async(*c, stream, p, id, accepted_so_far);
        } else {
            fill(*c, stream, p, r, stream.pcm);
        }
    }
    try {
        c->results.push_back(r);
    } catch (...) {  // out of memory: refuse the command, nothing may unwind into the title
        return E_OUTOFMEMORY;
    }
    ++stream.pending;
    ++c->accepted;
    if (accepted_so_far) *accepted_so_far = c->accepted;
    if ((id.options & kSignalWhenDone) && c->event) SetEvent(c->event);
    return S_OK;
}

HRESULT __stdcall XApuDequeueResult(Connection* c, Result* out) {
    note("XApuDequeueResult", 0, _ReturnAddress());
    if (!c || !out) return E_INVALIDARG;
    const std::lock_guard lock(c->mutex);
    if (c->results.empty()) return kNoResult;
    const Result r = c->results.front();
    c->results.pop_front();
    --c->streams[r.id.stream].pending;
    ++c->dequeued;
    std::memcpy(out, &r, sizeof(r));
    return S_OK;
}

uint32_t __stdcall XApuGetResultCount(Connection* c, uint32_t* dequeued_so_far) {
    note("XApuGetResultCount", 0, _ReturnAddress());
    if (!c) return 0;
    const std::lock_guard lock(c->mutex);
    if (dequeued_so_far) *dequeued_so_far = c->dequeued;
    return static_cast<uint32_t>(c->results.size());
}

}  // namespace

SHIM_TABLE(xapu,
    {"xapu.dll", "XApuConnect", reinterpret_cast<void*>(&XApuConnect)},
    {"xapu.dll", "XApuDequeueResult", reinterpret_cast<void*>(&XApuDequeueResult)},
    {"xapu.dll", "XApuDisconnect", reinterpret_cast<void*>(&XApuDisconnect)},
    {"xapu.dll", "XApuEnqueueCommand", reinterpret_cast<void*>(&XApuEnqueueCommand)},
    {"xapu.dll", "XApuGetResultCount", reinterpret_cast<void*>(&XApuGetResultCount)},
);
