#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="$ROOT/bin/shader-rewarm"

echo "==> 1. Building static musl binary"
make -C "$ROOT/c" clean all
test -x "$BIN"

FILE_OUT="$(file "$BIN")"
echo "    $FILE_OUT"
grep -q "statically linked" <<<"$FILE_OUT"
if ldd "$BIN" 2>&1 | grep -qvE "not a dynamic executable|statically linked"; then
    echo "FAIL: binary is dynamically linked!"
    ldd "$BIN"
    exit 1
fi
BIN_SIZE="$(stat -c%s "$BIN")"
echo "    Binary size: $BIN_SIZE bytes ($((BIN_SIZE / 1024)) KiB)"
LAYER_SO="$ROOT/c/libVkLayer_sr_filter.so"
test -f "$LAYER_SO"
if ldd "$LAYER_SO" 2>&1 | grep -qvE "not a dynamic executable|statically linked"; then
    echo "FAIL: embedded Vulkan filter layer has dynamic library dependencies!"
    ldd "$LAYER_SO"
    exit 1
fi
echo "    Embedded filter layer size: $(stat -c%s "$LAYER_SO") bytes (0 .so deps)"

TMP="$(mktemp -d /tmp/shader-rewarm-check.XXXXXX)"
trap 'rm -rf "$TMP"' EXIT
export XDG_DATA_HOME="$TMP/data"
export XDG_CACHE_HOME="$TMP/cache"
mkdir -p "$XDG_DATA_HOME" "$XDG_CACHE_HOME"

echo "==> 2. CLI smoke & JSON validation"
"$BIN" --version
"$BIN" status --json | python3 -m json.tool >/dev/null
"$BIN" list --json | python3 -m json.tool >/dev/null
if "$BIN" status "../bad" >/dev/null 2>&1; then
    echo "FAIL: accepted invalid game id"
    exit 1
fi

echo "==> 3. Testing 'run' wrapper env & latency"
CACHE_CUSTOM="$TMP/custom-cache"
ENV_DUMP="$TMP/env.txt"
T0="$(date +%s%3N)"
"$BIN" run testgame --name "Test Game" --cache "$CACHE_CUSTOM" -- /usr/bin/env >"$ENV_DUMP"
T1="$(date +%s%3N)"
echo "    run wrapper + env elapsed: $((T1 - T0)) ms"

grep -q "^ENABLE_VK_LAYER_VALVE_steam_fossilize_1=1$" "$ENV_DUMP"
grep -q "^STEAM_FOSSILIZE_DUMP_PATH=$XDG_DATA_HOME/shader-rewarm/testgame/foz/pipelines$" "$ENV_DUMP"
if grep -q "^DISABLE_VK_LAYER_VALVE_steam_fossilize_1=" "$ENV_DUMP"; then
    echo "FAIL: DISABLE_VK_LAYER_VALVE_steam_fossilize_1 was not unset"
    exit 1
fi

GPU_VENDOR="$("$BIN" status --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["gpu"]["vendor"])')"
if [ "$GPU_VENDOR" = "nvidia" ]; then
    grep -q "^__GL_SHADER_DISK_CACHE=1$" "$ENV_DUMP"
    grep -q "^__GL_SHADER_DISK_CACHE_PATH=$CACHE_CUSTOM$" "$ENV_DUMP"
    # Before first rewarm, existing warm NVIDIA cache should not be bypassed
    if grep -q "^__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME=" "$ENV_DUMP"; then
        echo "FAIL: READ_ONLY_APP_NAME was set before any prewarm cache existed"
        exit 1
    fi
fi

STATUS_NO_FOZ="$("$BIN" status testgame --json)"
python3 - "$STATUS_NO_FOZ" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["games"][0]["status"] == "no_foz", d
assert d["games"][0]["name"] == "Test Game", d
PY

SAMPLE_FOZ="${SR_TEST_FOZ:-}"
if [ -z "$SAMPLE_FOZ" ]; then
    SAMPLE_FOZ="$(find "$HOME/.local/share/Steam/steamapps/shadercache" -name '*.foz' -size +100k 2>/dev/null | head -n 1 || true)"
fi
REPLAY_BIN="$("$BIN" status --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["replay_bin"])')"

if [ -n "$SAMPLE_FOZ" ] && [ -x "$REPLAY_BIN" ] && [ "$GPU_VENDOR" = "nvidia" ]; then
    echo "==> 4. Live fossilize_replay NVIDIA 100% cache-hit test"
    echo "    Using sample archive: $SAMPLE_FOZ"
    cp "$SAMPLE_FOZ" "$XDG_DATA_HOME/shader-rewarm/testgame/foz/sample.foz"

    STATUS_UNWARMED="$("$BIN" status testgame --json)"
    python3 - "$STATUS_UNWARMED" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["games"][0]["status"] == "unwarmed", d
assert d["games"][0]["foz_count"] == 1, d
PY

    REWARM_JSON="$("$BIN" rewarm testgame --threads 8 --graphics-range 0 200 --json)"
    echo "$REWARM_JSON" | python3 -m json.tool >/dev/null
    COLD_MS="$(python3 - "$REWARM_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
r = d["results"][0]
assert d["ok"] is True and r["ok"] is True, d
assert r["graphics_pipelines"] > 0, r
assert r["prewarm_bytes"] > 65536, r
assert r["driver_hash"], r
print(r["duration_ms"])
PY
)"
    DRV_HASH="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["results"][0]["driver_hash"])' "$REWARM_JSON")"
    GPU_HASH="$(python3 -c 'import json,sys; print(json.loads(sys.argv[1])["results"][0]["gpu_hash"])' "$REWARM_JSON")"
    PW_DIR="$CACHE_CUSTOM/GLCache/$DRV_HASH/$GPU_HASH"

    test -f "$PW_DIR/sr_testgame.bin"
    test -f "$PW_DIR/sr_testgame.toc"
    test ! -e "$PW_DIR/sr_testgame0.bin"
    test ! -e "$PW_DIR/sr_testgame0.toc"
    echo "    Cold rewarm: ${COLD_MS} ms -> $(stat -c%s "$PW_DIR/sr_testgame.bin") B prewarm cache"

    # Verify embedded NVIDIA filter layer was materialized and hides VK_NV_push_constant_bank
    LAYER_DIR="$(find "$XDG_CACHE_HOME/shader-rewarm" -maxdepth 1 -type d -name '.vk-layer-*' | head -n 1)"
    test -n "$LAYER_DIR"
    test -f "$LAYER_DIR/libVkLayer_sr_filter.so"
    test -f "$LAYER_DIR/sr_filter.json"
    VK_ICD="$("$BIN" status --json | python3 -c 'import json,sys; print(json.load(sys.stdin)["gpu"]["vk_icd"])')"
    if VK_DRIVER_FILES="$VK_ICD" VK_ADD_LAYER_PATH="$LAYER_DIR" VK_INSTANCE_LAYERS="VK_LAYER_SR_filter" \
        "$REPLAY_BIN" --graphics-pipeline-range 0 1 "$SAMPLE_FOZ" 2>&1 | grep -q "VK_NV_push_constant_bank"; then
        echo "FAIL: VK_NV_push_constant_bank was NOT filtered out by embedded Vulkan layer!"
        exit 1
    fi
    echo "    Verified VK_LAYER_SR_filter hides VK_NV_push_constant_bank from fossilize_replay"

    # Verify 'shader-rewarm run' now attaches both APP_NAME and READ_ONLY_APP_NAME
    ENV_WARM="$TMP/env-warm.txt"
    "$BIN" run testgame --cache "$CACHE_CUSTOM" -- /usr/bin/env >"$ENV_WARM"
    grep -q "^__GL_SHADER_DISK_CACHE_APP_NAME=sr_testgame_live$" "$ENV_WARM"
    grep -q "^__GL_SHADER_DISK_CACHE_READ_ONLY_APP_NAME=sr_testgame$" "$ENV_WARM"

    # Replay the SAME pipelines through the REAL 'shader-rewarm run' wrapper
    # (verifies both APP_NAME=sr_testgame_live and READ_ONLY_APP_NAME=sr_testgame!)
    W0="$(date +%s%3N)"
    VK_DRIVER_FILES="$VK_ICD" \
    "$BIN" run testgame --cache "$CACHE_CUSTOM" -- \
        "$REPLAY_BIN" --num-threads 8 --graphics-pipeline-range 0 200 "$SAMPLE_FOZ" >/dev/null 2>&1
    W1="$(date +%s%3N)"
    WARM_MS=$((W1 - W0))
    test -f "$PW_DIR/sr_testgame_live0.bin"
    LIVE_DELTA="$(stat -c%s "$PW_DIR/sr_testgame_live0.bin")"
    echo "    Warm cache-hit replay via 'shader-rewarm run': ${WARM_MS} ms, sr_testgame_live0.bin delta = ${LIVE_DELTA} B"
    if [ "$LIVE_DELTA" -gt 4096 ]; then
        echo "FAIL: sr_testgame_live0.bin grew to ${LIVE_DELTA} B (cache miss!)"
        exit 1
    fi

    echo "==> 5. Stale driver detection & dead old-driver GLCache pruning"
    python3 - "$XDG_DATA_HOME/shader-rewarm/testgame/state.json" <<'PY'
import json, sys
p = sys.argv[1]
d = json.load(open(p))
d["driver_version"] = "000.00.00"
json.dump(d, open(p, "w"), indent=2)
PY
    DEAD_DIR="$CACHE_CUSTOM/GLCache/00000000000000000000000000000000/1111111111111111"
    mkdir -p "$DEAD_DIR"
    dd if=/dev/zero of="$DEAD_DIR/old.bin" bs=1024 count=1024 status=none
    touch -d "2025-01-01 00:00:00" "$DEAD_DIR/old.bin" "$DEAD_DIR" "$(dirname "$DEAD_DIR")"

    STALE_JSON="$("$BIN" status testgame --json)"
    python3 - "$STALE_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
g = d["games"][0]
assert g["status"] == "stale", g
assert g["dead_cache_dirs"] == 1, g
assert g["dead_cache_bytes"] >= 1048576, g
PY

    DRY_JSON="$("$BIN" prune testgame --dry-run --json)"
    python3 - "$DRY_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["dry_run"] is True and d["removed_dirs"] == 1 and d["reclaimed_bytes"] >= 1048576, d
PY
    test -d "$DEAD_DIR"

    # Add synthetic extra orphaned live shard + unrelated file to verify surgical _NVDICT_ cleanup
    dd if=/dev/zero of="$PW_DIR/sr_testgame_live3.bin" bs=1024 count=64 status=none
    dd if=/dev/zero of="$PW_DIR/sr_testgame_live3.toc" bs=1024 count=4 status=none
    echo "keep" > "$PW_DIR/unrelated.bin"

    REWARM2_JSON="$("$BIN" rewarm testgame --threads 8 --graphics-range 0 200 --prune-old --json)"
    python3 - "$REWARM2_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
r = d["results"][0]
assert d["ok"] is True and r["ok"] is True and r["pruned_dirs"] == 1, d
assert r["cleaned_live_files"] >= 4 and r["cleaned_live_bytes"] >= 65536, d
PY
    test ! -e "$CACHE_CUSTOM/GLCache/00000000000000000000000000000000"
    test ! -e "$PW_DIR/sr_testgame_live0.bin"
    test ! -e "$PW_DIR/sr_testgame_live0.toc"
    test ! -e "$PW_DIR/sr_testgame_live3.bin"
    test ! -e "$PW_DIR/sr_testgame_live3.toc"
    test -f "$PW_DIR/unrelated.bin"
    test -f "$PW_DIR/sr_testgame.bin"
    echo "    Stale detection, --prune-old, and orphaned _NVDICT_ live-shard cleanup verified!"
else
    echo "==> 4. Skipping live NVIDIA fossilize_replay test (no sample .foz or non-NVIDIA host)"
fi

echo "==> 6. Mixed .foz hash group detection & --stale-foz pruning"
FOZ_DIR="$XDG_DATA_HOME/shader-rewarm/testgame/foz"
dd if=/dev/zero of="$FOZ_DIR/pipelines.aaaaaaaaaaaaaaaa.1.foz" bs=1024 count=32 status=none
dd if=/dev/zero of="$FOZ_DIR/pipelines.bbbbbbbbbbbbbbbb.1.foz" bs=1024 count=48 status=none
touch -d "2026-01-01 00:00:00" "$FOZ_DIR/pipelines.aaaaaaaaaaaaaaaa.1.foz"
touch -d "2026-06-01 00:00:00" "$FOZ_DIR/pipelines.bbbbbbbbbbbbbbbb.1.foz"

MIXED_JSON="$("$BIN" status testgame --json)"
python3 - "$MIXED_JSON" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
g = d["games"][0]
assert g["foz_hash_groups"] == 2, g
assert g["foz_stale_files"] == 1, g
assert g["foz_stale_bytes"] == 32768, g
assert g["foz_active_hash"] == "bbbbbbbbbbbbbbbb", g
PY

FOZ_DRY="$("$BIN" prune testgame --stale-foz --dry-run --json)"
python3 - "$FOZ_DRY" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["dry_run"] is True and d["stale_foz"] is True, d
assert d["removed_foz_files"] == 1 and d["reclaimed_foz_bytes"] == 32768, d
assert d["games"][0]["kept_foz_hash"] == "bbbbbbbbbbbbbbbb", d
PY
test -f "$FOZ_DIR/pipelines.aaaaaaaaaaaaaaaa.1.foz"

FOZ_PRUNE="$("$BIN" prune testgame --stale-foz --json)"
python3 - "$FOZ_PRUNE" <<'PY'
import json, sys
d = json.loads(sys.argv[1])
assert d["removed_foz_files"] == 1 and d["reclaimed_foz_bytes"] == 32768, d
PY
test ! -e "$FOZ_DIR/pipelines.aaaaaaaaaaaaaaaa.1.foz"
test -f "$FOZ_DIR/pipelines.bbbbbbbbbbbbbbbb.1.foz"
echo "    Mixed .foz hash detection & --stale-foz pruning verified!"

echo "ALL CHECKS PASSED"
