// One Vulkan pipeline cache file per compiled compute pipeline: the "pipeline journal".
//
// The session cache (pipeline_cache_store.h) is one blob written at device teardown or at an idle checkpoint. A boot
// that ends by a crash, a device loss or `timeout` never tears the device down, and while the compute warm-up thread
// has builds queued the idle checkpoint never runs, so the hundreds of large compute pipelines a boot compiles were
// compiled again on every boot. The journal keeps each one in its own small cache file the moment it is built:
//
//   <cache dir>/pipeline_cache.d/cs-<16 hex digits>.bin
//
// The name is a hash of what the pipeline is made of (the SPIR-V words, the stage's subgroup request and the layout).
// Each file is a complete VkPipelineCache blob holding one pipeline. A build reads the file, if any, into a
// VkPipelineCache of its own and creates the pipeline against it: the driver finds the pipeline there (a hit, a few
// milliseconds where the compile took seconds) or compiles it and the file is written again. Files are published
// whole (write_pipeline_cache_file: a closed staging file renamed over the target), so a process killed mid-write
// leaves the previous file or none, and a boot that dies keeps everything it built before.
//
// The hash only picks the file. Whether the pipeline in it may be used is the driver's decision: it checks the blob
// header (vendor, device, pipeline-cache UUID; checked here first too, so a driver update starts over) and its own key.
//
// Upkeep (tidy, at the first pipeline of a device): staging files a killed writer left behind are removed once they are
// ten minutes old, and past LEONIDA_PIPELINE_JOURNAL_BYTES the least recently used files go until three quarters of
// it is left. A file's modification time is its last use: written, or touched when a build found its pipeline there.
//
// Pure stdlib apart from pipeline_cache_file.h's Windows rename retry; tested by pipeline_cache_journal_test.
#pragma once

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <vector>

#include "cached_pso.h"
#include "pipeline_cache_store.h"  // before pipeline_cache_file.h, whose <windows.h> may define max
#include "pipeline_cache_file.h"

namespace leonida::pipeline_journal {

// Bumped when what goes into a key changes, so files named under the old scheme are no longer looked up.
// Round 3 (cluster D, #18/#20): 1 -> 2. The key now also takes the translator
// fingerprint (translator version + the offline flags that change the SPIR-V),
// the executable path and the GPU name (the fork's fingerprint gotcha — a
// pipeline made by another copy of the program or on the other card of a
// two-GPU PC is NOT made for this one). Old journal files are NOT reused:
// the Hasher seeds with this version, so a v1 file name never matches a v2
// lookup. The files stay on disk until the next tidy; a v2 run simply
// rebuilds what it cannot find.
inline constexpr std::uint32_t key_version = 2;

// A file larger than this is not read (a corrupt or foreign file; one pipeline's cache is a few MiB at most).
inline constexpr std::size_t entry_read_limit = std::size_t{256} << 20;

// 64-bit FNV-1a. Not cryptographic: it names a file, and a collision costs one compile, not a wrong pipeline.
class Hasher {
public:
    Hasher() { value(key_version); }

    void bytes(const void* data, std::size_t size) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        std::uint64_t h = hash_;
        for (std::size_t i = 0; i < size; ++i) {
            h ^= p[i];
            h *= 0x100000001b3ull;
        }
        hash_ = h;
    }

    template<class T> void value(const T& v) {
        static_assert(std::is_trivially_copyable_v<T>);
        bytes(&v, sizeof(v));
    }

    void text(const char* s) {
        const std::string_view view(s ? s : "");
        value(std::uint64_t(view.size()));
        bytes(view.data(), view.size());
    }

    std::uint64_t digest() const { return hash_; }

private:
    std::uint64_t hash_ = 0xcbf29ce484222325ull;
};

// ---- Round 3 key audit (#18) and fingerprint / bad-list (#20) -------------
//
// The bug class (fork shader_cache.rs, KEYED, 45 switches): a run with
// VICTORY_WAVE_WIDE=0 was served translations cached by an earlier run with
// the switch unset — the switch was not in the cache key. Pink's equivalent
// is audited here. What the gr- / cs- keys ALREADY take (verified in
// d3d12_vulkan_device.cpp, not re-listed from memory):
//   - the SPIR-V words themselves (cs-key :11328, gr-key :13177) — so every
//     offline translator switch is captured INDIRECTLY, through the words it
//     produced. A translator change that produces identical SPIR-V needs no
//     new key; one that changes the words gets one for free.
//   - subgroup size, bindless layout, device diagnostics, pipeline flags,
//     the ShaderUserData size, and the full gr- render state.
// What the keys did NOT take, and now do (via hash_translation_inputs(),
// called by the two build sites before the existing key hash):
//   - the translator fingerprint: the `translation_sources.sha256` digest
//     (translator version + source hashes, written by make_game.py beside
//     the spirv) and the make_game.py flags that change translation
//     (--wave64-emulate, --descriptor-hash, --descriptor-table,
//     --loop-limit, --compact-spirv, --no-float-controls,
//     --bary-fallback, --texel-offset-fallback, --f16-interp-fallback,
//     --wave64-graphics). They are recorded by NAME in the key even though
//     the words already capture them, so a run with a different flag set
//     never reads a file written under another flag set even when the words
//     happen to coincide.
//   - the program path and the GPU (the fingerprint, below): the fork's
//     measured gotcha (a build made pipelines on an RTX 5060 Ti while runs
//     played on the 5070 beside it — black parts where the 5070 had not made
//     one yet). Pink's cached_pso::Identity already carries vendor/device/
//     driver/pipelineCacheUUID; the exe path was the missing half.
// Deliberately NOT keyed:
//   - LEONIDA_* RUNTIME switches that do not change translation (thread
//     counts, budgets, log levels, the skip-list flag): they change what the
//     runtime does with a pipeline, not the pipeline itself. Keying them
//     would split the cache for no correctness gain.
//   - the driver version beyond what cached_pso::Identity already carries:
//     it is in the identity, and the journal is per-driver by construction.
//
// The translator fingerprint string is the raw text of
// translation_sources.sha256 (or "" when the file is absent — an offline
// build without it is still keyed by the SPIR-V words alone).
struct TranslationInputs {
    const char* translator_fingerprint = "";  // translation_sources.sha256 text
    const char* translator_flags = "";        // the make_game.py flags, joined
    const char* exe_path = "";                // GetModuleFileNameA, lowercase
    const char* gpu_name = "";                // VkPhysicalDeviceProperties.deviceName
};

inline void hash_translation_inputs(Hasher& h, const TranslationInputs& in) {
    h.text(in.translator_fingerprint);
    h.text(in.translator_flags);
    h.text(in.exe_path);
    h.text(in.gpu_name);
}

// The fingerprint a pipeline is made for (fork warm.rs, fingerprint()):
// translator + driver + PROGRAM PATH + CARD. FNV-1a over the four strings
// (Pink has no blake3; the fingerprint names a journal entry, it does not
// authenticate one — a collision costs one compile, not a wrong pipeline).
// The driver string is the cached_pso::Identity driver field as text
// (vendor/device/driver, as the call site formats it).
inline std::uint64_t journal_fingerprint(const char* translator_fingerprint, const char* driver,
                                         const char* exe_path, const char* gpu_name) {
    Hasher h;
    h.text(translator_fingerprint);
    h.text(driver);
    h.text(exe_path);
    h.text(gpu_name);
    return h.digest();
}

// ---- Bad-list (fork warm.rs, warm-bad.txt) ---------------------------------
// A pipeline that ended a process (a compiler crash or hang — the warm
// process costs one pipeline, not the run) stays out until the translator,
// driver, program path or card changes, then is tried again. The list lives
// in the journal directory as `warm-bad.txt`, one line per entry:
//   <key as 16 lowercase hex> fp=<fingerprint as 16 hex> <why>
// A line whose fingerprint differs from the current one is stale and is
// ignored (the pipeline is tried again); a line with the current fingerprint
// keeps the pipeline out.
inline std::filesystem::path bad_list_path(const std::filesystem::path& journal_dir) {
    return journal_dir / "warm-bad.txt";
}

inline bool bad_list_contains(const std::filesystem::path& journal_dir, std::uint64_t key,
                              std::uint64_t fingerprint) {
    std::ifstream in(bad_list_path(journal_dir));
    if (!in) return false;
    char expected_key[17];
    std::snprintf(expected_key, sizeof(expected_key), "%016llx", static_cast<unsigned long long>(key));
    char expected_fp[17];
    std::snprintf(expected_fp, sizeof(expected_fp), "%016llx", static_cast<unsigned long long>(fingerprint));
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() < 36 || line.compare(0, 16, expected_key) != 0) continue;
        if (line.compare(17, 3, "fp=") != 0) continue;
        if (line.compare(20, 16, expected_fp) == 0) return true;
    }
    return false;
}

inline void append_bad_list(const std::filesystem::path& journal_dir, std::uint64_t key,
                            std::uint64_t fingerprint, const char* why) {
    std::error_code ec;
    std::filesystem::create_directories(journal_dir, ec);
    if (ec) return;
    std::ofstream out(bad_list_path(journal_dir), std::ios::app);
    if (!out) return;
    // Fixed-width 16-hex fields, matching bad_list_contains() (std::hex
    // would drop leading zeros and break the reader).
    char key_text[17];
    char fp_text[17];
    std::snprintf(key_text, sizeof(key_text), "%016llx", static_cast<unsigned long long>(key));
    std::snprintf(fp_text, sizeof(fp_text), "%016llx", static_cast<unsigned long long>(fingerprint));
    out << key_text << " fp=" << fp_text << " " << (why ? why : "") << "\n";
}

// ---- Readback verification on journal load (#18) --------------------------
// An entry that does not read back is translated again. The entries are raw
// driver pipeline-cache blobs (vkGetPipelineCacheData): pipeline_cache_file.h
// puts NO Pink header on them, so there is no magic or length to check at
// this layer — the cheap structural gate is non-empty and within the read
// limit (a truncated or empty file is a miss before it reaches the driver).
// The real readback is the driver's: a blob vkCreatePipelineCache rejects
// is a miss, and the existing should_write() path rewrites a seeded entry
// the driver would not take. That is the readback verification; this helper
// is only the pre-check, and says so.
inline bool entry_reads_back(const void* data, std::size_t size) {
    return data && size > 0 && size <= entry_read_limit;
}

// <dir>/<kind>-<key as 16 lowercase hex digits>.bin
inline std::filesystem::path entry_path(const std::filesystem::path& dir, const char* kind, std::uint64_t key) {
    char name[64];
    std::snprintf(name, sizeof(name), "%s-%016llx.bin", kind, static_cast<unsigned long long>(key));
    return dir / name;
}

// Resolve the two roots once, not on the compile path. With no seed keep the original single-root behavior.
// An explicit bad/overlapping pair disables the journal rather than accidentally publishing into the seed.
// This is a configuration check, not a substitute for a read-only mount/ACL and stable parent directories.
struct Roots {
    std::filesystem::path writable;
    std::filesystem::path seed;
};

inline Roots resolve_roots(const std::filesystem::path& local, const std::filesystem::path& seed) {
    namespace fs = std::filesystem;
    if (seed.empty() || local.empty()) return {local, {}};
    std::error_code ec;
    if (!seed.is_absolute() || !fs::is_directory(seed, ec) || ec) return {};
    const auto source = fs::canonical(seed, ec);
    if (ec) return {};
    const auto abs_local = fs::absolute(local, ec);
    if (ec) return {};
    const auto dest = fs::weakly_canonical(abs_local, ec); // The writable leaf need not exist yet.
    if (ec) return {};
    const bool dest_exists = fs::exists(dest, ec);
    if (ec || (dest_exists && !fs::is_directory(dest, ec))) return {};
    // Use directory identity, not string prefixes: NTFS aliases and case differences still identify one directory.
    auto overlaps = [&](const fs::path& existing, fs::path path) {
        for (;;) {
            if (fs::exists(path, ec) && fs::equivalent(existing, path, ec)) return true;
            if (ec) return true;
            const auto parent = path.parent_path();
            if (parent == path || parent.empty()) return false;
            path = parent;
        }
    };
    if (overlaps(source, dest) || (dest_exists && overlaps(dest, source))) return {};
    return {dest, source};
}

// The selected compatible bytes plus metadata for the *writable* leaf as the build found it.
struct EntryFile {
    std::vector<char> data;   // compatible local bytes, else compatible seed bytes; empty when neither is usable
    bool from_seed = false;   // an external hit must not refresh either the immutable seed or a stale local file
    std::uint64_t bytes = 0;  // its size on disk, whatever its contents (0: none): what a rewrite replaces
    std::filesystem::file_time_type used{};  // its modification time: its last use
};

inline EntryFile read_entry_file(const std::filesystem::path& path, const cached_pso::Identity& identity,
                                 std::size_t limit = entry_read_limit) {
    EntryFile entry;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec) return entry;
    entry.bytes = size;
    entry.used = std::filesystem::last_write_time(path, ec);
    if (ec || size < pipeline_cache_store::header_bytes || size > limit) return entry;
    std::ifstream file(path, std::ios::binary);
    if (!file) return entry;
    entry.data.resize(static_cast<std::size_t>(size));
    if (!file.read(entry.data.data(), static_cast<std::streamsize>(entry.data.size())) ||
        !pipeline_cache_store::header_matches(entry.data.data(), entry.data.size(), identity))
        entry.data.clear();
    return entry;
}

// The file's bytes, or empty when it is missing, unreadable, over `limit`, or its header does not name `identity`.
inline std::vector<char> read_entry(const std::filesystem::path& path, const cached_pso::Identity& identity,
                                    std::size_t limit = entry_read_limit) {
    return read_entry_file(path, identity, limit).data;
}

// Whether the file is there with a header naming this device and driver: only the header is read (gta6rt
// --precompile-pipelines asks this of thousands of files of a few MiB).
inline bool entry_usable(const std::filesystem::path& path, const cached_pso::Identity& identity,
                         std::size_t limit = entry_read_limit) {
    // A helper-ready file must also fit the consumer's bounded read. Check metadata, not the full payload.
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (ec || size < pipeline_cache_store::header_bytes || size > limit) return false;
    std::ifstream file(path, std::ios::binary);
    char header[pipeline_cache_store::header_bytes];
    return file && file.read(header, sizeof(header)) &&
           pipeline_cache_store::header_matches(header, sizeof(header), identity);
}

enum class ReadRole { runtime, materialize_local };

// A write always replaces the local file, not the seed. Keep its size and timestamp even if its
// data is unusable. A seed miss adds no writable bytes; the seed directory is never scanned.
inline EntryFile read_with_seed(const std::filesystem::path& local_entry, const std::filesystem::path& seed,
                                const cached_pso::Identity& identity, ReadRole role, std::size_t limit = entry_read_limit) {
    auto local = read_entry_file(local_entry, identity, limit);
    // Build hosts promise a file in the writable journal. External data must not satisfy such a request.
    if (role == ReadRole::runtime && local.data.empty() && !seed.empty()) {
        local.data = read_entry_file(seed / local_entry.filename(), identity, limit).data;
        local.from_seed = !local.data.empty();
    }
    return local;
}

// A create this long, with no feedback to say, was a compile.
inline constexpr std::uint64_t unreported_compile_ms = 1000;
// NVIDIA 630.20 answers FAIL_ON_PIPELINE_COMPILE_REQUIRED with a compiled pipeline (seconds) instead of
// VK_PIPELINE_COMPILE_REQUIRED. A pipeline from its own disk cache comes back fast and without the application-cache
// hit bit too, and is no sign of that.
inline constexpr std::uint64_t probe_compile_ms = 250;

// Whether a build writes its journal file. `seeded`: its cache was made from the file; `hit`: the creation feedback
// (1 found in that cache, 0 not, -1 not reported); `driver_ms`: the vkCreateComputePipelines call alone.
inline bool should_write(bool seeded, int hit, std::uint64_t driver_ms) {
    if (!seeded) return true;  // the pipeline is in no file yet
    if (hit >= 0) return hit == 0;
    return driver_ms >= unreported_compile_ms;
}

// Whether a pipeline the shared cache gave for FAIL_ON_PIPELINE_COMPILE_REQUIRED was compiled after all.
inline bool probe_compiled(int hit, std::uint64_t driver_ms) { return hit == 0 && driver_ms >= probe_compile_ms; }

// The journal's size after a file of `old_bytes` (0: none) is replaced by one of `new_bytes`.
inline std::uint64_t replace_bytes(std::uint64_t total, std::uint64_t old_bytes, std::uint64_t new_bytes) {
    return total - (std::min)(total, old_bytes) + new_bytes;
}

// A file's last use is refreshed when it is more than this old, not at every hit.
inline constexpr std::chrono::hours touch_after{1};

inline void touch(const std::filesystem::path& path, std::filesystem::file_time_type now) {
    std::error_code ec;
    std::filesystem::last_write_time(path, now, ec);
}

// Called only after a journal cache hit. Only the local entry that supplied the hit is eligible for LRU.
inline void touch_local_hit(const std::filesystem::path& local_entry, const EntryFile& file,
                            std::filesystem::file_time_type now) {
    if (!file.from_seed && file.bytes && now - file.used >= touch_after)
        touch(local_entry, now);
}

namespace detail {
inline bool digits(std::string_view s) {
    return !s.empty() && s.find_first_not_of("0123456789") == std::string_view::npos;
}
inline bool hex(std::string_view s) {
    return !s.empty() && s.find_first_not_of("0123456789abcdef") == std::string_view::npos;
}
}  // namespace detail

// <kind>-<16 hex digits>.bin, as entry_path names them.
inline bool entry_name(std::string_view name) {
    constexpr std::string_view ext = ".bin";
    const auto dash = name.find('-');
    if (dash == std::string_view::npos || dash == 0 || name.size() != dash + 1 + 16 + ext.size() ||
        name.substr(name.size() - ext.size()) != ext)
        return false;
    return detail::hex(name.substr(dash + 1, 16));
}

// What write_pipeline_cache_file stages an entry in: <entry>.tmp.<digits>.<digits>.
inline bool staging_name(std::string_view name) {
    constexpr std::string_view mark = ".tmp.";
    const auto at = name.rfind(mark);
    if (at == std::string_view::npos || !entry_name(name.substr(0, at))) return false;
    const auto suffix = name.substr(at + mark.size());
    const auto dot = suffix.find('.');
    return dot != std::string_view::npos && detail::digits(suffix.substr(0, dot)) &&
           detail::digits(suffix.substr(dot + 1));
}

struct EntryInfo {
    std::filesystem::path path;
    std::uint64_t bytes = 0;
    std::filesystem::file_time_type used{};
};

// Which entries go, least recently used first, when they hold more than `budget`: as many as leave at most `target`.
inline std::vector<std::size_t> plan_eviction(const std::vector<EntryInfo>& entries, std::uint64_t budget,
                                              std::uint64_t target) {
    std::uint64_t total = 0;
    for (const EntryInfo& entry : entries) total += entry.bytes;
    std::vector<std::size_t> out;
    if (total <= budget) return out;
    std::vector<std::size_t> order(entries.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (entries[a].used != entries[b].used) return entries[a].used < entries[b].used;
        return entries[a].path < entries[b].path;
    });
    for (const std::size_t i : order) {
        if (total <= target) break;
        out.push_back(i);
        total -= entries[i].bytes;
    }
    return out;
}

struct TidyResult {
    std::uint64_t bytes = 0;  // what the entries left take
    std::size_t entries = 0;  // how many are left
    std::size_t evicted = 0;  // entries removed for the budget
    std::size_t swept = 0;    // staging files removed
};

// Removes staging files older than `staging_age` (a writer still holding one keeps it: Windows refuses to delete an
// open file not shared for deletion), then, past `budget`, the least recently used entries until three quarters of
// it is left. Other files in `dir` are left alone and not counted.
inline TidyResult tidy(const std::filesystem::path& dir, std::uint64_t budget,
                       std::chrono::seconds staging_age = std::chrono::minutes(10),
                       std::filesystem::file_time_type now = std::filesystem::file_time_type::clock::now()) {
    TidyResult result;
    std::vector<EntryInfo> entries;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code stat;
        if (!it->is_regular_file(stat) || stat) continue;
        const std::string name = it->path().filename().string();
        const auto used = it->last_write_time(stat);
        if (stat) continue;
        if (staging_name(name)) {
            std::error_code removed;
            if (now - used >= staging_age && std::filesystem::remove(it->path(), removed) && !removed) ++result.swept;
            continue;
        }
        if (!entry_name(name)) continue;
        const auto size = it->file_size(stat);
        if (!stat) entries.push_back({it->path(), size, used});
    }
    std::vector<bool> gone(entries.size());
    for (const std::size_t i : plan_eviction(entries, budget, budget / 4 * 3)) {
        std::error_code removed;
        if (std::filesystem::remove(entries[i].path, removed) && !removed) {
            gone[i] = true;
            ++result.evicted;
        }
    }
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (gone[i]) continue;
        result.bytes += entries[i].bytes;
        ++result.entries;
    }
    return result;
}

// What the journal's files take on disk now: the sizes of the regular files in `dir` (0 when it does not exist).
inline std::uint64_t directory_bytes(const std::filesystem::path& dir) {
    std::uint64_t total = 0;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code stat;
        if (it->is_regular_file(stat) && !stat) {
            const auto size = it->file_size(stat);
            if (!stat) total += size;
        }
    }
    return total;
}

// LEONIDA_PIPELINE_JOURNAL_BYTES: how much the journal may hold. A compute pipeline's file is 2-5 MiB on NVIDIA: the
// ~1700 a boot builds take ~4 GiB, the whole library's ~5400 (gta6rt --precompile-pipelines) about 15. A boot writes
// nothing past it; the next one's tidy makes room.
inline constexpr std::uint64_t default_budget = std::uint64_t{32} << 30;

// Publishes `data` as the file at `path`, creating its directory. The previous file stays until the rename.
inline std::error_code write_entry(const std::filesystem::path& path, const void* data, std::size_t size) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return ec;
    return write_pipeline_cache_file(path, static_cast<const char*>(data), size);
}

}  // namespace leonida::pipeline_journal
