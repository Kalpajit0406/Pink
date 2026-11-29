# Known stops, by address

When the game stops, the run log (`<OutDir>\<Name>.log`) gets an entry from
the crash reporter (`runtime/src/crash_report.h`) like this one:

```
leonida: unhandled exception 0xc0000005 at game_scarlett_master.exe+0x55aa29b
```

The part after `+` is where in the game the stop happened. The addresses
below are for the Xbox Series build's `game_scarlett_master.exe` 1.0.2.1 —
the same build the fork's book (`docs/crash-addresses.md` in
trustno1-coder/VIctory-NVIDIA, HEAD 829188e969ff) covers, so fork entries
carried over here are marked as such. Look for yours here before opening an
issue or re-diagnosing a stop. Each entry says what is known, and nothing
more. "Cause not known" means just that.

## What a crash record carries

Besides the fault address, the record carries the last 8 lines of the
title's debug output (`OutputDebugStringA/W`, via the trace exception
handler — `runtime/shims/startup_trace.h`). The handler is installed on
every run, traced or not (review fix F7: untraced runs used to get an empty
tail), so the debug lines are there even without `--trace`. The
stacks-at-kill dump (`LEONIDA_STACKS_AT_KILL=1`) fires only on a write to
address 0, once per run.

## `+0x2474528`: the renderer world tripwire (patched by the loader)

- **What you see:** the loader log line `[rt] loader: patched renderer world
  tripwire at +0x2474528 -> jne +0x2474607` at boot. The `cmp` that gates on
  the capture flag is at `+0x2474521`; the conditional jump retargeted by the
  patch is at `+0x2474528`.
- **What it is:** the renderer world's capture block is entered through this
  jump. If the jump was NOPed, execution falls into the uninitialised capture
  block and crashes at `+0x24745E1` (see below). The patch retargets the jump
  one byte, to `+0x2474607` (unlock & ret), which restores the flag gate:
  flag==1 falls into the block, flag!=1 jumps to unlock & ret.
  (`runtime/src/pe_loader.cpp:1609-1634`.)
- **What to do:** stop on any `patch mismatch` line for this address. The
  patch must match; a mismatch means the exe is not the expected 1.0.2.1
  build — re-check offsets before anything else (see the version gate in the
  run brief: PUBG-style, the exe must be byte-identical to the validated one).

## `+0x24745E1`: the renderer world unmapped call (stubbed by the loader)

- **What you see:** `[rt] loader: stubbed renderer world unmapped call at
  +0x24745E1 -> xor eax,eax (defined return 0)`.
- **What it is:** a call in the uninitialised capture block that would
  otherwise execute with no valid target. The stub returns a defined 0.
  (`runtime/src/pe_loader.cpp:1643`.)
- **What to do:** same as the tripwire — any `patch mismatch` here stops the run.

## `+0x55aa29b`: culling compute AV, run130

- **What you see:** `0xC0000005` at `game_scarlett_master.exe+0x55aa29b`
  reading `0x205d9d4c50`, t=129.068 s (run130: EVICT=0, HANDOFF=0, KEEP=1),
  after culling compute `lib_cs_01449` read unmapped `0x200243170`.
- **What it is:** the corrected diagnosis (round-2 report §A5) is a race,
  not a plain residency miss: the async remap (SLOT31_ASYNC) returned
  before the worker mapped, and a CPU copy / probe / GPU-translation read
  of the window before the worker mapped fed stale/wrong data (e.g. culling
  record counts/indices) into arena buffers the culling compute then read
  out of bounds → MMU fault → `VK_ERROR_DEVICE_LOST`, then the AV.
- **What to do:** fixed in round 2 (B1: the async arm now waits for its own
  batch to map and returns the worker's failure instead of `S_OK`). If this
  address recurs, read the log for the B1 lines first: `batch … failed to
  map` (a remap failed — note the HRESULT) and `still waiting for batch …
  to map` (a stuck mapper). A recurrence with no B1 line means the race is
  elsewhere — the cross-queue/global epoch at dispatch time (round-2 R6,
  `VulkanQueue::execute_now`) is the known open gap.

## Culling compute dispatches `lib_cs_01457` / `lib_cs_01460` / `lib_cs_01462`: GPU hang, run132

- **What you see:** `VK_ERROR_DEVICE_LOST` at t=118.295 s (run132: EVICT=0,
  HANDOFF=0, KEEP=0); the culling compute dispatches hung the GPU compute
  queue; `vkWaitSemaphores` device loss followed. The process then sat in
  DEVICE_LOST to the 602 s limit (run131 shape) before round 2's B3.
- **What it is:** the same remap race as `+0x55aa29b`, seen as a hang rather
  than an AV. The culling kernels have no in-tree identity beyond the
  `lib_cs_01457`/`lib_cs_01460` names in the run logs (`lib_cs_01405` /
  `lib_cs_01410` are the only labelled culling kernels in diagnostic probe
  code).
- **What to do:** round 2's B3 exits `0x47` promptly on device loss (the
  `[rt] hang watchdog: device lost …` line). If the process still sits past
  ~130 s with no `0x47`, B3 did not engage — report the exact last lines.

## `+0x2215c35`: the title's hang watchdog (fork-carried)

- **What you see:** a write to address 0, thirty seconds after the frame
  loop stops. (Fork: `docs/crash-addresses.md` `+0x2215c35`, the title's own
  30-tick hang watchdog.)
- **What it is:** the title ends itself when its main loop hasn't ticked for
  30 s. It is the title killing itself, not a crash in the layer.
- **What to do:** the crash reporter's stacks-at-kill
  (`runtime/src/crash_report.h`, `LEONIDA_STACKS_AT_KILL=1`) dumps every
  other thread's stack once on the first such write — read that dump to see
  what the frame loop was stuck in. The diagnostics-only watchdog poke
  (`runtime/src/watchdog_poke.h`, `LEONIDA_POKE=<rva>:<byte>,...`) pokes the
  title's tick flag twice a second so a slow diagnostics run (shader builds)
  survives instead of self-killing.

## Staging flood / semaphore timeout (no single address), run129/run131

- **What you see:** `[rt] d3d12: title texture fill worker` with 15,431
  queued textures; `[rt] vulkan: vkWaitSemaphores (title staging): submitted
  work not done within 250 ms`; `VK_ERROR_DEVICE_LOST` at t≈121 s.
- **What it is:** the staging worker queue was unbounded (round-2 report
  §A3); the per-frame byte budget bounds fills per pass, never the queue.
- **What to do:** fixed in round 2 (B2: queue cap 1024, `LEONIDA_TITLE_FILL_QUEUE_MAX`,
  refused counter in the 10 s worker line). If the queue exceeds 1024 again
  the cap is not engaging — report it. If `refused` is large and the world
  still loads, the cap is working as backpressure; tune from the refused
  numbers, not by guessing.

## Over-budget memory (no single address), run132

- **What you see:** SOTM at t=120.13 s: `texture_vram 5512` MB vs the
  5,233 MB budget, `rendertarget_vram 1874` MB, `commit_peak_mb 62393` vs
  `commit_limit_mb 42745`, `phys_avail_mb 1418`.
- **What it is:** over budget even with 26,317 mip-capped textures saving
  7,059 MB. The commit-peak figure exceeds the commit limit and is
  unexplained — treat it as suspect, do not size the pagefile to it (see
  `scripts/windows-boot/boot.ps1`, pre-flight).
- **What to do:** this is a budget problem for the memory clusters, not a
  crash address. Do not "fix" it by raising a budget constant.

## Fork-carried entries (same 1.0.2.1 exe, not yet seen on Pink)

- **`+0x2237178` / `+0x2237320`: the game's package mounts.** Within a
  second of the start, at `System Init`, frame 0. `+0x2237178` is an
  `0x80000003`, `+0x2237320` a read of address 0, both under `+0x2236dae`.
  Registers `rax = rbx = rcx = 0`, `rdx = 0x66` mean a missing `appdata0.rpf`.
  Keep `game_scarlett_master.exe` in the folder that holds the package's
  archives; check the archives are there under their own names (a
  download's second copy saved as `appdata0 (1).rpf` is never opened); use
  the `appdata0.rpf` of the same package as the executable. The RPF-magic
  pre-start check (`make_game.py`: every `.rpf` must start with bytes
  `9FPR`) catches the zero-filled-RPF form of this before the run starts.
- **`+0x29defb1`: zero-filled RPF blocks.** A paused/resumed download
  leaves zero-filled blocks; every `.rpf` must start with bytes `9FPR`.
  Same pre-start check as above.
