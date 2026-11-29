#pragma once
// Live counters in the title bar of the window the title presents in, on by default (LEONIDA_TITLE_HUD=0 hides them).
// The title bar keeps whatever the title itself wrote there -- the counters are appended to that text, not put in its
// place -- so a caption the game sets is still readable. Shown:
//   frame rate and frame time from PresentX (average and worst frame of the last half second), or how long
//   since the last frame when there was none;
//   the process's private memory (its commit charge) and working set;
//   its GPU memory: in use and the budget over the device-local heaps, and in use in the other heaps, from the
//   device's VK_EXT_memory_budget; without it, DXGI's QueryVideoMemoryInfo (local and non-local segments), which
//   Wine leaves at 0; "n/a" when neither has a figure. Both memory figures and their text come from
//   src/memory_figures.h, which the dev overlay (src/dev_overlay.h) shows as well;
//   graphics and compute pipelines created, and the seconds spent in vkCreate*Pipelines in the last interval,
//   which is where an inline compile shows up as a hitch (needs LEONIDA_MEM_PROBE, src/mem_probe.h; else "-");
//   frame generation (Phase 5): generated frames / skipped frames / upscale dispatches captured by the
//   ffxDispatch hook (src/ffx_frame_capture.h), shown only once any of the three is non-zero —
//   "FG 0/0/0" would be noise on a machine where frame generation never ran;
//   time since the first present.
// The text is set from a thread of its own with SendMessageTimeout, so a busy or hung window thread never holds
// the present path.

#include <windows.h>
#include <dxgi1_4.h>
#include <psapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cwchar>
#include <functional>
#include <string>
#include <thread>
#include <utility>

#include "../src/ffx_frame_capture.h"
#include "../src/mem_probe.h"
#include "../src/memory_figures.h"

namespace rt::d3d12_xs {

class TitleHud {
public:
    // On by default; LEONIDA_TITLE_HUD=0 turns it off.
    static bool enabled() {
        static const bool on = [] {
            char v[2] = {};
            const DWORD length = GetEnvironmentVariableA("LEONIDA_TITLE_HUD", v, sizeof v);
            return !(length == 1 && v[0] == '0');
        }();
        return on;
    }

    // The VRAM figure's source, called once per refresh on the HUD's thread. Empty: the figure the device publishes
    // (memory_figures::latest_vram). A budget that is not available: DXGI's figures, else "n/a". Tests pass their own.
    using VramSource = std::function<leonida::VramBudget()>;

    explicit TitleHud(HWND window, VramSource vram = {}) : window_(window), vram_(std::move(vram)) {
        QueryPerformanceFrequency(&frequency_);
        // The title's caption is read once, here: the counters are appended to it, so it stays in front of them. Read
        // once rather than every refresh, because a cross-thread send to a busy window must not pace the counters.
        caption_ = caption_of(window_);
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (stop_) thread_ = std::thread([this] { run(); });
    }
    TitleHud(const TitleHud&) = delete;
    TitleHud& operator=(const TitleHud&) = delete;
    ~TitleHud() {
        if (stop_) SetEvent(stop_);
        if (thread_.joinable()) thread_.join();
        if (stop_) CloseHandle(stop_);
    }

    // On every successful PresentX.
    void note_present() {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const std::int64_t previous = last_present_.exchange(now.QuadPart, std::memory_order_relaxed);
        if (previous) {
            const std::int64_t gap = now.QuadPart - previous;
            std::int64_t worst = worst_gap_.load(std::memory_order_relaxed);
            while (gap > worst && !worst_gap_.compare_exchange_weak(worst, gap, std::memory_order_relaxed)) {}
            const std::uint32_t idx = gap_head_.fetch_add(1, std::memory_order_relaxed) & 255;
            gaps_[idx].store(gap, std::memory_order_relaxed);
        } else {
            first_present_.store(now.QuadPart, std::memory_order_relaxed);
        }
        presents_.fetch_add(1, std::memory_order_relaxed);
    }

    // Frame generation (Phase 5): one call per generated frame (true) or per skipped one (false),
    // from the present path. The upscale-dispatch count comes from the capture directly (the
    // hook's liveness signal: dispatches > 0 with generated == skipped == 0 means the hook is
    // installed and capturing but the stage never generated — the shaders are not ready yet).
    void note_framegen(bool generated) {
        (generated ? fg_generated_ : fg_skipped_).fetch_add(1, std::memory_order_relaxed);
    }

    // DXGI's figures as a budget. A local segment with no usage or no budget is how Wine's stub answers (a process
    // that presents through a GPU always has some memory there), so that is not available rather than a 0.
    static leonida::VramBudget dxgi_budget(const DXGI_QUERY_VIDEO_MEMORY_INFO& local,
                                           const DXGI_QUERY_VIDEO_MEMORY_INFO& non_local) {
        leonida::VramBudget out;
        out.local_usage = local.CurrentUsage;
        out.local_budget = local.Budget;
        out.shared_usage = non_local.CurrentUsage;
        out.available = local.CurrentUsage != 0 && local.Budget != 0;
        return out;
    }

private:
    static constexpr DWORD interval_ms = 500;

    void run() {
        Microsoft::WRL::ComPtr<IDXGIAdapter3> adapter = gpu_adapter();
        std::uint64_t last_presents = 0, last_compile_ns = 0;
        LARGE_INTEGER last;
        QueryPerformanceCounter(&last);
        while (WaitForSingleObject(stop_, interval_ms) == WAIT_TIMEOUT) {
            if (!IsWindow(window_)) return;
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            const double seconds = double(now.QuadPart - last.QuadPart) / double(frequency_.QuadPart);
            last = now;
            const std::uint64_t presents = presents_.load(std::memory_order_relaxed);
            const std::uint64_t frames = presents - last_presents;
            last_presents = presents;
            const double worst_ms =
                double(worst_gap_.exchange(0, std::memory_order_relaxed)) * 1000.0 / double(frequency_.QuadPart);
            const double fps = seconds > 0 ? double(frames) / seconds : 0.0;
            const double frame_ms = frames ? seconds * 1000.0 / double(frames) : 0.0;

            std::int64_t local_gaps[256];
            std::size_t num_gaps = 0;
            const std::uint32_t current_head = gap_head_.load(std::memory_order_relaxed);
            const std::uint32_t count = (std::min)(current_head, 256u);
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::int64_t val = gaps_[i].load(std::memory_order_relaxed);
                if (val > 0) local_gaps[num_gaps++] = val;
            }
            double p50_ms = frame_ms, p95_ms = worst_ms, p99_ms = worst_ms;
            if (num_gaps > 0) {
                std::sort(local_gaps, local_gaps + num_gaps);
                auto get_p = [&](double pct) -> double {
                    std::size_t idx = static_cast<std::size_t>((pct * num_gaps + 99.0) / 100.0);
                    if (idx == 0) idx = 1;
                    if (idx > num_gaps) idx = num_gaps;
                    return double(local_gaps[idx - 1]) * 1000.0 / double(frequency_.QuadPart);
                };
                p50_ms = get_p(50.0);
                p95_ms = get_p(95.0);
                p99_ms = get_p(99.0);
            }

            namespace mf = leonida::memory_figures;
            const std::wstring memory = widen(mf::ram_text(mf::process_memory()));
            leonida::VramBudget vram = vram_ ? vram_() : mf::latest_vram();
            DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
            if (!vram.available && adapter &&
                SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
                SUCCEEDED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared)))
                vram = dxgi_budget(local, shared);
            const std::wstring video = widen(mf::vram_text(vram));

            wchar_t pipelines[128] = L"PSO -";
            auto& probe = leonida::mem_probe::state();
            if (probe.installed) {
                std::uint64_t graphics, compute, ns;
                {
                    std::lock_guard lock(probe.mutex);
                    graphics = probe.graphics_made;
                    compute = probe.compute_made;
                    ns = probe.graphics_ns + probe.compute_ns;
                }
                const double compiling = double(ns - last_compile_ns) / 1e9;
                last_compile_ns = ns;
                std::swprintf(pipelines, 128, L"PSO %llug %lluc, compiling %.1f s", (unsigned long long)graphics,
                              (unsigned long long)compute, compiling);
            }

            const std::int64_t first = first_present_.load(std::memory_order_relaxed);
            const unsigned up = first ? unsigned((now.QuadPart - first) / frequency_.QuadPart) : 0;

            // Frame generation: generated / skipped / upscale dispatches captured. Shown only once
            // any of the three is non-zero, so the title bar is unchanged on a machine where frame
            // generation never ran.
            wchar_t fg[64] = L"";
            const std::uint64_t fg_gen = fg_generated_.load(std::memory_order_relaxed);
            const std::uint64_t fg_skip = fg_skipped_.load(std::memory_order_relaxed);
            const std::uint64_t fg_up = leonida::ffx_frame_capture().upscale_dispatches();
            const bool show_fg = fg_gen || fg_skip || fg_up;
            if (show_fg)
                std::swprintf(fg, 64, L"FG %llu gen, %llu skip, %llu up", (unsigned long long)fg_gen,
                              (unsigned long long)fg_skip, (unsigned long long)fg_up);

            // No present in this interval: how long since the last one, which tells a hang from a slow frame.
            wchar_t frame[128];
            const std::int64_t last_present = last_present_.load(std::memory_order_relaxed);
            if (frames || !last_present)
                std::swprintf(frame, 128, L"%.0f fps %.1f ms (p50 %.0f, p95 %.0f, w %.0f)", fps, frame_ms, p50_ms,
                              p95_ms, worst_ms);
            else
                std::swprintf(frame, 128, L"0 fps, no frame for %.1f s",
                              double(now.QuadPart - last_present) / double(frequency_.QuadPart));
            // The title's own caption stays in front: whatever it wrote there is still readable, with the counters
            // after it, as it read when this HUD was created.
            // This HUD's own text always carries " | PSO "; a caption that does is one of ours, not the title's,
            // so the counters never compound into the caption they are appended to.
            const std::wstring prefix = caption_.empty() ? std::wstring(L"Leonida") : caption_;

            wchar_t text[768];
            if (show_fg)
                std::swprintf(text, 768, L"%ls | %ls | %ls | %ls | %ls | %ls | %u:%02u", prefix.c_str(), frame,
                              memory.c_str(), video.c_str(), pipelines, fg, up / 60, up % 60);
            else
                std::swprintf(text, 768, L"%ls | %ls | %ls | %ls | %ls | %u:%02u", prefix.c_str(), frame,
                              memory.c_str(), video.c_str(), pipelines, up / 60, up % 60);
            static bool shown = false;
            if (!shown) {  // one line, so a log shows what the title bar carries
                shown = true;
                std::fprintf(stderr, "[rt] title hud: %ls\n", text);
            }
            DWORD_PTR ignored = 0;
            SendMessageTimeoutW(window_, WM_SETTEXT, 0, reinterpret_cast<LPARAM>(text), SMTO_ABORTIFHUNG,
                                interval_ms, &ignored);
        }
    }

    // memory_figures' text is ASCII.
    static std::wstring widen(const std::string& text) { return std::wstring(text.begin(), text.end()); }

    // The window's own text (the title's caption), read with the same SendMessageTimeout rule the set below
    // follows, so a busy window thread never holds the caller. A caption that carries " | PSO " is this HUD's own
    // text from an earlier one on the same window, not the title's, and is not adopted.
    static std::wstring caption_of(HWND window) {
        wchar_t buffer[256] = {};
        DWORD_PTR got = 0;
        if (!SendMessageTimeoutW(window, WM_GETTEXT, 256, reinterpret_cast<LPARAM>(buffer), SMTO_ABORTIFHUNG, 100, &got))
            return {};
        std::wstring text(buffer, (std::min)(static_cast<std::size_t>(got), sizeof buffer / sizeof buffer[0] - 1));
        return text.find(L" | PSO ") == std::wstring::npos ? text : std::wstring();
    }

    // The hardware adapter with the most dedicated memory: the one LEONIDA_VK_DEVICE picks on a machine with a
    // discrete GPU. The host's own dxgi.dll, not the title's shim.
    static Microsoft::WRL::ComPtr<IDXGIAdapter3> gpu_adapter() {
        using Create = HRESULT(WINAPI*)(REFIID, void**);
        HMODULE dxgi = LoadLibraryW(L"dxgi.dll");
        auto create = dxgi ? reinterpret_cast<Create>(GetProcAddress(dxgi, "CreateDXGIFactory1")) : nullptr;
        Microsoft::WRL::ComPtr<IDXGIFactory1> factory;
        Microsoft::WRL::ComPtr<IDXGIAdapter3> best;
        if (!create || FAILED(create(IID_PPV_ARGS(&factory)))) return best;
        SIZE_T most = 0;
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; ++i) {
            DXGI_ADAPTER_DESC1 desc{};
            if (FAILED(adapter->GetDesc1(&desc)) || (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) continue;
            Microsoft::WRL::ComPtr<IDXGIAdapter3> three;
            if (desc.DedicatedVideoMemory > most && SUCCEEDED(adapter.As(&three))) {
                most = desc.DedicatedVideoMemory;
                best = three;
            }
        }
        return best;
    }

    HWND window_;
    VramSource vram_;
    std::wstring caption_;  // the window's own text, adopted when the title sets or changes it
    HANDLE stop_ = nullptr;
    std::thread thread_;
    LARGE_INTEGER frequency_{};
    std::atomic<std::int64_t> last_present_{0}, first_present_{0}, worst_gap_{0};
    std::atomic<std::uint64_t> presents_{0};
    std::atomic<std::uint64_t> fg_generated_{0}, fg_skipped_{0};
    std::atomic<std::int64_t> gaps_[256]{};
    std::atomic<std::uint32_t> gap_head_{0};
};

}  // namespace rt::d3d12_xs
