# Pink

**Pink** is the public release of the **Darner** runtime (`whiteout-fix` HEAD `68f454cd0ec2c4902dde609f734fa136e1d4d535`): a Rust D3D12 translation layer that runs the Xbox Series build of *Grand Theft Auto VI* (version `1.0.2.1`) natively on Windows from the user's own copy of the game. It is the continuation of the VIctory-NVIDIA lineage, replacing the Leonida snapshot that previously lived in this repository.

> **Does not contain the game**
>
> This repository does not contain the game, keys, or an executable, and it does not explain how to get them. You need your own copy of the game with its files already readable on disk. Nothing here decrypts or works around any protection. Everything the build creates comes from your game and stays on your PC — never share those files.

## Project status

| Metric | Value |
| --- | --- |
| Crates (`crates/`) | 9 |
| Apps (`apps/`) | 1 |
| Rust source files (`.rs`) | 357 |
| Lines of Rust | 389,481 |
| Runtime | Rust D3D12 translation layer, Xbox Series GTA VI `1.0.2.1`, Series S profile, FSR 3 frame generation (3x), DLSS performance (preset K) |
| Measured performance (Dell G15 5530, Dec 1 run) | Playable: 10–12 fps native, 20–24 fps with frame generation |

## Whiteout (texture streaming) work

The `whiteout-fix` branch includes the following texture-streaming and stability changes (commit hashes from Darner):

- **`38c6b259` (fix1)** — Targets-reserve release (`768 MB` / `8,000 ms`) default on 8 GiB, first-upload allowance `128–256 MB`, frame-time-scaled prefetch cap, and slot eviction default-on for 8 GiB.
- **`7c6d0886` (fix2)** — Usable-room accounting (only blocks at least half full plus empty blocks count as room for the queue).
- **`cbaa186b` + `4aa93f2f` (fix3 + follow-up)** — Let `VICTORY_SAMPLED_EVICT` and `VICTORY_PRELOAD` through startup so they reach the game, and enable sampled eviction by default on 8 GiB (with pool space reuse and warning cleanup).
- **`7997ceb7` & `ba1fcfd7` (small takes)** — `copy_buffer_region` crash guard (skip copies that name no object) and the `xmem` cap (never tell the title it is past its memory limit, so it keeps streaming).

> **Note:** The whiteout issue is **still being fixed** — textures can still go white up close on a 6 GB card.

### Memory (from newest run log)

From `victory-nvidia-play-20261202-201111-11872.log` (latest texture queue room line):

- **In-use:** 5,626 MB
- **Weighed:** 5,337 MB against a 4,186 MB line (80.0% of a 5,233 MB budget; 3,930 MB after face headroom)
- **In texture copies:** 715 MB

## Reference machine

| Component | Spec |
| --- | --- |
| Laptop | Dell G15 5530 |
| CPU | Intel Core i5-13450HX |
| RAM | 24 GB DDR5 |
| GPU | NVIDIA GeForce RTX 3050 6 GB VRAM (11 GB shared graphics memory) |
| OS | Windows 11 |

## How to build

- **Toolchain:** MSVC `14.51.36231` (VS 18 Community) and Rust `1.98.1` (pinned by `rust-toolchain.toml`).
- Initialize the MSVC environment in `cmd`:

```bat
call "C:\Program Files\Microsoft Visual Studio\18\Community\VC\Auxiliary\Build\vcvarsall.bat" x64 -vcvars_ver=14.51
```

- **Clear every compiler environment variable** in the build session before running Cargo. A global `CC`/`CXX` pointing at MinGW `g++` will compile `mimalloc` with MinGW and fail the link with `LNK1143: invalid or corrupt file: no symbol for COMDAT section 0x46E`. Use the quoted form with `&` (not `&&`, because `set "VAR="` on an undefined variable returns nonzero and aborts `&&`):

```bat
set "CC=" & set "CXX=" & set "CC_x86_64-pc-windows-msvc=" & set "CC_x86_64_pc_windows_msvc=" & set "CXX_x86_64-pc-windows-msvc=" & set "CXX_x86_64_pc_windows_msvc=" & set "TARGET_CC=" & set "TARGET_CXX=" & set "HOST_CC=" & set "HOST_CXX="
```

Verify that `set CC` and `set CXX` both report `Environment variable ... not defined` before building.

- Build, test, and lint (expect ~19–21 minutes for the clean release build; **do not run `cargo fmt` in this tree**):

```bat
cargo clean --release
cargo build --release --locked -p victory
cargo test --locked --workspace
cargo clippy --all-targets
cargo clippy --all-features
```

## License

Licensed under **GPL-3.0** (`GPL-3.0-or-later`). See [LICENSE](LICENSE).
