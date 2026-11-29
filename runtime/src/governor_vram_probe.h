#pragma once
// SOTM Component C11: Governor hardware VRAM probe (item 4).
//
// The Governor runs before any device exists, so it cannot query the driver heap; it used to clamp on the
// configured LEONIDA_MAX_VRAM_MB only, and with the variable unset a 32 GB RAM / 6 GB VRAM machine got
// preset C (Series X profile). This probe asks host DXGI for the real hardware adapter before the preset
// clamp, and publishes the probed size as LEONIDA_MAX_VRAM_MB when the variable is unset, so the existing
// clamp block, load_budget_config(), and every consumer see one value with zero other code changes.
//
// Windows-only; a no-op elsewhere. No new link line: dxgi.dll and ole32.dll are both loaded dynamically
// (the host_adapter() pattern in runtime/shims/d3d12_xs_device.cpp:795-805). COM is initialised on the
// probing thread (the Governor runs on the main thread at startup, before the title's threads exist) and
// uninitialised in the same scope; this must NOT go through com_shim -- that shim is for the title's
// imports. All DXGI interfaces are released before CoUninitialize.
//
// Publishing uses BOTH SetEnvironmentVariableA and _putenv_s: the Win32 call updates the process block
// (what env_u64() reads via GetEnvironmentVariableA), _putenv_s updates the CRT copy (what the clamp
// block's std::getenv reads). One without the other leaves a reader blind.

#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dxgi.h>
#endif

namespace leonida::sotm {

struct HostVramProbe {
    bool found = false;              // a non-software adapter with sane DedicatedVideoMemory
    uint32_t vendor_id = 0;          // PCI vendor (0x10DE NVIDIA, 0x8086 Intel, 0x1002 AMD)
    uint64_t dedicated_bytes = 0;    // DXGI_ADAPTER_DESC1.DedicatedVideoMemory
    std::string description;         // adapter Description, ASCII-folded
};

inline HostVramProbe probe_host_vram() {
    HostVramProbe result{};
#ifdef _WIN32
    using CreateFactory1Fn = HRESULT(WINAPI*)(REFIID, void**);
    using CoInitFn = HRESULT(WINAPI*)(LPVOID, DWORD);
    using CoUninitFn = void(WINAPI*)();

    const HMODULE dxgi = LoadLibraryExA("dxgi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dxgi) {
        std::fprintf(stderr, "[sotm] Memory Governor: host VRAM probe: dxgi.dll not loadable, probe skipped\n");
        return result;
    }
    const auto create_factory = reinterpret_cast<CreateFactory1Fn>(
        reinterpret_cast<void*>(GetProcAddress(dxgi, "CreateDXGIFactory1")));
    if (!create_factory) {
        std::fprintf(stderr, "[sotm] Memory Governor: host VRAM probe: CreateDXGIFactory1 not found, probe skipped\n");
        FreeLibrary(dxgi);
        return result;
    }

    // COM lifetime: initialise on this thread, uninitialise in the same scope after every DXGI
    // interface is released. ole32 is loaded dynamically so no link line is needed.
    const HMODULE ole32 = LoadLibraryExA("ole32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    CoInitFn co_init = nullptr;
    CoUninitFn co_uninit = nullptr;
    bool com_initialised = false;
    if (ole32) {
        co_init = reinterpret_cast<CoInitFn>(reinterpret_cast<void*>(GetProcAddress(ole32, "CoInitializeEx")));
        co_uninit = reinterpret_cast<CoUninitFn>(reinterpret_cast<void*>(GetProcAddress(ole32, "CoUninitialize")));
        if (co_init && co_uninit) {
            const HRESULT hr = co_init(nullptr, COINIT_MULTITHREADED);
            com_initialised = SUCCEEDED(hr);
        }
    }

    IDXGIFactory1* factory = nullptr;
    HRESULT hr = create_factory(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory));
    if (FAILED(hr) || !factory) {
        std::fprintf(stderr, "[sotm] Memory Governor: host VRAM probe: CreateDXGIFactory1 failed (hr=0x%08lx), probe skipped\n",
                     static_cast<unsigned long>(hr));
        if (com_initialised) co_uninit();
        if (ole32) FreeLibrary(ole32);
        FreeLibrary(dxgi);
        return result;
    }

    // Optional escape hatch, same name and needle semantics as the host_adapter tests
    // (runtime/test/host_adapter.h): LEONIDA_HOST_ADAPTER names the hardware side by part of an
    // adapter's name, without case. A name match wins over the vendor/size heuristic.
    char needle_buf[128]{};
    std::string needle;
    if (GetEnvironmentVariableA("LEONIDA_HOST_ADAPTER", needle_buf, sizeof(needle_buf)) > 0) {
        needle = needle_buf;
        for (char& c : needle) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }

    // Heuristic, in order: skip software adapters; prefer VendorId 0x10DE (the tree's existing NVIDIA
    // marker); among same-vendor candidates take the largest DedicatedVideoMemory. Host DXGI order is
    // driver-dependent and the Intel iGPU can be index 0, so adapter 0 is never taken blindly.
    uint32_t best_vendor_pref = 0;
    uint64_t best_dedicated = 0;
    for (UINT i = 0;; ++i) {
        IDXGIAdapter1* adapter = nullptr;
        hr = factory->EnumAdapters1(i, &adapter);
        if (hr == DXGI_ERROR_NOT_FOUND) break;
        if (FAILED(hr) || !adapter) continue;
        DXGI_ADAPTER_DESC1 desc{};
        hr = adapter->GetDesc1(&desc);
        if (SUCCEEDED(hr)) {
            std::string description;
            for (const wchar_t* c = desc.Description; *c; ++c)
                description += static_cast<char>(*c < 128 ? *c : '?');
            if (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) {
                std::fprintf(stderr, "[sotm] Memory Governor: host VRAM probe: skipping software adapter %u (%s)\n",
                             i, description.c_str());
            } else if (!needle.empty()) {
                std::string lowered = description;
                for (char& c : lowered) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                if (lowered.find(needle) != std::string::npos) {
                    result.found = true;
                    result.vendor_id = desc.VendorId;
                    result.dedicated_bytes = desc.DedicatedVideoMemory;
                    result.description = description;
                    adapter->Release();
                    break;
                }
            } else {
                const uint32_t vendor_pref = (desc.VendorId == 0x10DE) ? 1u : 0u;
                if (vendor_pref > best_vendor_pref ||
                    (vendor_pref == best_vendor_pref && desc.DedicatedVideoMemory > best_dedicated)) {
                    best_vendor_pref = vendor_pref;
                    best_dedicated = desc.DedicatedVideoMemory;
                    result.found = true;
                    result.vendor_id = desc.VendorId;
                    result.dedicated_bytes = desc.DedicatedVideoMemory;
                    result.description = description;
                }
            }
        }
        adapter->Release();
    }
    factory->Release();
    if (com_initialised) co_uninit();
    if (ole32) FreeLibrary(ole32);
    FreeLibrary(dxgi);

    // Sanity: a non-software adapter with a plausible dedicated size. 512 MiB is the floor (below that
    // the card cannot hold the title at all); 128 GiB is the ceiling (above that the number is not a
    // real dedicated size). VendorId 0 means the description was garbage.
    if (result.found) {
        const uint64_t mib = result.dedicated_bytes >> 20;
        if (result.vendor_id == 0 || mib < 512 || mib > 131072) {
            std::fprintf(stderr,
                         "[sotm] Memory Governor: host VRAM probe: insane result (vendor=0x%04x, dedicated=%llu MiB, %s), ignored\n",
                         result.vendor_id, static_cast<unsigned long long>(mib), result.description.c_str());
            result = HostVramProbe{};
        }
    }
    if (!result.found) {
        std::fprintf(stderr, "[sotm] Memory Governor: host VRAM probe: no usable hardware adapter found, probe skipped\n");
    }
#else
    (void)result;
#endif
    return result;
}

// Probe once and, when LEONIDA_MAX_VRAM_MB is unset and the probe is sane, publish the probed size so
// the preset clamp below and load_budget_config() see it. When the variable is already set, the
// configured value still wins (effective_vram_budget()'s min() already enforces that) and the probe is
// log-only. A failed or insane probe falls through to today's behaviour and never fails startup.
inline void publish_probed_vram_mb() {
#ifdef _WIN32
    const HostVramProbe probe = probe_host_vram();
    if (!probe.found) return;
    const uint64_t probed_mb = probe.dedicated_bytes >> 20;
    char existing[32]{};
    if (GetEnvironmentVariableA("LEONIDA_MAX_VRAM_MB", existing, sizeof(existing)) > 0) {
        std::fprintf(stderr,
                     "[sotm] Memory Governor: host VRAM probe: %s (vendor 0x%04x, %llu MiB); "
                     "LEONIDA_MAX_VRAM_MB=%s already set, configured value wins\n",
                     probe.description.c_str(), probe.vendor_id,
                     static_cast<unsigned long long>(probed_mb), existing);
        return;
    }
    char value[32]{};
    std::snprintf(value, sizeof(value), "%llu", static_cast<unsigned long long>(probed_mb));
    SetEnvironmentVariableA("LEONIDA_MAX_VRAM_MB", value);
    _putenv_s("LEONIDA_MAX_VRAM_MB", value);
    std::fprintf(stderr,
                 "[sotm] Memory Governor: host VRAM probe: %s (vendor 0x%04x, %llu MiB); "
                 "LEONIDA_MAX_VRAM_MB published as %s\n",
                 probe.description.c_str(), probe.vendor_id,
                 static_cast<unsigned long long>(probed_mb), value);
#else
    return;
#endif
}

}  // namespace leonida::sotm
