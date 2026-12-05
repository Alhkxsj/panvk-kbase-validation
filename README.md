# PanVK kbase Validation & Diagnostic Suite

Validation, stress, real-time GPU ray tracing, DVFS/DDR frequency verification, and Vulkan Validation Layer (VVL) test suite for [Alhkxsj/mesa](https://github.com/Alhkxsj/mesa) (PanVK Vulkan 1.4 on Arm Mali-G925 / Mali-G720 `mali_kbase` CSF + KRAID).

## Directory Layout

```text
panvk-kbase-validation/
├── Makefile                          # Builds all C probes and SPIR-V shaders into build/
├── scripts/
│   ├── diagnose-driver.sh            # 8-stage diagnostic suite (DVFS, RT, leaks, pacing, -O0, VVL, clocks)
│   ├── run-acceptance.sh             # Full/fast release acceptance (--check | --fast <out> | <out>)
│   └── dvfs_ddr_probe.sh             # Live MTK GED GPU / LPDDR5X DVFSRC / DCS 12-core & flock probe
├── probes/
│   ├── rt_scene_probe.c              # 1280x720 multi-bounce GPU Ray Tracing benchmark + pixel oracle
│   ├── stability_probe.c             # VkDevice/Swapchain FD & RSS leak + FIFO/MAILBOX/IMMEDIATE pacing
│   ├── resize_oldswapchain_probe.c   # X11 DRI3 resize + oldSwapchain pixel readback verification
│   ├── regress.py                    # A-E pixel regression summarizer
│   ├── correlate_lag.py              # X11 window capture vs GPU present lag correlator
│   ├── legacy-event.cases            # Khronos CTS legacy event caselist
│   └── shaders/
│       ├── rt_scene.comp             # GLSL 460 ray_query + position_fetch + AABB compute ray tracer
│       └── {b.vert,b.frag,c.frag,dynrend.vert}.spv
└── prebuilt/arm64/                   # Compact legacy arm64 probes (no local .c sources)
    ├── abc-probe
    ├── cache-submit-bench
    ├── capture-window
    ├── present-draw-probe
    └── timestamp-queues
```

> **Note**: Upstream Khronos Vulkan CTS (`deqp-vk`, >1 GB) is intentionally excluded from Git. Point `PANVK_CTS_DIR` to a local `deqp-vk` distribution directory (`$PANVK_CTS_DIR/dist/deqp-vk-dist/deqp-vk`) to enable CTS stages automatically.

## Dependencies (Debian 13 / arm64)

```bash
sudo apt-get install -y build-essential libvulkan-dev libxcb1-dev glslang-tools \
    vulkan-tools vulkan-validationlayers python3 vkmark strace
```

## Build & Run

```bash
# 1. Build all probes & SPIR-V shaders
make

# 2. Quick environment & asset check
./scripts/run-acceptance.sh --check

# 3. Real 1280x720 multi-bounce GPU Ray Tracing benchmark (Bifrost / KRAID / VVL)
./build/rt_scene_probe 1280 720 30
PAN_USE_KRAID=all ./build/rt_scene_probe 1280 720 30
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./build/rt_scene_probe 640 360 3

# 4. Live MTK GPU / LPDDR5X DDR / DCS 12-core boost & multi-process flock verification
./scripts/dvfs_ddr_probe.sh

# 5. Full 8-stage diagnostic suite (requires X11 DISPLAY=:1 for WSI stages)
./scripts/diagnose-driver.sh

# 6. Fast (~1 min) or full (600s WSI soak + 10k CTS) acceptance run
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast
./scripts/run-acceptance.sh /tmp/panvk-accept-full
```

## Optional Environment Variables

| Variable | Purpose |
|---|---|
| `PANVK_CTS_DIR` | Path to Khronos `deqp-vk` bundle (`dist/deqp-vk-dist/deqp-vk`) |
| `PANVK_RELEASE_DIR` | Path to pinned release dir (`expected-so.sha256`, `current/`, `frozen/`) |
| `PANVK_O0_SO` | Path to `-O0` debug `libvulkan_panfrost.so` for assertion trap checks |
| `RT_SCENE_SPV` | Override SPIR-V path for `rt_scene_probe` |

## Reference Baseline (Mali-G925 MC12, `mesa-panvk-kbase 26.3.0~devel+kbase20261205-5`)

- **1280×720 GPU Ray Tracing (`rt_scene_probe`, 672 tris + 1 AABB, 2.22M rays/frame, hard shadows + 2nd-bounce reflections + `position_fetch`)**:
  - Bifrost: **205.7 FPS** (`4.86 ms`, **456.5 MRays/s**)
  - KRAID (`PAN_USE_KRAID=all`): **212.9 FPS** (`4.70 ms`, **472.3 MRays/s**)
  - Bifrost vs KRAID parity: **0 channel diff across 2,764,800 RGB bytes** (`max_abs_diff=0`)
  - VVL (`VK_LAYER_KHRONOS_validation`): **0 errors, 0 warnings**
- **Live DVFS/DDR (`dvfs_ddr_probe.sh`)**:
  - Idle `DDR 754 MHz / GPU 169 MHz / DCS 6c` → Active **`DDR 9,594 MHz (LPDDR5X-9600) / GPU 1,430 MHz (OPP 0) / DCS 12c`** → Multi-process `flock` anti-clobber & clean idle restore **PASS**
- **Fast Acceptance (`run-acceptance.sh --fast`)**: **195 Device Extensions**, **411/411** BC1–BC7 + Batch 1–3 + KRAID RT/VRS CTS **0 Fail**, `device-leak` / `swapchain-leak` `fd_delta=0`, 15s X11 DRI3 capture **503 frames / 0 drops**.

## License

MIT — see [LICENSE](LICENSE).
