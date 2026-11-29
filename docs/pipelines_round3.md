# Pipelines, round 3 (cluster D)

One combined doc for the round-3 pipeline work: worker scheduling (#16),
compile memory admission (#17), the shader skip-list (#7), the shader-cache
key audit (#18), DirectStorage weighted round-robin (#19), and offline warm /
fingerprint / bad-list (#20). FSR 3 frame generation (#8) has its own doc,
`docs/fsr_fg.md`. Fork evidence throughout is trustno1-coder/VIctory-NVIDIA,
HEAD `829188e969ff`.

## 1. Pipeline worker scheduling (#16)

Fork: `crates/victory-gpu/src/pipeline/make.rs:1594-1730`
(`worker_count_for`, `workers()`, `boost`, saver), `crates/victory-gpu/src/cores.rs:336-352`
(`keep_off_the_frames_cores`, `hold_long_on_fast_cores`).
Code: `runtime/src/pipeline_workers.h`.

### Worker count

`pipeline_worker_count(asked, logical, limited_ram)`: two thirds of the logical
processors, clamped 2..16; on limited RAM (<= 32 GiB of host RAM — the Dell's
24 GiB counts) three quarters clamped 2..8; `LEONIDA_PIPELINE_WORKERS`
overrides (1..64). This is a NEW function: `pipeline_threads()` is unchanged
(its behavior is pinned by `runtime/test/pipeline_workers_test.cpp`). The call
site (`d3d12_vulkan_device.cpp:14952`) switches to the fork formula at merge
time. **On the Dell the count does NOT change**: limited RAM applies, so the
formula gives 16*3/4 = 12 clamped to 8, the same 8 `pipeline_threads()` gives.
The 10 (16*2/3) applies only to an unlimited 16-core host. `limited_ram` is
computed by the call site from host RAM.

### Priority: below the title, boosted while a draw waits

General workers run at `THREAD_PRIORITY_BELOW_NORMAL` — below the title's own
threads (loading, recording, streaming). While a draw waits on a pipeline
(`run_waited()`), the workers are boosted to `THREAD_PRIORITY_NORMAL` for that
job and restored after it, set at every pipeline since a waiting draw may have
raised the thread during the last one. The boost is the fork's `boost`
(make.rs:884); Pink's `DriverTurn` (`d3d12_pipeline_compile.h:172-189`) already
boosts compile workers to normal while holding the submit gate — the two
mechanisms overlap on the submit path, and the merge should check they do not
double-boost the same thread.

### CPU sets: off the frame cores, slow pipelines on the fast cores

- `PipelineWorkers::set_non_frame_cpu_sets()` — the sets the frame threads are
  NOT on. Workers apply them at start via `SetThreadSelectedCpuSets` (fork
  `keep_off_the_frames_cores`). **Dormant until a caller supplies the sets**:
  Pink has no frame-core placement yet (no `cores.rs` equivalent), so the
  mechanism is implemented and the call shape is tested, not the placement.
- Slow list: `note_compile_ms(key, ms)` records a pipeline key that took >= 10 s
  (`kSlowMs`); `run_with_keys()` holds a job whose key is on the list on the
  fast cores while it compiles (`set_fast_cpu_sets()` + `hold_on_fast_cores`,
  fork `hold_long_on_fast_cores`). `LEONIDA_PIPELINE_FAST_CORES=n` gives the
  first fast logical processor; `fast_cpu_sets_from(n)` enumerates the set ids
  >= n via `GetSystemCpuSetInformation` (Windows-only; empty elsewhere).
- The call site that knows a compile's wall time (the build sites in
  `d3d12_vulkan_device.cpp`) must call `note_compile_ms()` — the pool cannot
  time its own jobs.

### Screens workers

`PipelineWorkers(threads, screens)`: dedicated workers for pipelines a draw
waits on. They take urgent batches first (an urgent batch jumps the queue),
and they never run at the lowest priority — their base is
`THREAD_PRIORITY_NORMAL`. `screens` defaults to 0, so existing call sites are
unchanged. Thread names for the Dell log: `leonida-pipelines-N`,
`leonida-pipelines-screens-N`, `leonida-pipelines-save`.

### Saver thread

`start_saver(save, seconds)`: saves the pipeline library every
`LEONIDA_PIPELINE_LIBRARY_SAVE_TIMER_S` seconds (5..3600; 0 or unset = off).
A save with nothing added writes nothing; the last pipelines of a burst wait
for the next pipeline to be saved, and with none made before the process ends
without an exit save, they are lost (fork `save_timer`). `save` is the owner's
library-save callback; a failed save must not kill the saver thread.

### Deliberately NOT taken

Carving one core for the submit thread alone: measured 19.0 vs 19.6 fps, inside
run-to-run noise, "not shown to help yet". Not implemented.

## 2. Compile memory admission (#17)

Fork: `crates/victory-gpu/src/compilemem.rs:1-40`,
`crates/victory-gpu/src/memguard.rs:1-40`. Code: `runtime/src/compile_admission.h`.

A compile starts only when (commit the PC can still promise − expected cost of
compiles already running) stays above a hard commit floor of 4,096 MB
(`LEONIDA_COMPILE_COMMIT_FLOOR_MB`); the free-physical floor of 1,024 MB
(`LEONIDA_COMPILE_MEMORY_FLOOR_MB`) is soft — under it, compiles go one at a
time, never zero. Unknown figures admit (the fork's behavior on Linux: no
figures, no gate).

The expected cost is LEARNED: each compile's private-bytes cost is measured
(sampled 4x/s while any compile runs), shared among overlapping compiles; the
guess is 1 GB until measured (fork `FIRST_GUESS`), clamped 256 MB..6 GB, and
the estimate needs 4 measured compiles before it is trusted (`TRUSTED_AFTER`).
A compile not let start is DEFERRED, not refused — retried after 1 s, never
recorded as refused. An OOM upload refusal blocks new compiles for 0.5 s
(`note_oom_refusal()`). Worker threads wait up to 10 s for a permit, other
threads 1 s.

Wiring: hold a `CompilePermit` across the compute creates
(`d3d12_vulkan_device.cpp:11439`, `:11454`) and the graphics create
(`:13286`). NOT wired in this cluster — the call sites are outside this
cluster's files. The gate is header-only and the call sites call
`compile_begin(name, worker_thread)` and hold the returned permit.

Convergence with Cluster B (#23): `sotm_accounting.h` already has
`query_system_commit()`; no Cluster B headroom source existed when this was
written, so the gate reads `GlobalMemoryStatusEx` + `GetProcessMemoryInfo`
directly. When Cluster B's commit accounting lands, the gate should take its
headroom from the same source — the convergence point is the `system_figures()`
function in `compile_admission.h` (replace its body, keep its signature).

Flag: `LEONIDA_COMPILE_MEMORY`, toggled (on unless "0"), default on.

## 3. Shader skip-list (#7) — mechanism with an EMPTY list

Fork: `crates/victory-gpu/src/pipeline/make.rs:245-290` (`left_out()`).
Code: `runtime/src/pipeline_skip_list.h`.

### Identification verification: CANNOT be proven — the list ships EMPTY

The fork identifies shaders by blake3 hash of the DXBC container bytes
(`left_out()` matches literal name bytes INSIDE the container, `container.windows(name)`),
plus the water-light pair `5dc3b25986622949` / `6f225b641c5b0708`
(`CS_TransmissionVolumetrics_Tiled` / `_Tiled_LocalLights`, skipped on 32-lane
hosts when `VICTORY_WATER_LIGHT=0`; measured RTX 5070: 25 fps with them, 30
without, ~15 ms/frame), the RT resolve `CS_RaytracingResolve` (skipped when the
BVH builder is off, ~1,000 shaders), and `CS_ScreenProbes_ActivateRays`
(skipped when `VICTORY_ACTIVATE_RAYS=0`).

Pink identifies shaders by `ShaderEntry::name` (the translator index stem,
e.g. `lib_cs_03141`, `fspx/<name>`, `library/<name>` — `shader_library.h:1235`)
plus SHA-256 `fssm_sha256` / `fspx_code_sha256` (`shader_library.h:841-847`).
Pink has NO blake3 anywhere, no code searches container bytes for a name, and
no in-tree evidence the `CS_*` strings occur in the DXBC bytes Pink receives.
So the fork's hashes do not map onto Pink's identification scheme, and no skip
entry can be populated with certainty. **The mechanism ships with the list
EMPTY and gated OFF** (`LEONIDA_PIPELINE_SKIP_LIST`, asked-for "1" only).

### The mechanism

`pipeline_skip_decision(name, sha256, container, extra_text)` returns the skip
reason or nothing. Matchers: exact entry-name, SHA-256 hex (case-insensitive),
container-byte substring (the fork's `named()`). Operator extras via
`LEONIDA_PIPELINE_SKIP_LIST_EXTRA` (comma-separated; a 64-hex token is a
sha256, anything else a name). The skip-list is NOT consulted at any
pipeline-creation site yet — the mechanism exists, consultation is not wired
(round-3 remainder, review fix F1). It is NOT a translator rule. It does not touch
`tools/rdna2spirv.py` or any translator rule, per the house rule (fix, don't
disable): a shader the translator rejects gets a rule, not a skip. This is a
deliberate runtime policy, documented as such in the header.

### Proof still needed (the census)

Before any entry is populated: a census over the translated corpus that, for
each candidate shader, records Pink's entry name, its FSSM/FSPX SHA-256, and
whether the fork's `CS_*` name bytes occur in the DXBC container Pink
receives. Only a shader whose name AND hash line up across both sides gets an
entry, with the census line cited in the header comment.

## 4. Shader-cache key audit (#18)

Fork: `crates/victory-gpu/src/shader_cache.rs:50-120` (`KEYED`, 45 switches),
`crates/victory-pipeline/src/cache.rs:1-60` (content-addressed `CacheKey`,
atomic publish, per-output gate). Code: `runtime/src/pipeline_cache_journal.h`
(key_version 1 -> 2), `runtime/src/pipeline_manifest_record.h` (optional
fingerprint fields).

The bug class: a run with `VICTORY_WAVE_WIDE=0` was served translations cached
by an earlier run with the switch unset. Pink's equivalent is audited in
`hash_translation_inputs()` — the full list is in the header comment, in short:

**Already keyed** (verified in `d3d12_vulkan_device.cpp`, not re-listed from
memory): the SPIR-V words themselves (cs-key :11328, gr-key :13177) — so every
offline translator switch is captured INDIRECTLY, through the words it
produced; subgroup size, bindless layout, device diagnostics, pipeline flags,
the `ShaderUserData` size, and the full gr- render state.

**Newly keyed**: the translator fingerprint (`translation_sources.sha256`
text — translator version + source hashes, written by `make_game.py` beside
the spirv) and the `make_game.py` flags that change translation, by name
(`--wave64-emulate`, `--descriptor-hash`, `--descriptor-table`,
`--loop-limit`, `--compact-spirv`, `--no-float-controls`,
`--bary-fallback`, `--texel-offset-fallback`, `--f16-interp-fallback`,
`--wave64-graphics`); the program path and the GPU name (the fingerprint, §6).
The build sites call `hash_translation_inputs()` before the existing key hash.

**Deliberately NOT keyed**: `LEONIDA_*` runtime switches that do not change
translation (thread counts, budgets, log levels, the skip-list flag) — they
change what the runtime does with a pipeline, not the pipeline itself; keying
them would split the cache for no correctness gain. The driver version beyond
what `cached_pso::Identity` already carries (vendor/device/driver/
pipelineCacheUUID) — it is in the identity, and the journal is per-driver by
construction.

**key_version 1 -> 2**: the Hasher seeds with the version, so a v1 file name
never matches a v2 lookup. Old journal files are NOT reused; a v2 run simply
rebuilds what it cannot find. The files stay on disk until the next tidy.

**Readback verification**: the entries are raw driver pipeline-cache blobs
(`vkGetPipelineCacheData`); `pipeline_cache_file.h` puts NO Pink header on
them, so there is no magic or length to check at this layer.
`entry_reads_back()` is the cheap structural pre-check (non-empty, within the
read limit). The real readback is the driver's: a blob
`vkCreatePipelineCache` rejects is a miss, and the existing `should_write()`
path rewrites a seeded entry the driver would not take.

## 5. DirectStorage weighted round-robin (#19)

Fork: `crates/victory-hle/src/modules/dstorage.rs:1-20`, `:796-833` (`COST`,
`STAGING`, `Lanes`). Code: `runtime/src/dstorage_wrr.h`.

One worker pool, queue order, weighted round-robin over priorities — about 10x
per level, counted against request sizes (`COST = [100, 10, 1]` per class:
LOW 100, NORMAL 10, HIGH 1, REALTIME 1 — HIGH and REALTIME share the cheapest
class; virtual time = bytes x cost; round-robin among lanes of a class by
bytes started). In-flight compressed source is capped at the staging buffer's
worth (32 MiB, the console default). Completion stays in order: a status entry
is written once every request enqueued before it on its queue has finished,
with the first failure in queue order (`complete_up_to()`).

Pink's B2 cap is count-based FIFO; WRR adds priority (world-load-critical
requests first) plus a byte-based in-flight cap. **Wiring is deferred**: each
DirectStorage queue currently owns its own worker thread (`dstorage.cpp`,
`worker_` + `run()`); there is no shared pool to schedule over, so the WRR
scheduler is built and tested as pure logic in this cluster and the
shared-pool refactor is the remaining wiring step. Pink's per-frame byte
budget already bounds fills per pass; WRR is about ORDERING, not bounding.

## 6. Offline warm, fingerprint, bad-list (#20)

Fork: `apps/victory/src/warm.rs:17-60` (`AT_ONCE`, `LONGEST`, `fingerprint()`,
`bad_keys`), `apps/victory/src/main.rs:426-470`, `apps/victory/src/translate.rs:2`.
Code: `runtime/src/pipeline_cache_journal.h` (fingerprint + bad-list),
`runtime/src/pipeline_manifest_record.h` (fingerprint fields).

- **Fingerprint — done, the highest-value sub-point.** `journal_fingerprint()`
  (FNV-1a over translator + driver + program path + card; Pink has no blake3)
  and `hash_translation_inputs()` take the exe path and the GPU name into the
  journal key. The fork's measured gotcha: a build made pipelines on an RTX
  5060 Ti while runs played on the 5070 beside it — black parts where the 5070
  had not made one yet. Pink's `cached_pso::Identity` already carried
  vendor/device/driver/pipelineCacheUUID; the exe path was the missing half.
  The manifest records the same three fields per pipeline
  (`translator_fingerprint`, `exe_path`, `gpu_name` — optional, "" when
  unknown; the manifest version does NOT change, and v2 parse ignores unknown
  fields).
- **Bad-list — done.** `warm-bad.txt` in the journal directory, one line per
  entry: `<key> fp=<fingerprint> <why>`. A pipeline that ended a process stays
  out until the translator, driver, program path or card changes, then is
  tried again (`bad_list_contains()`, `append_bad_list()`).
- **Isolated processes — deferred wiring.** `victory warm` makes host pipelines
  ahead of a run in processes of their own: 40 pipelines per process
  (`AT_ONCE`), a 180 s hang timeout (`LONGEST`) — a compiler crash or hang
  costs one pipeline, not the run. Pink already has the pieces:
  `PrecompileOptions` in `runtime/shims/d3d12_precompile.h` (threads, rebuild,
  limit, filters, dry run, via_helper) and the compile-helper process
  (`d3d12_compile_helper.h`, `LEONIDA_COMPILE_HELPER=1`). Running
  `--precompile-pipelines` in a child process per batch (40 pipelines, 180 s
  timeout) reuses that pattern; the per-batch child-process wiring is the
  remaining step, not a new design.

## 7. Flags

| Flag | Kind | Default | Meaning |
| --- | --- | --- | --- |
| `LEONIDA_PIPELINE_SKIP_LIST` | asked-for | off | enables the (empty) runtime skip-list mechanism (consultation not wired yet) |
| `LEONIDA_PIPELINE_SKIP_LIST_EXTRA` | text | — | comma list of extra skip entries (64-hex = sha256, else name) |
| `LEONIDA_PIPELINE_THREADS` | number | formula | overrides the worker count (1..64) |
| `LEONIDA_PIPELINE_FAST_CORES` | number | — | first fast logical processor for slow-list compiles |
| `LEONIDA_PIPELINE_LIBRARY_SAVE_TIMER_S` | number | off | pipeline-library save interval, 5..3600 s |
| `LEONIDA_COMPILE_MEMORY` | toggled | on | the compile memory admission gate |
| `LEONIDA_COMPILE_MEMORY_FLOOR_MB` | number | 1024 | free-physical floor (soft) |
| `LEONIDA_COMPILE_COMMIT_FLOOR_MB` | number | 4096 | commit floor (hard) |
| `LEONIDA_FSR_FRAMEGEN` | asked-for | off | SDK frame generation (see `docs/fsr_fg.md`) |
