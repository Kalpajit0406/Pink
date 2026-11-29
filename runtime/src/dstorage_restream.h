#pragma once
// SOTM Component C4 / item 5: on-fault restream.
//
// A read fault into a decommitted DeviceOnly page used to recommitted as zeros (EvictedRestreamable,
// "needs a restream"). This replays the request that wrote the page -- re-read the package file at the
// recorded offset, run the recorded decode stages (zlib -> BCPack -> swizzle, the decode_stages() order),
// and copy the faulting page's 64 KiB slice into the recommitted page -- synchronously, in the fault
// handler, before the faulting instruction resumes. Only the synchronous in-VEH restream is fully
// correct for a read fault: an async restream thread would fill the page after the instruction already
// consumed zeros, which only helps if the consumer re-reads (textures re-sampled next frame: usually
// fine; geometry/indices consumed once: still wrong).
//
// VEH constraints (the reason this file is shaped the way it is):
//   - No process-heap allocation in the handler: the faulting thread may hold the heap lock. The decode
//     therefore runs on three process-lifetime vectors reserved once at warm-up (warm_restream_staging(),
//     called from install_physical_page_fault_handler); every resize/push_back inside the handler stays
//     within reserved capacity and allocates nothing. zlib_inflate, bcpack::decode and unshuffle are all
//     allocation-free given pre-reserved output (verified: inflate_codes only push_back/resizes the
//     caller's vector; bcpack.cpp has no vector/new/malloc; unshuffle is pure memcpy).
//   - No blocking on runtime locks: the handler holds g_fault_lock exclusively while this runs. The
//     restream takes no runtime lock (the provenance copy is taken under prov_mutex_ BEFORE the restream
//     starts, by the caller), does no DStorage queue work, and is capped: SourceSize and DestinationSize
//     over 16 MiB each refuse outright and fall back to zeros. The 38k-image storm must not turn one
//     fault into an unbounded read.
//   - No first-use static initialisation in the handler: the BCPack calibration file is loaded at
//     warm-up (a second copy of the dstorage loader -- bcpack_history() lives in dstorage.cpp's anonymous
//     namespace and is not callable from here), and the decode flags are read from the environment once
//     at warm-up. (zlib_inflate's fixed-Huffman tables and bcpack::decode's relax_fitted static are
//     initialised by the first DStorage decode, which always precedes any eviction by construction:
//     a page cannot be evicted before it was streamed.)
//   - The compressed input lives in its own buffer: decode_restream_stages() must never alias its input
//     span with an output vector (zlib_inflate clears then appends to its output while reading the
//     input).
//
// The file is split in two halves: decode_restream_stages() is pure (spans + vectors, no Windows) and
// is host-tested on Linux; restream_page() is Windows-only (CreateFileW/ReadFile into the staging
// vector, then the slice copy). The option-bit constants mirror dsx::options in
// runtime/shims/dstorage_xs_abi.h (the authority); they are spelled out here rather than #included
// because that header pulls in <windows.h>/<unknwn.h> and is not Linux-compilable.

#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

#include "bcpack.h"
#include "dstorage_swizzle.h"
#include "shader_library.h"  // leonida::zlib_inflate

#ifdef _WIN32
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <windows.h>

#include "shader_directory.h"
#include "sotm_page_table.h"
#endif

namespace leonida::dstorage {

// Caps (item 5): a restream replays one whole request. Requests over these sizes keep today's
// behaviour (zeros + loud log). 16 MiB covers a 4K BC7 texture (16 MiB decoded) and matches the
// staging_bytes helper scale (dstorage.cpp:990-997); larger requests are rare and the fallback is safe.
inline constexpr size_t kRestreamMaxSourceBytes = 16u << 20;
inline constexpr size_t kRestreamMaxDestBytes = 16u << 20;

// DSTORAGE_REQUEST option bits (dsx::options, runtime/shims/dstorage_xs_abi.h:148-160).
inline constexpr std::uint64_t kRestreamZlib = 1ull << 0;
inline constexpr unsigned kRestreamBcpackShift = 1;
inline constexpr std::uint64_t kRestreamBcpackMask = 0xFull << kRestreamBcpackShift;
inline constexpr unsigned kRestreamSwizzleShift = 5;
inline constexpr std::uint64_t kRestreamSwizzleMask = 0xFFFFull << kRestreamSwizzleShift;

// The recipe a restream needs, copied out of a Provenance (sotm_page_table.h) before the handler runs.
struct RestreamRecipe {
    std::uint64_t options = 0;          // Full DSTORAGE_REQUEST option bits
    std::uint32_t dest_size = 0;        // DestinationSize (decoded length)
    std::uint32_t intermediate_size = 0; // IntermediateSize (zlib output when BCPack follows)
    std::uint32_t length = 0;           // SourceSize (compressed length)
};

// Pure half: replay the decode stages over `compressed` (the request's SourceSize bytes), ping-ponging
// between scratch_a/scratch_b, and return a span holding exactly dest_size decoded bytes, or an empty
// span on failure (with *failure set to a short static reason). Mirrors decode_stages()
// (dstorage.cpp:1297): zlib -> BCPack -> swizzle. `compressed` must not alias either scratch vector.
// Both scratch vectors must have capacity >= dest_size (reserved at warm-up); every resize/push_back
// below stays within capacity and allocates nothing. `history` is the BCPack calibration for bc >= 6
// (decode fails without it when a back-reference needs it -- bcpack.cpp:284 "missing-profile").
inline std::span<const std::uint8_t> decode_restream_stages(
    const RestreamRecipe& recipe, std::span<const std::uint8_t> compressed,
    std::vector<std::uint8_t>& scratch_a, std::vector<std::uint8_t>& scratch_b,
    const bcpack::Calibration* history, bool allow_fitted, bool fast_entropy, bool bulk_inflate,
    const char** failure) {
    if (failure) *failure = "restream-recipe";
    const std::uint64_t o = recipe.options;
    const bool use_zlib = (o & kRestreamZlib) != 0;
    const unsigned bc = static_cast<unsigned>((o & kRestreamBcpackMask) >> kRestreamBcpackShift);
    const unsigned sw = static_cast<unsigned>((o & kRestreamSwizzleMask) >> kRestreamSwizzleShift);
    if (recipe.dest_size == 0 || recipe.length == 0 || compressed.size() != recipe.length) return {};
    if (recipe.dest_size > kRestreamMaxDestBytes || recipe.length > kRestreamMaxSourceBytes) {
        if (failure) *failure = "restream-too-large";
        return {};
    }
    if (scratch_a.capacity() < recipe.dest_size || scratch_b.capacity() < recipe.dest_size) {
        if (failure) *failure = "restream-no-capacity";
        return {};
    }

    std::span<const std::uint8_t> cur = compressed;
    std::vector<std::uint8_t>* out = &scratch_a;
    std::vector<std::uint8_t>* alt = &scratch_b;
    if (use_zlib) {
        // validate_request() enforces (zlib && bc) == (IntermediateSize != 0): the zlib output size
        // is IntermediateSize when BCPack follows, DestinationSize otherwise.
        const std::size_t want = bc ? recipe.intermediate_size : recipe.dest_size;
        if (want == 0 || want > kRestreamMaxDestBytes) {
            if (failure) *failure = "restream-zlib-size";
            return {};
        }
        ZlibError why{};
        out->clear();
        if (!zlib_inflate(cur, *out, want, &why, bulk_inflate) || out->size() != want) {
            if (failure) *failure = "restream-inflate";
            return {};
        }
        cur = std::span<const std::uint8_t>(out->data(), out->size());
        std::swap(out, alt);
    }
    if (bc) {
        if (bc == 2 || bc > 7) {
            if (failure) *failure = "restream-bcpack-mode";
            return {};
        }
        out->resize(recipe.dest_size);
        const char* bc_failure = nullptr;
        const auto quality = bcpack::decode(bc, cur, std::span<std::uint8_t>(out->data(), out->size()),
                                            allow_fitted, bc >= 6 ? history : nullptr,
                                            &bc_failure, fast_entropy);
        if (quality == bcpack::Quality::failed) {
            if (failure) *failure = bc_failure ? bc_failure : "restream-bcpack";
            return {};
        }
        cur = std::span<const std::uint8_t>(out->data(), out->size());
        std::swap(out, alt);
    }
    if (sw) {
        out->resize(recipe.dest_size);
        if (!unshuffle(sw, cur, std::span<std::uint8_t>(out->data(), out->size()))) {
            if (failure) *failure = "restream-swizzle";
            return {};
        }
        cur = std::span<const std::uint8_t>(out->data(), out->size());
    }
    if (cur.size() != recipe.dest_size) {
        if (failure) *failure = "restream-size";
        return {};
    }
    return cur;
}

#ifdef _WIN32
namespace detail {

// Process-lifetime staging. Function-local statics are constructed on first call -- which would be in
// the VEH -- so these are namespace-scope inline variables: constructed empty at load, reserved at
// warm-up (outside the handler), never reallocated afterwards.
inline std::vector<std::uint8_t> g_restream_input;   // compressed request bytes (never an output)
inline std::vector<std::uint8_t> g_restream_scratch_a;
inline std::vector<std::uint8_t> g_restream_scratch_b;

// Decode flags, read once at warm-up (same defaults as the DStorage statics in dstorage.cpp:1284,
// :1313, :1318). The restream must use the same flags the original decode used, or the bytes can
// differ (fitted vs confirmed predictors).
struct RestreamFlags {
    bool enabled = true;       // LEONIDA_RESTREAM=0 forces zeros (kill-switch)
    bool allow_fitted = true;  // LEONIDA_DSTORAGE_FITTED
    bool fast_entropy = true;  // LEONIDA_DSTORAGE_FAST_BCPACK
    bool bulk_inflate = true;  // LEONIDA_DSTORAGE_FAST_INFLATE
};
inline RestreamFlags& restream_flags() {
    static RestreamFlags flags;
    return flags;
}

inline bool restream_env_flag(const char* name, bool fallback) {
    char value[2]{};
    if (GetEnvironmentVariableA(name, value, sizeof(value)) != 1) return fallback;
    return value[0] != '0';
}

// BCPack calibration, loaded once at warm-up. Mirrors bcpack_history() (dstorage.cpp:471-522): the
// explicit LEONIDA_DSTORAGE_HISTORY path first, else <shaders>/bcpack/history.bcph with the
// <shaders>/../bcpack/history.bcph fallback, "BCPHIST1" magic. Keep the search order in sync.
// A second copy of the ~60 KiB table is acceptable: it is loaded once and read-only afterwards.
inline const bcpack::Calibration* restream_bcpack_history() {
    static const auto table = []() -> std::unique_ptr<bcpack::Calibration> {
        std::wstring explicit_path(32768, L'\0');
        const DWORD n = GetEnvironmentVariableW(L"LEONIDA_DSTORAGE_HISTORY", explicit_path.data(),
                                                static_cast<DWORD>(explicit_path.size()));
        if (n >= explicit_path.size()) return {};
        std::filesystem::path path;
        if (n) {
            explicit_path.resize(n);
            if (explicit_path == L"0") return {};
            path = explicit_path;
        } else {
            auto shaders = shader_paths::configured();
            if (shaders.empty()) return {};
            if (!shaders.has_filename()) shaders = shaders.parent_path();
            path = shaders.parent_path() / "bcpack" / "history.bcph";
            std::error_code ec;
            if (!std::filesystem::exists(path, ec)) {
                auto work_path = shaders.parent_path().parent_path() / "bcpack" / "history.bcph";
                if (std::filesystem::exists(work_path, ec)) path = std::move(work_path);
            }
        }
        FILE* raw = nullptr;
        if (_wfopen_s(&raw, path.c_str(), L"rb") || !raw) return {};
        std::unique_ptr<FILE, decltype(&std::fclose)> file(raw, &std::fclose);
        auto table = std::make_unique<bcpack::Calibration>();
        char magic[8];
        if (std::fread(magic, 1, sizeof magic, raw) != sizeof magic ||
            std::memcmp(magic, "BCPHIST1", 8) ||
            std::fread(table.get(), 1, sizeof *table, raw) != sizeof *table ||
            std::fgetc(raw) != EOF || std::ferror(raw)) {
            return {};
        }
        return table;
    }();
    return table.get();
}

}  // namespace detail

// Warm-up, called once from install_physical_page_fault_handler() (xmem.cpp) before the handler can
// run: reserves the staging vectors (48 MiB commit charge -- 3 x 16 MiB -- demand-zero until touched),
// loads the BCPack calibration, and caches the decode flags. Everything the handler needs is ready
// before the first fault; nothing here runs in the VEH.
inline void warm_restream_staging() {
    auto& flags = detail::restream_flags();
    flags.enabled = detail::restream_env_flag("LEONIDA_RESTREAM", true);
    flags.allow_fitted = detail::restream_env_flag("LEONIDA_DSTORAGE_FITTED", true);
    flags.fast_entropy = detail::restream_env_flag("LEONIDA_DSTORAGE_FAST_BCPACK", true);
    flags.bulk_inflate = detail::restream_env_flag("LEONIDA_DSTORAGE_FAST_INFLATE", true);
    detail::g_restream_input.reserve(kRestreamMaxSourceBytes);
    detail::g_restream_scratch_a.reserve(kRestreamMaxDestBytes);
    detail::g_restream_scratch_b.reserve(kRestreamMaxDestBytes);
    const bool history = detail::restream_bcpack_history() != nullptr;
    std::fprintf(stderr,
                 "[rt] xmem: restream staging warmed (LEONIDA_RESTREAM=%d, bcpack history %s, "
                 "3 x 16 MiB reserved)\n",
                 flags.enabled ? 1 : 0, history ? "loaded" : "absent");
}

// Windows half: re-read prov's request from `path` (a stack copy from copy_provenance()), decode it,
// and copy the faulting page's 64 KiB slice into the already-recommitted page at page64. Returns false
// (with a short static reason in `reason`, when given) on any failure; the caller then keeps the zeros.
// Runs under g_fault_lock exclusively: bounded by the 16 MiB caps, no runtime locks, no heap
// allocation (all buffers pre-reserved at warm-up).
inline bool restream_page(std::uintptr_t page64, const sotm::Provenance& prov, const wchar_t* path,
                          char* reason, std::size_t reason_len) {
    const auto fail = [&](const char* why) {
        if (reason && reason_len > 0) {
            std::strncpy(reason, why, reason_len - 1);
            reason[reason_len - 1] = '\0';
        }
        return false;
    };
    if (!detail::restream_flags().enabled) return fail("restream-disabled");
    if (!path || !*path) return fail("restream-no-file");
    if (prov.length == 0 || prov.length > kRestreamMaxSourceBytes) return fail("restream-source-size");
    if (prov.dest_size == 0 || prov.dest_size > kRestreamMaxDestBytes) return fail("restream-dest-size");
    if (prov.dest_base == 0 || page64 < prov.dest_base) return fail("restream-range");
    const std::size_t page_off = static_cast<std::size_t>(page64 - prov.dest_base);
    if (page_off + sotm::kPageSize > prov.dest_size) return fail("restream-range");

    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                              FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return fail("restream-open");
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length)) {
        CloseHandle(file);
        return fail("restream-stat");
    }
    if (prov.offset > static_cast<std::uint64_t>(length.QuadPart) ||
        prov.length > static_cast<std::uint64_t>(length.QuadPart) - prov.offset) {
        CloseHandle(file);
        return fail("restream-eof");
    }
    auto& input = detail::g_restream_input;
    input.resize(prov.length);  // within reserved capacity: no allocation
    std::uint32_t done = 0;
    bool ok = true;
    while (done < prov.length) {
        OVERLAPPED at{};
        const std::uint64_t position = prov.offset + done;
        at.Offset = static_cast<DWORD>(position);
        at.OffsetHigh = static_cast<DWORD>(position >> 32);
        DWORD got = 0;
        if (!ReadFile(file, input.data() + done, prov.length - done, &got, &at) || got == 0) {
            ok = false;
            break;
        }
        done += got;
    }
    CloseHandle(file);
    if (!ok) return fail("restream-read");

    const RestreamRecipe recipe{prov.options, prov.dest_size, prov.intermediate_size, prov.length};
    const char* decode_failure = nullptr;
    const auto& flags = detail::restream_flags();
    const auto decoded = decode_restream_stages(
        recipe, std::span<const std::uint8_t>(input.data(), input.size()),
        detail::g_restream_scratch_a, detail::g_restream_scratch_b,
        detail::restream_bcpack_history(), flags.allow_fitted, flags.fast_entropy, flags.bulk_inflate,
        &decode_failure);
    if (decoded.empty()) return fail(decode_failure ? decode_failure : "restream-decode");
    std::memcpy(reinterpret_cast<void*>(page64), decoded.data() + page_off, sotm::kPageSize);
    return true;
}
#endif  // _WIN32

}  // namespace leonida::dstorage
