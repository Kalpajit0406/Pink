# Levels on demand (#3) — design record

**Status: designed in round 3 (F2 fix), Vulkan implementation deferred to
round 4. Single source of truth for this item going forward.**

- **Owner:** the GPU-data-paths domain (Cluster C's domain). Cluster C's
  round-3 report correctly records that C did not build it in round 3;
  that report is a historical record and is left untouched. This document
  is where the item lives now.
- **Decision logic:** `runtime/src/sparse_levels.h` — pure, Vulkan-types-free,
  host-tested (`runtime/test/sparse_levels_test.cpp`, CMake target
  `sparse_levels`). **NOT consulted by any production path yet.** Nothing
  in `runtime/` calls it; any claim that levels-on-demand is live in this
  tree is false until round 4 wires it in.
- **Sources:** takeaway #3 in
  `~/workspace/gta6/VICTORY_NVIDIA_TAKEAWAYS.md` §1.3 (fork
  `crates/victory-gpu/src/tiles.rs:1-50`); deep-research report
  `~/workspace/research_notes/vulkan-sparse-residency-20261129-1507/report.md`
  (Topic 1); `docs/gpu_data_paths.md` appendix (research findings, unchanged
  except for the status note pointing here).

## 1. The problem

Run 132: **5,512 MB of textures against a 5,233 MB budget** — 279 MB over,
before anything else is counted. The fork measured (runs 188–189) that
**2.2–3.0 GB of 4.3–5.5 GB of host texture copies sat in mip levels whose
title memory was not mapped**: a title texture's host copy used to be a
committed texture, every mip level taking VRAM from the first upload.
Pink has the same shape — a fully-committed upload per texture — so the
same 2.2–3.0 GB class of waste is the prize. It is the third-ranked
takeaway and the one that directly attacks run 132's over-budget; it is
also the largest single saving in the takeaways list, larger than the
FG holdback (150 MiB) and the card-buffers cap (941 MiB) combined.

Pink's own number for this waste is **not yet measured** — see §6. The
fork's 2.2–3.0 GB is the motivation, not Pink's receipt.

## 2. The design

### 2.1 The fork's method, ported

The fork makes the host copy a *reserved* resource with every level but
no memory. A level gets tiles (`UpdateTileMappings`, on the queue) only
in a submission-time step of a list that also writes that level, so the
mapping is ahead of the copy on the queue. Which levels are held is
decided by one function at staging-fill time (`Staging::held_levels`):
levels whose title memory is mapped and lies before the next texture
placed in the texture's span. Small levels sharing tiles are committed
together. The descriptor view is built from the first held level
(`show_from`) and remade when that level changes. A shader reaching an
unmapped level reads zeros (black texture), never faults.

### 2.2 The Vulkan equivalent

- **Creation:** sparse-resident image —
  `VK_IMAGE_CREATE_SPARSE_RESIDENCY_BIT` on top of
  `VK_IMAGE_CREATE_SPARSE_BINDING_BIT`, plus the `sparseBinding`
  feature. At creation every subresource is unbound.
- **Binding:** `vkQueueBindSparse` + `VkSparseImageMemoryBind`;
  `subresource.mipLevel` selects the mip. Different mips may bind to
  different `VkDeviceMemory` allocations; `memory == VK_NULL_HANDLE`
  unbinds. Binding happens in a pre-step of the upload submission,
  before the copy — never after, never in the same step without a
  synchronisation point (§2.4).
- **held_levels:** derived from Pink's page-table mapping state (§4).
  Held = levels whose title pages are mapped, plus the mip tail (§2.5).
  The decision is `leonida::sparse_levels::decide_held_levels()`; its
  inputs are a per-level mapped mask, the mip count, the tail's first
  LOD, per-level byte sizes, and the current over-budget bytes.
- **View:** built from the first held level (`show_from`) and remade
  when `show_from` changes, mirroring the fork.
- **Pressure rule (deliberate, pinned in the header and its test):**
  memory pressure does **not** change which levels are held. Mapped
  levels are the minimum correct set; dropping one would sample an
  unbound level. Pressure only reports the shortfall the unheld levels
  do not cover, so the caller escalates — drop whole textures, lower
  the mip cap — instead of silently dropping a mapped level.

### 2.3 Committed-texture fallback (~52% of devices)

`sparseResidencyImage2D` is on ~48% of devices (gpuinfo.org,
deep-research report Topic 1.5). The fallback is a first-class path,
not an error: a device without the feature keeps today's
fully-committed uploads and simply does not get the unmapped-level
saving. The choice is `sparse_path_for_device()` in the header, driven
in round 4 by the feature query at device creation (§4). Pink must not
refuse to run on a device that lacks the feature — the Dell is the
first device to check (§6), and the fallback is what every other
device gets.

### 2.4 Bind-before-copy ordering (load-bearing)

Sparse binds are **not automatically ordered against command-buffer
execution, even within a single queue** (vkQueueBindSparse refpage).
The mapping must be ordered ahead of the copy with explicit
synchronisation — a semaphore the copy submission waits on, or a fence
the host waits on before submitting the copy. This is the same rule
that already governs Pink's sparse buffers
(`runtime/src/queue_families.h`: a family without
`VK_QUEUE_SPARSE_BINDING_BIT` cannot back a D3D12 queue that offers
reserved resources) and it complements round-2 B1 rather than
replacing it: B1 fences compute on mappings; this avoids allocating
the unmapped levels at all.

The header pins the host-side half of this rule as a state machine
(`BindGate`): `Unbound → BindSubmitted → Bound → safe-to-copy`, with
the fence signal as the only transition into `Bound`, and `copy_allowed()`
false until then. The gate is the record of the wait, not a substitute
for it: round 4 must still put the real semaphore/fence wait in the
submission. A copy submitted while the gate is in `BindSubmitted`
would be a bug this state machine exists to catch in tests.

Anecdotal cost note (NVIDIA forum, deep-research report Topic 1.5):
`vkQueueBindSparse` has been reported painfully slow on some drivers
(seconds to bind 1000 pages, cost growing with pages already bound).
Round 4 must measure bind cost on the Dell driver before binding
per-frame at volume; batching binds per submission is the design's
answer, and the Dell census (§6) decides whether it is enough.

### 2.5 Mip tail: always bound

Small mips are grouped into a per-layer mip tail (or a single tail
with `VK_SPARSE_IMAGE_FORMAT_SINGLE_MIPTAIL_BIT`), bound **only**
opaquely via `VkSparseImageOpaqueMemoryBindInfo`. The tail holds the
image metadata and must be bound before device use; metadata is bound
with `VK_SPARSE_MEMORY_BIND_METADATA_BIT`. The rule pinned in the
header: whenever the image is in use at all (any level held), the tail
is bound with it. When nothing is mapped the image is unused and
nothing is bound, tail included. `mip_tail_first_lod()` computes the
tail boundary from (extent, mip count, sparse-block shape,
`ALIGNED_MIP_SIZE` flag); with the aligned flag, any mip whose
dimensions are not integer multiples of the block shape — and all
later mips — are in the tail.

### 2.6 Block size

Sparse blocks are **64 KiB** (`VkMemoryRequirements::alignment` for
sparse images; standard shapes are all 64 KiB, e.g. 128×128×1 for
32-bit texels). Partially-used edge blocks still cost their full block
size. `kSparseBlockBytes` in the header is that constant, and it is
the granularity the round-4 binding code must allocate at.

### 2.7 Unbound reads: the conflict is preserved, not resolved

Reading an unbound level never faults. What it *returns* depends on
`VkPhysicalDeviceSparseProperties::residencyNonResidentStrict`:

- Present: reads behave as if bound to all-zero memory; writes are
  discarded.
- Absent: the sources **disagree** — Lunarg spec 1.4.321.1 says reads
  return **undefined** values; the current docs.vulkan.org spec says
  reads return **poison**. Both agree reads and writes are safe and
  cannot corrupt other resources or populated regions.

This document preserves the conflict exactly as the deep-research
report found it and does **not** resolve it. Round 4 must therefore
design as if the worst reading were true: never let a shader sample an
unbound level. The two safe practices, in order:

1. Build the sampled view from the first *bound* level (`show_from`),
   so unbound mips are never sampled.
2. Where the aliased flag is available (`sparseResidencyAliased`,
   ~32% of devices), bind a shared zeroed dummy block to unbound
   regions — one physical range backing many sparse locations.
   `dummy_block_available()` in the header records that gate. Practice
   (1) is mandatory; (2) is defence in depth where the device allows it.

### 2.8 No-mix rule with the in-place host heap (legality UNVERIFIED)

**NEVER mix sparse/tiled bindings with an in-place heap.** Tile
mappings into such a heap are refused and remove the device (fork
`inplace.rs`, Pink's Phase 2 plan, `docs/gpu_data_paths.md` §#37).
The deep-research follow-up adds that sparse bindings into
host-imported memory (`VK_EXT_external_memory_host`,
`VkImportMemoryHostPointerInfoEXT` +
`vkGetMemoryHostPointerPropertiesEXT`) are **UNVERIFIED**: no spec
statement either way was found. Do not assume sparse + in-place host
heap can mix. The no-mix rule **stands** regardless, and levels-on-demand
must allocate its sparse backing from ordinary device-local memory,
never from the in-place heap. If round 4 ever wants to revisit this, it
needs a spec citation first, not a test run.

## 3. What is built (round 3) and what is not (round 4)

Built, host-tested, and the only code this fix adds:

- `runtime/src/sparse_levels.h` — mip-tail grouping
  (`mip_tail_first_lod`), the `held_levels` decision
  (`decide_held_levels`, including the pressure-shortfall rule), the
  bind-ordering gate (`BindGate`), and the device-capability decision
  (`sparse_path_for_device`, `dummy_block_available`). No Vulkan types,
  no queue, no image, no memory. No budget constant added or raised.
- `runtime/test/sparse_levels_test.cpp` (+ CMake target
  `sparse_levels`) — every function in the header is exercised,
  including the hand-pinned 1024×1024 RGBA8 byte table
  (total 5,592,404 bytes; held 5,526,868 / unheld 65,536 for levels
  0–2 mapped), the pressure shortfall, the nothing-mapped case, and
  every illegal `BindGate` transition.

Explicitly NOT built — round 4, with the Dell preconditions in §6:

- No sparse-resident image is created anywhere in the tree.
- No `vkQueueBindSparse` call, no `VkSparseImageMemoryBind`, no bind
  semaphore/fence wiring.
- No per-level mapped query over the page table (the input
  `decide_held_levels` needs does not exist yet — §4).
- No view rebuilt from `show_from`, no `held_levels` consultation at
  staging-fill time.
- No feature query for `sparseResidencyImage2D` at device creation.
- No unmapped-level census (§6) — the round-3 census measures
  write-back volume by kind, not unmapped mip levels (see the
  correction in §6).

## 4. Integration points (where round 4 consults the decision)

Named files and functions, grounded in what Pink actually has. Round 4
touches the texture upload / tiled-mapping path — the exact path behind
the run 129–132 device-loss crashes — which is why this fix wires
nothing (§5).

| Step | Location | What round 4 does there |
| --- | --- | --- |
| Per-texture mip layout | `runtime/shims/d3d12_vulkan_device.cpp`, `DeviceState::register_title_texture()` (~16142) | Record extent, mip count, and the per-level title-page ranges, so a mapped mask can be computed per texture. |
| **The consultation point** | `runtime/shims/d3d12_vulkan_device.cpp`, `DeviceState::refresh_title_textures()` (~16202) | At staging-fill time, per texture: build the mapped mask, call `decide_held_levels()`, bind only held levels, copy only held levels. This is the fork's `Staging::held_levels` call site, mapped onto Pink. |
| View from `show_from` | `runtime/shims/d3d12_vulkan_device.cpp`, `DeviceState::write_placed_texture_view()` (~16058) | Build the sampled view from the first held level; remake it when `show_from` changes. |
| Mapped-level source | `runtime/src/sotm_page_table.h`, `PageTable` / `PageState` | Title pages present = `HostOnly` / `BothClean` / `BothDirty`; host copy gone = `DeviceOnly` / `EvictedRestreamable` (`is_device_only()`, `set_range()`). Round 4 adds a per-level "mapped" query over a level's title-page range — no such query exists today. |
| Sparse image + binds | `runtime/src/vulkan_backend.h`, `SparseResource` (~1073, `mapped` map of `TileMapping`), `add_sparse_resource()` (~1452), `copy_tile_mappings()` (~2744) | Sparse-resident images are created and bound here, alongside the existing reserved-buffer plumbing. The new bind step must precede the copy in the same submission, with the §2.4 wait. `copy_tile_mappings()` is the existing `CopyTileMappings` path whose bind ordering the new step must respect. |
| Bind queue | `runtime/src/queue_families.h`, `sparse_capable_queue_families()` | The queue passed to `vkQueueBindSparse` must carry `VK_QUEUE_SPARSE_BINDING_BIT`; the existing helper already falls back to the graphics family for sparse-capable work. |
| Feature enablement | `runtime/shims/d3d12_vulkan_device.cpp` device creation (~23350) | Request `sparseBinding` + `sparseResidencyImage2D` alongside the already-requested `sparseResidencyBuffer` / `sparseResidencyAliased` (buffer features only today); log the result — it is the §6 precondition (1) receipt. |
| D3D12 entry points | `runtime/shims/d3d12_com.cpp`, `UpdateTileMappings` (~2563) / `CopyTileMappings` (~2578) | Reserved-texture tile mappings arrive here today and are refused with "sparse residency unavailable"; round 4 decides what they do once sparse images exist. |
| Census pattern | `runtime/src/texback_census.h`, `Census` | Per-kind reporting pattern to reuse for the §6 unmapped-level census; `DeviceState::note_title_write()` (~3213) is the existing hook point the census hangs off. |

## 5. Why the Vulkan wiring is deferred to round 4

Two reasons, both hard:

1. **Crash-path risk.** The wiring touches the texture upload /
   tiled-mapping path — the exact path that caused the run 129–132
   device-loss crashes. Shipping Vulkan-backend code into that path
   that cannot be compiled here (no Vulkan headers on this VM) and
   cannot be run here (no GPU) would trade a documented design for an
   unverified crash-path change. A wrong bind — an unbound level
   sampled, a copy submitted ahead of its bind, a tail left unbound —
   removes the device exactly the way the run 129–132 bugs did.
2. **No verification surface here.** No Vulkan headers, no GPU, no
   Windows toolchain on this VM. The only verifiable artefact is the
   pure decision logic, which is what this fix pins in code and tests.
   The Vulkan half needs the Dell (headers, driver, device) and the
   §6 preconditions first.

This is the honest scoping the review asked for: owned, designed, and
pinned in testable code — not dressed up as built.

## 6. Dell preconditions for round-4 implementation

Round 4 must have all four before it writes the wiring:

1. **Feature receipt.** Verify `sparseResidencyImage2D` on the RTX 3050
   (log the physical-device feature query at device creation). If it
   is absent, round 4 builds the fallback path only and the saving does
   not apply on the Dell — that outcome must be recorded, not worked
   around.
2. **Unmapped-level census, per texture class.** Measure, on a Dell
   run, how many bytes sit in unmapped levels per texture class
   (format/size bucket), so round 4 knows whether Pink's waste matches
   the fork's 2.2–3.0 GB and which classes to convert first.
   **Correction to the F2 brief:** the round-3 census hooks do *not*
   already measure this. `runtime/src/texback_census.h` (`Census`,
   fed from `DeviceState::note_title_write()` /
   `write_back_titles()`) measures GPU→CPU write-back volume by kind
   (ranges, bytes, distinct textures). It has no per-mip-level input
   and no mapping-state input. The unmapped-level census is a round-4
   hook at `refresh_title_textures()`, consulting the page table per
   level and reporting per class in the texback census's pattern. Do
   not cite the round-3 census as the unmapped-level receipt.
3. **Sparse requirements per title format.** For each format the title
   uses, read `vkGetImageSparseMemoryRequirements` on the Dell:
   `imageMipTailFirstLod` / `Size` / `Offset` / `Stride`, the
   `SINGLE_MIPTAIL` / `ALIGNED_MIP_SIZE` flags, and the 64 KiB block
   granularity. The header's tail computation must agree with the
   driver's numbers before any bind is issued.
4. **Bind-cost measurement.** Time `vkQueueBindSparse` on the Dell
   driver at the binding volume round 4 plans (per-submission batching).
   If the anecdotal slow-bind behaviour reproduces, round 4 must batch
   harder or stage binds across frames — it must not discover the cost
   in a world-load run.

## 7. Budget

HARD, unchanged: 6 GB VRAM / 24 GB RAM, 5,233 MB effective. Nothing in
this fix raises any budget constant or adds one. The saving is
structural — VRAM never allocated for unheld levels — and is bounded
above by the §6 census, not by any number in this document.

## 8. Docs reconciliation (F2)

The review found the docs disagreeing about this item. Resolved:

- This document is the **single source of truth** going forward.
- `docs/gpu_data_paths.md` (appendix) now carries a status note
  pointing here: owned by the GPU-data-paths domain, designed in round
  3, Vulkan implementation deferred to round 4 pending the Dell census.
  Its research content (bind sync, undefined-vs-poison, mip tail, 48%
  fallback, no-mix rule) is unchanged.
- `research/cluster_C_report.md` is **left untouched**: it is the
  historical record of what Cluster C did in round 3, and its
  "levels-on-demand (#3) is NOT this cluster's item" was correct for
  round 3 — C recorded the research for the owning cluster. Editing
  history to match the new ownership would falsify the record.
