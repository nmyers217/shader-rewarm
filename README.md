# 🔥 shader-rewarm

**Stop playing through shader stutter every time you update your GPU driver on Linux.**

When you update your NVIDIA or AMD/Intel graphics driver, Linux throws away your game's compiled shader cache. For games where Steam doesn't download pre-compiled shaders for you — like **Path of Exile 2** — or anything you play through Lutris, Heroic, or standalone launchers, your next session turns into an hour of hitching while shaders recompile mid-fight.

`shader-rewarm` fixes that automatically using the shader tools Steam already includes on Linux:

1. **Play normally once** — it quietly saves a list of every shader your game uses.
2. **Update your GPU driver** whenever you want.
3. **Run one command** before playing — it uses every CPU core to rebuild your shader cache offline in under a minute, so your game feels smooth from frame one.

> ⚡ **Tiny, standalone, zero bloat:** A single **`129 KB`** binary with zero dependencies, **`2 ms`** startup time (nothing stays running in the background), and works on any Linux distro with **NVIDIA, AMD, or Intel** GPUs.

---

## ✨ What it does

- 🎥 **Learns your shaders while you play:** Wrap a game's launch command once and forget about it. New shaders are saved automatically as you explore new zones without duplicating ones it already knows — and on your first session before any rewarm, your existing GPU shader cache stays completely intact.
- 🔒 **Anti-cheat safe (zero injection into live games):** `shader-rewarm run` never injects any custom `.so` or `LD_PRELOAD` into the game process — it only sets Valve's own stock Steam Fossilize variables and standard GPU driver cache env vars, then calls `execvp()` and exits immediately. Our tiny `13 KB` filter layer is loaded *only* into Valve's offline `fossilize_replay` tool when you run `shader-rewarm rewarm`.
- 🚀 **Rebuilds caches offline after driver updates:** Instead of stuttering in-game on one thread at a time, `shader-rewarm rewarm --all` compiles all your recorded shaders at once across all your CPU cores.
- 🎯 **Actually works on NVIDIA (including modern DX12 / `vkd3d-proton 3.2`):** Automatically works around three silent NVIDIA + `fossilize_replay` pitfalls that cause manual scripts to get a 0% cache hit or trigger GPU faults (`Xid 109` / `Xid 31`) in-game — verified at a **100% live in-game cache hit rate** with zero GPU errors.
- 🛡️ **Handles broken shaders gracefully:** If a game has a buggy shader that would normally crash offline compilation, `shader-rewarm` automatically skips and blacklists just that shader and finishes the rest.
- 🧹 **Cleans up dead old-driver caches:** NVIDIA creates a brand-new cache folder after every driver update and abandons the old one forever. One flag (`--prune-old`) safely deletes old driver caches and gives you your disk space back.

---

## ⚡ Real results

Measured on Linux with an **NVIDIA RTX 5060 Laptop GPU** (16 CPU threads):

| Test | Without `shader-rewarm` | With `shader-rewarm` |
| :--- | :---: | :---: |
| **Path of Exile 2 DX12 (`2,235` pipelines / `3,425` shaders)** | Stutters after driver updates (and naive `fossilize_replay` causes `Xid 31`/`109`) | **`18.5s` offline compile** → **100% live hit (`0` recompiled overlap, `0` Xids)** |
| **200-shader warm vs. cold load** | `1.11s` (and `1.20s` / `0%` hit with naive scripts) | **`0.38s`** (`2.9×` faster, **`32 B`** delta = **100% cache hit**) |
| **Abandoned old NVIDIA caches** | Sits on disk forever | **957 MB freed** in one command |
| **Tool size & game launch delay** | — | **`129 KB`** single binary · **`2 ms`** launch overhead |

---

## 🚀 Install

### What you need
- **Steam installed on Linux** (native or Flatpak — `shader-rewarm` uses the Fossilize tools Valve already ships with Steam)
- **`musl-gcc` + `make`** to build the static binary *(or `gcc` for a standard build)*

```bash
git clone https://github.com/nmyers217/shader-rewarm.git
cd shader-rewarm
make -C c
install -Dm755 bin/shader-rewarm ~/.local/bin/shader-rewarm
```

*(Prefer a standard `gcc` build instead of `musl-gcc`? Run `make -C c CC=gcc CFLAGS='-std=c11 -Os -Wall -Wextra' LDFLAGS='-s'`.)*

---

## 🎮 How to use it

### 1. Wrap your game's launch command

**In Steam** (Right-click game → Properties → Launch Options):

```sh
shader-rewarm run 2694490 --name 'Path of Exile 2' -- %command%
```

*(If you already keep a custom shader cache folder, pass `--cache /path/to/cache`. Use single quotes around names with spaces in Steam launch options.)*

**Outside Steam** (Lutris, Heroic, Wine, or native Vulkan games):

```sh
shader-rewarm run mygame --name 'My Game' -- /path/to/game
```

Launch the game and play normally — your shaders are now being recorded in the background with no noticeable FPS cost.

### 2. After a GPU driver update, check & rewarm

Check which games need a fresh cache:

```bash
shader-rewarm status
```

```text
GPU: nvidia (0000:01:00.0)  Driver: 620.85.02
Replayer: /home/user/.local/share/Steam/ubuntu12_64/fossilize_replay
Layer:    /home/user/.local/share/vulkan/implicit_layer.d/steamfossilize_x86_64.json

ID             STATUS     DRIVER              FOZ      CACHE    RECLAIM  NAME
2694490        warm       620.85.02      99.9 MiB   3.73 GiB        0 B  Path of Exile 2
```

When a driver update marks a game as `stale`, rebuild everything and delete the dead old-driver cache in one command:

```bash
shader-rewarm rewarm --all --prune-old
```

---

## 💻 Commands

Every command except `run` also accepts `--json` for scripts and tools:

```bash
shader-rewarm run <id> [--name <name>] [--cache <dir>] -- <cmd...>   # Record shaders & launch game
shader-rewarm status [<id>] [--json]                                 # See warm / stale games & reclaimable space
shader-rewarm rewarm [<id> | --all] [--threads N] [--prune-old]      # Pre-compile shaders for the current driver
shader-rewarm prune [<id> | --all] [--dry-run] [--json]              # Clean up dead old-driver caches
shader-rewarm list [--json]                                          # List tracked games
```

### 👁️ Optional Ogrewatch integration

`shader-rewarm` works standalone on any Linux desktop. If you also run **[Ogrewatch](https://github.com/nmyers217/ogrewatch)** (`v0.4.0+`) on Omarchy, it automatically watches your shader warmth after driver updates and shows a one-click **`Rewarm`** button right in your bar.

---

## 🔧 Under the hood *(technical details)*

For anyone curious about how it works (or why a dedicated tool was needed instead of a 5-line shell script):

- **How shaders are captured & replayed:** Uses Valve's Fossilize Vulkan layer (`libVkLayer_steam_fossilize.so`) to record pipelines into `.foz` files under `~/.local/share/shader-rewarm/<id>/foz/` (mounted read-write inside Steam's `pressure-vessel` sandbox), and Valve's `fossilize_replay` to recompile them offline.
- **Why naive NVIDIA scripts fail (0% hit or `Xid 31` / `Xid 109` GPU faults):** Three silent NVIDIA + `fossilize_replay` pitfalls trip up manual setups:
  1. **Trailing `0`-suffix cache miss:** Single-process `fossilize_replay` with `__GL_SHADER_DISK_CACHE_APP_NAME=foo` writes `foo0.bin` and `foo0.toc` (with a trailing `0`), so `READ_ONLY_APP_NAME=foo` looks for `foo.bin` and misses 100% of the time.
  2. **Ignored `READ_ONLY_APP_NAME`:** NVIDIA completely ignores `__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME` unless `__GL_SHADER_DISK_CACHE_APP_NAME` is *also* explicitly set on the game process.
  3. **`VK_NV_push_constant_bank` GLCache poisoning:** Valve's `fossilize_replay` blindly enables every GPU Vulkan extension — including `VK_NV_push_constant_bank`. On NVIDIA 620.xx drivers, enabling `VK_NV_push_constant_bank` alters compiled compute-shader push-constant bank addressing for `VK_EXT_descriptor_heap` (`vkd3d-proton 3.2`) pipelines *without* changing NVIDIA's GLCache key hash, causing an immediate `GPCCLIENT_GCC` MMU fault (`Xid 109` / `Xid 31` → `DXGI_ERROR_DEVICE_REMOVED`) when the live game executes those cached shaders.
  `shader-rewarm` handles all three automatically — compiling single-process into one unified cache (falling back to `--master-process --on-disk-validation-blacklist` with disk caching off only if a faulty SPIR-V crashes replay), hiding `VK_NV_push_constant_bank` during offline `rewarm` via an embedded **`13 KB` zero-dependency `-nostdlib` Vulkan instance layer** (never loaded into the live game; overridable via `SHADER_REWARM_DENY_EXTS`), atomically renaming `sr_<id>0.{bin,toc}` → `sr_<id>.{bin,toc}`, and setting both `APP_NAME=sr_<id>_live` and `READ_ONLY_APP_NAME=sr_<id>` at launch.
- **AMD / Intel (Mesa):** Shares `MESA_SHADER_CACHE_DIR` directly between replay and gameplay and detects Mesa driver updates from the active Vulkan ICD.
- **Hybrid laptops & Btrfs:** Auto-picks the discrete GPU's Vulkan ICD so replay doesn't run on your iGPU, and marks cache directories NoCoW (`+C`) on Btrfs filesystems to prevent fragmentation.
- **Self-test:** Run `./scripts/check.sh` to verify static linking, wrapper overhead, live 100% NVIDIA cache hits, stale detection, and old-cache pruning in an isolated temporary directory.

```text
c/
├── main.c             CLI commands, execvp() launch wrapper, human & --json output
├── gpu.c              dGPU discovery, live NVIDIA/Mesa driver version, Vulkan ICD & fossilize_replay lookup
├── store.c            state.json, .foz archive scanner, NVIDIA GLCache hash detection & pruning
├── replay.c           fossilize_replay runner, embedded filter layer setup, blacklist fallback, atomic 0-suffix rename
├── vk_filter_layer.c  Zero-dependency -nostdlib Vulkan layer (hides VK_NV_push_constant_bank during offline replay only)
└── util.c             Btrfs NoCoW (+C), atomic file writes, zero-dependency JSON helpers
```

## 📄 License

[MIT](LICENSE)
