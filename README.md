[English](README.md) | [简体中文](README.zh-CN.md)

# PanVK `mali_kbase` Validation Suite

On-device test scripts and Vulkan probes for **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)** (`panvk` on `mali_kbase` CSF + KRAID).

All probes execute real workloads on `/dev/mali0` and verify pixel readbacks, timestamps, memory coherency, FD/RSS counts, or hardware clock sysfs nodes against deterministic expected values. Khronos CTS summaries require `Fail == 0` and `Passed > 0` for every suite.

## What It Covers

| Area | Tools | Checks | Pass Criteria |
|---|---|---|---|
| Core GPU Oracles | `timestamp-queues`, `cache-submit-bench` | Dual-queue 64-bit timestamps, range queries, cached BO coherency | `64/64 PASS`, `failures=0/7`, `mismatches=0` |
| GPU Ray Tracing | `rt_scene_probe` (`rt_scene.comp`) | 1280×720 multi-bounce ray tracer (672 tris + 1 procedural AABB, compacted BLAS, per-frame TLAS, hard shadows, reflections, `position_fetch`, 2.22M rays/frame) | 6 RGB region checks PASS; Bifrost vs `PAN_USE_KRAID=all` `max_abs_diff == 0` over 2,764,800 bytes |
| WSI & Lifecycle | `stability_probe`, `resize_oldswapchain_probe`, `present-draw-probe`, `capture-window` | `VkDevice`×20 & swapchain×50 FD/RSS leaks, FIFO/MAILBOX/IMMEDIATE pacing, DRI3 resize readback, 15s or 600s X11 window capture | `fd_delta == 0`, `failures == 0`, `unmatched == 0`, `draw_missing == 0` |
| Khronos CTS | `deqp-vk` (optional via `PANVK_CTS_DIR`) | BC1–BC7 GPU decode, Batch 1–3 (ASTC 3D, VRS, 4-stream GS, KRAID Ray Query + AS + Descriptor Buffer), plus 40-suite full matrix | `Fail == 0`, every suite `Passed > 0` |
| Power / DVFS | `dvfs_ddr_probe.sh` (6 phases) | Sysfs permissions, idle baseline, active OPP 0 / max DDR / 12-core DCS (`max` profile), multi-process anti-clobber via `panvk-kbase-powerd`, client `SIGKILL` restore, arbiter `SIGKILL` guardian restore | All 6 phases PASS |
| Debug & VVL | `-O0` KRAID + `VK_LAYER_KHRONOS_validation` | Mesa/NIR/KRAID assertions and strict Vulkan validation across WSI and RT | 0 assertions, `Validation Error == 0` |

## Layout

```text
panvk-kbase-validation/
├── Makefile                          # Builds probes and SPIR-V into build/
├── LICENSE                           # MIT
├── README.md / README.zh-CN.md
├── scripts/
│   ├── run-acceptance.sh             # Acceptance runner (--check | --fast | full 600s)
│   ├── diagnose-driver.sh            # 8-stage diagnostic and clock/syscall profiler
│   └── dvfs_ddr_probe.sh             # 6-phase panvk-kbase-powerd / GED / DVFSRC probe
├── probes/
│   ├── rt_scene_probe.c              # 1280x720 GPU RT benchmark and pixel check
│   ├── stability_probe.c             # Leak and frame-pacing probe
│   ├── resize_oldswapchain_probe.c   # X11 DRI3 resize and oldSwapchain readback probe
│   ├── regress.py                    # A-E pixel regression checker
│   ├── correlate_lag.py              # Window capture vs GPU present lag checker
│   ├── legacy-event.cases            # Khronos CTS legacy event caselist
│   └── shaders/
│       ├── rt_scene.comp
│       └── {b.vert,b.frag,c.frag,dynrend.vert}.spv
└── prebuilt/arm64/                   # Legacy small arm64 probes (614 KB total)
    ├── abc-probe
    ├── cache-submit-bench
    ├── capture-window
    ├── present-draw-probe
    └── timestamp-queues
```

Khronos `vk-gl-cts` (`deqp-vk` + data files) is >1.1 GB and is not vendored here. Point `PANVK_CTS_DIR` at a local build to enable CTS stages.

## Requirements

- **Primary tested hardware**: Mali-G925-Immortalis MC12 (Dimensity 9400+ / MT6991, `mali_kbase` r49p1).
- **Other compatible hardware**: Mali-G720-Immortalis MC12 (Dimensity 9300+ / MT6989, `mali_kbase` r44) and other Valhall `mali_kbase` CSF GPUs (`dvfs_ddr_probe.sh` specifically targets MediaTek GED/DVFSRC sysfs).
- **Userspace**: Debian 13 arm64 (or similar glibc Linux arm64); X11 server with `DRI3` + `Present` (such as Termux:X11) for WSI tests.
- **Packages**:
  ```bash
  sudo apt-get install -y build-essential libvulkan-dev libxcb1-dev glslang-tools \
      vulkan-tools vulkan-validationlayers python3 vkmark strace x11-utils
  ```

## Usage

```bash
# Build probes and SPIR-V shaders into build/
make

# Check environment, probes, sysfs permissions, and optional CTS
./scripts/run-acceptance.sh --check

# Fast acceptance (~1 min: RT + DVFS + VVL + Fast CTS + vkmark + 15s DRI3)
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast

# Full soak (~15 min: adds 1,600-round A-E regression, 10k+ CTS, 600s DRI3 capture)
./scripts/run-acceptance.sh /tmp/panvk-accept-full

# 8-stage diagnostic profiler
./scripts/diagnose-driver.sh
```

### Standalone Probes

```bash
# GPU RT benchmark (width height frames [optional_ppm_out])
# Pin max profile for fixed-clock numbers; omit for default auto governor
PANVK_KBASE_MTK_PROFILE=max ./build/rt_scene_probe 1280 720 60 /tmp/rt_frame0.ppm
PANVK_KBASE_MTK_PROFILE=max PAN_USE_KRAID=all ./build/rt_scene_probe 1280 720 60

# Strict Vulkan Validation Layer check (0 errors expected)
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./build/rt_scene_probe 640 360 3

# Lifecycle leaks and present-mode pacing (requires X11 DISPLAY)
./build/stability_probe device-leak 20
./build/stability_probe swapchain-leak 50
./build/stability_probe pacing mailbox 300 640 360
./build/resize_oldswapchain_probe

# 6-phase panvk-kbase-powerd / GED / DVFSRC / SIGKILL recovery check
./scripts/dvfs_ddr_probe.sh
```

## Environment Variables

| Variable | Default / Auto-Discovery | Description |
|---|---|---|
| `PANVK_CTS_DIR` | `./cts` or `../mesa-port-backups/validation/cts` | Directory containing `dist/deqp-vk-dist/deqp-vk` and `runtime/` |
| `PANVK_RELEASE_DIR` | `../mesa-port-backups/release` | Optional pin directory (`expected-so.sha256`, `current/`, `frozen/`) |
| `PANVK_O0_SO` | `$PANVK_RELEASE_DIR/current/libvulkan_panfrost-o0.so` | Debug `-O0` driver binary used by `diagnose-driver.sh` |
| `RT_SCENE_SPV` | `<exe_dir>/rt_scene.comp.spv` | Override compiled SPIR-V path for `rt_scene_probe` |
| `DISPLAY` | `:1` | Target X11 display for WSI stages (honored by `run-acceptance.sh`) |

## Baseline Results (Mali-G925 MC12, Dimensity 9400+)

Numbers below distinguish power profiles (`auto` vs `max`):

| Check | Result | Build / Profile |
|---|---|---|
| Vulkan capability & rollback | Vulkan 1.4 · 195 device extensions (`1.4` → `1.0` PASS) | `20261206-9` (`9c48b019…`) |
| `rt_scene_probe` 1280×720 (`PAN_USE_KRAID=all`) | **212.71 FPS / 471.98 MRays/s** (0 diff vs Bifrost & BVH2, VVL 0 err) | `main` `050ab38` (BVH4), `max` profile |
| `rt_scene_probe` 1280×720 (`PAN_USE_KRAID=all`, fast gate) | **161.31 FPS / 357.92 MRays/s** (0 diff, VVL 0 err) | `20261206-9`, `auto` profile |
| `dvfs_ddr_probe.sh` (6 phases) | PASS (OPP 0 / 9,594 MHz DDR / 12c DCS, multi-proc, client & arbiter `SIGKILL` restore) | `20261206-9`, `max` profile |
| Fast CTS matrix (BC1–7 + Batch 1–3 + KRAID) | **411 / 411 PASS** (`Fail=0`, all `pa > 0`); full RT CTS **882 / 882 PASS** on `050ab38` | `20261206-9` / `050ab38` |
| `vkmark` headless 7-scene (800×600) | **23,324** (`20261206-8`: 23,699) | `20261206-9`, `auto` profile |
| `vkmark` X11 7-scene (`DISPLAY=:1`, 800×600) | `mailbox` **23,299** · `immediate` **23,155** | `20261206-7`, `auto` profile |
| Lifecycle & X11 DRI3 capture | `device-leak fd_delta=0`, `swapchain-leak fd_delta=0`, `resize 0/20`, 15s capture 483 frames / 0 drops | `20261206-9` |

## License

MIT — see [LICENSE](LICENSE). Driver repository: **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**.
