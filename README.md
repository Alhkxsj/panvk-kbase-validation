[English](README.md) | [简体中文](README.zh-CN.md)

# PanVK kbase Validation & Diagnostic Suite

[![Platform](https://img.shields.io/badge/platform-Linux%20arm64-0071C5)](#hardware--software-requirements)
[![Primary GPU](https://img.shields.io/badge/Primary%20GPU-Immortalis--G925%20MC12-0091BD)](#hardware--software-requirements)
[![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20(195%20ext)-AC162C)](#verified-baseline-scorecard)
[![License: MIT](https://img.shields.io/badge/License-MIT-2EA44F.svg)](LICENSE)

Standalone on-device verification, real-time GPU ray tracing benchmark, MediaTek DVFS/DDR telemetry, Vulkan Validation Layer (VVL) compliance gate, and WSI stability harness for **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)** (`panvk` on `mali_kbase` CSF + KRAID).

> **Design Principle**: Every check in this repository executes real GPU workloads on `/dev/mali0` and validates numerical, pixel, memory, or hardware-clock readbacks against deterministic ground truth. Zero mocked passes, zero silent 0-case CTS skips (`assert pa > 0`).

---

## Architecture & Verification Pipeline

```text
                       ┌───────────────────────────────────────────┐
                       │   Entry Points (scripts/)                 │
                       │  • run-acceptance.sh  (--check|--fast|600s│
                       │  • diagnose-driver.sh (8-stage deep audit)│
                       └─────────────────────┬─────────────────────┘
                                             │
        ┌────────────────────┬───────────────┼───────────────┬────────────────────┐
        ▼                    ▼               ▼               ▼                    ▼
┌───────────────┐  ┌─────────────────┐ ┌───────────┐ ┌───────────────┐  ┌─────────────────┐
│ Real-World RT │  │ HW Clock & DVFS │ │  VVL & -O0│ │ WSI & Memory  │  │  Khronos CTS    │
│ rt_scene_probe│  │ dvfs_ddr_probe  │ │  Gates    │ │ stability /   │  │ (optional via   │
│ 1280x720 2.2M │  │ GED + LPDDR5X   │ │ VVL 0 err │ │ resize / DRI3 │  │ PANVK_CTS_DIR)  │
│ Bifrost=KRAID │  │ 12c + flock     │ │ -O0 KRAID │ │ 600s capture  │  │ BC/B1-3/KRAID   │
└───────────────┘  └─────────────────┘ └───────────┘ └───────────────┘  └─────────────────┘
```

---

## Test Matrix & Evidence Tiers

| Layer | Probe / Runner | What It Verifies | Pass Criteria |
|---|---|---|---|
| **E1 · Core GPU Oracles** | `timestamp-queues`, `cache-submit-bench` | Dual-queue 64-bit timestamp ordering, range queries, cached BO coherency | `64/64 PASS`, `failures=0/7`, `mismatches=0` |
| **E1 · Real-Time GPU RT** | `rt_scene_probe` (`rt_scene.comp`) | 1280×720 multi-bounce ray tracer (672 tris + 1 procedural AABB, BLAS compaction, dynamic TLAS, hard shadows, 2nd-bounce reflections, `position_fetch`, 2.22M rays/frame) | 6 semantic RGB region checks PASS; Bifrost vs `PAN_USE_KRAID=all` `max_abs_diff == 0` over 2,764,800 bytes |
| **E2 · WSI & Lifecycle** | `stability_probe`, `resize_oldswapchain_probe`, `present-draw-probe` + `capture-window` | `VkDevice`×20 & swapchain×50 FD/RSS leaks, FIFO/MAILBOX/IMMEDIATE pacing & multi-client contention, DRI3 resize readback, 15s / 600s live X11 pixel capture | `fd_delta == 0`, `failures == 0`, `unmatched == 0`, `draw_missing == 0` |
| **E3 · Khronos CTS** | `deqp-vk` (external via `PANVK_CTS_DIR`) | BC1–BC7 GPU decode, Batch 1 (Multiview GS/TES, PatchList Restart, EDS3 Neg1to1, DeviceClock), Batch 2 (ASTC 3D, KRAID VRS, 4-Stream GS), Batch 3 (KRAID Ray Query + AS + Descriptor Buffer), plus 40-suite core matrix | `Fail == 0`, every suite `Passed > 0` |
| **E4 · Hardware DVFS** | `dvfs_ddr_probe.sh` | Sysfs permissions, idle baseline, active LPDDR5X-9600 (`9594 MHz`) + GPU OPP 0 + DCS 12-core unlock, dual-process `flock` anti-clobber, clean exit restore | All 4 phases PASS |
| **E5 · Debug & VVL** | `-O0` KRAID + `VK_LAYER_KHRONOS_validation` | Internal Mesa/NIR/KRAID debug assertions + strict Khronos VUID validation across WSI and Ray Tracing | 0 assertions, `Validation Error == 0` |

---

## Repository Layout

```text
panvk-kbase-validation/
├── Makefile                          # Builds source probes + SPIR-V into build/
├── LICENSE                           # MIT License
├── README.md / README.zh-CN.md       # Bilingual documentation
├── scripts/
│   ├── diagnose-driver.sh            # 8-stage diagnostic & performance profiler
│   ├── run-acceptance.sh             # Release acceptance gate (--check | --fast | full 600s)
│   └── dvfs_ddr_probe.sh             # MTK GED GPU / DVFSRC DDR / DCS boost verifier
├── probes/
│   ├── rt_scene_probe.c              # 1280x720 GPU Ray Tracing benchmark + pixel verifier
│   ├── stability_probe.c             # Leak, frame-pacing, stutter & contention probe
│   ├── resize_oldswapchain_probe.c   # X11 DRI3 resize & oldSwapchain readback probe
│   ├── regress.py                    # A-E pixel regression analyzer
│   ├── correlate_lag.py              # Window capture vs GPU present frame-lag analyzer
│   ├── legacy-event.cases            # Khronos CTS legacy event caselist
│   └── shaders/
│       ├── rt_scene.comp             # GLSL 460 ray_query + position_fetch compute shader
│       └── {b.vert,b.frag,c.frag,dynrend.vert}.spv
└── prebuilt/arm64/                   # Compact legacy arm64 probes (614 KB total)
    ├── abc-probe
    ├── cache-submit-bench
    ├── capture-window
    ├── present-draw-probe
    └── timestamp-queues
```

> **Why is `cts/` not vendored?** Khronos `vk-gl-cts` (`deqp-vk` + data + `dEQP-VK-cases.txt`) exceeds 1.1 GB. Keep it outside Git and expose it via `PANVK_CTS_DIR`.

---

## Hardware & Software Requirements

- **Primary Target Hardware & Maintainer**:
  - **Immortalis-G925 MC12** (`Mali-G925-Immortalis MC12`, Dimensity 9400+ / MT6991, OnePlus Ace 5 Supreme / PLC110, `mali_kbase` r49p1) — **[@Alhkxsj](https://github.com/Alhkxsj)** *(all baseline scorecard results below are verified on this target)*
- **Compatible Hardware (via `Alhkxsj/mesa`)**:
  - **Immortalis-G720 MC12** (`Mali-G720-Immortalis MC12`, Dimensity 9300+ / MT6989, `mali_kbase` r44, co-maintained by **[@fengyun-shaohua](https://github.com/fengyun-shaohua)**) and other Valhall `mali_kbase` CSF GPUs *(note: `dvfs_ddr_probe.sh` targets MediaTek GED/DVFSRC sysfs; RT/Batch 1–3 scorecard not yet benchmarked on G720)*
- **OS / Display**: Linux arm64 userspace (Debian 13 Trixie tested); X11 server with `DRI3` + `Present` (e.g., Termux:X11 on `DISPLAY=:1`) for WSI stages.
- **Packages**:
  ```bash
  sudo apt-get install -y build-essential libvulkan-dev libxcb1-dev glslang-tools \
      vulkan-tools vulkan-validationlayers python3 vkmark strace x11-utils
  ```

---

## Quick Start

```bash
# 1. Compile all source probes and SPIR-V shaders into build/
make

# 2. Preflight check (binary pins, probes, sysfs permissions, optional CTS discovery)
./scripts/run-acceptance.sh --check

# 3. Fast end-to-end acceptance (~1 min; RT + DVFS + VVL + Batch 1-3 CTS + vkmark + 15s DRI3)
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast

# 4. Full release soak (~15 min; adds 1,600-round A-E regression, 10k+ CTS, 600s DRI3 capture)
./scripts/run-acceptance.sh /tmp/panvk-accept-full

# 5. Deep 8-stage diagnostic & clock/syscall profiler
./scripts/diagnose-driver.sh
```

### Dimensity 9300+ (Mali-G720 / MT6989) Adaptation

`scripts/panvk-env.sh` automatically detects Dimensity 9300+ environments while remaining 100% backward-compatible with Dimensity 9400+:

- **ICD / Prefix**: auto-detects `/usr/share/vulkan/icd.d/panfrost_kbase_icd.aarch64.json` (9400+ Debian package) or `/opt/panvk-9300-next/share/vulkan/icd.d/panfrost_icd.aarch64.json` (9300+ `/opt` install). Override via `PANVK_PREFIX`, `PANVK_ICD`, or `PANVK_LIBDIR`.
- **Host PID Namespace Wrapper**: auto-uses `/run/anland-mobilegl/kbase-run` when `kbase_runner.sock` is present (required on kernels where `mali_kbase` rejects child PID namespaces with `-ESRCH`). Override with `PANVK_RUN_WRAPPER=""` for direct execution.
- **X11 Display**: honors `PANVK_X11_DISPLAY` or `DISPLAY`, otherwise probes active sockets `:1`, `:5`, `:9`, `:0`.
- **DVFS & Capability Gating**: reads GPU clocks from GED or `/proc/gpufreqv2/gpufreq_status`, handles non-writable `mtk-dvfsrc-devfreq` gracefully, and gates Ray Tracing / KRAID checks based on advertised Vulkan device extensions.

### Standalone Probe Examples

```bash
# 1280x720 GPU Ray Tracing benchmark (optional 4th arg exports rendered PPM image)
./build/rt_scene_probe 1280 720 30 /tmp/rt_frame0.ppm
PAN_USE_KRAID=all ./build/rt_scene_probe 1280 720 30

# Strict Vulkan Validation Layer check (0 errors expected)
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./build/rt_scene_probe 640 360 3

# Live MTK GPU / LPDDR5X DDR / DCS 12-core boost & multi-process flock verification
./scripts/dvfs_ddr_probe.sh
```

---

## Configuration Reference

| Environment Variable | Default / Auto-Discovery | Description |
|---|---|---|
| `PANVK_CTS_DIR` | `./cts` or `../mesa-port-backups/validation/cts` | Root directory containing `dist/deqp-vk-dist/deqp-vk` and `runtime/` |
| `PANVK_RELEASE_DIR` | `../mesa-port-backups/release` | Optional release pin directory (`expected-so.sha256`, `current/`, `frozen/`) |
| `PANVK_O0_SO` | `$PANVK_RELEASE_DIR/current/libvulkan_panfrost-o0.so` | Debug `-O0` driver binary for assertion-trap checks in `diagnose-driver.sh` |
| `RT_SCENE_SPV` | `<exe_dir>/rt_scene.comp.spv` | Override compiled SPIR-V path for `rt_scene_probe` |
| `DISPLAY` | `:1` | Target X11 display with `DRI3` + `Present` extensions |

---

## Verified Baseline Scorecard

Measured on **Mali-G925-Immortalis MC12** (Dimensity 9400+, `mesa-panvk-kbase 26.3.0~devel+kbase20261205-5`, SHA-256 `2c734df4…`):

| Benchmark / Gate | Result | Notes |
|---|---|---|
| **Vulkan Capability Surface** | **Vulkan 1.4 · 195 Device Extensions** | 4-tier rollback (`1.4` → `1.0`) PASS |
| **1280×720 GPU RT (Bifrost)** | **205.71 FPS** · `4.86 ms` · **456.45 MRays/s** | 2,218,875 rays/frame, 6/6 semantic image checks PASS |
| **1280×720 GPU RT (`PAN_USE_KRAID=all`)** | **212.87 FPS** · `4.70 ms` · **472.33 MRays/s** | **+3.5% vs Bifrost**; **0 channel diff** across 2,764,800 RGB bytes |
| **Strict VVL (WSI + GPU RT)** | **0 Errors · 0 Warnings** | `VK_LAYER_KHRONOS_validation` |
| **Live DVFS / DDR / DCS** | `DDR 754 → 9,594 MHz` · `GPU 169 → 1,430 MHz` · `DCS 6c → 12c` | Single-process & 2-process `flock` anti-clobber PASS |
| **Fast CTS Matrix (BC1–7 + Batch 1–3 + KRAID)** | **411 / 411 PASS** (`Fail=0`, all suites `pa > 0`) | Full RT KRAID CTS: **730 / 730 PASS** in 16s |
| **`vkmark` X11 MAILBOX (7-scene)** | **22,073** (`cube` up to `31,633` X11 / `34,527` headless) | Locked LPDDR5X-9600 |
| **Lifecycle & X11 DRI3 Capture** | `device-leak fd_delta=0`, `swapchain-leak fd_delta=0` | `resize 0/20`, 15s capture **503 frames / 0 drops** |

---

## License

MIT License — see [LICENSE](LICENSE). Companion driver repository: **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**.
