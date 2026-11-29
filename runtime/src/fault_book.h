// Fault book (cluster E, round 3): what guarded-view write faults cost.
//
// Fork evidence: crates/victory-gpu/src/faultbook.rs + scripts/faultbook.py.
//   A diagnostics run writes 40-byte records for faults on guarded view
//   memory; the Python analyzer reports per-frame cost and which blocks
//   fault again and again.
//
// Pink equivalent: LEONIDA_FAULT_BOOK=<file> (+ LEONIDA_FAULT_BOOK_AT,
// seconds after start, default "150,210,270" like the fork). While a
// recording window is open, the guarded-copy / write-watch path records one
// 40-byte record per event into <file>.<n>.bin. The analyzer is
// scripts/faultbook.py (same record layout, same report shape).
//
// Record layout (little-endian, 40 bytes, matches the fork exactly):
//   i64 ticks (QueryPerformanceCounter), u64 a, u64 b, u64 c, u32 thread, u32 what
// What codes: 0 frame, 1 fault, 2 taken, 3 known, 4 asked, 5 ours, 6 alias,
// 7 open, 9 site, 10 stored, 11 unlocked (same meanings as the fork).
//
// Portable writer; the Windows-only part is the tick source (QPC) and the
// call sites in the guarded-copy path (not wired here — see the report).
#pragma once

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace leonida::fault_book {

enum class What : std::uint32_t {
    frame = 0,
    fault = 1,
    taken = 2,
    known = 3,
    asked = 4,
    ours = 5,
    alias = 6,
    open = 7,
    site = 9,
    stored = 10,
    unlocked = 11,
};

#pragma pack(push, 1)
struct Record {
    std::int64_t ticks;
    std::uint64_t a;
    std::uint64_t b;
    std::uint64_t c;
    std::uint32_t thread;
    std::uint32_t what;
};
#pragma pack(pop)
static_assert(sizeof(Record) == 40, "fault-book record must be 40 bytes");

inline const char* what_name(What what) {
    switch (what) {
        case What::frame: return "frame";
        case What::fault: return "fault";
        case What::taken: return "taken";
        case What::known: return "known";
        case What::asked: return "asked";
        case What::ours: return "ours";
        case What::alias: return "alias";
        case What::open: return "open";
        case What::site: return "site";
        case What::stored: return "stored";
        case What::unlocked: return "unlocked";
        default: return "unknown";
    }
}

inline std::int64_t ticks_now() {
#ifdef _WIN32
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    return static_cast<std::int64_t>(qpc.QuadPart);
#else
    return 0;  // no QPC off Windows; the analyzer's --freq still applies
#endif
}

inline std::uint32_t thread_id_now() {
#ifdef _WIN32
    return static_cast<std::uint32_t>(GetCurrentThreadId());
#else
    return 0;
#endif
}

// One recording window's worth of records, flushed to <file>.<n>.bin when
// the window ends. The caller (guarded-copy path) decides when a window
// opens: LEONIDA_FAULT_BOOK_AT gives the seconds after start (default
// 150,210,270); each window records 40 frames' worth of events.
class Book {
  public:
    explicit Book(std::string base_path) : base_path_(std::move(base_path)) {}

    bool enabled() const { return !base_path_.empty(); }

    void record(What what, std::uint64_t a, std::uint64_t b, std::uint64_t c) {
        if (base_path_.empty()) return;
        std::lock_guard<std::mutex> guard(mutex_);
        records_.push_back(Record{ticks_now(), a, b, c, thread_id_now(),
                                  static_cast<std::uint32_t>(what)});
    }

    void record_frame(std::uint64_t frame_number) { record(What::frame, frame_number, 0, 0); }

    // Flushes the buffered records to <base>.<n>.bin (n = window index) and
    // clears the buffer. Returns false when nothing was written.
    bool flush_window(unsigned window) {
        std::vector<Record> records;
        {
            std::lock_guard<std::mutex> guard(mutex_);
            records.swap(records_);
        }
        if (records.empty()) return false;
        const std::string path = base_path_ + "." + std::to_string(window) + ".bin";
        FILE* file = nullptr;
#ifdef _WIN32
        fopen_s(&file, path.c_str(), "wb");
#else
        file = std::fopen(path.c_str(), "wb");
#endif
        if (file == nullptr) return false;
        std::fwrite(records.data(), sizeof(Record), records.size(), file);
        std::fclose(file);
        return true;
    }

  private:
    std::string base_path_;
    std::mutex mutex_;
    std::vector<Record> records_;
};

// LEONIDA_FAULT_BOOK=<file>, or empty when unset.
inline std::string book_path_from_env() {
    const char* path = std::getenv("LEONIDA_FAULT_BOOK");
    return path != nullptr ? path : std::string();
}

// LEONIDA_FAULT_BOOK_AT: seconds after start, comma-separated.
inline std::vector<double> book_times_from_env() {
    const char* text = std::getenv("LEONIDA_FAULT_BOOK_AT");
    std::vector<double> times{150.0, 210.0, 270.0};
    if (text == nullptr || *text == '\0') return times;
    std::vector<double> parsed;
    std::string rest(text);
    std::size_t pos = 0;
    while (pos <= rest.size()) {
        const std::size_t comma = rest.find(',', pos);
        const std::string part =
            rest.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
        char* end = nullptr;
        const double value = std::strtod(part.c_str(), &end);
        if (end != part.c_str() && *end == '\0' && value >= 0.0) parsed.push_back(value);
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return parsed.empty() ? times : parsed;
}

}  // namespace leonida::fault_book
