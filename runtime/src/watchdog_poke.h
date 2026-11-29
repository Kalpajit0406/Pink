// Watchdog poke, diagnostics-only (cluster E, round 3).
//
// Fork evidence: apps/victory/src/run.rs:990-1018.
//   VICTORY_POKE=<rva>:<byte>,... (hex, diagnostics feature only): a thread
//   writes the byte at each title+rva twice a second. Purpose: the title
//   ends itself when its main loop hasn't ticked for 30 s; poking its tick
//   flag lets it run on through slow frames (shader builds). Address must be
//   writable title data; RVAs are range-checked against the image size.
//
// Pink equivalent: LEONIDA_POKE=<rva>:<byte>,... with the same rules.
//
// This is a debugging aid writing to title data, not a protection
// workaround: it writes a byte the title itself writes (its tick flag) at
// an address the run operator names, to keep a slow diagnostics run alive
// through shader builds. It touches no protection, signing, or integrity
// check, and it is off unless LEONIDA_POKE names an RVA.
//
// Wiring: call leonida::watchdog_poke::install(title_base, title_size) once
// after the title image is mapped. The thread is a plain std::thread; stop
// it with stop() before the image is unmapped. RVAs are range-checked
// against the image size at install time; out-of-range entries are dropped
// with a log line, never written.
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#include <atomic>
#include <chrono>
#endif

namespace leonida::watchdog_poke {

struct Poke {
    std::uint64_t rva;
    std::uint8_t byte;
};

inline bool parse_hex(const std::string& text, std::uint64_t& out) {
    if (text.empty()) return false;
    const char* p = text.c_str();
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    if (*p == '\0') return false;
    char* end = nullptr;
    const unsigned long long value = std::strtoull(p, &end, 16);
    if (end == p || *end != '\0') return false;
    out = static_cast<std::uint64_t>(value);
    return true;
}

// Parses LEONIDA_POKE's list, keeping only RVAs inside the image
// (rva < image_size) and bytes that fit in one byte.
inline std::vector<Poke> parse_pokes(const char* text, std::uint64_t image_size) {
    std::vector<Poke> pokes;
    if (text == nullptr || *text == '\0') return pokes;
    std::string rest(text);
    std::size_t pos = 0;
    while (pos <= rest.size()) {
        const std::size_t comma = rest.find(',', pos);
        const std::string entry =
            rest.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        const std::size_t colon = entry.find(':');
        if (colon != std::string::npos) {
            std::uint64_t rva = 0, byte = 0;
            if (parse_hex(entry.substr(0, colon), rva) &&
                parse_hex(entry.substr(colon + 1), byte) && byte <= 0xFF) {
                if (rva < image_size) {
                    pokes.push_back(Poke{rva, static_cast<std::uint8_t>(byte)});
                } else {
                    std::fprintf(stderr,
                                 "[rt] poke: dropping RVA 0x%llx: outside the title image "
                                 "(size 0x%llx)\n",
                                 static_cast<unsigned long long>(rva),
                                 static_cast<unsigned long long>(image_size));
                }
            }
        }
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return pokes;
}

#ifdef _WIN32
inline std::thread& poke_thread_slot() {
    static std::thread thread;
    return thread;
}

inline std::atomic<bool>& poke_stop_slot() {
    static std::atomic<bool> stop{false};
    return stop;
}

// Starts the poke thread (twice a second). No-op when LEONIDA_POKE is
// unset or names no in-range RVA.
inline void install(std::uintptr_t title_base, std::uint64_t title_size) {
    const std::vector<Poke> pokes = parse_pokes(std::getenv("LEONIDA_POKE"), title_size);
    if (pokes.empty() || title_base == 0) return;
    std::fprintf(stderr, "[rt] poke: diagnostics-only watchdog poke, %zu address(es), 2/s\n",
                 pokes.size());
    poke_stop_slot().store(false);
    poke_thread_slot() = std::thread([title_base, pokes] {
        while (!poke_stop_slot().load(std::memory_order_relaxed)) {
            for (const Poke& poke : pokes) {
                // A byte inside the mapped image, range-checked at install.
                // Volatile so the write is never optimised away.
                *reinterpret_cast<volatile std::uint8_t*>(title_base + poke.rva) = poke.byte;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
    });
}

inline void stop() {
    poke_stop_slot().store(true);
    if (poke_thread_slot().joinable()) poke_thread_slot().join();
}
#else
inline void install(std::uintptr_t, std::uint64_t) {}
inline void stop() {}
#endif

}  // namespace leonida::watchdog_poke
