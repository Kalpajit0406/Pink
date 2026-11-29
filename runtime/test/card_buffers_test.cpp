// Host test for card-side buffers (runtime/src/card_buffers.h and
// runtime/src/card_hash_compare_mirror.h): the fork's threshold arithmetic
// (default_card_limits_mb / resolve_card_limits), the shared range math,
// the GPU-RO bit classification, the card registry (cap, dirty ranges,
// compare accounting, verify mismatches), and the hash/compare mirror
// byte-for-byte against a reference implementation. No GPU, no GLSL
// compiler, no Vulkan device: the GLSL syntax is verified by the Dell
// build, the dispatch by the Dell run.
//
// SPDX-License-Identifier: MIT (test code, this project's license)

#include "../src/card_buffers.h"
#include "../src/card_hash_compare_mirror.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>
#endif

namespace {

using namespace leonida;
using namespace leonida::card_buffers;

int failures = 0;

void check(bool ok, const char* what) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "[fail] %s\n", what);
    }
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    setenv(name, value, 1);
#endif
}

void unset_env(const char* name) {
#ifdef _WIN32
    _putenv_s(name, "");
#else
    unsetenv(name);
#endif
}

void test_thresholds() {
    using namespace leonida::card_buffers;
    // Unknown budget: (512 KiB floor, 512 MiB).
    auto [min0, max0] = default_card_limits_mb(0, false);
    check(min0 == (512ull << 10) && max0 == (512ull << 20), "unknown budget -> (512KiB, 512MiB)");
    // Pink's Dell: 5,233 MiB budget -> 18% = 941 MiB (clamped 512..2048).
    auto [min1, max1] = default_card_limits_mb(5233, true);
    check(min1 == (512ull << 10), "5233MiB min is the 512KiB floor");
    check(max1 == (941ull << 20), "5233MiB max is 18% = 941MiB");
    // 11,229 MiB (fork's RTX 4070 SUPER budget): 18% = 2021 MiB.
    auto [min2, max2] = default_card_limits_mb(11229, true);
    check(max2 == (2021ull << 20), "11229MiB max is 18% = 2021MiB");
    // Exactly 12 GiB: still the <=12 GiB branch (18% of 12288 = 2211 -> clamp 2048).
    auto [min3, max3] = default_card_limits_mb(12288, true);
    check(max3 == (2048ull << 20), "12GiB max clamps to 2048MiB");
    // 16 GiB class: (1 MiB, 2048 MiB).
    auto [min4, max4] = default_card_limits_mb(15209, true);
    check(min4 == (1ull << 20) && max4 == (2048ull << 20), "16GiB class -> (1MiB, 2048MiB)");
    // 24 GiB class: (1 MiB, min(budget/4, 8192)) = (1, 6144).
    auto [min5, max5] = default_card_limits_mb(24576, true);
    check(min5 == (1ull << 20) && max5 == (6144ull << 20), "24GiB class -> (1MiB, 6144MiB)");
    // 32 GiB class: budget/4 = 8192, at the cap.
    auto [min6, max6] = default_card_limits_mb(32768, true);
    check(max6 == (8192ull << 20), "32GiB class caps at 8192MiB");
    // Overrides: explicit min/max win; min is floored to 512 KiB.
    unset_env("LEONIDA_CARD_BUFFERS_MIN_MB");
    unset_env("LEONIDA_CARD_BUFFERS_MB");
    auto [rmin, rmax] = resolve_card_limits(5233, true);
    check(rmin == (512ull << 10) && rmax == (941ull << 20), "resolve without overrides = defaults");
    set_env("LEONIDA_CARD_BUFFERS_MB", "100");
    auto [rmin2, rmax2] = resolve_card_limits(5233, true);
    check(rmax2 == (100ull << 20), "LEONIDA_CARD_BUFFERS_MB overrides the max");
    set_env("LEONIDA_CARD_BUFFERS_MIN_MB", "0");
    auto [rmin3, rmax3] = resolve_card_limits(5233, true);
    check(rmin3 == (512ull << 10), "min override 0 floors to 512KiB");
    unset_env("LEONIDA_CARD_BUFFERS_MIN_MB");
    unset_env("LEONIDA_CARD_BUFFERS_MB");
    // Piece counts: exact multiples and rounding.
    check(piece_count_for(64ull << 10) == 1, "one piece is one piece");
    check(piece_count_for((64ull << 10) + 1) == 2, "one byte over rounds up");
    check(piece_count_for(0) == 0, "zero bytes is zero pieces");
}

void test_ranges() {
    using namespace leonida::ranges;
    IntervalSet s;
    check(s.empty() && s.total_bytes() == 0, "empty set");
    s.insert(100, 200);
    s.insert(300, 400);
    check(s.total_bytes() == 200, "two disjoint spans total 200");
    check(s.contains(150) && !s.contains(250) && !s.contains(400), "contains");
    check(s.overlap_bytes(150, 350) == 100, "overlap across a gap is 100");
    s.insert(150, 350);  // merges all three
    check(s.spans.size() == 1 && s.spans[0].first == 100 && s.spans[0].second == 400, "insert merges");
    check(s.total_bytes() == 300, "merged total 300");
    s.remove(200, 300);
    check(s.spans.size() == 2 && s.spans[0].second == 200 && s.spans[1].first == 300, "remove splits");
    // subtract: the RO-clip shape. RO = [0,100) + [200,300); range [50,250) -> [100,200).
    IntervalSet ro;
    ro.insert(0, 100);
    ro.insert(200, 300);
    auto kept = ro.subtract(50, 250);
    check(kept.size() == 1 && kept[0].first == 100 && kept[0].second == 200, "subtract leaves the writable middle");
    auto kept2 = ro.subtract(0, 100);
    check(kept2.empty(), "a range fully inside one RO span subtracts to nothing");
    auto kept3 = ro.subtract(400, 500);
    check(kept3.size() == 1 && kept3[0].first == 400, "uncovered range survives whole");
    // Adjacent inserts merge; empty inserts/removes are no-ops.
    IntervalSet t;
    t.insert(10, 20);
    t.insert(20, 30);
    check(t.spans.size() == 1 && t.spans[0].second == 30, "adjacent spans merge");
    t.insert(40, 40);
    t.remove(50, 60);
    check(t.spans.size() == 1, "empty insert/remove are no-ops");
}

void test_gpu_ro_classify() {
    using namespace leonida::gpu_ro;
    check(classify_gpu_protection(kPageGraphicsReadonly) == Protection::kReadOnly, "RO bit -> ReadOnly");
    check(classify_gpu_protection(kPageGraphicsExecute) == Protection::kReadOnly, "EXECUTE -> ReadOnly");
    check(classify_gpu_protection(kPageGraphicsExecuteRead) == Protection::kReadOnly, "EXECUTE_READ -> ReadOnly");
    check(classify_gpu_protection(kPageGraphicsReadwrite) == Protection::kClear, "READWRITE -> Clear");
    check(classify_gpu_protection(kPageGraphicsExecuteReadwrite) == Protection::kClear, "EXECUTE_READWRITE -> Clear");
    check(classify_gpu_protection(kPageGraphicsReadonly | kPageGraphicsReadwrite) == Protection::kClear,
          "RO+RW -> Clear (writable wins)");
    check(classify_gpu_protection(0x04) == Protection::kClear, "plain PAGE_READWRITE (no GPU bits) -> Clear");
    check(classify_gpu_protection(kPageGraphicsNoaccess) == Protection::kKeep,
          "NOACCESS alone -> Keep (placeholder reservations)");
    check(classify_gpu_protection(0x01 | kPageGraphicsNoaccess) == Protection::kKeep,
          "PAGE_NOACCESS|GRAPHICS_NOACCESS -> Keep");
}

void test_registry() {
    using namespace leonida::card_buffers;
    CardRegistry reg(941ull << 20);  // Pink's cap
    check(reg.max_card_bytes() == (941ull << 20), "registry cap");
    check(!reg.try_card(0x1000, 256ull << 10, 512ull << 10), "below-min buffer is not carded");
    check(reg.try_card(0x100000, 1ull << 20, 512ull << 10), "1MiB buffer cards");
    check(reg.card_bytes_used() == (1ull << 20) && reg.buffers_carded() == 1, "carded accounting");
    check(reg.try_card(0x100000, 1ull << 20, 512ull << 10), "re-card of the same buffer is a no-op success");
    check(reg.card_bytes_used() == (1ull << 20), "re-card does not double-count");
    // Declared writes land on the carded buffer's dirty set.
    check(reg.note_declared_write(0x100000, 4096) == 4096, "declared write hits the carded buffer");
    check(reg.note_declared_write(0x900000, 4096) == 0, "declared write outside misses");
    // Cap: a 941 MiB buffer does not fit next to the 1 MiB already held.
    check(!reg.try_card(0x200000, 941ull << 20, 512ull << 10), "over-cap card is refused");
    // Compare accounting + verify mode.
    reg.note_compare_result(0x100000, 16, 2, 2, 2, true);
    check(reg.verify_mismatches() == 0, "matching GPU/CPU compare is no mismatch");
    reg.note_compare_result(0x100000, 16, 3, 3, 2, true);
    check(reg.verify_mismatches() == 1, "GPU 3 vs CPU 2 is one mismatch");
    reg.note_compare_result(0x100000, 16, 3, 3, 2, false);
    check(reg.verify_mismatches() == 1, "verify off does not count");
    char line[512];
    check(reg.summary(line, sizeof(line)), "summary prints when carded");
    reg.uncard(0x100000);
    check(reg.card_bytes_used() == 0 && reg.buffers_carded() == 0, "uncard frees the accounting");
    check(!reg.summary(line, sizeof(line)), "empty registry prints nothing");
}

void test_hash_mirror() {
    using namespace leonida::card_buffers;
    // Deterministic pseudo-random piece.
    std::vector<std::uint32_t> words(kHashWordsPerPiece);
    std::uint64_t state = 0x9e3779b97f4a7c15ull;
    for (auto& w : words) {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        w = static_cast<std::uint32_t>(state >> 32);
    }
    const PieceHash mirror = hash_piece_mirror(words);
    std::vector<std::uint8_t> bytes(words.size() * 4);
    std::memcpy(bytes.data(), words.data(), bytes.size());
    const PieceHash reference = hash_piece_reference(bytes);
    check(mirror == reference, "mirror == byte-at-a-time reference on random data");
    // All-zero and all-ones pieces.
    std::vector<std::uint32_t> zeros(kHashWordsPerPiece, 0);
    std::vector<std::uint8_t> zbytes(zeros.size() * 4, 0);
    check(hash_piece_mirror(zeros) == hash_piece_reference(zbytes), "mirror == reference on zeros");
    std::vector<std::uint32_t> ones(kHashWordsPerPiece, 0xffffffffu);
    std::vector<std::uint8_t> obytes(ones.size() * 4, 0xff);
    check(hash_piece_mirror(ones) == hash_piece_reference(obytes), "mirror == reference on ones");
    // One-word change in each lane changes exactly that lane.
    std::vector<std::uint32_t> changed = words;
    changed[0] ^= 1u;                       // lane 0
    changed[kHashWordsPerLane] ^= 1u;       // lane 1
    const PieceHash h2 = hash_piece_mirror(changed);
    check(h2[0] != mirror[0] && h2[1] != mirror[1] && h2[2] == mirror[2] && h2[3] == mirror[3],
          "a change in lanes 0/1 moves only lanes 0/1");
    // Store/compare over two pieces: only the changed piece flags.
    std::vector<std::uint32_t> card(2 * kHashWordsPerPiece);
    std::memcpy(card.data(), words.data(), words.size() * 4);
    std::memcpy(card.data() + kHashWordsPerPiece, words.data(), words.size() * 4);
    std::vector<PieceHash> before(2);
    std::vector<std::uint32_t> flags(2, 99);
    hash_compare_mirror(card, 2, 0, before, flags);
    check(flags[0] == 0 && flags[1] == 0, "store mode clears flags");
    hash_compare_mirror(card, 2, 1, before, flags);
    check(flags[0] == 0 && flags[1] == 0, "unchanged pieces do not flag");
    card[kHashWordsPerPiece + 1234] ^= 0xdeadbeefu;  // second piece only
    hash_compare_mirror(card, 2, 1, before, flags);
    check(flags[0] == 0 && flags[1] == 1, "only the changed piece flags");
}

}  // namespace

int main() {
    test_thresholds();
    test_ranges();
    test_gpu_ro_classify();
    test_registry();
    test_hash_mirror();
    if (failures) {
        std::fprintf(stderr, "card_buffers_test: %d FAILURES\n", failures);
        return 1;
    }
    std::fprintf(stderr, "card_buffers_test: all checks passed\n");
    return 0;
}
