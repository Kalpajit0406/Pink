// Crash reporter + stacks-at-kill (cluster E, round 3).
//
// Fork evidence: crates/victory-loader/src/crash.rs (1,706 lines),
// crates/victory-loader/src/stacks.rs.
//   A vectored handler + unhandled-exception filter printing: exception code
//   + module+rva (GetModuleHandleExW + GetModuleFileNameW), all registers, up
//   to 40 unwound frames via RtlVirtualUnwind, and memory_at(): a VirtualQuery
//   classification of the fault address ("nothing mapped there" / "reserved,
//   never committed" / "a guard page" / protection + module). Also decodes
//   MSVC C++ throws (decorated type name + HRESULT), keeps the title's last 8
//   debug-output lines and attaches them, installs a panic hook, appends
//   records with a single write() so concurrent crash records stay together.
//   Diagnostics builds can dump named memory ranges on crash.
//   Stacks-at-kill: the title's GPU watchdog writes to address 0 thirty
//   seconds after the frame loop stops (+0x2215c35); on that first write, dump
//   every other thread's stack once — unwound via unwind-over-a-copied-stack
//   (so sampling a live thread can't fault on reserved stack pages).
//
// Pink has a vectored handler already (for instruction emulation,
// cpu_emulation.h) but no reporting layer on top of it. This file IS the
// reporting layer, built ON TOP of that handler: it installs its own
// unhandled-exception filter and a SECOND vectored handler (added last, so
// the emulation handler still gets first crack at #UD), and never replaces
// or unregisters the emulation handler.
//
// Stacks-at-kill reuses Pink's own thread_stacks.h (LEONIDA_STACKS):
// print_thread_stacks_now(0, ...) unwinds every other thread over a copied
// stack, which is the same unwind_copy shape the fork uses.
//
// Windows-only. On other platforms every function is a no-op.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <mutex>
#include <vector>

#include "env_switch.h"
#include "thread_stacks.h"

namespace leonida::crash_report {

inline constexpr int kMaxFrames = 40;
inline constexpr int kLastDebugLines = 8;

// The title's last debug-output lines. The loader's debug-output path calls
// note_debug_output(); the crash record attaches the last 8. (Fork: crash.rs
// keeps the title's last 8 debug-output lines.)
inline std::mutex& debug_lines_mutex() {
    static std::mutex mutex;
    return mutex;
}

inline std::vector<std::string>& debug_lines() {
    static std::vector<std::string> lines;
    return lines;
}

inline void note_debug_output(const char* line) {
    if (line == nullptr) return;
    std::lock_guard<std::mutex> guard(debug_lines_mutex());
    debug_lines().push_back(line);
    while (debug_lines().size() > static_cast<std::size_t>(kLastDebugLines))
        debug_lines().erase(debug_lines().begin());
}

// "module.dll+0xRVA" for an address inside a loaded module, else the raw
// address. (Fork: GetModuleHandleExW + GetModuleFileNameW.)
inline std::string locate(void* address) {
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCWSTR>(address), &module) == 0 ||
        module == nullptr) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "0x%p", address);
        return buf;
    }
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(module, path, MAX_PATH);
    const wchar_t* base = path;
    for (const wchar_t* p = path; *p != L'\0'; ++p) {
        if (*p == L'\\' || *p == L'/') base = p + 1;
    }
    char name[MAX_PATH] = {};
    WideCharToMultiByte(CP_UTF8, 0, base, -1, name, MAX_PATH, nullptr, nullptr);
    char buf[MAX_PATH + 32];
    std::snprintf(buf, sizeof(buf), "%s+0x%llx", name,
                  static_cast<unsigned long long>(
                      reinterpret_cast<std::uintptr_t>(address) -
                      reinterpret_cast<std::uintptr_t>(module)));
    return buf;
}

// VirtualQuery classification of a fault address (fork: memory_at()).
inline std::string memory_at(void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(address, &info, sizeof(info)) == 0) return "nothing mapped there";
    if (info.State == MEM_RESERVE) return "reserved, never committed";
    if (info.Protect & PAGE_GUARD) return "a guard page";
    if (info.Protect == PAGE_NOACCESS) return "no access";
    const char* prot = "unknown protection";
    switch (info.Protect & 0xFF) {
        case PAGE_READONLY: prot = "read-only"; break;
        case PAGE_READWRITE: prot = "read-write"; break;
        case PAGE_WRITECOPY: prot = "write-copy"; break;
        case PAGE_EXECUTE: prot = "execute"; break;
        case PAGE_EXECUTE_READ: prot = "execute-read"; break;
        case PAGE_EXECUTE_READWRITE: prot = "execute-read-write"; break;
        case PAGE_EXECUTE_WRITECOPY: prot = "execute-write-copy"; break;
        default: break;
    }
    std::string out = prot;
    if (info.Type == MEM_IMAGE || info.Type == MEM_MAPPED) {
        out += " in ";
        out += locate(info.AllocationBase);
    }
    return out;
}

// RtlVirtualUnwind under SEH: the call can fault on a corrupt unwind entry.
// A separate helper because __try is illegal in a function with C++ objects
// (C2712) — unwind_frames holds a std::string temporary from locate(), so the
// guarded call lives here, where every local is a scalar or a pointer.
inline bool virtual_unwind_guarded(DWORD64 image_base, DWORD64 rip, RUNTIME_FUNCTION* fn,
                                   CONTEXT* ctx, void** handler_data, DWORD64* establisher_frame) {
    __try {
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, rip, fn, ctx, handler_data,
                         establisher_frame, nullptr);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// One unwound frame: module+rva of the function start when unwind data
// exists, else the raw return address.
inline void unwind_frames(CONTEXT* context, std::string& out) {
    DWORD64 image_base = 0;
    void* handler_data = nullptr;
    DWORD64 establisher_frame = 0;
    CONTEXT ctx = *context;
    for (int i = 0; i < kMaxFrames; ++i) {
        const DWORD64 rip = ctx.Rip;
        if (rip == 0) break;
        char line[256];
        std::snprintf(line, sizeof(line), "  #%d %s\n", i, locate(reinterpret_cast<void*>(rip)).c_str());
        out += line;
        RUNTIME_FUNCTION* fn = RtlLookupFunctionEntry(rip, &image_base, nullptr);
        if (fn == nullptr) break;
        DWORD64 next_rip = 0;
        if (!virtual_unwind_guarded(image_base, rip, fn, &ctx, &handler_data, &establisher_frame)) {
            out += "  (unwind faulted)\n";
            break;
        }
        next_rip = ctx.Rip;
        if (next_rip == 0 || next_rip == rip) break;
    }
}

// SEH-guarded hex copy of a memory range. This function has NO C++ local
// objects (only scalars and a char array), so __try is legal here — MSVC
// rejects __try in a function whose locals need unwinding (C2712), which is
// why this is a separate helper and not inline in dump_ranges().
inline bool copy_bytes_hex_guarded(const std::uint8_t* src, std::uint64_t count,
                                   std::string& out) {
    __try {
        for (std::uint64_t i = 0; i < count; ++i) {
            char byte[4];
            std::snprintf(byte, sizeof(byte), "%02x", src[i]);
            out += byte;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// Best-effort MSVC C++ throw decode (exception 0xE06D7363): the decorated
// type name from the throw info's first catchable type, and the HRESULT when
// the thrown type is a _com_error (its first data member, after the vtable
// pointer, is the HRESULT). Everything is guarded; a bad read yields no
// type line, never a second crash.
inline void decode_msvc_throw(const EXCEPTION_RECORD* record, std::string& out) {
    if (record == nullptr || record->ExceptionCode != 0xE06D7363 ||
        record->NumberParameters < 3)
        return;
    const std::uintptr_t throw_info = static_cast<std::uintptr_t>(record->ExceptionInformation[2]);
    __try {
        // _ThrowInfo on x64: attributes(0), pmfnUnwind(8), pForwardCompat(16),
        // pCatchableTypeArray(24).
        const std::uintptr_t catchable_array =
            *reinterpret_cast<const std::uintptr_t*>(throw_info + 24);
        if (catchable_array == 0) return;
        const std::int32_t count = *reinterpret_cast<const std::int32_t*>(catchable_array);
        if (count <= 0 || count > 1024) return;
        // _CatchableTypeArray: nCatchableTypes(0), then the pointer array —
        // pointers are 8-byte aligned, so the first entry is at offset 8.
        const std::uintptr_t first =
            *reinterpret_cast<const std::uintptr_t*>(catchable_array + 8);
        if (first == 0) return;
        // _CatchableType: properties(0), pType(8), thisDisplacement(16),
        // sizeOrOffset(28), copyFunction(32). pType -> _TypeDescriptor, whose
        // layout is pVFTable(0), spare(8), name[](16) — the name is at +16,
        // not +8 (spare is a second pointer).
        const std::uintptr_t type_desc = *reinterpret_cast<const std::uintptr_t*>(first + 8);
        if (type_desc == 0) return;
        const char* name = reinterpret_cast<const char*>(type_desc + 16);
        if (name != nullptr && name[0] != '\0') {
            out += "  C++ throw type: ";
            out += name;
            out += "\n";
        }
        // _com_error: vtable(0), m_hresult(8). The thrown object is
        // ExceptionInformation[1].
        if (name != nullptr && std::strstr(name, "com_error") != nullptr &&
            record->NumberParameters >= 2) {
            const std::uintptr_t object =
                static_cast<std::uintptr_t>(record->ExceptionInformation[1]);
            if (object != 0) {
                const std::uint32_t hr =
                    *reinterpret_cast<const std::uint32_t*>(object + 8);
                char line[64];
                std::snprintf(line, sizeof(line), "  C++ throw HRESULT: 0x%08x\n",
                              static_cast<unsigned>(hr));
                out += line;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Unreadable throw info: report nothing rather than crash the reporter.
    }
}

// Diagnostics-only named range dump: LEONIDA_CRASH_DUMP_RANGES is a list of
// <rva>:<bytes> pairs (hex), resolved against the title image base. Ranges
// are appended to the crash record as hex; unreadable bytes are skipped.
inline void dump_ranges(std::uintptr_t title_base, std::uint64_t title_size, std::string& out) {
    const char* spec = std::getenv("LEONIDA_CRASH_DUMP_RANGES");
    if (spec == nullptr || *spec == '\0' || title_base == 0) return;
    out += "  dumped ranges:\n";
    std::string rest(spec);
    std::size_t pos = 0;
    while (pos <= rest.size()) {
        const std::size_t comma = rest.find(',', pos);
        const std::string entry =
            rest.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const std::size_t colon = entry.find(':');
        if (colon != std::string::npos) {
            char* end = nullptr;
            const std::uint64_t rva = std::strtoull(entry.substr(0, colon).c_str(), &end, 16);
            const std::uint64_t bytes = std::strtoull(entry.substr(colon + 1).c_str(), &end, 16);
            if (rva < title_size && bytes > 0 && bytes <= (64u << 20)) {
                char head[128];
                std::snprintf(head, sizeof(head), "    +0x%llx (%llu bytes): ",
                              static_cast<unsigned long long>(rva),
                              static_cast<unsigned long long>(bytes));
                out += head;
                // Guarded copy lives in its own function (C2712): dump_ranges
                // has std::string locals, so it cannot __try here.
                const bool copied = copy_bytes_hex_guarded(
                    reinterpret_cast<const std::uint8_t*>(title_base + rva), bytes, out);
                if (!copied) out += "(unreadable)";
                out += "\n";
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
}

// The full record for one unhandled exception. Built into one string, then
// appended with a single WriteFile so concurrent crash records stay
// together (fork: crash.rs appends with a single write()).
inline std::string format_report(EXCEPTION_POINTERS* info, std::uintptr_t title_base,
                                 std::uint64_t title_size) {
    std::string out;
    const EXCEPTION_RECORD* record = info != nullptr ? info->ExceptionRecord : nullptr;
    const CONTEXT* context = info != nullptr ? info->ContextRecord : nullptr;
    char head[512];
    if (record != nullptr) {
        std::snprintf(head, sizeof(head), "leonida: unhandled exception 0x%08x at %s\n",
                      static_cast<unsigned>(record->ExceptionCode),
                      locate(record->ExceptionAddress).c_str());
        out += head;
        if (record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
            record->NumberParameters >= 2) {
            std::snprintf(head, sizeof(head), "  access violation: %s address %p (%s)\n",
                          record->ExceptionInformation[0] == 1 ? "writing" : "reading",
                          reinterpret_cast<void*>(record->ExceptionInformation[1]),
                          memory_at(reinterpret_cast<void*>(record->ExceptionInformation[1]))
                              .c_str());
            out += head;
        }
        decode_msvc_throw(record, out);
    } else {
        out += "leonida: unhandled exception (no record)\n";
    }
    if (context != nullptr) {
        std::snprintf(head, sizeof(head),
                      "  registers: rip=%p rsp=%p rbp=%p rax=%p rbx=%p rcx=%p rdx=%p "
                      "rsi=%p rdi=%p r8=%p r9=%p r10=%p r11=%p r12=%p r13=%p r14=%p r15=%p\n",
                      reinterpret_cast<void*>(context->Rip), reinterpret_cast<void*>(context->Rsp),
                      reinterpret_cast<void*>(context->Rbp), reinterpret_cast<void*>(context->Rax),
                      reinterpret_cast<void*>(context->Rbx), reinterpret_cast<void*>(context->Rcx),
                      reinterpret_cast<void*>(context->Rdx), reinterpret_cast<void*>(context->Rsi),
                      reinterpret_cast<void*>(context->Rdi), reinterpret_cast<void*>(context->R8),
                      reinterpret_cast<void*>(context->R9), reinterpret_cast<void*>(context->R10),
                      reinterpret_cast<void*>(context->R11), reinterpret_cast<void*>(context->R12),
                      reinterpret_cast<void*>(context->R13), reinterpret_cast<void*>(context->R14),
                      reinterpret_cast<void*>(context->R15));
        out += head;
        out += "  stack:\n";
        CONTEXT ctx = *context;
        unwind_frames(&ctx, out);
    }
    {
        std::lock_guard<std::mutex> guard(debug_lines_mutex());
        if (!debug_lines().empty()) {
            out += "  title's last debug-output lines:\n";
            for (const auto& line : debug_lines()) {
                out += "    ";
                out += line;
                out += "\n";
            }
        }
    }
    dump_ranges(title_base, title_size, out);
    return out;
}

inline std::uintptr_t& title_base_slot() {
    static std::uintptr_t base = 0;
    return base;
}

inline std::uint64_t& title_size_slot() {
    static std::uint64_t size = 0;
    return size;
}

inline std::string& crash_log_path_slot() {
    static std::string path;
    return path;
}

inline void append_record(const std::string& record) {
    const std::string& path = crash_log_path_slot();
    if (path.empty()) {
        std::fwrite(record.data(), 1, record.size(), stderr);
        std::fflush(stderr);
        return;
    }
    HANDLE file = CreateFileA(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                              OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        std::fwrite(record.data(), 1, record.size(), stderr);
        std::fflush(stderr);
        return;
    }
    DWORD written = 0;
    // One write: concurrent crash records stay together.
    WriteFile(file, record.data(), static_cast<DWORD>(record.size()), &written, nullptr);
    CloseHandle(file);
}

inline LONG WINAPI unhandled_filter(EXCEPTION_POINTERS* info) {
    const std::string record = format_report(info, title_base_slot(), title_size_slot());
    append_record(record);
    return EXCEPTION_CONTINUE_SEARCH;
}

// Panic hook equivalent: an unhandled C++ exception / terminate() gets a
// record too (no registers — there is no exception context — but the
// debug-output tail and a marker, so the log shows it happened).
inline void install_terminate_hook() {
    std::set_terminate([] {
        append_record("leonida: terminate called (unhandled C++ exception)\n");
        std::abort();
    });
}

// Installs the reporting layer. `title_base`/`title_size` are the mapped
// title image (for module+rva and the diagnostics range dump); `log_path`
// empty means stderr. Call once, after the emulation handler is installed.
inline void install_crash_reporter(std::uintptr_t title_base, std::uint64_t title_size,
                                   const char* log_path) {
    title_base_slot() = title_base;
    title_size_slot() = title_size;
    if (log_path != nullptr) crash_log_path_slot() = log_path;
    SetUnhandledExceptionFilter(&unhandled_filter);
    install_terminate_hook();
}

// --- Stacks-at-kill -------------------------------------------------------
// The title's GPU watchdog writes to address 0 thirty seconds after the
// frame loop stops (fork docs/crash-addresses.md +0x2215c35; Pink's round-2
// watchdog exits 0x47 but nothing names the stuck thread). On the FIRST such
// write, dump every other thread's stack once, then let the fault continue
// to whatever the title/watchdog does with it. Gated on
// LEONIDA_STACKS_AT_KILL=1 (asked_for: off unless exactly "1").
//
// This is a second vectored handler, added LAST (flag 0), so the emulation
// handler (installed first in the chain) still sees the exception first.
// It never replaces the emulation handler.
inline bool& stacks_at_kill_done() {
    static bool done = false;
    return done;
}

inline LONG CALLBACK stacks_at_kill_handler(EXCEPTION_POINTERS* info) {
    if (info == nullptr || info->ExceptionRecord == nullptr) return EXCEPTION_CONTINUE_SEARCH;
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (stacks_at_kill_done()) return EXCEPTION_CONTINUE_SEARCH;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || record->NumberParameters < 2)
        return EXCEPTION_CONTINUE_SEARCH;
    if (record->ExceptionInformation[0] != 1 || record->ExceptionInformation[1] != 0)
        return EXCEPTION_CONTINUE_SEARCH;  // only a WRITE to address 0
    // Read through the shared env_switch API (review fix F9): on only when
    // exactly "1" (asked_for). The first read caches; the handler runs on the
    // faulting thread, but the cache mutex is only ever held across a map
    // lookup/insert, so this cannot deadlock on the fault path.
    if (!leonida_env_asked_for("LEONIDA_STACKS_AT_KILL")) return EXCEPTION_CONTINUE_SEARCH;
    stacks_at_kill_done() = true;
    std::fprintf(stderr,
                 "[rt] crash: stacks-at-kill: first write to address 0 (title watchdog); "
                 "dumping every other thread's stack once\n");
    // tid 0 = every other thread; unwound over a copied stack (rt::StackSampler).
    rt::print_thread_stacks_now(0, "stacks-at-kill");
    std::fflush(stderr);
    return EXCEPTION_CONTINUE_SEARCH;
}

inline void install_stacks_at_kill() {
    AddVectoredExceptionHandler(0, &stacks_at_kill_handler);
}

}  // namespace leonida::crash_report

#else  // not _WIN32

namespace leonida::crash_report {
inline void note_debug_output(const char*) {}
inline void install_crash_reporter(std::uintptr_t, std::uint64_t, const char*) {}
inline void install_stacks_at_kill() {}
}  // namespace leonida::crash_report

#endif
