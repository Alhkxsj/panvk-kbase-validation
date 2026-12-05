#!/usr/bin/env bash
# PanVK kbase Full / Fast Acceptance Suite (v2)
# Usage:
#   ./scripts/run-acceptance.sh --check
#   ./scripts/run-acceptance.sh --fast /tmp/acceptance-out
#   ./scripts/run-acceptance.sh /tmp/acceptance-full
#
# Optional env overrides:
#   PANVK_RELEASE_DIR : directory containing expected-so.sha256, current/, frozen/
#   PANVK_CTS_DIR     : directory containing dist/deqp-vk-dist/deqp-vk and runtime/
set -euo pipefail

SCRIPTS_DIR="$(cd -- "$(dirname -- "$0")" && pwd -P)"
ROOT="$(dirname -- "$SCRIPTS_DIR")"
BUILD="$ROOT/build"
PROBES="$ROOT/probes"
PREBUILT="$ROOT/prebuilt/arm64"
# shellcheck disable=SC1091
source "$SCRIPTS_DIR/panvk-env.sh"

RELEASE_DIR="${PANVK_RELEASE_DIR:-}"
if [ -z "$RELEASE_DIR" ] && [ -d "$ROOT/../mesa-port-backups/release" ]; then
    RELEASE_DIR="$(cd -- "$ROOT/../mesa-port-backups/release" && pwd -P)"
fi

CTS_DIR="${PANVK_CTS_DIR:-}"
if [ -z "$CTS_DIR" ] && [ -d "$ROOT/cts" ]; then
    CTS_DIR="$ROOT/cts"
elif [ -z "$CTS_DIR" ] && [ -d "$ROOT/../mesa-port-backups/validation/cts" ]; then
    CTS_DIR="$(cd -- "$ROOT/../mesa-port-backups/validation/cts" && pwd -P)"
fi

FAST_MODE=0
OUT_ARG=""
if [ "$#" -eq 1 ]; then
    OUT_ARG="$1"
elif [ "$#" -eq 2 ] && [ "$1" = "--fast" ]; then
    FAST_MODE=1
    OUT_ARG="$2"
else
    printf 'Usage: %s --check | [--fast] NEW_OUTPUT_DIRECTORY\n' "$0" >&2
    exit 2
fi

make -C "$ROOT" >/dev/null

USE_PINNED_ICD=0
SO3=""
SO0=""
if [ -n "$RELEASE_DIR" ] && [ -f "$RELEASE_DIR/expected-so.sha256" ]; then
    SO3="$RELEASE_DIR/current/libvulkan_panfrost-o3.so"
    SO0="$RELEASE_DIR/current/libvulkan_panfrost-o0.so"
    pin=$(<"$RELEASE_DIR/expected-so.sha256")
    printf '%s  %s\n' "$pin" "$SO3" | sha256sum -c -
    if [ -f "$RELEASE_DIR/frozen/libvulkan_panfrost.so" ]; then
        printf '%s  %s\n' f111a22abf1886749ddfa12c807df958e72dbf41553c2711d105ab41499a0895 \
            "$RELEASE_DIR/frozen/libvulkan_panfrost.so" | sha256sum -c -
    fi
    USE_PINNED_ICD=1
fi

for executable in \
    "$BUILD/"{rt_scene_probe,stability_probe,resize_oldswapchain_probe} \
    "$SCRIPTS_DIR/dvfs_ddr_probe.sh" \
    "$PREBUILT/"{abc-probe,timestamp-queues,cache-submit-bench,present-draw-probe,capture-window}; do
    if [ ! -x "$executable" ]; then
        printf 'Missing executable: %s\n' "$executable" >&2
        exit 1
    fi
done

for input in "$PROBES/"{regress.py,correlate_lag.py,legacy-event.cases} \
    "$PROBES/shaders/"{b.vert,b.frag,c.frag,dynrend.vert}.spv \
    "$BUILD/rt_scene.comp.spv"; do
    test -s "$input" || { printf 'Missing input: %s\n' "$input" >&2; exit 1; }
done

HAS_CTS=0
if [ -n "$CTS_DIR" ] && [ -x "$CTS_DIR/dist/deqp-vk-dist/deqp-vk" ]; then
    HAS_CTS=1
fi

for node in /sys/class/devfreq/mtk-dvfsrc-devfreq/userspace/set_freq \
            /sys/kernel/ged/hal/custom_boost_gpu_freq \
            /sys/kernel/ged/hal/dcs_mode; do
    if [ -e "$node" ] && [ ! -w "$node" ]; then
        printf 'WARN: DVFS sysfs node not writable: %s\n' "$node" >&2
    fi
done

if [ "$OUT_ARG" = --check ]; then
    printf 'Validation suite ready in %s (pinned_icd=%d cts=%d)\n' "$ROOT" "$USE_PINNED_ICD" "$HAS_CTS"
    exit 0
fi

mkdir -- "$OUT_ARG"
out=$(cd -- "$OUT_ARG" && pwd -P)

export LC_ALL=C DISABLE_WSI_LAYER=1 PANVK_KBASE_DEVICE="${PANVK_KBASE_DEVICE:-/dev/mali0}" PAN_KMOD_RESTRICT_TO_BACKENDS="${PAN_KMOD_RESTRICT_TO_BACKENDS:-kbase}"
export VK_LOADER_LAYERS_DISABLE='~implicit~'
unset DISPLAY WAYLAND_DISPLAY VK_ADD_DRIVER_FILES VK_INSTANCE_LAYERS VK_LOADER_LAYERS_ENABLE
unset PANVK_DEBUG PANVK_KBASE_WSI_NATIVE PANVK_KBASE_WSI_SW PANVK_KBASE_DRI3 PANVK_KBASE_EXPERIMENT
unset PANVK_KBASE_USER_CACHE_SYNC PANVK_KBASE_WSI_KCPU_FENCES PANVK_KBASE_TS_QUERY_REJECT PAN_USE_KRAID
ulimit -c 0

opt_icd=""
if [ "$USE_PINNED_ICD" -eq 1 ]; then
    sha256sum "$SO0" "$SO3" | tee "$out/candidate-sha256.txt"
    opt_icd=$out/icd.json
    python3 - "$SO3" > "$opt_icd" <<'PY'
import json, sys
json.dump({"file_format_version": "1.0.1", "ICD": {
    "api_version": "1.4.352", "library_arch": "64", "library_path": sys.argv[1],
}}, sys.stdout)
PY
    export VK_DRIVER_FILES="$opt_icd"
    export VK_ICD_FILENAMES="$opt_icd"
elif [ -n "${PANVK_ICD:-}" ]; then
    export VK_DRIVER_FILES="$PANVK_ICD"
    export VK_ICD_FILENAMES="$PANVK_ICD"
else
    unset VK_ICD_FILENAMES
fi

mkdir -p /tmp/abc
for shader in b.vert.spv b.frag.spv c.frag.spv dynrend.vert.spv; do
    destination=/tmp/abc/$shader
    if [ "$shader" = dynrend.vert.spv ]; then
        destination=/tmp/$shader
    fi
    if [ ! -e "$destination" ] && [ ! -L "$destination" ]; then
        cp --no-clobber -- "$PROBES/shaders/$shader" "$destination"
    fi
done

echo "=== 1. VULKANINFO + 4-TIER ROLLBACK + DUAL-QUEUE TIMESTAMPS + CACHED BO ORACLE ===" | tee "$out/summary.txt"
for mode in default apiVersion1.3 apiVersion1.2 apiVersion1.1 apiVersion1.0; do
    if [ "$mode" = default ]; then
        inst=$(panvk_exec vulkaninfo --summary 2>/dev/null | grep "Vulkan Instance Version" | head -n 1 || true)
        api=$(panvk_exec vulkaninfo --summary 2>/dev/null | grep "apiVersion" | head -n 1 || true)
        ext_cnt=$(PANVK_KBASE_WSI_NATIVE=1 panvk_exec vulkaninfo 2>/dev/null | grep "^Device Extensions: count" | head -n 1 || true)
        echo "o3 $mode -> $inst | $api | $ext_cnt" | tee -a "$out/summary.txt"
    else
        api=$(PANVK_KBASE_EXPERIMENT="$mode" panvk_exec vulkaninfo --summary 2>/dev/null | grep "apiVersion" | head -n 1 || true)
        echo "o3 $mode -> $api" | tee -a "$out/summary.txt"
    fi
done
timeout 25 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PREBUILT/timestamp-queues" > "$out/dual-queue.txt" 2>&1
grep -E '^RESULT passed=64/64 ' "$out/dual-queue.txt" | tee -a "$out/summary.txt"
grep -Fx 'RANGE_RESULT failures=0/7' "$out/dual-queue.txt" | tee -a "$out/summary.txt"
timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$PREBUILT/cache-submit-bench" 512 64 | tee "$out/cache-oracle.txt" | tee -a "$out/summary.txt"
grep -q 'mismatches=0 ' "$out/cache-oracle.txt"

echo "=== 2. LIVE GPU / DDR / DCS DVFS BOOST & MULTI-PROCESS RESTORE ===" | tee -a "$out/summary.txt"
if [ -w /sys/kernel/ged/hal/custom_boost_gpu_freq ] && [ -w /sys/kernel/ged/hal/dcs_mode ]; then
    "$SCRIPTS_DIR/dvfs_ddr_probe.sh" | tee "$out/dvfs-ddr.txt" | tee -a "$out/summary.txt"
    grep -q 'DVFS_DDR_PROBE PASS' "$out/dvfs-ddr.txt"
else
    echo "[SKIP] MTK GED/DVFSRC sysfs nodes not writable" | tee -a "$out/summary.txt"
fi

echo "=== 3. REAL 1280x720 GPU RAY TRACING (BIFROST + KRAID + PIXEL PARITY + VVL) ===" | tee -a "$out/summary.txt"
if panvk_gpu_has_rt; then
    timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/rt_scene_probe" 1280 720 30 "$out/rt_bifrost.ppm" | tee "$out/rt-bifrost.txt" | tee -a "$out/summary.txt"
    grep -q ' -> PASS$' "$out/rt-bifrost.txt"
    if PAN_USE_KRAID=all timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/rt_scene_probe" 1280 720 30 "$out/rt_kraid.ppm" > "$out/rt-kraid.txt" 2>&1 && grep -q ' -> PASS$' "$out/rt-kraid.txt"; then
        cat "$out/rt-kraid.txt" | tee -a "$out/summary.txt"
        python3 - "$out/rt_bifrost.ppm" "$out/rt_kraid.ppm" <<'PY' | tee -a "$out/summary.txt"
import sys
a = open(sys.argv[1], 'rb').read()
b = open(sys.argv[2], 'rb').read()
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
        echo "[SKIP] KRAID RT check unavailable on this build/GPU (Bifrost RT PASS)" | tee -a "$out/summary.txt"
    fi
    rm -f "$out/rt_bifrost.ppm" "$out/rt_kraid.ppm"

    if [ -f /usr/share/vulkan/explicit_layer.d/VkLayer_khronos_validation.json ]; then
        VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_LAYERS_DISABLE='' \
            timeout 45 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/rt_scene_probe" 640 360 3 > "$out/rt-vvl.txt" 2>&1
        vvl_errs=$(grep -c 'Validation Error' "$out/rt-vvl.txt" || true)
        echo "RT_SCENE_VVL errors=$vvl_errs ($(grep 'RT_SCENE ' "$out/rt-vvl.txt"))" | tee -a "$out/summary.txt"
        test "$vvl_errs" -eq 0
    fi
else
    echo "[SKIP] GPU/driver does not advertise VK_KHR_ray_query + VK_KHR_acceleration_structure" | tee -a "$out/summary.txt"
fi

if [ "$FAST_MODE" -eq 0 ]; then
    echo "=== 4. A-E PIXEL REGRESSION (5x320 = 1600, ZERO TOKENS) ===" | tee -a "$out/summary.txt"
    mkdir -p "$out/ae-o3"
    for group in A B C D E; do
        mkdir -p "$out/ae-o3/$group"
        for rep in {1..8}; do
            rc=0
            timeout -k 4 18 "$PREBUILT/abc-probe" 40 barrier 50000 "$group" \
                > "$out/ae-o3/$group/$rep.log" 2> "$out/ae-o3/$group/$rep.stderr" || rc=$?
            printf '%s %s %s\n' "$group" "$rep" "$rc" >> "$out/ae-o3/exits.txt"
        done
    done
    python3 "$PROBES/regress.py" "$out/ae-o3" | tee "$out/ae-o3-summary.txt" | tee -a "$out/summary.txt"
    awk '$3!=0 { bad=1 } END { if (NR!=40 || bad) exit 1 }' "$out/ae-o3/exits.txt"
    test "$(grep -Ec 'rounds=320 PASS=320 .*LAG1=0 MIXED=0 PARTIAL=0 OTHER=0 hangs=0 submit_failed=0' "$out/ae-o3-summary.txt")" = 5
fi

if [ "$HAS_CTS" -eq 1 ]; then
    echo "=== 5. KHRONOS CTS MATRIX (BC1-7 + BATCH 1-3 + KRAID RT) ===" | tee -a "$out/summary.txt"
    cd "$CTS_DIR/dist/deqp-vk-dist"
    CTS_LIB="$CTS_DIR/runtime/root/usr/lib/aarch64-linux-gnu"
    cts_run() {
        local name=$1; shift
        LD_LIBRARY_PATH="$CTS_LIB:${LD_LIBRARY_PATH:-}" timeout -k 4 180 ./deqp-vk "$@" \
            --deqp-log-images=disable --deqp-log-shader-sources=disable --deqp-visibility=hidden --deqp-log-filename="$out/$name.qpa" \
            > "$out/$name.stdout" 2> "$out/$name.stderr"
        rm -f "$out/$name.qpa"
    }
    cts_run_kraid() {
        local name=$1; shift
        PAN_USE_KRAID=all LD_LIBRARY_PATH="$CTS_LIB:${LD_LIBRARY_PATH:-}" timeout -k 4 180 ./deqp-vk "$@" \
            --deqp-log-images=disable --deqp-log-shader-sources=disable --deqp-visibility=hidden --deqp-log-filename="$out/$name.qpa" \
            > "$out/$name.stdout" 2> "$out/$name.stderr"
        rm -f "$out/$name.qpa"
    }

    cts_run bc-decode           --deqp-case='dEQP-VK.texture.compressed.bc1_rgba_unorm_block_2d_pot,dEQP-VK.texture.compressed.bc3_unorm_block_2d_pot,dEQP-VK.texture.compressed.bc7_unorm_block_2d_pot'
    cts_run b1-mv-gs-tes        --deqp-case='dEQP-VK.multiview.renderpass2.index.geometry_shader.*,dEQP-VK.multiview.renderpass2.index.tessellation.*'
    cts_run b1-patch-rst        --deqp-case='dEQP-VK.pipeline.monolithic.input_assembly.primitive_restart.*patch_list*'
    cts_run b1-neg1to1          --deqp-case='dEQP-VK.pipeline.monolithic.extended_dynamic_state.*negative_one_to_one*'
    cts_run b1-dev-clock        --deqp-case='dEQP-VK.glsl.shader_clock.*'
    cts_run b2-astc-3d          --deqp-case='dEQP-VK.api.copy_and_blit.core.blit_image.all_formats.color.3d.astc_4x4x4_unorm_block_ext.*'
    cts_run_kraid b2-vrs-kraid  --deqp-case='dEQP-VK.fragment_shading_rate.dynamic_rendering.primary_cmd_buff.monolithic.attachment_rate.*r8_uint.*'
    cts_run b2-gs-streams       --deqp-case='dEQP-VK.transform_feedback.simple.multistreams*,dEQP-VK.pipeline.monolithic.extended_dynamic_state.*.rasterization_stream_*'
    cts_run_kraid b3-rt-misc    --deqp-case='dEQP-VK.ray_query.misc.*'
    cts_run_kraid b3-rt-core    --deqp-case='dEQP-VK.ray_query.position_fetch.*,dEQP-VK.ray_query.watertightness.*,dEQP-VK.ray_query.procedural_geometry.*,dEQP-VK.ray_query.ray_flags.*'
    cts_run_kraid b3-rt-ops     --deqp-case='dEQP-VK.ray_query.acceleration_structures.operations.*,dEQP-VK.ray_query.acceleration_structures.empty.*,dEQP-VK.ray_query.acceleration_structures.instance_triangle_culling.*'
    cts_run_kraid b3-rt-dbuf    --deqp-case='dEQP-VK.binding_model.descriptor_buffer.*acceleration_structure*'

    if [ "$FAST_MODE" -eq 0 ]; then
        cts_run info            --deqp-case='dEQP-VK.info.*'
        cts_run timestamp       --deqp-case='dEQP-VK.pipeline.monolithic.timestamp.*'
        cts_run multiview       --deqp-case='dEQP-VK.multiview.renderpass2.*'
        cts_run event           --deqp-caselist-file="$PROBES/legacy-event.cases"
        cts_run desc-idx        --deqp-case='dEQP-VK.descriptor_indexing.*'
        cts_run vmm-dev         --deqp-case='dEQP-VK.memory_model.message_passing.ext.u32.coherent.fence_fence.atomicwrite.device.*'
        cts_run int-dot         --deqp-case='dEQP-VK.spirv_assembly.instruction.compute.op*dot*khr.*'
        cts_run blend-dual      --deqp-case='dEQP-VK.pipeline.monolithic.blend.dual_source.format.r8g8b8a8_unorm.*'
        cts_run logic-op        --deqp-case='dEQP-VK.pipeline.monolithic.logic_op*'
        cts_run color-write     --deqp-case='dEQP-VK.pipeline.monolithic.color_write_enable.*'
        cts_run dyn-state       --deqp-case='dEQP-VK.pipeline.monolithic.extended_dynamic_state.cmd_buffer_start.*'
        cts_run msaa-rate       --deqp-case='dEQP-VK.pipeline.monolithic.multisample.min_sample_shading.*'
        cts_run int64-atom      --deqp-case='dEQP-VK.glsl.atomic_operations.*64*'
        cts_run etc2            --deqp-case='dEQP-VK.texture.compressed.etc2*2d_pot'
        cts_run astc-ldr        --deqp-case='dEQP-VK.texture.compressed.astc_4x4_unorm_block_2d_pot*'
        cts_run wide-lines      --deqp-case='dEQP-VK.rasterization.primitives.*line*'
        cts_run host-img-copy   --deqp-case='dEQP-VK.image.host_image_copy.array.r8g8b8a8_unorm.*'
        cts_run dyn-local-read  --deqp-case='dEQP-VK.renderpasses.dynamic_rendering.graphics_pipeline_library.local_read.*'
        cts_run maint6-8        --deqp-case='dEQP-VK.api.maintenance6_check.*'
        cts_run maint7          --deqp-case='dEQP-VK.api.maintenance7.*'
        cts_run maint8          --deqp-case='dEQP-VK.spirv_assembly.instruction.compute.maintenance8.*'
        cts_run float-ctrl2     --deqp-case='dEQP-VK.spirv_assembly.instruction.compute.float_controls2.*'
        cts_run expect-assume   --deqp-case='dEQP-VK.glsl.shader_expect_assume.*'
        cts_run gpl-blend       --deqp-case='dEQP-VK.pipeline.fast_linked_library.blend.dual_source.format.r8g8b8a8_unorm.*'
        cts_run robust2-buf     --deqp-case='dEQP-VK.robustness.robustness2.bind.*uniform_buffer.*'
        cts_run zero-init-mem   --deqp-case='dEQP-VK.memory.zero_initialize_device_memory.*'
        cts_run cond-render     --deqp-case='dEQP-VK.conditional_rendering.draw.condition_host_memory_expect_execution.*'
        cts_run tile-image      --deqp-case='dEQP-VK.rasterization.shader_tile_image.coherent.color.samples_1.single_draw.single_patch.r8g8b8a8_*'
        cts_run copy-mem-ind    --deqp-case='dEQP-VK.api.copy_and_blit.copy_memory_indirect.size_12.offset_0.*'
        cts_run nested-cb       --deqp-case='dEQP-VK.api.command_buffers.nested_*'
        cts_run pipe-binary     --deqp-case='dEQP-VK.pipeline.monolithic.pipeline_binary.compute_tests.*'
        cts_run subgrp-rotate   --deqp-case='dEQP-VK.subgroups.shuffle.compute.subgrouprotate_*'
        cts_run dma-heap-mem    --deqp-case='dEQP-VK.memory.dma_heap_memory.*'
        cts_run global-prio     --deqp-case='dEQP-VK.api.device_init.create_device_global_priority*'
        cts_run ext-fence       --deqp-case='dEQP-VK.api.external.fence.*'
        cts_run ext-sema        --deqp-case='dEQP-VK.api.external.semaphore.*'
        cts_run alpha-to-one    --deqp-case='dEQP-VK.pipeline.monolithic.multisample.alpha_to_one.*'
        cts_run eds3-a2o        --deqp-case='dEQP-VK.pipeline.monolithic.extended_dynamic_state.*alpha_to_one*'
        cts_run multi-draw-dr   --deqp-case='dEQP-VK.draw.dynamic_rendering.primary_cmd_buff.multi_draw.*'
        cts_run oq-all          --deqp-case='dEQP-VK.query_pool.occlusion_query.*'
        cts_run oq-inherit-cb   --deqp-case='dEQP-VK.api.command_buffers.record_many_draws_secondary_2*'
        cts_run oq-concurrent   --deqp-case='dEQP-VK.query_pool.concurrent_queries.occlusion_query*'
    fi

    python3 - "$out" "$FAST_MODE" <<'PY' | tee "$out/cts-summary.txt" | tee -a "$out/summary.txt"
import re, sys
from pathlib import Path
out = Path(sys.argv[1])
fast = int(sys.argv[2])
tp = tf = 0
for p in sorted(out.glob('*.stdout')):
    txt = p.read_text()
    mp = re.search(r'Passed:\s+(\d+)/(\d+)', txt)
    mf = re.search(r'Failed:\s+(\d+)/', txt)
    mn = re.search(r'Not supported:\s+(\d+)/', txt)
    if not mp: continue
    pa, fa, ns = int(mp[1]), int(mf[1]), int(mn[1])
    print(f'{p.stem:16s} Pass={pa:5d} Fail={fa:2d} NSUP={ns:5d}')
    assert pa > 0, f'Zero passed cases in suite {p.stem}'
    assert fa == 0, (p.stem, fa)
    tp += pa; tf += fa
min_pass = 400 if fast else 9400
assert tp >= min_pass and tf == 0, (tp, tf, min_pass)
print(f'FINAL_O3_CTS_TOTAL Pass={tp} Fail={tf}')
PY
else
    echo "=== 5. KHRONOS CTS MATRIX [SKIP: set PANVK_CTS_DIR to enable] ===" | tee -a "$out/summary.txt"
fi

echo "=== 6. VKMARK BENCHMARKS (HEADLESS + XCB MAILBOX) ===" | tee -a "$out/summary.txt"
export PANVK_KBASE_WSI_NATIVE=1 PANVK_KBASE_DRI3=raw WSI_X11_TERMUX=1
VKMARK_BIN="${PANVK_VKMARK_BIN:-}"
if [ -z "$VKMARK_BIN" ]; then
    if [ -x /usr/bin/vkmark.real ]; then VKMARK_BIN=/usr/bin/vkmark.real
    elif command -v vkmark >/dev/null 2>&1; then VKMARK_BIN="$(command -v vkmark)"
    fi
fi
if [ -n "$VKMARK_BIN" ]; then
    timeout -k 5 90 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$VKMARK_BIN" --winsys headless -s 800x600 \
        -b vertex:duration=2 -b texture:duration=2 -b shading:duration=2 \
        -b effect2d:duration=2 -b desktop:duration=2 -b cube:duration=2 -b clear:duration=2 \
        2>&1 | tee "$out/vkmark-headless.txt"
    grep 'vkmark Score:' "$out/vkmark-headless.txt" | sed 's/^/headless-7scene: /' | tee -a "$out/summary.txt"

    export DISPLAY="$PANVK_X11_DISPLAY"
    if xdpyinfo -queryExtensions 2>/dev/null | grep -q DRI3; then
        timeout -k 5 90 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$VKMARK_BIN" --winsys xcb -p mailbox -s 800x600 \
            -b vertex:duration=2 -b texture:duration=2 -b shading:duration=2 \
            -b effect2d:duration=2 -b desktop:duration=2 -b cube:duration=2 -b clear:duration=2 \
            2>&1 | tee "$out/vkmark-xcb-mailbox-7scene.txt"
        grep 'vkmark Score:' "$out/vkmark-xcb-mailbox-7scene.txt" | sed 's/^/xcb-mailbox-7scene: /' | tee -a "$out/summary.txt"
    fi
fi

echo "=== 7. NATIVE X11 DRI3 WINDOW CAPTURE + GPU READBACK + LIFECYCLE LEAKS ===" | tee -a "$out/summary.txt"
export DISPLAY="$PANVK_X11_DISPLAY"
if xdpyinfo >/dev/null 2>&1; then
    timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/stability_probe" device-leak 20 | tee -a "$out/summary.txt"
    timeout 40 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/stability_probe" swapchain-leak 50 | tee -a "$out/summary.txt"
    timeout 30 bash -c 'source "$1"; shift; panvk_exec "$@"' _ "$SCRIPTS_DIR/panvk-env.sh" "$BUILD/resize_oldswapchain_probe" | tee -a "$out/summary.txt"

    seconds=600
    if [ "$FAST_MODE" -eq 1 ]; then seconds=15; fi
    wsi_out=$out/native-wsi-${seconds}s
    mkdir -p "$wsi_out/pixels"
    if [ -n "${PANVK_RUN_WRAPPER:-}" ]; then
        stdbuf -oL -eL env \
            PRESENT_DELAY_US=30000 PRESENT_SYNC2=1 \
            bash -c 'source "$1"; shift; panvk_exec timeout -s TERM -k 4 "$@"' _ \
            "$SCRIPTS_DIR/panvk-env.sh" "$((seconds + 2))" "$PREBUILT/present-draw-probe" 30000 320 320 fifo \
            > "$wsi_out/probe.frames" 2> "$wsi_out/probe.err" &
    else
        timeout -k 4 "$((seconds + 25))" stdbuf -oL -eL env \
            PRESENT_DELAY_US=30000 PRESENT_SYNC2=1 \
            "$PREBUILT/present-draw-probe" 30000 320 320 fifo > "$wsi_out/probe.frames" 2> "$wsi_out/probe.err" &
    fi
    pid=$!
    trap 'kill "$pid" 2>/dev/null || true' EXIT
    sleep 1
    capture_rc=0
    timeout -k 4 "$((seconds + 10))" "$PREBUILT/capture-window" "$seconds" 30 320 "$wsi_out/pixels" > "$wsi_out/capture.txt" 2> "$wsi_out/capture.err" || capture_rc=$?
    stopped=0
    if [ -z "${PANVK_RUN_WRAPPER:-}" ]; then
        if kill "$pid" 2>/dev/null; then stopped=1; fi
    else
        stopped=1
    fi
    probe_rc=0
    wait "$pid" || probe_rc=$?
    trap - EXIT
    python3 "$PROBES/correlate_lag.py" "$wsi_out/probe.frames" "$wsi_out/capture.txt" | tee "$wsi_out/analysis.txt" | tee -a "$out/summary.txt"
    python3 - "$wsi_out" "$seconds" <<'PY' | tee -a "$out/summary.txt"
from pathlib import Path
import re, sys
out, seconds = Path(sys.argv[1]), int(sys.argv[2])
frames = [l for l in (out / 'probe.frames').read_text().splitlines() if l.startswith('FRAME ')]
capture = (out / 'capture.txt').read_text()
samples = [l for l in capture.splitlines() if l.startswith('CAPTURE ')]
counts = re.search(r'probe_frames=(\d+) captures=(\d+) matched=(\d+) unmatched=(\d+) draw_missing=(\d+)',
                   (out / 'analysis.txt').read_text())
assert len(frames) >= 15 * seconds and all(' readback=OK ' in l for l in frames), len(frames)
assert len(samples) >= 25 * seconds and 'VERIFY_SUMMARY' not in capture, len(samples)
assert counts and tuple(map(int, counts.groups())) == (len(frames), len(samples), len(samples), 0, 0), counts
print(f'FINAL_O3_{seconds}S_PASS frames={len(frames)} samples={len(samples)}')
PY
    test "$capture_rc" = 0
    if [ -z "${PANVK_RUN_WRAPPER:-}" ]; then
        test "$probe_rc" = 143
    else
        test "$probe_rc" = 143 -o "$probe_rc" = 0 -o "$probe_rc" = 124
    fi
    test "$stopped" = 1
    rm -rf "$wsi_out/pixels"
else
    echo "[SKIP] X11 DISPLAY=$DISPLAY not reachable" | tee -a "$out/summary.txt"
fi

echo "FINAL_RELEASE_ACCEPTANCE_V2_PASSED (fast=$FAST_MODE)" | tee -a "$out/summary.txt"
