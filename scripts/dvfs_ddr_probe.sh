#!/usr/bin/env bash
# PanVK kbase Live GPU / DDR / DCS DVFS Boost & Multi-Process Restore Probe
set -euo pipefail

SCRIPTS_DIR="$(cd -- "$(dirname -- "$0")" && pwd -P)"
ROOT="$(dirname -- "$SCRIPTS_DIR")"
# shellcheck disable=SC1091
source "$SCRIPTS_DIR/panvk-env.sh"
RT_PROBE="${PANVK_RT_PROBE:-$ROOT/build/rt_scene_probe}"

USE_RT_LOAD=0
if panvk_gpu_has_rt; then
    if [ ! -x "$RT_PROBE" ]; then
        make -C "$ROOT" build/rt_scene_probe build/rt_scene.comp.spv >/dev/null
    fi
    USE_RT_LOAD=1
fi

run_gpu_load() {
    local dur_frames=$1
    local res="${2:-1280 720}"
    local w h
    read -r w h <<< "$res"
    if [ "$USE_RT_LOAD" -eq 1 ]; then
        ( unset DISPLAY WAYLAND_DISPLAY; panvk_exec "$RT_PROBE" "$w" "$h" "$dur_frames" ) >/dev/null 2>&1
    elif command -v vkmark >/dev/null 2>&1; then
        local sec=1
        local vkmark_bin="${PANVK_VKMARK_BIN:-}"
        if [ -z "$vkmark_bin" ]; then
            if [ -x /usr/bin/vkmark.real ]; then vkmark_bin=/usr/bin/vkmark.real
            else vkmark_bin="$(command -v vkmark)"; fi
        fi
        [ "$dur_frames" -le 20 ] && sec=0.25
        ( unset DISPLAY WAYLAND_DISPLAY; panvk_exec "$vkmark_bin" --winsys headless -s 800x600 -b "cube:duration=${sec}" ) >/dev/null 2>&1
    else
        ( unset DISPLAY WAYLAND_DISPLAY; panvk_exec "$ROOT/prebuilt/arm64/cache-submit-bench" 512 64 ) >/dev/null 2>&1
    fi
}

host_exec() {
    if [ -n "${PANVK_RUN_WRAPPER:-}" ]; then
        "$PANVK_RUN_WRAPPER" "$@"
    else
        "$@"
    fi
}

find_powerd_pid() {
    host_exec pgrep -x panvk-kbase-pow 2>/dev/null | head -n 1 || true
}

find_probe_pid() {
    if [ -n "${PANVK_RUN_WRAPPER:-}" ]; then
        host_exec pgrep -n rt_scene_probe 2>/dev/null || true
    else
        echo "${1:-}"
    fi
}

DDR_CUR=/sys/class/devfreq/mtk-dvfsrc-devfreq/cur_freq
DDR_MAX=/sys/class/devfreq/mtk-dvfsrc-devfreq/max_freq
DDR_SET=/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq
GED_BOOST=/sys/kernel/ged/hal/custom_boost_gpu_freq
GED_DCS=/sys/kernel/ged/hal/dcs_mode
GED_CUR=/sys/kernel/ged/hal/current_freqency
GED_CNT=/sys/kernel/ged/hal/total_gpu_freq_level_count

# This probe verifies the boost plumbing (OPP 0 / max DDR / DCS off), clean
# restore and multi-process anti-clobber. The default `auto` governor ramps
# progressively (T3 -> T6) based on frame pacing, so pin the deterministic
# `max` profile here; `auto` behaviour is covered by the paced stability run.
export PANVK_KBASE_MTK_PROFILE="${PANVK_KBASE_MTK_PROFILE:-max}"

fail() {
    echo "DVFS_DDR_PROBE FAIL: $*" >&2
    exit 1
}

read_ddr_mhz() {
    local hz
    hz=$(cat "$DDR_CUR" 2>/dev/null || echo 0)
    echo $((hz / 1000000))
}

read_gpu_boost_opp() {
    head -n 1 "$GED_BOOST" 2>/dev/null | tr -d '[:space:]'
}

read_dcs_state() {
    if head -n 1 "$GED_DCS" 2>/dev/null | grep -qi "disabled"; then
        echo "disabled(12c)"
    else
        local cores
        cores=$(grep -oE 'Current in use core num: [0-9]+' "$GED_DCS" 2>/dev/null | awk '{print $NF}' || echo "?")
        echo "enabled(${cores}c)"
    fi
}

read_real_gpu_khz() {
    panvk_read_gpu_khz
}

# 1. Check sysfs node presence & write permissions
HAS_DDR_SET=1
for node in "$GED_BOOST" "$GED_DCS"; do
    if [ ! -e "$node" ]; then
        fail "Missing sysfs node: $node (MediaTek Dimensity GED required)"
    fi
    if [ ! -w "$node" ]; then
        fail "Sysfs node NOT writable by current user ($(id -un)): $node ($(ls -ld "$node"))"
    fi
done
if [ ! -e "$DDR_SET" ] || [ ! -w "$DDR_SET" ]; then
    HAS_DDR_SET=0
    echo "WARN: DVFSRC userspace set_freq unavailable/unwritable ($DDR_SET); checking GPU boost + DCS only" >&2
fi

MAX_DDR_MHZ=0
if [ -r "$DDR_MAX" ]; then
    MAX_DDR_MHZ=$(( $(cat "$DDR_MAX") / 1000000 ))
fi
IDLE_OPP=$(( $(cat "$GED_CNT") - 1 ))

# 2. Idle baseline check
IDLE_DDR=$(read_ddr_mhz)
IDLE_BOOST=$(read_gpu_boost_opp)
IDLE_DCS=$(read_dcs_state)
IDLE_GPU=$(read_real_gpu_khz)
echo "DVFS_IDLE ddr_mhz=${IDLE_DDR} (max=${MAX_DDR_MHZ}) gpu_khz=${IDLE_GPU} boost_opp=${IDLE_BOOST} (idle_opp=${IDLE_OPP}) dcs=${IDLE_DCS}"

# 3. Single-process active boost + clean restore check (120 frames ~0.6s so DVFSRC settles)
run_gpu_load 120 &
P1=$!
ACTIVE_DDR=0
ACTIVE_SET=0
ACTIVE_BOOST=999
ACTIVE_DCS="unknown"
ACTIVE_GPU="N/A"
for _ in $(seq 1 20); do
    sleep 0.04
    d=$(read_ddr_mhz)
    s=$(($(cat "$DDR_SET" 2>/dev/null || echo 0) / 1000000))
    b=$(read_gpu_boost_opp)
    c=$(read_dcs_state)
    g=$(read_real_gpu_khz)
    if [ "$d" -gt "$ACTIVE_DDR" ]; then ACTIVE_DDR=$d; fi
    if [ "$s" -gt "$ACTIVE_SET" ]; then ACTIVE_SET=$s; fi
    if [ "$b" -lt "$ACTIVE_BOOST" ]; then ACTIVE_BOOST=$b; fi
    if [ "$c" = "disabled(12c)" ]; then ACTIVE_DCS=$c; fi
    if [ "$g" != "N/A" ] && [ "$g" != "N/A(root-only)" ]; then
        if [ "$ACTIVE_GPU" = "N/A" ] || [ "$g" -gt "$ACTIVE_GPU" ]; then ACTIVE_GPU=$g; fi
    fi
    kill -0 "$P1" 2>/dev/null || break
done
wait "$P1"
sleep 0.1
POST1_DDR=$(read_ddr_mhz)
POST1_SET=$(cat "$DDR_SET" 2>/dev/null | tr -d '[:space:]' || echo 0)
POST1_BOOST=$(read_gpu_boost_opp)
POST1_DCS=$(read_dcs_state)
echo "DVFS_SINGLE active(ddr_mhz=${ACTIVE_DDR} set_mhz=${ACTIVE_SET} gpu_khz=${ACTIVE_GPU} boost_opp=${ACTIVE_BOOST} dcs=${ACTIVE_DCS}) -> restored(ddr_mhz=${POST1_DDR} set_freq=${POST1_SET} boost_opp=${POST1_BOOST} dcs=${POST1_DCS})"

if [ "$HAS_DDR_SET" -eq 1 ] && [ "$MAX_DDR_MHZ" -gt 0 ]; then
    [ "$ACTIVE_SET" -ge $((MAX_DDR_MHZ - 200)) ] || fail "Driver did not request max DDR set_freq (${ACTIVE_SET} < ${MAX_DDR_MHZ})"
    [ "$ACTIVE_DDR" -ge $((MAX_DDR_MHZ - 200)) ] || fail "DDR cur_freq did not reach max (${ACTIVE_DDR} < ${MAX_DDR_MHZ})"
    [ "$POST1_SET" = "0" ] || fail "DDR set_freq not restored to 0 after exit (got ${POST1_SET})"
fi
[ "$ACTIVE_BOOST" -eq 0 ] || fail "GPU custom_boost_gpu_freq did not reach OPP 0 (got ${ACTIVE_BOOST})"
[ "$ACTIVE_DCS" = "disabled(12c)" ] || fail "DCS did not disable to 12 cores (got ${ACTIVE_DCS})"
[ "$POST1_BOOST" -ne 0 ] || fail "GPU boost_opp stuck at 0 after exit"

# 4. Two-process flock anti-clobber check
run_gpu_load 300 "1280 720" &
P_LONG=$!
sleep 0.25
run_gpu_load 10 "640 360" &
P_SHORT=$!
wait "$P_SHORT"
sleep 0.08
kill -0 "$P_LONG" 2>/dev/null || fail "Long process exited prematurely before anti-clobber check"
MID_SET=$(cat "$DDR_SET" 2>/dev/null | tr -d '[:space:]' || echo 0)
MID_BOOST=$(read_gpu_boost_opp)
MID_DCS=$(read_dcs_state)
MID_DDR=$(read_ddr_mhz)
wait "$P_LONG"
sleep 0.1
END_SET=$(cat "$DDR_SET" 2>/dev/null | tr -d '[:space:]' || echo 0)
END_BOOST=$(read_gpu_boost_opp)
END_DCS=$(read_dcs_state)
END_DDR=$(read_ddr_mhz)
echo "DVFS_MULTI_PROC after_short_exit(ddr_mhz=${MID_DDR} set_freq=${MID_SET} boost_opp=${MID_BOOST} dcs=${MID_DCS}) -> after_all_exit(ddr_mhz=${END_DDR} set_freq=${END_SET} boost_opp=${END_BOOST} dcs=${END_DCS})"

if [ "$HAS_DDR_SET" -eq 1 ]; then
    [ "$MID_SET" != "0" ] || fail "Multi-process clobber! Short process reset DDR set_freq=0 while long process still active!"
    [ "$END_SET" = "0" ] || fail "Final DDR set_freq not restored to 0 (got ${END_SET})"
fi
[ "$MID_BOOST" -eq 0 ] || fail "Multi-process clobber! Short process reset boost_opp=${MID_BOOST} while long process still active!"
[ "$END_BOOST" -eq "$IDLE_OPP" ] || [ "$END_BOOST" -ne 0 ] || fail "Final boost_opp not restored (got ${END_BOOST})"

# 5. Client SIGKILL recovery check (socket-bound vote must revoke on abrupt death)
run_gpu_load 600 "1280 720" &
P_KILL=$!
sleep 0.30
kill -0 "$P_KILL" 2>/dev/null || fail "SIGKILL probe client exited prematurely"
HP_KILL=$(find_probe_pid "$P_KILL")
PRE_KILL_BOOST=$(read_gpu_boost_opp)
if [ -n "$HP_KILL" ]; then
    host_exec kill -9 "$HP_KILL" 2>/dev/null || true
fi
kill -9 "$P_KILL" 2>/dev/null || true
wait "$P_KILL" 2>/dev/null || true
sleep 0.15
KILL_SET=$(cat "$DDR_SET" 2>/dev/null | tr -d '[:space:]' || echo 0)
KILL_BOOST=$(read_gpu_boost_opp)
KILL_DCS=$(read_dcs_state)
KILL_DDR=$(read_ddr_mhz)
echo "DVFS_SIGKILL_CLIENT pre_boost=${PRE_KILL_BOOST} -> after_sigkill(ddr_mhz=${KILL_DDR} set_freq=${KILL_SET} boost_opp=${KILL_BOOST} dcs=${KILL_DCS})"

[ "$PRE_KILL_BOOST" -eq 0 ] || fail "SIGKILL client did not reach OPP 0 before kill (got ${PRE_KILL_BOOST})"
if [ "$HAS_DDR_SET" -eq 1 ]; then
    [ "$KILL_SET" = "0" ] || fail "DDR set_freq stuck at ${KILL_SET} after client SIGKILL!"
fi
[ "$KILL_BOOST" -eq "$IDLE_OPP" ] || fail "GPU boost_opp stuck at ${KILL_BOOST} after client SIGKILL!"

# 6. Arbiter SIGKILL guardian failsafe check (when panvk-kbase-powerd is active)
DPID=$(find_powerd_pid)
if [ -n "$DPID" ]; then
    run_gpu_load 600 "1280 720" &
    P_ARBK=$!
    sleep 0.30
    HP_ARBK=$(find_probe_pid "$P_ARBK")
    if [ -n "$HP_ARBK" ]; then
        host_exec kill -STOP "$HP_ARBK" 2>/dev/null || true
    else
        kill -STOP "$P_ARBK" 2>/dev/null || true
    fi
    DPID=$(find_powerd_pid)
    if [ -n "$DPID" ]; then
        host_exec kill -9 "$DPID" 2>/dev/null || true
        sleep 0.15
        G_SET=$(cat "$DDR_SET" 2>/dev/null | tr -d '[:space:]' || echo 0)
        G_BOOST=$(read_gpu_boost_opp)
        G_DDR=$(read_ddr_mhz)
        echo "DVFS_SIGKILL_ARBITER after_sigkill(ddr_mhz=${G_DDR} set_freq=${G_SET} boost_opp=${G_BOOST})"
        if [ -n "$HP_ARBK" ]; then
            host_exec kill -CONT "$HP_ARBK" 2>/dev/null || true
            host_exec kill -9 "$HP_ARBK" 2>/dev/null || true
        fi
        kill -CONT "$P_ARBK" 2>/dev/null || true
        kill -9 "$P_ARBK" 2>/dev/null || true
        wait "$P_ARBK" 2>/dev/null || true
        if [ "$HAS_DDR_SET" -eq 1 ]; then
            [ "$G_SET" = "0" ] || fail "Guardian did not restore DDR set_freq=0 after arbiter SIGKILL (got ${G_SET})"
        fi
        [ "$G_BOOST" -eq "$IDLE_OPP" ] || fail "Guardian did not restore boost_opp=${IDLE_OPP} after arbiter SIGKILL (got ${G_BOOST})"
    else
        if [ -n "$HP_ARBK" ]; then
            host_exec kill -CONT "$HP_ARBK" 2>/dev/null || true
            host_exec kill -9 "$HP_ARBK" 2>/dev/null || true
        fi
        kill -CONT "$P_ARBK" 2>/dev/null || true
        kill -9 "$P_ARBK" 2>/dev/null || true
        wait "$P_ARBK" 2>/dev/null || true
        fail "panvk-kbase-powerd disappeared before SIGKILL arbiter check"
    fi
else
    echo "WARN: panvk-kbase-powerd PID not found for step 6" >&2
fi

echo "DVFS_DDR_PROBE PASS"
