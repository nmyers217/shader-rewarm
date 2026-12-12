# `shader-rewarm`

**Standalone, distro-agnostic Fossilize Vulkan shader recording & offline pre-compilation CLI for Linux gaming.**

`shader-rewarm` eliminates post-driver-upgrade shader compilation stutter on Linux — especially for titles where Steam disables server-side shader pre-caching (such as Path of Exile 2) as well as non-Steam Lutris, Heroic, and native Vulkan games.

Built as a single, completely static `musl` C11 binary (`~115 KiB`, `0` shared library dependencies, `<1 ms` launch wrapper overhead) with zero desktop environment or distro coupling. Works on Arch, CachyOS, Bazzite, SteamOS, Fedora, Ubuntu, NixOS, and across NVIDIA, AMD RADV, and Intel ANV GPUs.

---

## How It Works

Valve's Linux Steam installation already ships both components needed for Fossilize shader caching:

1. **Recording layer:** `libVkLayer_steam_fossilize.so` (`VK_LAYER_VALVE_steam_fossilize_64`) captures every Vulkan pipeline created by a game into a portable `.foz` archive while you play.
2. **Offline replayer:** `fossilize_replay` compiles recorded `.foz` archives across all CPU threads into the active GPU driver's shader cache whenever you upgrade your GPU driver.

### Why a dedicated tool is needed on NVIDIA

On NVIDIA Vulkan drivers, single-process `fossilize_replay` writes its cache to `<APP_NAME>0.{bin,toc}` (with a trailing `0` suffix). Setting `__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME=<APP_NAME>` without fixing that filename causes a **0% cache hit** (silently recompiling everything in-game), while `--master-process` duplicates shaders across N shard files.

`shader-rewarm` handles this automatically:
1. Runs single-process multi-threaded `fossilize_replay` into one unified `sr_<id>0.{bin,toc}` archive.
2. If a faulty SPIR-V module crashes single-process replay, automatically isolates it with `--master-process --on-disk-validation-blacklist blacklist.foz --timeout-seconds 10` (with disk caching disabled so no shards are written), then replays cleanly in single-process mode with the blacklist.
3. Atomically `rename()`s `sr_<id>0.{bin,toc}` → `sr_<id>.{bin,toc}` inside `<cache_dir>/GLCache/<driver_hash>/<gpu_hash>/` so `__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME=sr_<id>` achieves a **100% cache hit** while live game writes stay isolated in the game's own cache file.
4. Detects stale caches after GPU driver upgrades and safely prunes dead old-driver `GLCache/<old-hash>` directories.

On Mesa (AMD RADV / Intel ANV), `shader-rewarm` shares `MESA_SHADER_CACHE_DIR` directly between replay and gameplay.

---

## Build & Install

Requires `musl-gcc` (or pass `CC=gcc` for a dynamic glibc build).

```sh
make -C c
install -Dm755 bin/shader-rewarm ~/.local/bin/shader-rewarm
```

Verify static ELF & end-to-end cache-hit behavior:

```sh
./scripts/check.sh
```

---

## Usage

### 1. Wrap a game's launch command

**Steam launch options** (example: Path of Exile 2 with a dedicated NVIDIA cache directory):

```sh
shader-rewarm run 2694490 --name "Path of Exile 2" --cache ~/.cache/nvidia/poe2-dx12 -- %command%
```

**Any non-Steam / native / Wine command:**

```sh
shader-rewarm run mygame --name "My Game" -- /path/to/game
```

`shader-rewarm run` creates directories with Btrfs NoCoW (`+C`) when supported, records metadata to `${XDG_DATA_HOME:-~/.local/share}/shader-rewarm/<id>/state.json`, sets Fossilize + GPU cache environment variables, and immediately `execvp()`s the game (zero lingering wrapper process).

### 2. Check warmth after a driver update

```sh
shader-rewarm status
shader-rewarm status --json
```

Statuses:
- `warm` — prewarmed on the currently running GPU driver
- `stale` — GPU driver changed since last rewarm (run `shader-rewarm rewarm`)
- `unwarmed` — `.foz` pipelines recorded, not yet compiled into the active cache
- `no_foz` — tracked game has no recorded `.foz` archives yet

### 3. Rewarm offline after a GPU driver upgrade

```sh
shader-rewarm rewarm 2694490 --prune-old
shader-rewarm rewarm --all --prune-old
```

### 4. Reclaim dead old-driver NVIDIA cache directories

```sh
shader-rewarm prune --all --dry-run
shader-rewarm prune --all
```

---

## Storage Layout

- **Archives & state:** `${XDG_DATA_HOME:-~/.local/share}/shader-rewarm/<id>/`
  - `foz/` — recorded `.foz` pipeline archives (Btrfs `+C` NoCoW)
  - `blacklist.foz` — auto-isolated faulty SPIR-V modules (created only if needed)
  - `state.json` — game metadata, cache path, last rewarmed driver version & metrics
- **Default shader cache:** `${XDG_CACHE_HOME:-~/.cache}/shader-rewarm/<id>/` (overridable per game with `--cache <dir>`)

Both `$XDG_DATA_HOME` and `$XDG_CACHE_HOME` are bind-mounted read-write inside Valve's Steam Linux Runtime (`pressure-vessel`) container.

---

## License

MIT — see [LICENSE](LICENSE).
