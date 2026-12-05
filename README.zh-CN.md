[English](README.md) | [简体中文](README.zh-CN.md)

# PanVK kbase 真机验证与诊断套件

[![Platform](https://img.shields.io/badge/platform-Linux%20arm64-0071C5)](#软硬件依赖)
[![Primary GPU](https://img.shields.io/badge/Primary%20GPU-Immortalis--G925%20MC12-0091BD)](#软硬件依赖)
[![Vulkan](https://img.shields.io/badge/Vulkan-1.4%20(195%20ext)-AC162C)](#实机基线记分卡)
[![License: MIT](https://img.shields.io/badge/License-MIT-2EA44F.svg)](LICENSE)

面向 **[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**（Arm Mali `mali_kbase` CSF + KRAID Vulkan 1.4 驱动）的独立实机验收、实时 GPU 光线追踪基准、联发科 GED/DDR 频率探测、Vulkan Validation Layer（VVL）合规门禁与 X11 WSI 稳定性诊断套件。

> **核心工程原则**：本仓库所有测试均在 `/dev/mali0` 真机 GPU 上执行真实渲染/计算负载，并将数值、像素、内存水位与硬件频率读回与确定性真值比对。**零 mock 假通过，零 0 用例静默跳过（CTS 汇总强制 `assert pa > 0`）。**

---

## 架构与验证流水线

```text
                       ┌───────────────────────────────────────────┐
                       │   统一入口脚本 (scripts/)                 │
                       │  • run-acceptance.sh  (--check|--fast|600s│
                       │  • diagnose-driver.sh (8 阶段深度诊断)    │
                       └─────────────────────┬─────────────────────┘
                                             │
        ┌────────────────────┬───────────────┼───────────────┬────────────────────┐
        ▼                    ▼               ▼               ▼                    ▼
┌───────────────┐  ┌─────────────────┐ ┌───────────┐ ┌───────────────┐  ┌─────────────────┐
│ 实景 GPU 光追 │  │ 真实频率与 DVFS │ │ VVL & -O0 │ │ WSI 与内存泄漏│  │  Khronos CTS    │
│ rt_scene_probe│  │ dvfs_ddr_probe  │ │ 严格门禁  │ │ stability /   │  │ (通过 PANVK_CTS │
│ 1280x720 222万│  │ GED + LPDDR5X   │ │ VVL 0 错  │ │ resize / DRI3 │  │ _DIR 按需接入)  │
│ Bifrost=KRAID │  │ 12 核 + flock   │ │ -O0 KRAID │ │ 600s 帧捕获   │  │ BC/B1-3/KRAID   │
└───────────────┘  └─────────────────┘ └───────────┘ └───────────────┘  └─────────────────┘
```

---

## 测试矩阵与证据分级（E1–E5）

| 证据层级 | 探针 / 运行器 | 验证内容 | 通过硬门禁 |
|---|---|---|---|
| **E1 · 核心 GPU 预言机** | `timestamp-queues`、`cache-submit-bench` | 双队列 64-bit 时间戳顺序、区间查询、Cached BO 缓存一致性 | `64/64 PASS`、`failures=0/7`、`mismatches=0` |
| **E1 · 实时 GPU 光追** | `rt_scene_probe`（`rt_scene.comp`） | 1280×720 多反射/硬阴影光追（672 三角形 + 1 程序化 AABB、BLAS 压缩、每帧动态 TLAS、`position_fetch`、221.9 万光线/帧） | 6 项语义像素区全过；Bifrost 与 `PAN_USE_KRAID=all` 在 2,764,800 字节上 `max_abs_diff == 0` |
| **E2 · WSI 与生命周期** | `stability_probe`、`resize_oldswapchain_probe`、`present-draw-probe` + `capture-window` | `VkDevice`×20 与 Swapchain×50 FD/RSS 泄漏、FIFO/MAILBOX/IMMEDIATE 帧 pacing 与多客户端争用、DRI3 缩放回读、15s/600s 实时窗采 | `fd_delta == 0`、`failures == 0`、`unmatched == 0`、`draw_missing == 0` |
| **E3 · Khronos CTS** | `deqp-vk`（经 `PANVK_CTS_DIR` 外部挂载） | BC1–BC7 GPU 软解、Batch 1（多视图 GS/TES、PatchList Restart、EDS3 Neg1to1、DeviceClock）、Batch 2（ASTC 3D、KRAID VRS、4 流 GS）、Batch 3（KRAID 光追 + AS + 描述符缓冲）及 40 套核心回归 | `Fail == 0`，且每套 `Passed > 0` |
| **E4 · 硬件 DVFS 遥测** | `dvfs_ddr_probe.sh` | sysfs 写权限、空闲基线、运行态 LPDDR5X-9600（`9594 MHz`）+ GPU OPP 0 + DCS 12 核全开、双进程 `flock` 防误恢复、退出恢复 | 4 阶段全部 PASS |
| **E5 · 调试断言与 VVL** | `-O0` KRAID + `VK_LAYER_KHRONOS_validation` | Mesa/NIR/KRAID 内部调试断言 + Khronos 严格 VUID 校验（覆盖 WSI 与光追） | 0 断言触发、`Validation Error == 0` |

---

## 目录结构

```text
panvk-kbase-validation/
├── Makefile                          # 一键编译源码探针与 SPIR-V 至 build/
├── LICENSE                           # MIT 许可证
├── README.md / README.zh-CN.md       # 中英双语文档
├── scripts/
│   ├── diagnose-driver.sh            # 8 阶段综合诊断与真实频率/系统调用剖析
│   ├── run-acceptance.sh             # 全链路发布验收（--check | --fast | 完整 600s）
│   └── dvfs_ddr_probe.sh             # 联发科 GED GPU / DVFSRC DDR / DCS 提频校验
├── probes/
│   ├── rt_scene_probe.c              # 1280×720 实景多反射/阴影 GPU 光追基准
│   ├── stability_probe.c             # 泄漏、帧 pacing、卡顿与并发争用探针
│   ├── resize_oldswapchain_probe.c   # X11 DRI3 缩放与 oldSwapchain 像素回读校验
│   ├── regress.py                    # A-E 像素回归分析器
│   ├── correlate_lag.py              # 窗口捕获与 GPU 呈现帧延迟关联分析
│   ├── legacy-event.cases            # Khronos CTS legacy event 用例集
│   └── shaders/
│       ├── rt_scene.comp             # GLSL 460 ray_query + position_fetch 计算着色器
│       └── {b.vert,b.frag,c.frag,dynrend.vert}.spv
└── prebuilt/arm64/                   # 5 个紧凑型早期无源码 arm64 探针（合计 614 KB）
    ├── abc-probe
    ├── cache-submit-bench
    ├── capture-window
    ├── present-draw-probe
    └── timestamp-queues
```

> **为何不打包 `cts/`？** Khronos 官方 `vk-gl-cts`（`deqp-vk` + 数据文件 + `dEQP-VK-cases.txt`）超过 `1.1 GB`，不适合纳入 Git；通过环境变量 `PANVK_CTS_DIR` 指向本地构建目录即可自动启用。

---

## 软硬件依赖

- **主目标硬件与维护者**：
  - **Immortalis-G925 MC12**（`Mali-G925-Immortalis MC12`，天玑 9400+ / MT6991，一加 Ace 5 至尊版 / PLC110，`mali_kbase` r49p1）— **[@Alhkxsj](https://github.com/Alhkxsj)** *(下文全部基线记分卡数据均基于本目标实机验收)*
- **兼容硬件（依托 `Alhkxsj/mesa`）**：
  - **Immortalis-G720 MC12**（`Mali-G720-Immortalis MC12`，天玑 9300+ / MT6989，`mali_kbase` r44，由 **[@fengyun-shaohua](https://github.com/fengyun-shaohua)** 协维）及其他 Valhall `mali_kbase` CSF GPU *(注：`dvfs_ddr_probe.sh` 面向联发科 GED/DVFSRC sysfs；Batch 1–3 与光追记分卡尚未在 G720 上实测)*
- **系统 / 显示**：Linux arm64 用户态（Debian 13 Trixie 验证）；WSI 阶段需支持 `DRI3` + `Present` 的 X11 服务（如 `DISPLAY=:1` 上的 Termux:X11）。
- **依赖包**：
  ```bash
  sudo apt-get install -y build-essential libvulkan-dev libxcb1-dev glslang-tools \
      vulkan-tools vulkan-validationlayers python3 vkmark strace x11-utils
  ```

---

## 快速上手

```bash
# 1. 编译全部源码探针与 SPIR-V 着色器至 build/
make

# 2. 环境与资产预检（核对哈希、探针、sysfs 写权限与可选 CTS）
./scripts/run-acceptance.sh --check

# 3. 快速全链路验收（约 1 分钟：光追 + DVFS + VVL + Batch 1-3 CTS + vkmark + 15s DRI3）
./scripts/run-acceptance.sh --fast /tmp/panvk-accept-fast

# 4. 完整发布长稳验收（约 15 分钟：追加 1,600 轮 A-E 回归、10,000+ CTS 与 600s DRI3 窗采）
./scripts/run-acceptance.sh /tmp/panvk-accept-full

# 5. 8 阶段深度诊断与真实频率/系统调用剖析
./scripts/diagnose-driver.sh
```

### 独立运行单项探针

```bash
# 1280×720 实景 GPU 光追基准（第 4 参数可选导出渲染帧 PPM）
./build/rt_scene_probe 1280 720 30 /tmp/rt_frame0.ppm
PAN_USE_KRAID=all ./build/rt_scene_probe 1280 720 30

# 严格 VVL 合规检查（期望 0 Errors）
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation ./build/rt_scene_probe 640 360 3

# 实时联发科 GPU / LPDDR5X DDR / DCS 12 核提频与多进程 flock 校验
./scripts/dvfs_ddr_probe.sh
```

---

## 环境变量配置参考

| 环境变量 | 默认值 / 自动探测顺序 | 说明 |
|---|---|---|
| `PANVK_CTS_DIR` | `./cts` 或 `../mesa-port-backups/validation/cts` | 含 `dist/deqp-vk-dist/deqp-vk` 与 `runtime/` 的 CTS 目录 |
| `PANVK_RELEASE_DIR` | `../mesa-port-backups/release` | 可选发布 Pin 目录（含 `expected-so.sha256`、`current/`、`frozen/`） |
| `PANVK_O0_SO` | `$PANVK_RELEASE_DIR/current/libvulkan_panfrost-o0.so` | 供 `diagnose-driver.sh` 执行断言陷阱检查的 `-O0` 调试库 |
| `RT_SCENE_SPV` | `<可执行文件目录>/rt_scene.comp.spv` | 覆盖 `rt_scene_probe` 加载的 SPIR-V 路径 |
| `DISPLAY` | `:1` | 具备 `DRI3` 与 `Present` 扩展的 X11 显示号 |

---

## 实机基线记分卡

实测平台：**Mali-G925-Immortalis MC12**（天玑 9400+，`mesa-panvk-kbase 26.3.0~devel+kbase20261205-5`，SHA-256 `2c734df4…`）：

| 测试项 / 门禁 | 实测结果 | 备注 |
|---|---|---|
| **Vulkan 能力面** | **Vulkan 1.4 · 195 项设备扩展** | 4 档版本回退（`1.4` → `1.0`）全过 |
| **1280×720 GPU 光追（Bifrost）** | **205.71 FPS** · `4.86 ms` · **456.45 MRays/s** | 2,218,875 rays/帧，6/6 语义像素检查 PASS |
| **1280×720 GPU 光追（`PAN_USE_KRAID=all`）** | **212.87 FPS** · `4.70 ms` · **472.33 MRays/s** | **领先 Bifrost +3.5%**；276 万字节逐通道 **0 差异** |
| **严格 VVL（WSI + GPU 光追）** | **0 Errors · 0 Warnings** | `VK_LAYER_KHRONOS_validation` |
| **实时 DVFS / DDR / DCS** | `DDR 754 → 9,594 MHz` · `GPU 169 → 1,430 MHz` · `DCS 6c → 12c` | 单进程与双进程 `flock` 防误恢复全过 |
| **Fast CTS 矩阵（BC1–7 + Batch 1–3 + KRAID）** | **411 / 411 PASS**（`Fail=0`，全部 `pa > 0`） | KRAID 光追全套 CTS：**730 / 730 PASS**（16s） |
| **`vkmark` X11 MAILBOX（7 场景）** | **22,073**（`cube` 峰值 `31,633` X11 / `34,527` Headless） | LPDDR5X-9600 满血锁定 |
| **生命周期与 X11 DRI3 捕获** | `device-leak fd_delta=0`、`swapchain-leak fd_delta=0` | `resize 0/20`，15s 窗采 **503 帧 / 0 丢帧** |

---

## 许可证

MIT 许可证，详见 [LICENSE](LICENSE)。配套驱动主仓库：**[Alhkxsj/mesa](https://github.com/Alhkxsj/mesa)**。
