# GPU-side data paths (round 3, cluster C)

Status: host-verified only. All five unit tests pass on Linux (g++, no GPU,
no Vulkan device, no game). The GLSL kernel and the Windows-only call sites
were not compiled on this VM (no glslangValidator, no Windows toolchain) —
the Dell build is the real verification. Nothing here raises any budget
constant, vendors any DLL, or touches `sotm_budget.h`.

Fork evidence throughout is trustno1-coder/VIctory-NVIDIA, HEAD
`829188e969ff` (GPL-3.0), under `~/workspace/gta6/fork_victory_nvidia/tree/`
in the workspace. The full item list is
`~/workspace/gta6/VICTORY_NVIDIA_TAKEAWAYS.md` (#4, #6, #9, #10, #21, #27,
#28, #29, #37). The cluster report is
`~/workspace/pink_impl_mirror3/research/cluster_C_report.md`.

Env flags (all in `scripts/windows-boot/boot.ps1`, delimited block
`# --- round3 cluster C ---`):

| Flag | Default | Meaning |
| ---- | ------- | ------- |
| `LEONIDA_CARD_BUFFERS` | `0` | Card-side buffers: OFF until a Dell run proves the compare path |
| `LEONIDA_CARD_BUFFERS_VERIFY` | `0` | `=1`: cross-check the GPU compare against the CPU compare |
| `LEONIDA_GPU_RO_CHECK` | `0` | `=1`: RO census (expect 0 warnings); clipping stays OFF |
| `LEONIDA_INDIRECT_BATCH` | `0` | `0` (default) = per-call clamp as today; `1` = MODE 1 batching (replay wiring not built yet) |
| `LEONIDA_INDIRECT_QUIET_WAITS` | `0` | `=1`: skip a full wait when nothing wrote since the last one |
| `LEONIDA_UPLOAD_AHEAD` | `0` | `=1`: picker runs (log-only; transfer-queue submit not built yet) |
| `LEONIDA_TEXBACK_CENSUS` | `0` | `=1`: GPU→CPU write-back flow census for the texback decision |
| `LEONIDA_WC_MEASURE` | `1` | WC copy-back volume measurement (counters + a log line only) |

All booleans go through the Cluster E shared API
(`runtime/src/env_switch.h`: `leonida_env_toggled` / `leonida_env_asked_for`,
values cached, read once). `LEONIDA_INDIRECT_BATCH` is the one exception:
it is a numeric mode (0/1/2/3), parsed with `getenv`/`strtoul` in
`runtime/src/indirect_clamp.h`. The numeric card-limit overrides
`LEONIDA_CARD_BUFFERS_MIN_MB` / `LEONIDA_CARD_BUFFERS_MB` are likewise numeric, not boolean.

## #4 Card-side buffers + GPU 64 KiB hash compare

Fork: `crates/victory-gpu/src/shadow.rs:200-310` (`cards()`,
`card_before`/`card_back`/`card_merge`); thresholds in
`default_card_limits_mb` + `resolve_card_limits` at `:290-355`. Measured on
an RTX 4070 SUPER: the six heaviest compute passes 42/32/27/22/19/19 ms →
0.19/0.25/0.41 ms; gameplay 21–25 fps (was ~3 fps). Pink's round-1
shadow-keep does a CPU per-256-byte compare plus CPU-side shadow copies —
this is its direct GPU-side replacement.

Design (what is built):

- `runtime/src/card_buffers.h` — the whole bookkeeping layer.
  - Thresholds: `default_card_limits_mb` / `resolve_card_limits`
    (`:263-341`), ported exactly from the fork. Budget unknown → (512 KiB,
    512 MiB); budget ≤12 GiB → (512 KiB, clamp(18% of budget, 512, 2048)
    MiB); 12–20 GiB → (1, 2048) MiB; ≥20 GiB → (1, min(budget/4, 8192))
    MiB. On Pink's 5,233 MiB effective budget that is (512 KiB, ~942 MiB
    max). The budget comes from the governor's VRAM probe: the singleton in
    `runtime/shims/d3d12_vulkan_device.cpp:2468` reads
    `LEONIDA_MAX_VRAM_MB` as MiB (matching `sotm_budget.h`'s `<< 20`
    treatment) and falls back to (512 KiB, 512 MiB) when the probe has not
    published a value. The "5,233 MB" figure is used as 5,233 MiB for the
    18% rule.
  - Hash: `piece_hash_basis` (`:253`), four 32-bit FNV-1a lanes, one per
    quarter of a 64 KiB piece — 16 bytes per piece, stored on the card, the
    same function in the GLSL kernel, the C++ mirror, and this header.
  - `CardRegistry` (`:345`): `try_card` (size gate + cap accounting),
    `note_declared_write` (dirty ranges + per-piece dirty counts, fed from
    `note_title_write` at `d3d12_vulkan_device.cpp:3223`), `store_hashes` /
    `compare_and_flag` (mode 0/1 bookkeeping), verify-mismatch accounting,
    `summary`.
  - `ranges::IntervalSet` (`:60-160`): the interval math shared by the card
    registry and the RO registry below.
- `runtime/src/card_hash_compare.comp` (92 lines) — the compute kernel:
  modes 0 (store hashes) / 1 (compare + flag changed pieces), 1D dispatch,
  local size 64, one work-item per 64 KiB piece, four FNV-1a lanes.
  Build-time SPIR-V target `card_hash_compare_spv` in
  `runtime/CMakeLists.txt` (delimited block), same pattern as
  `dstorage_decode_spv` (`glslangValidator -V --target-env vulkan1.2`),
  opt-in, NOT part of the default build. No checked-in `_spv.h`.
- `runtime/src/card_hash_compare_mirror.h` (78 lines) — the host mirror
  (`hash_piece_mirror`, byte-at-a-time `hash_piece_reference`,
  `hash_compare_mirror` store/compare). Little-endian layout assumed
  (title memory is LE; Vulkan buffer uints are LE).
- Wiring that IS live: `note_title_write` feeds dirty ranges + counts from
  the first run, so the registry's dirty accounting is real even while the
  card side is off. The summaries print on the existing throttled
  `write_back_titles` log (first 4 calls, then powers of 2) at
  `d3d12_vulkan_device.cpp:3377`.

What is NOT built (honest remainder): the GPU dispatch — pipeline creation
from the compiled `.spv` and recording the dispatch alongside
`heap_gpu->queue_copy` in `gpu_copy_shadow` needs backend plumbing in
`vulkan_backend.h`, which is outside this cluster's files. Nothing consumes
the `.spv` yet. The fetch-merge path (copy only the flagged pieces back
after the compare) is designed in `card_buffers.h` but has no dispatch to
run it. Card-side compare is OFF by default (`LEONIDA_CARD_BUFFERS=0`)
until a Dell run proves it: the compare path changes correctness-critical
shadow behaviour. `LEONIDA_CARD_BUFFERS_VERIFY=1` is the verification mode
that cross-checks GPU vs CPU compare and reports mismatches — it needs the
dispatch too.

Sparse-residency note (from the deep-research report, see the appendix):
card buffers are committed device-local memory, NOT sparse. If a future
variant binds sparse pages for the card side, the binds must be ordered
ahead of the copy with an explicit semaphore/fence — binds are NOT
auto-ordered against command execution, even within a single queue.

## #6 RO tracking + CHECK verification mode — CLIPPING STAYS OFF

Fork: `crates/victory-hle/src/modules/xmem.rs:77-130`
(`PAGE_GRAPHICS_*` constants, `classify_gpu_protection`,
`note_gpu_protection`); verification mode `VICTORY_GPU_RO_CHECK=1`
(`host.rs:3677-3701`, `shadow.rs:5553-5572`); clipping
(`shadow.rs:5348-5390`, `writable_subranges` at `:3765`). Measured:
+16.1% median FPS, −69 to −94% flight waits. The cause was a 174 MiB heap
with a 27 MiB RO prefix declared wholly writable.

Pink's gap was real: Pink parsed the `PAGE_GRAPHICS_*` bits
(`runtime/shims/xmem.cpp:327`) and then DROPPED them (`:2328`, "Not done:
whether…"). What is built:

- Classification + range math in `runtime/src/card_buffers.h`,
  namespace `leonida::gpu_ro` (`:180-236`): `classify_gpu_protection`
  (RO if the RO bit is set and no RW bit; Clear if the RW bit is set or no
  GPU bits; Keep for NOACCESS alone — the fork's exact rule),
  `clip_writable` (exists, is never called by shipped code — see below),
  `gpu_ro_check_enabled` (`LEONIDA_GPU_RO_CHECK`, asked-for semantics),
  and the live-registry declarations (`record_range` / `remove_range` /
  `overlap_bytes`).
- The registry itself in `runtime/shims/xmem.cpp:338` (mutex-guarded
  `IntervalSet`, 4 KiB page alignment at record time). Recorded at both
  allocation sites — `XMemVirtualAlloc` (`:852`) and `TitleVirtualAlloc`
  (`:2393`) — and removed on release in `title_free_impl` (`:2538`).
  Re-commit of a range clears the old record first (the fork's rule);
  NOACCESS alone keeps the old record (the fork's rule).
- CHECK mode: `note_title_write` (`d3d12_vulkan_device.cpp:3223`) asks the
  registry for the RO overlap of every declared write and logs it
  (throttled: first 16, then powers of 2). Expect 0 warnings — this is the
  Dell RO census instrument. The merge side in `write_back_titles`
  (`:3310`) logs the same check for the ranges actually copied back.
- `runtime/test/gpu_ro_test.cpp` covers the registry behaviour including
  the fork's 174 MiB / 27 MiB RO-prefix case, re-commit clearing, NOACCESS
  keeping, and release removing.

CLIPPING STAYS OFF. `clip_writable` is built and tested but no shipped
code calls it. It stays gated OFF pending the Dell RO census: clipping a
range the title genuinely writes would corrupt it. Say so in the code
comments — it is said there, here, and in the cluster report.

## #9 Indirect clamp batching + quiet waits (MODE 1 ONLY)

Fork: `crates/victory-gpu/src/draw.rs:507-574` (`batches()`,
`quiet_waits()`), `crates/victory-gpu/src/indirect.rs` (batch semantics,
budget 2^27). A replayed frame had 4,809 indirect executions, 2,355
clamps, each a dispatch between two full waits; batching took 84.6 ms →
75.3 ms.

What is built: `runtime/src/indirect_clamp.h` (241 lines) — the MODE 1
`Batcher` state machine (one clamp pass opens at the first execution after
a point where arguments may have changed; all executions up to the next
such point read from it) plus the `QuietWaits` tracker (a full wait is
skipped when nothing that writes was recorded since the last one; the
first wait in each list is always kept). `batch_mode()` parses
`LEONIDA_INDIRECT_BATCH`: 0 = per-call clamp as today (the default until
the replay wiring lands), 1 = MODE 1,
2/3 = fall back to 1 with a loud log. Quiet waits default OFF
(`LEONIDA_INDIRECT_QUIET_WAITS=1` to enable).

What is NOT built: the replay wiring. The four prepare/emit sites live in
`runtime/src/vulkan_replay.h` (`:4320-4330`, `:4527-4548`, `:5514`, `:5710`),
which is outside this cluster's files. The integration point for the
coordinator: at each site, replace the per-execution clamp dispatch with
`Batcher::execution_recorded` / `change_point_reached` calls and emit one
clamp pass per open batch; gate the full `vkCmdPipelineBarrier` drains
behind `QuietWaits::should_wait`. Modes 2/3 are documented future work
only — they depend on knowing all title wait paths, which is not
established.

## #10 Upload-ahead on a dedicated copy queue

Fork: `crates/victory-gpu/src/texture/ahead.rs:1-50` (`MOST`, `BATCH`,
`on()`), 480 lines. First uploads of textures picked by index, before any
frame needs them: a texture made in the last second, in the common state,
never asked for an upload before, is read, detiled and copied by worker
threads on a copy queue of its own. Caps: 96 MiB of title memory in flight
at most, 16 MiB / 64 textures per submission; past the cap, uploads go into
the lists as before.

What is built: `runtime/src/upload_ahead.h` (197 lines) — `Caps` (96 MiB
in flight / 16 MiB + 64 textures per submission, env-overridable),
`Picker` (freshness window 1000 ms, never-asked rule, batch + in-flight
caps, `note_finished`). Wiring that IS live:

- `TitleTexture::created_ms` — steady-clock milliseconds at registration,
  set in `register_title_texture` (`d3d12_vulkan_device.cpp:14154`,
  `:16146`).
- The picker runs in `refresh_title_textures` (`:16236`), after
  `++stats.passes`, over a snapshot of the registry (mutex held, `!gpu_written
  && layout_known && fills == 0`). The fork's "common state" gate maps to
  Pink's `!gpu_written` (CPU-filled textures); `layout_known` and
  `fills == 0` are Pink's extra gates (a texture whose layout is unknown or
  already filled has nothing to gain from a speculative first upload).
  Picks are LOG-ONLY (throttled: first 8, then powers of 2) — no upload is
  issued — so the Dell run can measure pick rate and cap pressure first.
- `queue_title_fill` (`:16784`) marks `note_upload_asked` when the normal
  path asks for the upload, so a texture the normal path already asked for
  is never picked again.

What is NOT built: the speculative transfer-queue submit. It needs a
transfer command pool + queue handle plumbed through `vulkan_backend.h`
(Pink's `queue_families.h` already picks a transfer-only family when one
exists), which is outside this cluster's files. Vulkan transfer-queue
model, per the docs.vulkan.org transfer-queues tutorial
(<https://docs.vulkan.org/tutorial/latest/Synchronization/Transfer_Queues_Streaming/02_non_blocking_uploads.html>)
and queues guide (<https://docs.vulkan.org/guide/latest/queues.html>): a
transfer-only family (TRANSFER without GRAPHICS/COMPUTE) is a DMA engine;
work on it needs an explicit handoff (semaphore/fence) before the texture
is sampled, and the descriptor is shown only once the transfer fence
signals.

## #21 Landing parallelization — CHECK FAILED, SKIPPED

Fork: `crates/victory-gpu/src/land.rs:1-50`. What shaders wrote goes back
into title memory on a thread pool; each piece merged in one pass (compared
32 bytes at a time, title memory read only where it differs); pieces in the
same 64 KiB of title memory stay in one job in order; a landing finishes
whole before the title is told anything; `VICTORY_LAND_BESIDE` writes
through the layer's own view of the same pages (no protection changes, no
guard faults). The relay land step was 58–60 ms of a 104 ms frame.

The check: Pink HAS a merge-back step — `write_back_titles` →
`ShadowPages::write_back` (`d3d12_vulkan_device.cpp:3202`, `:424`) — but
NOT the same shape. Pink's step is a whole-range memcpy per 4 KiB
page-group with NO per-piece compare, NO guard fault per page, and volume
capped by `kTitleWriteBackRanges` / `kTitleWriteBackBytes`. VIctory's
bottleneck (per-piece compare + guard faults, 58–60 ms) does not exist in
Pink's shape, so thread-pool parallelization and the beside-write have
nothing to parallelize. NO `runtime/src/landing.*` file was created (the
brief allows this: "only if the #21 check passes"), no thread pool, no
beside-write. If a future census shows the whole-range memcpy itself is
hot, revisit — with numbers, not by analogy.

## #27 Texback — DO NOT build the read-back path; census hook built

Fork: `crates/victory-gpu/src/texback.rs:1-60` (pooled readback buffers,
64 MiB cap; fixed boats sinking — ocean 256×256 height/displacement maps
the title's CPU samples were never brought back). Found via
`VICTORY_READ_WATCH`: ~30 title reads of the two kinds. Pink has no
GPU→CPU texture read-back path (only compute-input probes). The read-back
path was NOT built.

What is built: `runtime/src/texback_census.h` (134 lines) — `Census`
(per-kind ranges/bytes/distinct textures, `summary`, `report_table`).
Wired into `write_back_titles` (`d3d12_vulkan_device.cpp:3310`): for each
finished range, under a `try_lock` on `title_texture_mutex` plus a
`!t_in_title_textures` guard (the submission path holds no such lock, so
the census must never block it), every overlapping registered title
texture is counted under its kind string `<width>x<height>f<format>`
(`desc[1]xdesc[2]fdesc[5]`; `ResourceDesc` field order is dimension,
width, height, depth, mips, format) when `layout_known`.

How to run it: set `LEONIDA_TEXBACK_CENSUS=1` (default off) and run a
session that reaches the world (boats/ocean are the fork's case; any
shader-written texture the title samples on CPU is the general case). The
summary prints on the throttled `write_back_titles` log. What it decides:
whether a texback read-back path is ever built — if no kind shows
sustained flow, it is not.

Honest limit: the census measures FLOW that would need a read-back (a
GPU→CPU write-back overlapping a registered title texture), NOT a proven
CPU read. Proving the title reads the texture on CPU needs the
guard-based read-watch (a fault-handler hook in `physical_page_fault`),
which is documented follow-up, not built.

## #28 WC no-back — DO NOT build the rule; measurement built

Fork: `crates/victory-gpu/src/shadow.rs:3801-3847` (`wc_no_back`, floor
1 MiB; measured 36 MB/frame of copy-back saved of ~360 MB/frame of WC
writes). Risks stated in the fork's code: title CPU reads stale bytes,
mixed pages lose shader bytes, small results read back went stale and
cutscenes went near-black. The rule was NOT built.

What is built: `runtime/src/wc_measure.h` (141 lines) — `Measure`
(`note_range`, `refresh_end`, `summary`). Per refresh it counts declared
write-back ranges, WC vs non-WC (VirtualQuery `PAGE_WRITECOMBINE` at the
hook), size buckets (≤64K, ≤256K, ≤1M, ≤16M, >16M), and the ≥1 MiB floor
share. Wired into `write_back_titles` (`d3d12_vulkan_device.cpp:3310`):
every finished range is classified; the summary prints on the throttled
log. Default ON (`LEONIDA_WC_MEASURE=1`) — it only counts and logs.

How to run it: it is on by default; run any session and read the
`[rt] wc:` line. Decision rule for the report: build `wc_no_back` only if
WC copy-back is a large share of the total AND concentrated in ≥1 MiB
ranges (the fork's shape). If the volume is small, or spread across small
ranges, the rule is not worth its stale-read risk.

Naming note: the unit is one `write_back_titles` call per refresh
(one submission's worth), NOT a rendered frame — the API says `refresh`,
not `frame`. The summary's WC-share % is over declared ranges offered to
the copy-back, not post-filter bytes; the existing `written` total in the
same log line is the actual memcpy volume.

## #29 WC_BAR — DEFER, document only

Fork: `crates/victory-gpu/src/shadow.rs:3853-3900` (single-sided
GPU_UPLOAD heap; off by default, NO result recorded). Needs ReBAR verified
on the Dell (mobile RTX 3050 — unconfirmed) and bus-bench numbers first.
No code was written.

Design note (Vulkan equivalent): a `DEVICE_LOCAL | HOST_VISIBLE` heap
(ideally `HOST_COHERENT` as well, or explicit flushes) holding
write-only data — mapped card memory CPU writes run ~32 GB/s but CPU
reads run ~0.09 GB/s, so only data the CPU never reads back belongs there
(shader inputs, upload staging that the GPU consumes once). The fork's
measured asymmetry is the whole design constraint: put anything the CPU
re-reads on this heap and it becomes slower than system RAM. Before
building: confirm ReBAR is enabled on the Dell (check the BAR size the
driver reports for the RTX 3050), then bench the mapped-write bandwidth;
if ReBAR is off or the bench does not show the write-side win, do not
build it.

## #37 In-place heap rules — docs only, no code

Fork: `crates/victory-gpu/src/inplace.rs:1-45`. The method is already in
Pink's Phase 2 plan (`~/workspace/gta6/PINK_MEMORY_PLAN.md`) — it is not
re-listed here. The two safety rules, folded into the plan as an addendum
and mirrored here:

1. NEVER mix sparse/tiled bindings with an in-place heap. Tile mappings
   into such a heap are refused and REMOVE THE DEVICE. The no-mix rule
   stands — and the deep-research follow-up adds that sparse bindings into
   host-imported memory (`VK_EXT_external_memory_host`) are UNVERIFIED
   (no spec statement either way was found): do NOT assume sparse +
   in-place host heap can mix.
2. Prefer the section-based opening (`OpenExistingHeapFromFileMapping`,
   locks nothing: 256 MiB in 0.2 ms) over the address-based one
   (`OpenExistingHeapFromAddress`, locks every page: 256 MiB in 70 ms +
   256 MB working set). While a heap stands, the title cannot
   decommit/release/protect those pages.

No code.

## Appendix: Vulkan sparse residency (deep-research findings, 2026-11-29)

Source: `~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md`
(Topic 1 + Sources; verified live against the Vulkan spec/refpages unless
marked). Where it conflicts with the brief, the research wins. Levels-on-demand
(#3) is NOT this cluster's item — this appendix records the findings as
they bear on #4 (card buffers) and #37 (in-place heaps), and points the
owning cluster at the research.

Status (F2 fix, round 3): levels-on-demand (#3) is owned by the GPU-data-paths
domain (Cluster C's domain), designed in round 3, and its Vulkan-backend
implementation is deferred to round 4 pending the Dell census.
`docs/levels_on_demand_design.md` is the single source of truth going
forward; the decision logic round 4 will wire in lives in
`runtime/src/sparse_levels.h` (host-tested; NOT consulted by any production
path yet). Cluster C's round-3 report correctly records that C did not build
it in round 3 — that historical record is left untouched.

1. Sparse residency IS the designed mechanism for on-demand mip commit.
   Creation: `VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT` on top of
   `VK_IMAGE_CREATE_SPARSE_BINDING_BIT` (plus the `sparseBinding`
   feature). Binding: `vkQueueBindSparse` + `VkSparseImageMemoryBind`,
   `subresource.mipLevel` selects the mip. Different mips CAN bind to
   different `VkDeviceMemory`; mips CAN be left unbound (all unbound at
   creation); `memory == VK_NULL_HANDLE` unbinds.
2. Binds are NOT auto-ordered against command execution — semaphore/fence
   required. This is load-bearing for levels-on-demand: the mapping must
   be ordered ahead of the copy on the queue with explicit synchronization,
   even within a single queue. Any future sparse card buffer must be
   designed with this bind/commit step.
3. Unbound reads: no fault. If `residencyNonResidentStrict` is present:
   reads as-if-zero, writes discarded. If absent, the wording CONFLICTS —
   Lunarg spec 1.4.321.1 says "undefined", current docs.vulkan.org says
   "poison". The conflict is preserved here, not resolved; both agree
   reads/writes are safe and cannot corrupt other resources. Safe
   practice: bind a shared zeroed dummy block to unbound regions (possible
   with the aliased flag) or ensure sampled views start at the first bound
   mip; the mip-tail and metadata must always be bound before use.
4. Requirements: `vkGetImageSparseMemoryRequirements` returns
   `VkSparseImageMemoryRequirements`
   (`imageMipTailFirstLod/Size/Offset/Stride`). Small mips are grouped
   into a per-layer mip tail (or a single tail with
   `VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT`), bound ONLY opaquely via
   `VkSparseImageOpaqueMemoryBindInfo`. Sparse blocks are 64 KiB.
   Metadata is bound with `VK_SPARSE_MEMORY_BIND_METADATA_BIT`.
5. Practical: `sparseResidencyImage2D` is on ~48% of devices (gpuinfo.org)
   — design levels-on-demand WITH a fallback path for non-supporting
   hardware (committed-texture fallback). Anecdotal NVIDIA-forum reports
   of slow `vkQueueBindSparse` (driver-specific) — note it.
6. UNVERIFIED — sparse bindings into host-imported memory
   (`VK_EXT_external_memory_host`) are allowed or not: no spec statement
   either way was found. Do NOT assume sparse + in-place host heap can
   mix. The no-mix rule from #37 STANDS. (Import itself:
   `VkImportMemoryHostPointerInfoEXT` +
   `vkGetMemoryHostPointerPropertiesEXT`, alignment
   `minImportedHostPointerAlignment`, typically 4 KiB.)

External sources for the load-bearing facts:

- <https://docs.vulkan.org/guide/latest/sparse_resources.html>
- <https://docs.vulkan.org/tutorial/latest/Synchronization/Transfer_Queues_Streaming/02_non_blocking_uploads.html>
- <https://docs.vulkan.org/guide/latest/queues.html>
- <https://www.asawicki.info/news_1698_vulkan_sparse_binding_-_a_quick_overview>
- <https://vkdoc.net/chapters/sparsememory>

## Honest remainders

- Card-side compare: bookkeeping + kernel + mirror built; GPU dispatch,
  pipeline creation and the fetch-merge path NOT built (needs
  `vulkan_backend.h` plumbing). OFF by default pending a Dell run.
- RO clipping: built, tested, never called. Stays OFF pending the Dell RO
  census.
- Indirect batching: MODE 1 logic built and tested; replay wiring NOT
  built (`vulkan_replay.h` is outside this cluster's files). Modes 2/3
  are future work.
- Upload-ahead: picker built and wired log-only; the transfer-queue
  submit NOT built (needs a transfer command pool + queue handle).
- Landing: skipped, with evidence (#21 above). Texback read-back path:
  not built by design; census hook built. WC no-back rule: not built by
  design; measurement built. WC_BAR: deferred, design note only.
  In-place heaps: docs only.
- The GLSL kernel was not compiled on this VM (no glslangValidator);
  its syntax is Dell-verified, same as round 2. The Windows-only call
  sites were not compiled here either.
- `LEONIDA_MAX_VRAM_MB` is treated as MiB (matching `sotm_budget.h`'s
  `<< 20`); the "5,233 MB" budget figure is used as 5,233 MiB for the 18%
  rule. If the probe ever publishes bytes instead, the threshold math
  moves by 1,024× — the singleton's comment says so.
- The `env_switch.h` the headers include is Cluster E's; it landed in
  the tree during this round (`runtime/src/env_switch.h`) and the unit
  tests were re-run against it (all pass). The test-only stub at
  `/tmp/cluster_c_env_stub/env_switch.h` must never be copied into the
  tree.
