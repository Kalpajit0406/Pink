// Cluster B round-3 unit tests: pure admission arithmetic. No GPU, no game,
// no Windows calls (all Windows sampling lives behind _WIN32 in the headers
// and is not exercised here -- the pure functions take mocked values).
// Build: g++ -std=c++20 -I../src cluster_b_admission_test.cpp -o /tmp/cluster_b_admission_test
//   (or the CMake target cluster_b_admission_test).
// Every number below is pinned from docs/memory_admission.md; the fork's own
// test vectors (resource.rs:6710-6730 targets_kept, residency.rs tests) are
// replayed where the brief names them.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <vector>

#ifdef _WIN32
#include <stdlib.h>
#endif

#include "../src/commit_gates.h"
#include "../src/host_idle_sweep.h"
#include "../src/pagefile_commit.h"
#include "../src/sotm_budget.h"

namespace cg = leonida::commit_gates;
namespace pf = leonida::pagefile;
namespace hi = leonida::host_idle;
namespace sotm = leonida::sotm;

static constexpr uint64_t MiB = 1ull << 20;
static constexpr uint64_t GiB = 1ull << 30;

static int failures = 0;
#define CHECK(cond)                                                                            \
    do {                                                                                       \
        if (!(cond)) {                                                                         \
            ++failures;                                                                        \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                        \
        }                                                                                      \
    } while (0)

// Set or clear an env var for the override checks below (same pattern as
// dlss_route_test.cpp). sotm_budget.h reads env fresh on every call, so
// these take effect immediately; the override block unsets them again.
void set_env(const char* name, const char* value) {
#ifdef _WIN32
    if (value) {
        _putenv_s(name, value);
    } else {
        _putenv_s(name, "");
    }
#else
    if (value) {
        setenv(name, value, 1);
    } else {
        unsetenv(name);
    }
#endif
}

int main() {
    // ---- #15: room line for Pink's 5,233 MiB budget ----
    // budget/20 = 261.65 MiB < 768 MiB, so line = 5,233 - 768 = 4,465, floored
    // up to 90% = 4,709.7 MiB. Exact bytes are budget*90/100 (4,938,478,387);
    // the MiB figures are truncations -- exact MiB equality does not hold.
    const uint64_t budget = 5233 * MiB;
    CHECK(sotm::room_line_for(budget) == budget * 90 / 100);
    CHECK(sotm::room_line_for(budget) / MiB == 4709);
    // Fork's own example: 10,600 MiB budget -> 10,600 - max(768, 530) = 9,832,
    // floor 9,540 -- the ~290 MB the fork's doc cites (9,832 - 9,540 = 292).
    CHECK(sotm::room_line_for(10600 * MiB) == 9832 * MiB);
    // Small budget: the 90% floor binds (1,000 - 768 = 232 < 900).
    CHECK(sotm::room_line_for(1000 * MiB) == 900 * MiB);
    CHECK(sotm::room_line_for(0) == 0);

    // ---- #15: face headroom (re-derived: 256 * 5233/10600 = 126 -> 128 MiB) ----
    CHECK(sotm::face_headroom_bytes() == 128 * MiB);
    CHECK(sotm::ordinary_room_line(budget) == sotm::room_line_for(budget) - 128 * MiB);
    CHECK(sotm::ordinary_room_line(budget) / MiB == 4581);  // 4,709.7 - 128

    // ---- #15: FG room reservation (FSR3 FG, ~100-150 MB at 720p) ----
    // FG on: 4,709.7 - 150 = 4,559.7 MiB (87.1% of budget). Ready-but-off:
    // 4,709.7 - 75 = 4,634.7 MiB (88.6%). Off: the plain line.
    CHECK(sotm::fg_room_line(budget, sotm::FgState::On) == sotm::room_line_for(budget) - 150 * MiB);
    CHECK(sotm::fg_room_line(budget, sotm::FgState::On) / MiB == 4559);
    CHECK(sotm::fg_room_line(budget, sotm::FgState::ReadyOff) ==
          sotm::room_line_for(budget) - 75 * MiB);
    CHECK(sotm::fg_room_line(budget, sotm::FgState::ReadyOff) / MiB == 4634);
    CHECK(sotm::fg_room_line(budget, sotm::FgState::Off) == sotm::room_line_for(budget));
    // Percentages, integer-checked: 4559/5233 = 87.1%, 4634/5233 = 88.6%.
    CHECK(4559 * 100 / 5233 == 87);
    CHECK(4634 * 100 / 5233 == 88);
    // The fork's 80/86% does NOT transfer: 80% of 5,233 is 4,186.4 MiB, which
    // would hold back 1,047 MiB -- 7x the measured FSR3 FG cost at 720p.
    CHECK(budget * 80 / 100 / MiB == 4186);
    // The 80% floor never binds at these holdbacks, but it holds on a tiny budget.
    CHECK(sotm::fg_room_line(1000 * MiB, sotm::FgState::On) == 800 * MiB);  // floor binds

    // ---- #5: RT settle (fork resource.rs:6720 vectors, most = 1,888 MiB) ----
    const uint64_t most = 1888 * MiB;
    // Growing: kept = reserve - targets.
    CHECK(sotm::rt_targets_kept(most, 2083 * MiB, 5000, 20000) == 0);  // over reserve: saturates
    // The fork's 3,072 vectors replayed at Pink's scale: targets 2,083 of
    // 1,888 -> 0 kept (already over); use the fork's literal vectors too.
    CHECK(sotm::rt_targets_kept(3072 * MiB, 2083 * MiB, 5000, 20000) == 989 * MiB);
    CHECK(sotm::rt_targets_kept(3072 * MiB, 2432 * MiB, 20000, 20000) == 0);  // settled
    CHECK(sotm::rt_targets_kept(3072 * MiB, 1402 * MiB, 60000, 20000) == 0);  // settled below half
    CHECK(sotm::rt_targets_kept(3072 * MiB, 1402 * MiB, 5000, 20000) == 1670 * MiB);
    CHECK(sotm::rt_targets_kept(3072 * MiB, 2432 * MiB, 600000, 0) == 640 * MiB);  // settle 0: kept
    // Pink scale: targets settle at 1,402 MiB (fork's 720p figure) -> kept
    // 486 MiB until settled, then 0.
    CHECK(sotm::rt_targets_kept(most, 1402 * MiB, 5000, 20000) == 486 * MiB);
    CHECK(sotm::rt_targets_kept(most, 1402 * MiB, 20000, 20000) == 0);
    // Quarter threshold: 472 MiB is exactly most/4 -- settles; 471 does not.
    CHECK(sotm::rt_targets_kept(most, 472 * MiB, 20000, 20000) == 0);
    CHECK(sotm::rt_targets_kept(most, 471 * MiB, 20000, 20000) == most - 471 * MiB);
    // targets_seen: growth of 64 MiB restarts the clock; less does not; a
    // fall lowers the record without restarting it.
    CHECK(sotm::rt_targets_seen(2000 * MiB, 1000, 2050 * MiB, 9000) ==
          std::make_pair(2000 * MiB, uint64_t{1000}));
    CHECK(sotm::rt_targets_seen(2000 * MiB, 1000, 2064 * MiB, 9000) ==
          std::make_pair(2064 * MiB, uint64_t{9000}));
    const auto fell = sotm::rt_targets_seen(2400 * MiB, 1000, 1000 * MiB, 9000);
    CHECK(fell == std::make_pair(1000 * MiB, uint64_t{1000}));
    CHECK(sotm::rt_targets_seen(fell.first, fell.second, 2400 * MiB, 30000) ==
          std::make_pair(2400 * MiB, uint64_t{30000}));
    // Tracker end to end: targets grow to 1,402 MiB, sit 20 s, release to 0;
    // a new scene growing them by >= 64 MiB brings the reserve back.
    {
        sotm::RtReserveTracker tracker;
        tracker.configure(most, 20000);
        CHECK(tracker.note(1402 * MiB, 1000) == 486 * MiB);
        CHECK(tracker.note(1402 * MiB, 10000) == 486 * MiB);
        CHECK(tracker.note(1402 * MiB, 21000) == 0);  // 20 s still -> released
        CHECK(tracker.note(1402 * MiB, 30000) == 0);  // stays released
        CHECK(tracker.note(1466 * MiB, 31000) == 486 * MiB - 64 * MiB);  // +64: back
        CHECK(tracker.note(1466 * MiB, 40000) == 486 * MiB - 64 * MiB);  // not settled yet
        CHECK(tracker.note(1466 * MiB, 51000) == 0);                     // settled again
    }
    // Pressure ratio with the release: usage 4,000 MiB of a 5,233 cap.
    // Full reserve: (4000+1888)/5233 = 112.5% -> OverBudget. Released:
    // 4000/5233 = 76.4% -> Elevated. The release moves a whole tier.
    {
        leonida::VramBudget vram;
        vram.available = true;
        vram.local_usage = 4000 * MiB;
        vram.local_budget = 5233 * MiB;  // the effective budget is the cap here
        sotm::BudgetConfig cfg;
        cfg.max_vram_bytes = 6144 * MiB;
        cfg.rt_reserve_bytes = 1888 * MiB;
        CHECK(sotm::evaluate_pressure_with_released_rt(vram, 0, 0, cfg) ==
              sotm::PressureTier::OverBudget);
        CHECK(sotm::evaluate_pressure_with_released_rt(vram, 0, 1888 * MiB, cfg) ==
              sotm::PressureTier::Elevated);
    }

    // ---- #11: reserve gates (fork residency.rs test vectors) ----
    for (const auto& [commit, bake, lookahead, growth] :
         {std::tuple<uint64_t, bool, bool, bool>{128 * MiB, false, false, false},
          {256 * MiB, true, false, false},
          {512 * MiB, true, true, false},
          {768 * MiB, true, true, false},
          {1024 * MiB, true, true, true}}) {
        CHECK(cg::has_upload_reserve(commit, true) == bake);
        CHECK(cg::has_upload_reserve(commit, false) == lookahead);
        CHECK(cg::has_growth_reserve(commit, false) == growth);
    }
    CHECK(cg::has_growth_reserve(256 * MiB, true));
    CHECK(!cg::has_growth_reserve(255 * MiB, true));

    // ---- #11: hysteresis ----
    CHECK(!cg::next_pressure(false, 4 * GiB, 5 * GiB));   // not entered
    CHECK(cg::next_pressure(false, 3 * GiB, 5 * GiB));    // phys <= 3: enter
    CHECK(cg::next_pressure(false, 4 * GiB, 4 * GiB));    // commit <= 4: enter
    CHECK(cg::next_pressure(true, 4 * GiB, 5 * GiB));     // stays: exit needs 5/6
    CHECK(cg::next_pressure(true, 5 * GiB, 5 * GiB));     // commit < 6: stays
    CHECK(!cg::next_pressure(true, 5 * GiB, 6 * GiB));    // exit at 5/6
    {
        cg::HostPressure hp;
        CHECK(!hp.update(4 * GiB, 5 * GiB, 0));
        CHECK(hp.update(2 * GiB, 5 * GiB, 1000));  // enters (1 s throttle expired)
        CHECK(hp.pressured());
        CHECK(hp.update(4 * GiB, 5 * GiB, 1500));  // throttled to 1 s: still pressured
        CHECK(hp.update(4 * GiB, 5 * GiB, 2000));  // re-evaluated, still pressured
        CHECK(!hp.update(6 * GiB, 7 * GiB, 3000));  // cleared at 5/6
    }

    // ---- #11: OOM backoff + 32 ms sampling ----
    {
        cg::CommitGates gates;
        CHECK(gates.admit_texture_pass(1024 * MiB, false, 0));
        CHECK(gates.cached_commit() == 1024 * MiB);
        CHECK(gates.admit_texture_pass(0, false, 10));   // cached sample: still admitted
        CHECK(!gates.admit_texture_pass(0, false, 32));  // re-sampled: refused
        CHECK(!gates.critical_commit(2048 * MiB, 64));  // 2 GiB: not critical
        CHECK(gates.critical_commit(1535 * MiB, 96));   // < 1.5 GiB: critical
        gates.note_oom(1000);
        CHECK(!gates.admit_texture_pass(8192 * MiB, false, 1200));  // 500 ms refusal window
        CHECK(!gates.allow_staging_growth(8192 * MiB, false, 1499));
        CHECK(gates.admit_texture_pass(8192 * MiB, false, 1500));   // window over
        CHECK(!gates.in_backoff(1500));
    }

    // ---- #26: host-RAM tiers ----
    CHECK(cg::host_ram_tier(16 * GiB) == cg::HostRamTier::Small);
    CHECK(cg::host_ram_tier(24 * GiB) == cg::HostRamTier::Limited);  // Pink: limited, NOT small
    CHECK(cg::host_ram_tier(23 * GiB + 512 * MiB) == cg::HostRamTier::Small);
    CHECK(cg::host_ram_tier(32 * GiB) == cg::HostRamTier::Limited);
    CHECK(cg::host_ram_tier(33 * GiB) == cg::HostRamTier::Large);
    CHECK(cg::host_ram_tier(64 * GiB) == cg::HostRamTier::Large);
    CHECK(cg::host_ram_tier(0) == cg::HostRamTier::Large);  // unreadable: nothing scaled
    CHECK(cg::small_host_ram(16 * GiB) && !cg::small_host_ram(24 * GiB));
    CHECK(cg::limited_host_ram(24 * GiB) && !cg::limited_host_ram(64 * GiB));
    CHECK(cg::scaled_default(std::nullopt, 128, 1024, true) == 128);
    CHECK(cg::scaled_default(std::nullopt, 128, 1024, false) == 1024);
    CHECK(cg::scaled_default(42, 128, 1024, true) == 42);  // explicit wins
    {
        const cg::PoolDefaults small = cg::pool_defaults_for(cg::HostRamTier::Small);
        CHECK(small.upload_pool_mb == 128 && small.exact_pool_mb == 64);
        CHECK(small.buffers_ahead_mb == 512 && small.send_spares_mb == 128);
        CHECK(small.hot_floor_mb == 16 && small.prefetch_most_mb == 32);
        const cg::PoolDefaults limited = cg::pool_defaults_for(cg::HostRamTier::Limited);
        CHECK(limited.upload_pool_mb == 1024 && limited.exact_pool_mb == 256);
        CHECK(limited.buffers_ahead_mb == 4096 && limited.send_spares_mb == 768);
        CHECK(limited.prefetch_most_mb == 32);  // limited: large pools, 32 MiB prefetch cap
        const cg::PoolDefaults large = cg::pool_defaults_for(cg::HostRamTier::Large);
        CHECK(large.prefetch_most_mb == 64);
    }

    // ---- #23: pagefile growth math (mocked values) ----
    // Fork's motivating case, scaled: 24 GiB RAM, commit limit 32 GiB
    // (pagefile 8 GiB now), volume 1 TiB total / 500 GiB free.
    // Managed max = min(max(3*24, 4), 1024/8) = min(72, 128) = 72 GiB.
    // size_now = 32 - 24 = 8 GiB. Growth = (72 - 8) min (500 - 8) = 64 GiB.
    CHECK(pf::managed_max_bytes(24 * GiB, 1024 * GiB) == 72 * GiB);
    CHECK(pf::managed_max_bytes(24 * GiB, 64 * GiB) == 8 * GiB);  // volume/8 binds
    {
        const std::vector<pf::PagefileCap> caps = {
            {"C:\\", std::nullopt, 1024 * GiB, 500 * GiB}};
        CHECK(pf::commit_growth_bytes(24 * GiB, 8 * GiB, caps) == 64 * GiB);
    }
    // Custom pagefile capped at 16 GiB max, already 8 GiB now: growth 8 GiB.
    {
        const std::vector<pf::PagefileCap> caps = {
            {"C:\\", 16 * GiB, 1024 * GiB, 500 * GiB}};
        CHECK(pf::commit_growth_bytes(24 * GiB, 8 * GiB, caps) == 8 * GiB);
    }
    // Two pagefiles on the same volume: max sums, room counts once.
    {
        const std::vector<pf::PagefileCap> caps = {
            {"C:\\", std::nullopt, 1024 * GiB, 20 * GiB},
            {"C:\\", std::nullopt, 1024 * GiB, 20 * GiB}};
        // most = 144 GiB, size_now 8 -> 136; room = 20 - 8 = 12 GiB binds.
        CHECK(pf::commit_growth_bytes(24 * GiB, 8 * GiB, caps) == 12 * GiB);
    }
    // No pagefiles: no growth. Volume nearly full: room binds at 0.
    CHECK(pf::commit_growth_bytes(24 * GiB, 8 * GiB, {}) == 0);
    {
        const std::vector<pf::PagefileCap> caps = {
            {"C:\\", std::nullopt, 1024 * GiB, 4 * GiB}};
        CHECK(pf::commit_growth_bytes(24 * GiB, 8 * GiB, caps) == 0);
    }
    // available_commit = limit of the moment + growth; headroom = min(phys, commit).
    CHECK(pf::available_commit_bytes(900 * MiB, 64 * GiB) == 900 * MiB + 64 * GiB);
    CHECK(pf::headroom_bytes(23 * GiB, 900 * MiB + 64 * GiB) == 23 * GiB);
    CHECK(pf::headroom_bytes(512 * MiB, 64 * GiB) == 512 * MiB);
    // PagingFiles parsing (fork residency.rs test vectors).
    {
        const auto f = pf::parse_pagefile_entry(R"(?:\pagefile.sys)", "C:\\");
        CHECK(f.has_value() && f->root == "C:\\" && !f->max_mb.has_value());
        const auto g = pf::parse_pagefile_entry(R"(d:\pagefile.sys 0 0)", "C:\\");
        CHECK(g.has_value() && g->root == "D:\\" && !g->max_mb.has_value());
        const auto h = pf::parse_pagefile_entry(R"(C:\pagefile.sys 16384 49152)", "C:\\");
        CHECK(h.has_value() && h->root == "C:\\" && h->max_mb.has_value() && *h->max_mb == 49152);
        CHECK(!pf::parse_pagefile_entry("", "C:\\").has_value());
    }

    // ---- #24: host idle sweep ----
    // Below 8 GiB headroom: 1 s, whatever the RAM (the first branch binds).
    CHECK(hi::host_texture_idle_ms(7 * GiB, 24 * GiB) == std::optional<uint64_t>(1000));
    CHECK(hi::host_texture_idle_ms(5 * GiB, 24 * GiB) == std::optional<uint64_t>(1000));
    // 5 s needs 8 GiB <= headroom < min(RAM/4, 16 GiB): on a 64 GiB host the
    // line is 16 GiB, so 8-12 GiB headroom sweeps at 5 s.
    CHECK(hi::host_texture_idle_ms(8 * GiB, 64 * GiB) == std::optional<uint64_t>(5000));
    CHECK(hi::host_texture_idle_ms(12 * GiB, 64 * GiB) == std::optional<uint64_t>(5000));
    CHECK(hi::host_texture_idle_ms(16 * GiB, 64 * GiB) == std::nullopt);  // at the line: no sweep
    CHECK(hi::host_texture_idle_ms(20 * GiB, 64 * GiB) == std::nullopt);  // plenty: card rule
    CHECK(hi::host_texture_idle_ms(20 * GiB, 0) == std::nullopt);         // unknown RAM: no sweep
    // Staging idle ladder (fork host.rs ram_idle_for).
    CHECK(hi::staging_idle_ms(12 * GiB, true) == 300000);
    CHECK(hi::staging_idle_ms(12 * GiB, false) == 10000);  // keep off: no 300 s arm
    CHECK(hi::staging_idle_ms(11 * GiB, true) == 10000);
    CHECK(hi::staging_idle_ms(3 * GiB, true) == 5000);
    CHECK(hi::staging_idle_ms(1 * GiB, true) == 2000);
    CHECK(hi::staging_idle_ms(std::nullopt, true) == 10000);

    // ---- #25: first-upload allowance (#1496 fix) ----
    {
        const uint64_t line = 4709 * MiB;
        const uint64_t allowance = 128;
        // Ceiling: line + 128, never past 80% of budget (4,186.4 MiB).
        // 4,709.7 + 128 = 4,837.7 > 4,186.4, so the 80% cap binds on Pink's budget.
        CHECK(cg::first_upload_ceiling(line, allowance, budget) == budget * 80 / 100);
        // On a 10,600 MiB budget the 80% cap (8,480) binds as well: the
        // ceiling caps TEXTURE copies at 80% of the card, and the line is
        // already ~93% there. The allowance only matters when texture copies
        // are well under the line while whole-card use is over it.
        CHECK(cg::first_upload_ceiling(9832 * MiB, allowance, 10600 * MiB) == 8480 * MiB);
        using D = cg::FirstUploadDecision;
        // Room under the line: allowed without spending the allowance.
        CHECK(cg::first_upload_decision_with_line(true, false, allowance, line, 4000 * MiB, 64 * MiB,
                                                  0, 0, budget, 4500 * MiB) == D::Allow);
        // Explicit budget limit stays absolute.
        CHECK(cg::first_upload_decision_with_line(false, true, allowance, line, 1000 * MiB, 64 * MiB,
                                                  0, 0, budget, 4500 * MiB) == D::ExplicitBudget);
        // No memory figure: refused, spends nothing.
        CHECK(cg::first_upload_decision_with_line(false, false, allowance, line, 1000 * MiB, 64 * MiB,
                                                  0, 0, 0, 0) == D::NoMemory);
        // Allowance off.
        CHECK(cg::first_upload_decision_with_line(false, false, 0, line, 1000 * MiB, 64 * MiB, 0, 0,
                                                  budget, 4500 * MiB) == D::AllowanceOff);
        // Filled ceiling: texture copies + reserve reach the 80% ceiling.
        // (The fork's bug weighed whole-card use here and double-counted
        // targets; this weighs texture copies only.)
        CHECK(cg::first_upload_decision_with_line(false, false, allowance, line, 4186 * MiB, 1 * MiB,
                                                  0, 0, budget, 4500 * MiB) == D::FilledCeiling);
        // Whole card: over budget, upload needs a new block (no free range
        // fits it) and used + new bytes reach the budget.
        CHECK(cg::first_upload_decision_with_line(false, false, allowance, line, 4000 * MiB, 64 * MiB,
                                                  0, 32 * MiB, budget, 5200 * MiB) == D::WholeCard);
        // Same numbers, but the upload fits an existing free range: allowed.
        // (The #1496 case: 893 MB free in the blocks while the charged sum
        // was over budget -- charging the sum refused 60,000 faces.)
        CHECK(cg::first_upload_decision_with_line(false, false, allowance, line, 4000 * MiB, 64 * MiB,
                                                  893 * MiB, 128 * MiB, budget, 5200 * MiB) == D::Allow);
        // And when it fits inside the free blocks entirely, no new heap at all.
        CHECK(cg::first_upload_decision_with_line(false, false, allowance, line, 4000 * MiB, 64 * MiB,
                                                  128 * MiB, 128 * MiB, budget, 5200 * MiB) == D::Allow);
        // A refused request spends nothing: the decision is pure, so calling
        // it twice with the same inputs gives the same answer and no state
        // changes (no counters exist to charge).
        const D first = cg::first_upload_decision_with_line(false, false, allowance, line, 4186 * MiB,
                                                            1 * MiB, 0, 0, budget, 4500 * MiB);
        const D second = cg::first_upload_decision_with_line(false, false, allowance, line, 4186 * MiB,
                                                             1 * MiB, 0, 0, budget, 4500 * MiB);
        CHECK(first == D::FilledCeiling && second == D::FilledCeiling);
    }
    // Widest-free-range helper.
    {
        const uint64_t sizes[] = {16 * MiB, 128 * MiB, 64 * MiB};
        CHECK(cg::widest_free_range(sizes, 3) == 128 * MiB);
        CHECK(cg::widest_free_range(nullptr, 0) == 0);
    }

    // ---- #15 cross-check: the fork's 80/86% on Pink's budget ----
    // 80% of 5,233 = 4,186.4 MiB would hold back 1,046.6 MiB for FG -- 7x the
    // measured FSR3 FG cost at 720p (~150 MiB). The re-derived holdback is
    // 150 MiB on / 75 MiB ready-but-off. Total held back from the budget with
    // FG on: 523.3 MiB line margin + 150 MiB FG = 673.3 MiB.
    CHECK((budget - sotm::fg_room_line(budget, sotm::FgState::On)) / MiB == 673);

    // ---- F6 (review fix): explicit percent + FG holdback ----
    // An explicit LEONIDA_TEXTURE_ROOM_PERCENT used to win outright: the
    // override returned budget/100*pct with no FG holdback, so percent=90
    // with FG on gave 4,709.7 MiB instead of the FG-on line 4,559.7 MiB.
    // The holdback now applies after the override, and the percent is
    // computed multiply-first (budget*pct/100), exact to the byte.
    set_env("LEONIDA_TEXTURE_ROOM_PERCENT", "90");
    set_env("LEONIDA_FRAMEGEN", "0");
    set_env("LEONIDA_FRAMEGEN_READY", "0");
    CHECK(sotm::texture_room_line(budget) == sotm::room_line_for(budget));
    CHECK(sotm::texture_room_line(budget) == budget * 90 / 100);
    CHECK(sotm::texture_room_line(budget) / MiB == 4709);
    set_env("LEONIDA_FRAMEGEN", "1");
    CHECK(sotm::texture_room_line(budget) == sotm::room_line_for(budget) - 150 * MiB);
    CHECK(sotm::texture_room_line(budget) / MiB == 4559);
    set_env("LEONIDA_FRAMEGEN", "0");
    set_env("LEONIDA_FRAMEGEN_READY", "1");
    CHECK(sotm::texture_room_line(budget) == sotm::room_line_for(budget) - 75 * MiB);
    CHECK(sotm::texture_room_line(budget) / MiB == 4634);
    // No 80% floor on the override path: the operator chose the line, the
    // holdback only subtracts. 50% of 5,233 = 2,616.5 MiB, less 150 = 2,466.5.
    set_env("LEONIDA_TEXTURE_ROOM_PERCENT", "50");
    set_env("LEONIDA_FRAMEGEN", "1");
    set_env("LEONIDA_FRAMEGEN_READY", "0");
    CHECK(sotm::texture_room_line(budget) == budget * 50 / 100 - 150 * MiB);
    CHECK(sotm::texture_room_line(budget) / MiB == 2466);
    set_env("LEONIDA_TEXTURE_ROOM_PERCENT", nullptr);
    set_env("LEONIDA_FRAMEGEN", nullptr);
    set_env("LEONIDA_FRAMEGEN_READY", nullptr);

    if (failures == 0) {
        std::printf("[test] All cluster B admission tests passed.\n");
        return 0;
    }
    std::printf("[test] %d cluster B admission check(s) FAILED.\n", failures);
    return 1;
}
