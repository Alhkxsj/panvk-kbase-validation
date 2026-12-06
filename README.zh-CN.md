[English](README.md) | [简体中文](README.zh-CN.md)

# PanVK `mali_kbase` 真机验证套件

面向 **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**（`mali_kbase` CSF + KRAID）的独立真机测试脚本与 Vulkan 探针集。

所有测试均在 `/dev/mali0` 真机 GPU 上运行，并将像素读回、时间戳、缓存一致性、FD/RSS 变化或硬件频率节点与确定性预期结果核对。Khronos CTS 汇总脚本要求每组 `Fail == 0` 且 `Passed > 0`。

## 覆盖范围

| 类别 | 工具 | 验证内容 | 通过条件 |
|---|---|---|---|
| 核心 GPU 探针 | `timestamp-queues`、`cache-submit-bench` | 双队列 64-bit 时间戳顺序、区间查询、Cached BO 一致性 | `64/64 PASS`、`failures=0/7`、`mismatches=0` |
| GPU 光线追踪 | `rt_scene_probe`（`rt_scene.comp`） | 1280×720 多反射/硬阴影光追（672 三角形 + 1 程序化 AABB、压缩 BLAS、每帧 TLAS、`position_fetch`、221.9 万光线/帧） | 6 项语义像素区通过；Bifrost 与 `PAN_USE_KRAID=all` 在 2,764,800 字节上 `max_abs_diff == 0` |
| WSI 与生命周期 | `stability_probe`、`resize_oldswapchain_probe`、`present-draw-probe`、`capture-window` | `VkDevice`×20 与 Swapchain×50 FD/RSS 泄漏、FIFO/MAILBOX/IMMEDIATE 帧 pacing、DRI3 缩放回读、15s 或 600s X11 窗采 | `fd_delta == 0`、`failures == 0`、`unmatched == 0`、`draw_missing == 0` |
| Khronos CTS | `deqp-vk`（通过 `PANVK_CTS_DIR` 挂载） | BC1–BC7 解码、Batch 1–3（ASTC 3D、VRS、4 流 GS、KRAID Ray Query + AS + Descriptor Buffer）及完整 40 组矩阵 | `Fail == 0`，每组 `Passed > 0` |
| 功耗 / DVFS | `dvfs_ddr_probe.sh`（6 阶段） | sysfs 写权限、空闲基线、`max` 档满频（OPP 0 / 最高 DDR / 12 核 DCS）、`panvk-kbase-powerd` 多进程防踩、客户端 `SIGKILL` 恢复、仲裁器 `SIGKILL` 守护恢复 | 6 阶段全部 PASS |
| 调试断言与 VVL | `-O0` KRAID + `VK_LAYER_KHRONOS_validation` | Mesa/NIR/KRAID 内部断言与 WSI/光追严格 Vulkan 校验 | 0 断言、`Validation Error == 0` |

## 目录结构

```text
panvk-kbase-validation/
├── Makefile                          # 编译探针与 SPIR-V 到 build/
├── LICENSE                           # MIT
├── README.md / README.zh-CN.md
├── scripts/
│   ├── run-acceptance.sh             # 验收脚本（--check | --fast | 完整 600s）
│   ├── diagnose-driver.sh            # 8 阶段诊断与频率/系统调用剖析
│   └── dvfs_ddr_probe.sh             # 6 阶段 panvk-kbase-powerd / GED / DVFSRC 探针
├── probes/
│   ├── rt_scene_probe.c              # 1280×720 GPU 光追基准与像素校验
│   ├── stability_probe.c             # 泄漏与呈现 pacing 探针
│   ├── resize_oldswapchain_probe.c   # X11 DRI3 缩放与 oldSwapchain 回读探针
│   ├── regress.py                    # A-E 像素回归分析
│   ├── correlate_lag.py              # 窗采与 GPU 呈现帧延迟关联分析
│   ├── legacy-event.cases            # Khronos CTS legacy event 用例集
│   └── shaders/
│       ├── rt_scene.comp
│       └── {b.vert,b.frag,c.frag,dynrend.vert}.spv
└── prebuilt/arm64/                   # 早期小型无源码 arm64 探针（共 614 KB）
    ├── abc-probe
    ├── cache-submit-bench
    ├── capture-window
    ├── present-draw-probe
    └── timestamp-queues
```

Khronos `vk-gl-cts`（`deqp-vk` 与数据文件）超过 1.1 GB，不纳入本仓库。本地编译后通过 `PANVK_CTS_DIR` 指向即可启用 CTS 阶段。

## 环境要求

- **主测试硬件**：Mali-G925-Immortalis MC12（天玑 9400+ / MT6991，`mali_kbase` r49p1）。
- **其他兼容硬件**：Mali-G720-Immortalis MC12（天玑 9300+ / MT6989，`mali_kbase` r44）及其他 Valhall `mali_kbase` CSF GPU（注：`dvfs_ddr_probe.sh` 针对联发科 GED/DVFSRC sysfs）。
- **系统与显示**：Debian 13 arm64（或同类 glibc Linux arm64）；WSI 测试需要支持 `DRI3` + `Present` 的 X11 服务（如 Termux:X11）。
- **依赖包**：
  ```bash
  sudo apt-get install -y build-essential libvulkan-dev libxcb1-dev glslang-tools \
      vulkan-tools vulkan-validationlayers python3 vkmark strace x11-utils
  ```

## 使用方法

```bash
# 编译探针与 SPIR-V 着色器到 build/
make

# 环境与资产预检
./scripts/run-acceptance.sh --check

# 快速验收（约 1 分钟：光追 + DVFS + VVL + Fast CTS + vkmark + 15s DRI3）
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast

# 完整长稳验收（约 15 分钟：追加 1,600 轮 A-E、全量 CTS 与 600s DRI3 窗采）
./scripts/run-acceptance.sh /tmp/panvk-accept-full

# 8 阶段诊断剖析
./scripts/diagnose-driver.sh
```

### 单独运行探针

```bash
# GPU 光追基准（参数：宽 高 帧数 [可选输出 PPM]）
# 固定频率对比可设 max 档；不设则走默认 auto 闭环调频
PANVK_KBASE_MTK_PROFILE=max ./build/rt_scene_probe 1280 720 60 /tmp/rt_frame0.ppm
PANVK_KBASE_MTK_PROFILE=max PAN_USE_KRAID=all ./build/rt_scene_probe 1280 720 60

# 严格 Vulkan Validation Layer 校验（期望 0 Errors）
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./build/rt_scene_probe 640 360 3

# 生命周期泄漏与呈现 pacing（需可用 X11 DISPLAY）
./build/stability_probe device-leak 20
./build/stability_probe swapchain-leak 50
./build/stability_probe pacing mailbox 300 640 360
./build/resize_oldswapchain_probe

# 6 阶段 panvk-kbase-powerd / GED / DVFSRC / SIGKILL 恢复校验
./scripts/dvfs_ddr_probe.sh
```

## 环境变量

| 变量 | 默认值 / 自动探测 | 说明 |
|---|---|---|
| `PANVK_CTS_DIR` | `./cts` 或 `../mesa-port-backups/validation/cts` | 包含 `dist/deqp-vk-dist/deqp-vk` 与 `runtime/` 的 CTS 目录 |
| `PANVK_RELEASE_DIR` | `../mesa-port-backups/release` | 可选发布 Pin 目录（`expected-so.sha256`、`current/`、`frozen/`） |
| `PANVK_O0_SO` | `$PANVK_RELEASE_DIR/current/libvulkan_panfrost-o0.so` | 供 `diagnose-driver.sh` 使用的 `-O0` 调试驱动 |
| `RT_SCENE_SPV` | `<可执行文件目录>/rt_scene.comp.spv` | 覆盖 `rt_scene_probe` 使用的 SPIR-V 路径 |
| `DISPLAY` | `:1` | WSI 阶段使用的 X11 显示号（`run-acceptance.sh` 会保留传入值） |

## 实机基线数据（Mali-G925 MC12，天玑 9400+）

不同功耗档位（`auto` 与 `max`）的频率上限不同，下表已分别注明：

| 项目 | 实测结果 | 版本 / 功耗档位 |
|---|---|---|
| Vulkan 能力面与回退 | Vulkan 1.4 · 195 项设备扩展（`1.4 → 1.0` 全过） | `20261206-9`（`9c48b019…`） |
| `rt_scene_probe` 1280×720（`PAN_USE_KRAID=all`） | **212.71 FPS / 471.98 MRays/s**（与 Bifrost 及 BVH2 0 差异，VVL 0 错） | `main` `050ab38`（BVH4），`max` 档 |
| `rt_scene_probe` 1280×720（`PAN_USE_KRAID=all`，快速验收） | **161.31 FPS / 357.92 MRays/s**（0 差异，VVL 0 错） | `20261206-9`，`auto` 档 |
| `dvfs_ddr_probe.sh`（6 阶段） | PASS（OPP 0 / 9,594 MHz DDR / 12 核 DCS，多进程、客户端与仲裁器 `SIGKILL` 恢复） | `20261206-9`，`max` 档 |
| Fast CTS（BC1–7 + Batch 1–3 + KRAID） | **411 / 411 PASS**（`Fail=0`，全部 `pa > 0`）；`050ab38` 全套 RT CTS **882 / 882 PASS** | `20261206-9` / `050ab38` |
| `vkmark` headless 7 场景（800×600） | **23,324**（`20261206-8` 为 23,699） | `20261206-9`，`auto` 档 |
| `vkmark` X11 7 场景（`DISPLAY=:1`，800×600） | `mailbox` **23,299** · `immediate` **23,155** | `20261206-7`，`auto` 档 |
| 生命周期与 X11 DRI3 捕获 | `device-leak fd_delta=0`、`swapchain-leak fd_delta=0`、`resize 0/20`、15s 窗采 483 帧 / 0 丢帧 | `20261206-9` |

## 许可证

MIT — 见 [LICENSE](LICENSE)。配套驱动主仓库：**[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**。
