#pragma once

// MMCSS (Multimedia Class Scheduler Service) registration for the audio pump threads (4.1).
// An audio thread that only sets THREAD_PRIORITY_HIGHEST still competes with every other high-priority thread;
// MMCSS ("Pro Audio", falling back to "Audio") gives it the scheduler's audio priority boost and a guaranteed
// quantum, so a render stall cannot starve the XMA pump and couple audio gaps to frame stalls. EcoQoS opt-out is
// process-wide (main.cpp); this is the per-thread half. Avrt.lib (avrt.h); Windows-only, a no-op elsewhere.

#ifdef _WIN32
#include <windows.h>
#include <avrt.h>
#pragma comment(lib, "avrt.lib")
#endif

namespace leonida {

// RAII MMCSS registration for the current thread. "Pro Audio" first (the task WASAPI and Chromium use for
// low-latency audio), "Audio" as the fallback; if both fail the thread simply runs unregistered (no error: the
// pump still works, just without the scheduler boost). Reverting on destruction covers every exit path of the
// pump loops, including their early returns.
class MmcssAudioThread {
public:
    MmcssAudioThread() {
#ifdef _WIN32
        DWORD task_index = 0;
        handle_ = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task_index);
        if (!handle_) {
            // AvSetMmThreadCharacteristics takes task_index as in/out and may have written it on failure;
            // the contract requires 0 on entry, so re-zero before the fallback call.
            task_index = 0;
            handle_ = AvSetMmThreadCharacteristicsW(L"Audio", &task_index);
        }
#endif
    }
    ~MmcssAudioThread() {
#ifdef _WIN32
        if (handle_) AvRevertMmThreadCharacteristics(handle_);
#endif
    }
    MmcssAudioThread(const MmcssAudioThread&) = delete;
    MmcssAudioThread& operator=(const MmcssAudioThread&) = delete;
    bool registered() const {
#ifdef _WIN32
        return handle_ != nullptr;
#else
        return false;
#endif
    }

private:
#ifdef _WIN32
    HANDLE handle_ = nullptr;
#endif
};

}  // namespace leonida
