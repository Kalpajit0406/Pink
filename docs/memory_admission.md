# Memory admission (round 3, cluster B)

Pink's memory admission, ported from trustno1-coder/VIctory-NVIDIA
(HEAD `829188e969ff`, GPL-3.0-or-later; local copy
`~/workspace/gta6/fork_victory_nvidia/tree/`), re-derived for Pink's
**5,233 MB effective budget** (6 GiB VRAM, `LEONIDA_MAX_VRAM_MB=6144`,
driver heap ~5.2 GiB) and **24 GiB host RAM**. Every number below is pinned
by `runtime/test/cluster_b_admission_test.cpp`.

Hard rule, unchanged: **no budget constant is raised.** The 5,233 MB budget,
the 1,888 MiB RT reserve, the 1,024 MiB staging arena and the 96/128/192 MiB
staging tiers are inputs, never outputs. What changes is *how* the reserve
is counted and *when* uploads are admitted.

## 1. The room line (#15)

Fork (`crates/victory-gpu/src/resource.rs:2500-2600`, `room_percent`,
`face_headroom_bytes`, `room_line`, `line_for`, `card_copy_fits`):

```
line_for(budget) = budget - max(768 MiB, budget/20), never under 90% of budget
```

A flat 90% left 1,060 MB of a 10,600 MB budget unused while new textures
waited; the formula gives ~290 MB of it back while keeping 90% on cards
≤ 7.5 GB.

Pink (`runtime/src/sotm_budget.h: room_line_for`):

```
budget       = 5,233 MiB
budget / 20  = 261.65 MiB  <  768 MiB
line         = 5,233 - 768 = 4,465 MiB
floor        = 5,233 * 90 / 100 = 4,709.7 MiB
room line    = max(4,465, 4,709.7) = 4,709.7 MiB  (90.0% of budget)
```

The formula collapses to flat 90% on every card of 7.5 GiB or less -- the
fork says exactly that -- so **Pink's line IS 90%: 4,709.7 MiB**.
`LEONIDA_TEXTURE_ROOM_PERCENT` (50..97) overrides it, as in the fork.
The FG holdback still applies on top of an explicit percent (review fix
F6): an explicit percent must not silently defeat the FG reservation.
(Multiply before dividing: `budget*pct/100` is exact to the byte; the
divide-first form drops the sub-100-byte remainder.)

### Face headroom

Fork default 256 MiB (0..512) on a ~10,600 MiB budget, kept inside the line
for first uploads of slots that draw black until they have a host texture --
the ordinary queue cannot spend the whole allowance before a face gets one.
Re-derived proportionally: 256 * 5,233/10,600 = 126 MiB, rounded to
**128 MiB** (`LEONIDA_FACE_HEADROOM_MB`, 0..512). Ordinary line:

```
ordinary line = 4,709.7 - 128 = 4,581.7 MiB
```

In Pink every VRAM-growing upload is a first upload: a re-fill replaces
bytes already held, so it grows no VRAM and the room line is not its bound.
The operative two tiers are therefore (a) first uploads against the full
FG-adjusted line (below) and (b) re-fills ungated on VRAM. The ordinary
line is defined, tested and available (`ordinary_room_line()`); there is
no separate ordinary-upload gate in the fill path, deliberately -- gating
re-fills on VRAM usage would stall refreshes without saving any memory.
If a future VRAM-growth point appears that is not a first upload, that is
where the ordinary line binds.

### FG room reservation -- re-derived, fork numbers do NOT transfer

Fork (`apps/victory/src/play.rs:477`, `VICTORY_FRAMEGEN_ROOM_RESERVE=1`):
FG on holds back a fifth of the budget (80%), ready-but-off 86%. Those
numbers are for 12-16 GB cards, where FG takes 1.5-2 GB.

Pink's FG is **FSR3 FG, not DLSS FG**. The ~200-250 MB figure in the
takeaways (#36) is DLSS FG scaled down from ~489 MB at 1440p -- a different
feature, and it must NOT fund this reservation. The FSR 3.1.4 manual
(RX 7900 XTX, DX12, excl. swapchain overhead) gives:

- 1080p Quality: upscaler 78.93 MB + FG 71.92 MB = 150.85 MB total
- FG 4.0.2 at 1080p: ~111 MB

so at 720p FSR3 FG costs on the order of **~100-150 MB**. Funded from the
upper end:

```
FG on:          holdback 150 MiB -> line 4,709.7 - 150 = 4,559.7 MiB (87.1% of budget)
FG ready-but-off: holdback  75 MiB -> line 4,709.7 -  75 = 4,634.7 MiB (88.6% of budget)
FG off:         holdback   0      -> line 4,709.7 MiB (90.0% of budget)
```

Total held back from the budget with FG on: 523.3 MiB line margin + 150 MiB
FG = 673.3 MiB. The fork's 80% would hold back 1,046.6 MiB -- 7x the
measured FSR3 FG cost at 720p. The line never drops under 80% of budget
(a floor, not a target).

Version distinction (same SDK 2.4.0, numbers NOT interchangeable): FG 3.1.6
is the analytical "FSR 3" version; FG 4.0.2 is the ML version. The 1080p
Quality figures above are the 3.1.4 manual / 4.0.2 respectively. The
manual's 1440p Quality FG cell (1,496.42 MB FG vs 265.54 MB total) is
internally inconsistent, likely a typo, and is NOT quoted anywhere.

Sources: FSR 3.1.4 manual VRAM table,
<https://gpuopen.com/manuals/fidelityfx_sdk/techniques/super-resolution-interpolation/>;
FG 4.0.2 cost, <https://gpuopen.com/amd-fsr-framegeneration/>; full
research report `~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md`,
Topic 3.

FG state is read from `LEONIDA_FRAMEGEN` (=1: on) and
`LEONIDA_FRAMEGEN_READY` (=1: ready but off); both are budget-rule inputs
only -- they do not turn FG on. `boot.ps1` sets both `"0"` until Cluster
A's FG ships. `sotm_budget.h: fg_room_line / texture_room_line`.

## 2. Settling RT-reserve release (#5)

Fork (`crates/victory-gpu/src/resource.rs:2335-2405`, `targets_room_kept`,
`targets_kept`, `:6720`; measured on a laptop RTX 3050 4 GB / 24 GB RAM --
the closest machine to Pink's): reserve = requested MiB minus targets
held; once targets reach >= 1/4 of the reserve and show no >= 64 MiB
growth for 20,000 ms (`VICTORY_CARD_ROOM_FOR_TARGETS_SETTLE_MS`, 0 = kept
for the run), the kept room drops to **0**. It comes back automatically
when targets grow >= 64 MiB again (new scene).

Pink (`runtime/src/sotm_budget.h: rt_targets_seen / rt_targets_kept /
RtReserveTracker / note_rt_targets_held`, wired in
`runtime/shims/d3d12_vulkan_device.cpp: refresh_title_textures`): the
device notes the targets held each pass (sum of backing bytes of
`gpu_written` title textures); `evaluate_pressure` counts the *kept*
reserve instead of the full configured 1,888 MiB.

Re-derived for 6 GB (Pink's 1,888 MiB is already the right scale -- the
fork's default is 3,072 MiB, 2,560 on <= 8 GiB-budget cards; Pink's
measured render targets were 652 MB before the world and 2,255-2,352 MB
right after its first frame, so 1,888 covers the ~1,700 MB growth with
margin):

```
most (requested) = 1,888 MiB
quarter          = 472 MiB
step             = 64 MiB
settle           = 20,000 ms (LEONIDA_RT_SETTLE_MS, 0 = kept for the run)

targets settle at 1,402 MiB (fork's 720p figure):
  unsettled: kept = 1,888 - 1,402 = 486 MiB
  settled (>= 20 s still): kept = 0 MiB
targets settle at 1,874 MiB (run132 rendertarget figure):
  kept = 1,888 - 1,874 = 14 MiB even before settling
```

Effect on the pressure ratio (usage 4,000 MiB of a 5,233 cap): full
reserve -> (4,000+1,888)/5,233 = 112.5% (OverBudget); released ->
4,000/5,233 = 76.4% (Elevated). The release moves a whole tier. Run132
had texture_vram 5,512 MB vs a 5,233 MB budget with rendertarget 1,874 MB,
so the reserve is exactly the headroom textures are missing -- but note
the honest bound from the fork's own doc: releasing the reserve did *not*
empty the queue alone (~19,500 slots still waited, frame 272 ms).

Before the first note the tracker keeps the full configured reserve, so
the world-frame guarantee holds from boot. `LEONIDA_RT_RESERVE_MB=0`
still removes the reserve entirely.

## 3. Commit-reserve admission gates + OOM backoff (#11)

Fork (`crates/victory-gpu/src/residency.rs:180-260`):

```
uploads:              commit >= 256 MiB (bakes) / 512 MiB (otherwise)
fresh 64 MiB staging: commit >= 256 MiB (bakes) / 1,024 MiB (otherwise)
any E_OUTOFMEMORY:    500 ms refusal window (RETRY_UPLOAD_AT)
commit sampled:       at most once per 32 ms
hysteresis:           enter at phys <= 3 GiB or commit <= 4 GiB;
                      exit only at phys >= 5 GiB AND commit >= 6 GiB
critical_commit():    < 1.5 GiB or a recent OOM
```

Pink (`runtime/src/commit_gates.h: CommitGates / HostPressure /
has_upload_reserve / has_growth_reserve / next_pressure`): thresholds are
absolute commit headroom, not re-scaled -- the fork's rationale (a floor
against OOM aborts without starving bindless world textures or one-shot
bakes) holds unchanged on a 24 GiB host, where steady-state headroom sits
in the 1-4 GiB range the fork tuned for.

Wiring (`runtime/shims/d3d12_vulkan_device.cpp`):

- `queue_title_fill` -- texture-pass admission: a refused enqueue behaves
  exactly like a B2 queue-cap refusal (stays stale, re-enqueued later).
  Counter `TitleFiller::gate_refused`, throttled log line.
- `run_title_filler` -- staging-growth gate before a staged fill: a
  refused fill marks the texture stale and counts as skipped.
- `fill_unlocked` `bad_alloc` catch -- `note_oom()`: the only OOM
  observation point wired so far (see §7).
- `refresh_title_textures` fill budget -- the growth-aware commit cap and
  the hysteresis cap, both `min()`, never loosening the configured tiers.

This directly addresses the run129 shape (15,431-deep flood, semaphore
timeout): the flood now meets two gates before it meets the queue cap.

## 4. Pagefile-growth-aware commit accounting (#23)

Fork (`crates/victory-gpu/src/residency.rs:30-100`):

```
available commit = ullAvailPageFile + growth
growth = (sum of pagefile maxima - size now), capped by volume free
         space less 8 GiB per distinct volume; size now = ullTotalPageFile
         - ullTotalPhys; system-managed max = max(3x RAM, 4 GiB), capped
         at volume total / 8; read from the PagingFiles registry value;
         refreshed every 5 s. VICTORY_COMMIT_GROWTH=0 restores old behaviour.
```

Pink (`runtime/src/pagefile_commit.h`): the same math, pure functions
(`commit_growth_bytes`, `managed_max_bytes`, `parse_pagefile_entry`,
`available_commit_bytes`, `headroom_bytes`) plus the Windows sampler
(`sample_available_commit`: `GlobalMemoryStatusEx` + `RegGetValueW` for
`HKLM\SYSTEM\CurrentControlSet\Control\Session Manager\Memory
Management\PagingFiles` + `GetDiskFreeSpaceExW`, 5 s refresh;
`LEONIDA_COMMIT_GROWTH=0` disables).

Worked example (mocked values, pinned in the test): 24 GiB RAM, commit
limit 32 GiB (pagefile 8 GiB now), volume 1 TiB total / 500 GiB free.
Managed max = min(max(72, 4), 128) = 72 GiB. size now = 32 - 24 = 8 GiB.
Growth = (72 - 8) min (500 - 8) = 64 GiB.

**Interaction -- do not double-count.** Pink's headroom today is
`LEONIDA_MAX_HOST_RAM_MB` minus process private bytes -- a configured
cap. The growth-aware figure is an ALTERNATIVE headroom source (system
commit), not an addition to it. Callers take the MINIMUM of the two
independent caps; the two headrooms are alternative views of the same
commit, never summed. On the Dell config (`LEONIDA_MAX_HOST_RAM_MB=16384`)
the configured cap is the binding one; the growth-aware figure only
matters when the system cannot promise commit at all (the fork's case:
0.9 GiB left to commit while 23 GiB of RAM was free).

External sources: Microsoft Learn, "How to determine the appropriate
page file size for 64-bit versions of Windows"
<https://learn.microsoft.com/en-us/troubleshoot/windows-client/performance/how-to-determine-the-appropriate-page-file-size-for-64-bit-versions-of-windows>;
"Introduction to the page file"
<https://learn.microsoft.com/sk-sk/troubleshoot/windows-client/performance/introduction-to-the-page-file>;
"Memory Performance Information"
<https://learn.microsoft.com/en-us/windows/win32/memory/memory-performance-information>.

## 5. Host-side idle sweep for unmapped texture copies (#24)

Fork (`crates/victory-gpu/src/residency.rs:340-380`, `resource.rs:2955`,
`pool.rs:51`, `host.rs:687-699`): host copies of placed textures whose
title memory is no longer mapped are swept after **1 s** below 8 GiB
headroom, **5 s** below min(RAM/4, 16 GiB); mapped/hot textures keep the
card's 10-minute rule. Staging: 300 s idle when >= 12 GiB available,
scaled down under pressure (10 s normally, 5 s below 4 GiB, 2 s below
2 GiB, never less than 2 s). Found 12.8 GB of host textures held on a
64 GB host with 14 GB left, 5.2 GB of it for unmapped title memory.

Pink (`runtime/src/host_idle_sweep.h: host_texture_idle_ms /
staging_idle_ms`; wired in `evict_idle_title_textures`): Pink's "host
copy" of a title texture is the title memory itself plus the upload ring
/ fill scratch that stages it -- there is no separate host-side image
cache to sweep. The fork rule therefore lands on Pink's existing
eviction of UNMAPPED title textures (the candidate filter already
excludes mapped textures): under host pressure their idle age shortens
to 1 s / 5 s instead of the pressure-tier ages (12 s / 3 s / 5 s), and
it applies even when VRAM pressure is Normal -- the fork's case (host
pressure with a quiet card). The staging idle replaces Pink's fixed
120 s with the fork's headroom-scaled ladder. `LEONIDA_HOST_TEXTURE_SWEEP=0`
restores the card-only rule.

Note the 5 s arm needs headroom >= 8 GiB *and* below min(RAM/4, 16 GiB):
on Pink's 24 GiB host the line is 6 GiB, so the 5 s arm never fires there
(headroom below 8 GiB always takes the 1 s arm); it fires on hosts over
32 GiB. That is the fork's formula, not a Pink deviation.

## 6. First-upload allowance with refusal accounting (#25)

Fork (`crates/victory-gpu/src/resource.rs:2136-2290`, issue #1496):
a bounded allowance (default 128 MiB, 0-512) over the normal room line,
spent only on slots that have never had a host texture (they draw black
while waiting), never past 80% of the card budget; render-target and
buffer-copy reserves still have to fit.

**Copy the #1496 fix, not the bug:**

- A refused request spends nothing. The decision is a pure function
  (`commit_gates.h: first_upload_decision_with_line`) -- no counters are
  charged on any path, allow or refuse.
- The 80% ceiling is weighed on TEXTURE copies held (`filled`), not on
  whole-card use. The old code counted render targets twice: at one log
  line they held 2,663 MB of the 6,016 MB weighed, and the ceiling was
  unreachable, so no black slot could ever be admitted.
- Over budget, an upload must fit a free range that exists now
  (`widest_free`). The old code charged uploads against a sum that
  double-counted targets and refused 60,000 faces in five seconds; the
  fix counts only bytes past the free texture blocks, and those still
  have to fit under the budget.

Pink wiring (`d3d12_vulkan_device.cpp: visit` in `refresh_title_textures`):
the per-slot "never had a host texture" flag is the existing `t.fills ==
0` (no new field). The check fires only for never-filled, non-mapped
textures when VRAM use is already over the FG-adjusted room line; a
refused first upload stays stale for a later pass. `filled` is
`Accounting::Category::TextureVram`. Allowance default 128 MiB kept
absolute (`LEONIDA_TEXTURE_FIRST_UPLOAD_MB`, 0-512): 2.4% of Pink's
budget against 1.2% of the fork's -- same order, and bounded by the 80%
ceiling either way (on Pink's budget the ceiling is 4,186.4 MiB of
texture copies).

**Deferred:** the live widest-free-range query from Pink's pool. The
pure helper exists (`commit_gates.h: widest_free_range`); the call site
passes `free_blocks = 0, widest_free = 0` (conservative: over budget, any
reserve then needs a new block). Feeding it needs a one-method accessor
on `TitleImagePool` (`runtime/src/vulkan_title_image_pool.h`), which is
outside Cluster B's file ownership. Until it lands, the whole-card guard
is stricter than the fork's, never looser.

## 7. Host-RAM-tiered pool defaults (#26)

Fork (`crates/victory-gpu/src/residency.rs:259-285`, `pool.rs:1276`,
`shadow.rs:789`, `texture/ahead.rs:107`): `small_host_ram()` < 24 GiB;
`limited_host_ram()` <= 32 GiB; `scaled_default` (explicit value wins,
else small-host value on a small host, else large). Small-host values:
upload pool 128 MiB (was 1,024), exact pool 64 (was 256), buffers-ahead
512 (was 4,096), send spares 128 (was 768), 16 MiB hot floor.

Pink (`runtime/src/commit_gates.h: host_ram_tier / scaled_default /
pool_defaults_for`): Pink's machine is 24 GiB, so it is `limited`
(<= 32 GiB) but NOT `small` (< 24 GiB) by the fork's definitions. A
limited host takes the LARGE pool values -- only small hosts scale down --
except the prefetch cap, which the fork drops to 32 MiB on limited hosts
(`texture/ahead.rs:107`).

Pink's dynamic headroom caps already cover the pressure response; the
tiers are the backstop for when dynamic caps fail open. **No pool
creation site in Pink was changed to consume these defaults in this
round** -- Pink's staging budget is VRAM-tiered (`refresh_title_textures`)
and its headroom cap is dynamic, and there is no single pool-creation
choke point where the fork's static defaults map 1:1. The tier function
and defaults are implemented, tested and available; wiring them into a
pool constructor is a follow-up once the coordinator picks the site.
This is a deliberate deferral, not an oversight: a wrong static default
applied to the wrong pool would silently shrink the world-load stream.

## 8. Descriptor dynamic-overflow pool (#30) -- VERIFIED FIRST, SKIPPED

Fork (`crates/victory-gpu/src/descriptor/host.rs:171-176`): keeps 2^18
dynamic slots on a capped host heap; upstream falls back to 2^16; 2^16
and 2^17 both ran out in this title, dropping thousands of draws a frame
on NVIDIA.

Verification against Pink's code (no D3D12 descriptor heap exists in a
Vulkan backend):

- Pink's bindless set is sized from the device's own limits
  (`runtime/src/vulkan_bindless.h: size_bindings`, `:242-370`): it grows
  toward maxima (65,536 2D images, 16,384 2D-array, 4,096 3D/1D/storage,
  4,096 samplers) within `maxPerSetDescriptors`, with 64 descriptors of
  growth headroom, and `vkGetDescriptorSetLayoutSupport` can grow it
  past the nominal limit. Failure mode is `size_bindings` returning
  false at startup (a count below its default because the device's
  limits are) -- a sizing failure, not a per-draw drop.
- Pink's descriptor table (`runtime/src/descriptor_table.h: grow_locked`)
  grows by doubling up to 2^31 slots and **throws `std::length_error`**
  on exhaustion -- loud failure, never a silent draw drop.
- The only "dropped" descriptor behaviour in Pink is an atomic through a
  null descriptor reading zeros (`vulkan_bindless.h:39`), a defined
  fallback, not a draw skip.
- The run-132 SOTM "descriptor mirrors 255 MB" is a memory-accounting
  category (`sotm_accounting.h: Category::DescriptorMirrors`), not a
  capped heap.

**Verdict: SKIP.** There is no capped host heap in Pink for an overflow
pool to overflow from, and no code path that silently drops draws when
descriptors exhaust. Building a 4x overflow pool would be a solution
without a problem. If a future run shows descriptor exhaustion, the
failure will be loud (throw / `size_bindings` false), and that is the
signal to revisit.

## 9. Flags added

| Flag | Default | Meaning |
|---|---|---|
| `LEONIDA_RT_SETTLE_MS` | `20000` | RT-reserve settle window (ms); 0 = kept for the run |
| `LEONIDA_TEXTURE_ROOM_PERCENT` | unset | Explicit room-line percent (50..97); overrides the formula, FG holdback still applies on top |
| `LEONIDA_FACE_HEADROOM_MB` | `128` | Face headroom inside the room line (0..512) |
| `LEONIDA_FRAMEGEN` | `0` (boot.ps1) | FG on -- budget-rule input only |
| `LEONIDA_FRAMEGEN_READY` | `0` (boot.ps1) | FG ready but off -- budget-rule input only |
| `LEONIDA_TEXTURE_FIRST_UPLOAD_MB` | `128` | First-upload allowance (0..512) |
| `LEONIDA_COMMIT_GROWTH` | on | Pagefile-growth-aware commit (0 = limit of the moment) |
| `LEONIDA_HOST_TEXTURE_SWEEP` | on | Host-side unmapped sweep (0 = card-only rule) |

Env-flag semantics follow Cluster E's `env_switch.h` when it exists
(`leonida_env_toggled` / `leonida_env_asked_for`); until it lands,
`commit_gates.h` implements the same two semantics under cluster-B-local
names and never defines the shared API. `sotm_budget.h` keeps its
existing `env_u64` readers.

## 10. Honest remainders

- **No Windows build is claimed.** `d3d12_vulkan_device.cpp` is
  Windows-only; there is no Windows toolchain on this VM. The device
  edits were verified by reading only (exact-anchor edits, regions
  re-read after editing, brace balance deltas equal). The Dell build is
  the real verification.
- **OOM observation is one site only.** The 500 ms backoff is fed by the
  `fill_unlocked` `bad_alloc` catch. Other `E_OUTOFMEMORY` sites in the
  device file (e.g. the allocation retry loop at `:7740`, arena/buffer
  creation failures) do not call `note_oom()` yet. A refused window that
  never opens is the failure mode; watch for it in the log.
- **Widest-free-range is conservative (0) at the call site** (§6).
- **Pool tier defaults are not consumed by any pool constructor yet** (§7).
- **Tuning numbers are unmeasured on the Dell**: the settle window
  (20,000 ms), the 64 MiB growth step, the 128 MiB allowance, the
  150/75 MiB FG holdbacks (from the manual's 1080p figures, not a Dell
  measurement) and the hysteresis exits (5/6 GiB) are all fork-measured
  or manual-derived, not Dell-measured. The log lines added here
  (`commit gate` refusals, `staging eviction` with ms) are the
  instruments to tune them from.
- **FG state flags are "0" in boot.ps1** until Cluster A's FG ships; the
  holdback is live-keyed but dormant.
- **The RT settle release was not observed on hardware.** The fork's
  bound stands: it did not empty the queue alone.
