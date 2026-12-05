#!/usr/bin/env bash
# PanVK kbase Stability, Bug-Finding, Real-World RT & DVFS Diagnostic Suite (v2)
set -euo pipefail

SCRIPTS_DIR="$(cd -- "$(dirname -- "$0")" && pwd -P)"
ROOT="$(dirname -- "$SCRIPTS_DIR")"
BUILD="$ROOT/build"
# shellcheck disable=SC1091
source "$SCRIPTS_DIR/panvk-env.sh"

make -C "$ROOT" >/dev/null

PROBE="$BUILD/stability_probe"
RESIZE="$BUILD/resize_oldswapchain_probe"
RT_PROBE="$BUILD/rt_scene_probe"
DVFS_PROBE="$SCRIPTS_DIR/dvfs_ddr_probe.sh"

# Optional -O0 debug driver for assertion trap check
O0_SO="${PANVK_O0_SO:-}"
if [ -z "$O0_SO" ] && [ -f "${PANVK_RELEASE_DIR:-$ROOT/../mesa-port-backups/release}/current/libvulkan_panfrost-o0.so" ]; then
    O0_SO="${PANVK_RELEASE_DIR:-$ROOT/../mesa-port-backups/release}/current/libvulkan_panfrost-o0.so"
fi

export DISPLAY="$PANVK_X11_DISPLAY"
export LC_ALL=C
export PANVK_KBASE_WSI_NATIVE=1 PANVK_KBASE_DRI3=raw WSI_X11_TERMUX=1

read_real_gpu_mhz() {
    local khz
    khz=$(panvk_read_gpu_khz)
    if [ -n "$khz" ] && [ "$khz" != "N/A" ]; then
        echo $((khz / 1000))
    else
        echo "N/A"
    fi
}

read_ddr_mhz() {
    local hz
    hz=$(cat /sys/class/devfreq/mtk-dvfsrc-devfreq/cur_freq 2>/dev/null || echo 0)
    echo $((hz / 1000000))
}

echo "============================================================"
echo " PanVK kbase Diagnostic Suite v2 (RT + KRAID + DVFS + VVL)"
echo "============================================================"
if [ -n "${PANVK_SO:-}" ] && [ -f "$PANVK_SO" ]; then
    echo "Installed .so : $(sha256sum "$PANVK_SO" | awk '{print $1}') ($PANVK_SO)"
fi
echo "DISPLAY       : $DISPLAY (wrapper=${PANVK_RUN_WRAPPER:-direct})"
echo "Idle GPU/DDR  : GPU=$(read_real_gpu_mhz) MHz | DDR=$(read_ddr_mhz) MHz | DCS=$(head -n 1 /sys/kernel/ged/hal/dcs_mode 2>/dev/null || echo N/A)"
echo ""

if pgrep -af 'deqp-vk|vkmark|glmark2|rt_scene_probe' >/dev/null 2>&1; then
    echo "[WARN] Another GPU workload is currently running! Results may show contention:"
    pgrep -af 'deqp-vk|vkmark|glmark2|rt_scene_probe' || true
    echo ""
fi

echo "=== [1/8] Live GPU / DDR / DCS DVFS Boost & Multi-Process Restore ==="
if [ -w /sys/kernel/ged/hal/custom_boost_gpu_freq ] && [ -w /sys/kernel/ged/hal/dcs_mode ]; then
    "$DVFS_PROBE"
else
    echo "[SKIP] MTK GED/DVFSRC sysfs nodes not present or not writable"
fi
echo ""

echo "=== [2/8] Real 1280x720 GPU Ray Tracing (Bifrost vs KRAID + Pixel Parity) ==="
if panvk_gpu_has_rt; then
    env -u DISPLAY -u WAYLAND_DISPLAY timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RT_PROBE" 1280 720 30 /tmp/diag_rt_bi.ppm
    if env -u DISPLAY -u WAYLAND_DISPLAY PAN_USE_KRAID=all timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RT_PROBE" 1280 720 30 /tmp/diag_rt_kr.ppm 2>&1; then
        python3 - <<'PY'
a = open('/tmp/diag_rt_bi.ppm', 'rb').read()
b = open('/tmp/diag_rt_kr.ppm', 'rb').read()
assert len(a) == len(b)
off = a.index(b'255\n') + 4
pa, pb = a[off:], b[off:]
diffs = [abs(x - y) for x, y in zip(pa, pb)]
nz = sum(1 for d in diffs if d > 0)
mx = max(diffs)
print(f"RT_BIFROST_VS_KRAID bytes={len(pa)} diff_channels={nz} max_abs_diff={mx} -> {'PASS' if mx <= 1 else 'FAIL'}")
assert mx <= 1
PY
    else
        echo "[SKIP] KRAID RT check unavailable on this build/GPU"
    fi
    rm -f /tmp/diag_rt_bi.ppm /tmp/diag_rt_kr.ppm
else
    echo "[SKIP] GPU/driver does not advertise VK_KHR_ray_query + VK_KHR_acceleration_structure"
fi
echo ""

echo "=== [3/8] Lifecycle & FD/Memory Leak Checks (-O3 system ICD) ==="
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" device-leak 20
timeout 40 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" swapchain-leak 50
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RESIZE"
echo ""

echo "=== [4/8] Frame-Pacing, Stutter & Breakdown (FIFO / MAILBOX / IMMEDIATE) ==="
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing fifo 240 640 360
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing mailbox 1000 640 360
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing immediate 400 640 360
echo ""

echo "=== [5/8] Concurrent Multi-Client GPU Contention (FIFO UI + MAILBOX load) ==="
panvk_exec "$PROBE" pacing mailbox 1200 640 360 > /tmp/diag_bg_mailbox.txt 2>&1 &
BG_PID=$!
sleep 0.2
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing fifo 180 480 320 || true
wait "$BG_PID" || true
echo "Background MAILBOX client: $(cat /tmp/diag_bg_mailbox.txt)"
rm -f /tmp/diag_bg_mailbox.txt
echo ""

echo "=== [6/8] Debug (-O0 + KRAID) Assertion Trap Check ==="
if [ -n "$O0_SO" ] && [ -f "$O0_SO" ]; then
    O0_ICD=/tmp/diag_o0_icd.json
    python3 - "$O0_SO" > "$O0_ICD" <<'PY'
import json, sys
json.dump({"file_format_version": "1.0.1", "ICD": {
    "api_version": "1.4.352", "library_arch": "64", "library_path": sys.argv[1],
}}, sys.stdout)
PY
    VK_DRIVER_FILES="$O0_ICD" VK_ICD_FILENAMES="$O0_ICD" timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RESIZE"
    VK_DRIVER_FILES="$O0_ICD" VK_ICD_FILENAMES="$O0_ICD" timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing mailbox 200 480 320
    VK_DRIVER_FILES="$O0_ICD" VK_ICD_FILENAMES="$O0_ICD" timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" swapchain-leak 15
    if panvk_gpu_has_rt; then
        env -u DISPLAY -u WAYLAND_DISPLAY VK_DRIVER_FILES="$O0_ICD" VK_ICD_FILENAMES="$O0_ICD" \
            PAN_USE_KRAID=all timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RT_PROBE" 640 360 3 || true
    fi
    rm -f "$O0_ICD"
else
    echo "[SKIP] -O0 library not configured (set PANVK_O0_SO to enable)"
fi
echo ""

echo "=== [7/8] Strict Khronos Vulkan Validation Layer (VVL) Gate ==="
if [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
    VAL_LOG=/tmp/diag_vvl_wsi.log
    VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_LAYERS_DISABLE='' \
        timeout 40 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PROBE" pacing mailbox 60 320 240 >"$VAL_LOG" 2>&1 || true
    VVL_ERRS=$(grep -c 'Validation Error' "$VAL_LOG" || true)
    VVL_WARNS=$(grep -c 'Validation Warning\|Performance Warning' "$VAL_LOG" || true)
    echo "VVL stability_probe(mailbox): errors=${VVL_ERRS} warnings=${VVL_WARNS}"
    grep -E 'PACING|Validation Error|FAIL' "$VAL_LOG" | head -n 10 || true
    rm -f "$VAL_LOG"
    test "$VVL_ERRS" -eq 0

    if panvk_gpu_has_rt; then
        VAL_RT=/tmp/diag_vvl_rt.log
        env -u DISPLAY -u WAYLAND_DISPLAY VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_LAYERS_DISABLE='' \
            timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$RT_PROBE" 640 360 3 >"$VAL_RT" 2>&1 || true
        RT_ERRS=$(grep -c 'Validation Error' "$VAL_RT" || true)
        RT_WARNS=$(grep -c 'Validation Warning\|Performance Warning' "$VAL_RT" || true)
        echo "VVL rt_scene_probe(640x360): errors=${RT_ERRS} warnings=${RT_WARNS}"
        grep -E 'RT_SCENE|Validation Error|FAIL' "$VAL_RT" | head -n 10 || true
        rm -f "$VAL_RT"
        test "$RT_ERRS" -eq 0
    fi
else
    echo "[SKIP] VkLayer_khronos_validation not installed"
fi
echo ""

echo "=== [8/8] Performance & Real GPU/DDR Frequency Profile ==="
VKMARK_BIN="${PANVK_VKMARK_BIN:-}"
if [ -z "$VKMARK_BIN" ]; then
    if [ -x /usr/bin/vkmark.real ]; then VKMARK_BIN=/usr/bin/vkmark.real
    elif command -v vkmark >/dev/null 2>&1; then VKMARK_BIN="$(command -v vkmark)"
    fi
fi
if [ -n "$VKMARK_BIN" ]; then
    sample_clocks() {
        local gpu_out=$1 ddr_out=$2 set_out=$3
        : > "$gpu_out"; : > "$ddr_out"; : > "$set_out"
        for _ in $(seq 1 20); do
            read_real_gpu_mhz >> "$gpu_out"
            read_ddr_mhz >> "$ddr_out"
            cat /sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq 2>/dev/null | awk '{print int($1/1000000)}' >> "$set_out" || echo "N/A" >> "$set_out"
            sleep 0.1
        done
    }
    sample_clocks /tmp/diag_gpu_hl.txt /tmp/diag_ddr_hl.txt /tmp/diag_set_hl.txt &
    FPID=$!
    timeout 20 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$VKMARK_BIN" --winsys headless -s 800x600 -b cube:duration=2 2>&1 | grep -E '\[cube\]|vkmark Score'
    wait "$FPID" || true
    echo "Headless cube GPU (MHz)     : $(tr '\n' ' ' < /tmp/diag_gpu_hl.txt)"
    echo "Headless cube DDR (MHz)     : $(tr '\n' ' ' < /tmp/diag_ddr_hl.txt)"
    echo "Headless cube set_freq (MHz): $(tr '\n' ' ' < /tmp/diag_set_hl.txt)"

    sample_clocks /tmp/diag_gpu_x11.txt /tmp/diag_ddr_x11.txt /tmp/diag_set_x11.txt &
    FPID=$!
    timeout 20 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$VKMARK_BIN" --winsys xcb -p mailbox -s 800x600 -b cube:duration=2 2>&1 | grep -E '\[cube\]|vkmark Score'
    wait "$FPID" || true
    echo "X11 mailbox cube GPU (MHz)  : $(tr '\n' ' ' < /tmp/diag_gpu_x11.txt)"
    echo "X11 mailbox cube DDR (MHz)  : $(tr '\n' ' ' < /tmp/diag_ddr_x11.txt)"
    echo "X11 mailbox set_freq (MHz)  : $(tr '\n' ' ' < /tmp/diag_set_x11.txt)"

    if command -v strace >/dev/null 2>&1 && [ -z "${PANVK_RUN_WRAPPER:-}" ]; then
        echo "--- strace -fc on 2s vkmark headless cube ---"
        strace -fc -S time timeout 15 "$VKMARK_BIN" --winsys headless -s 800x600 -b cube:duration=2 >/dev/null 2>/tmp/diag_strace.txt || true
        head -n 20 /tmp/diag_strace.txt
    fi
    rm -f /tmp/diag_gpu_*.txt /tmp/diag_ddr_*.txt /tmp/diag_set_*.txt /tmp/diag_strace.txt
else
    echo "[SKIP] vkmark not installed"
fi
echo ""
echo "DIAGNOSTIC_SUITE_V2_COMPLETED"
