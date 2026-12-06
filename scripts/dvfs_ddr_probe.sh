#!/usr/bin/env bash
# PanVK kbase Live GPU / DDR / DCS DVFS Boost & Multi-Process Restore Probe
set -euo pipefail

SCRIPTS_DIR="$(cd -- "$(dirname -- "$0")" && pwd -P)"
ROOT="$(dirname -- "$SCRIPTS_DIR")"
RT_PROBE="${PANVK_RT_PROBE:-$ROOT/build/rt_scene_probe}"

if [ ! -x "$RT_PROBE" ]; then
    make -C "$ROOT" build/rt_scene_probe build/rt_scene.comp.spv >/dev/null
fi

DDR_CUR=/sys/class/devfreq/mtk-dvfsrc-devfreq/cur_freq
DDR_MAX=/sys/class/devfreq/mtk-dvfsrc-devfreq/max_freq
DDR_SET=/sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq
GED_BOOST=/sys/kernel/ged/hal/custom_boost_gpu_freq
GED_DCS=/sys/kernel/ged/hal/dcs_mode
GED_CUR=/sys/kernel/ged/hal/current_freqency
GED_CNT=/sys/kernel/ged/hal/total_gpu_freq_level_count

# This probe verifies the boost plumbing (OPP 0 / max DDR / DCS off), clean
# restore, multi-process anti-clobber, and SIGKILL recovery. The default `auto`
# governor scales continuously across all OPPs based on CSF GPU busy telemetry,
# so pin the deterministic `max` profile here; `auto` behaviour is covered by
# paced workloads.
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
    if [ -r "$GED_CUR" ]; then
        awk '{print $2}' "$GED_CUR" 2>/dev/null || echo "N/A"
    elif sudo -n test -r "$GED_CUR" 2>/dev/null; then
        sudo -n awk '{print $2}' "$GED_CUR" 2>/dev/null || echo "N/A"
    else
        echo "N/A(root-only)"
    fi
}

# 1. Check sysfs node presence & write permissions
for node in "$DDR_SET" "$GED_BOOST" "$GED_DCS"; do
    if [ ! -e "$node" ]; then
        fail "Missing sysfs node: $node (MediaTek Dimensity GED/DVFSRC required)"
    fi
    if [ ! -w "$node" ]; then
        fail "Sysfs node NOT writable by current user ($(id -un)): $node ($(ls -ld "$node"))"
    fi
done

MAX_DDR_MHZ=$(( $(cat "$DDR_MAX") / 1000000 ))
IDLE_OPP=$(( $(cat "$GED_CNT") - 1 ))

# 2. Idle baseline check
IDLE_DDR=$(read_ddr_mhz)
IDLE_BOOST=$(read_gpu_boost_opp)
IDLE_DCS=$(read_dcs_state)
IDLE_GPU=$(read_real_gpu_khz)
echo "DVFS_IDLE ddr_mhz=${IDLE_DDR} (max=${MAX_DDR_MHZ}) gpu_khz=${IDLE_GPU} boost_opp=${IDLE_BOOST} (idle_opp=${IDLE_OPP}) dcs=${IDLE_DCS}"

# 3. Single-process active boost + clean restore check (120 frames ~0.6s so DVFSRC settles)
env -u DISPLAY -u WAYLAND_DISPLAY "$RT_PROBE" 1280 720 120 >/dev/null 2>&1 &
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
POST1_SET=$(cat "$DDR_SET" | tr -d '[:space:]')
POST1_BOOST=$(read_gpu_boost_opp)
POST1_DCS=$(read_dcs_state)
echo "DVFS_SINGLE active(ddr_mhz=${ACTIVE_DDR} set_mhz=${ACTIVE_SET} gpu_khz=${ACTIVE_GPU} boost_opp=${ACTIVE_BOOST} dcs=${ACTIVE_DCS}) -> restored(ddr_mhz=${POST1_DDR} set_freq=${POST1_SET} boost_opp=${POST1_BOOST} dcs=${POST1_DCS})"

[ "$ACTIVE_SET" -ge $((MAX_DDR_MHZ - 200)) ] || fail "Driver did not request max DDR set_freq (${ACTIVE_SET} < ${MAX_DDR_MHZ})"
[ "$ACTIVE_DDR" -ge $((MAX_DDR_MHZ - 200)) ] || fail "DDR cur_freq did not reach max (${ACTIVE_DDR} < ${MAX_DDR_MHZ})"
[ "$ACTIVE_BOOST" -eq 0 ] || fail "GPU custom_boost_gpu_freq did not reach OPP 0 (got ${ACTIVE_BOOST})"
[ "$ACTIVE_DCS" = "disabled(12c)" ] || fail "DCS did not disable to 12 cores (got ${ACTIVE_DCS})"
[ "$POST1_SET" = "0" ] || fail "DDR set_freq not restored to 0 after exit (got ${POST1_SET})"
[ "$POST1_BOOST" -ne 0 ] || fail "GPU boost_opp stuck at 0 after exit"

# 4. Two-process powerd anti-clobber check
env -u DISPLAY -u WAYLAND_DISPLAY "$RT_PROBE" 1280 720 300 >/dev/null 2>&1 &
P_LONG=$!
sleep 0.25
env -u DISPLAY -u WAYLAND_DISPLAY "$RT_PROBE" 640 360 10 >/dev/null 2>&1 &
P_SHORT=$!
wait "$P_SHORT"
sleep 0.08
kill -0 "$P_LONG" 2>/dev/null || fail "Long process exited prematurely before anti-clobber check"
MID_SET=$(cat "$DDR_SET" | tr -d '[:space:]')
MID_BOOST=$(read_gpu_boost_opp)
MID_DCS=$(read_dcs_state)
MID_DDR=$(read_ddr_mhz)
wait "$P_LONG"
sleep 0.1
END_SET=$(cat "$DDR_SET" | tr -d '[:space:]')
END_BOOST=$(read_gpu_boost_opp)
END_DCS=$(read_dcs_state)
END_DDR=$(read_ddr_mhz)
echo "DVFS_MULTI_PROC after_short_exit(ddr_mhz=${MID_DDR} set_freq=${MID_SET} boost_opp=${MID_BOOST} dcs=${MID_DCS}) -> after_all_exit(ddr_mhz=${END_DDR} set_freq=${END_SET} boost_opp=${END_BOOST} dcs=${END_DCS})"

[ "$MID_SET" != "0" ] || fail "Multi-process clobber! Short process reset DDR set_freq=0 while long process still active!"
[ "$MID_BOOST" -eq 0 ] || fail "Multi-process clobber! Short process reset boost_opp=${MID_BOOST} while long process still active!"
[ "$END_SET" = "0" ] || fail "Final DDR set_freq not restored to 0 (got ${END_SET})"
[ "$END_BOOST" -eq "$IDLE_OPP" ] || fail "Final boost_opp not restored (got ${END_BOOST})"

# 5. Client SIGKILL recovery check (socket-bound vote must revoke on abrupt death)
env -u DISPLAY -u WAYLAND_DISPLAY "$RT_PROBE" 1280 720 600 >/dev/null 2>&1 &
P_KILL=$!
sleep 0.30
kill -0 "$P_KILL" 2>/dev/null || fail "SIGKILL probe client exited prematurely"
PRE_KILL_BOOST=$(read_gpu_boost_opp)
kill -9 "$P_KILL" 2>/dev/null || true
wait "$P_KILL" 2>/dev/null || true
sleep 0.15
KILL_SET=$(cat "$DDR_SET" | tr -d '[:space:]')
KILL_BOOST=$(read_gpu_boost_opp)
KILL_DCS=$(read_dcs_state)
KILL_DDR=$(read_ddr_mhz)
echo "DVFS_SIGKILL_CLIENT pre_boost=${PRE_KILL_BOOST} -> after_sigkill(ddr_mhz=${KILL_DDR} set_freq=${KILL_SET} boost_opp=${KILL_BOOST} dcs=${KILL_DCS})"

[ "$PRE_KILL_BOOST" -eq 0 ] || fail "SIGKILL client did not reach OPP 0 before kill (got ${PRE_KILL_BOOST})"
[ "$KILL_SET" = "0" ] || fail "DDR set_freq stuck at ${KILL_SET} after client SIGKILL!"
[ "$KILL_BOOST" -eq "$IDLE_OPP" ] || fail "GPU boost_opp stuck at ${KILL_BOOST} after client SIGKILL!"

# 6. Arbiter SIGKILL guardian failsafe check (when panvk-kbase-powerd is active)
DPID=$(pgrep -x panvk-kbase-pow 2>/dev/null | head -n 1 || true)
if [ -n "$DPID" ]; then
    env -u DISPLAY -u WAYLAND_DISPLAY "$RT_PROBE" 1280 720 600 >/dev/null 2>&1 &
    P_ARBK=$!
    sleep 0.30
    kill -STOP "$P_ARBK" 2>/dev/null || true
    DPID=$(pgrep -x panvk-kbase-pow 2>/dev/null | head -n 1 || true)
    if [ -n "$DPID" ]; then
        kill -9 "$DPID" 2>/dev/null || true
        sleep 0.15
        G_SET=$(cat "$DDR_SET" | tr -d '[:space:]')
        G_BOOST=$(read_gpu_boost_opp)
        G_DDR=$(read_ddr_mhz)
        echo "DVFS_SIGKILL_ARBITER after_sigkill(ddr_mhz=${G_DDR} set_freq=${G_SET} boost_opp=${G_BOOST})"
        kill -CONT "$P_ARBK" 2>/dev/null || true
        kill -9 "$P_ARBK" 2>/dev/null || true
        wait "$P_ARBK" 2>/dev/null || true
        [ "$G_SET" = "0" ] || fail "Guardian did not restore DDR set_freq=0 after arbiter SIGKILL (got ${G_SET})"
        [ "$G_BOOST" -eq "$IDLE_OPP" ] || fail "Guardian did not restore boost_opp=${IDLE_OPP} after arbiter SIGKILL (got ${G_BOOST})"
    else
        kill -CONT "$P_ARBK" 2>/dev/null || true
        kill -9 "$P_ARBK" 2>/dev/null || true
        wait "$P_ARBK" 2>/dev/null || true
    fi
fi

echo "DVFS_DDR_PROBE PASS"
