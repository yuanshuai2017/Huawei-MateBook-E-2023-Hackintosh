# 源码目录索引 (`src/`)

本目录收录了为 **Huawei MateBook E 2023 (`DRR-WXX`)** 自研及移植适配的全部内核驱动、用户态工具、ACPI 补丁与构建脚本。

## 目录结构

| 目录 | 对应产物 / 版本 | 说明 |
| :--- | :--- | :--- |
| [`MateBookE2023Fix/`](MateBookE2023Fix/) | `MateBookE2023Fix.kext v1.8.6` | 综合外设核心驱动：磁吸键盘（USB `12d1:10b8` 防挂死 + 顶排功能热键 + S0ix 睡醒 `HS02` 恢复）、5 指 PTP 触控板（`MBETrackpadNub`）、OLED 触控屏（`IF0` 重塑 + `MBETouchMt2Nub` + iPad 手势引擎 + 宿主机单测）、FS2119 双功放与 CX11970 54 条隐藏 Verbs、Type-C DP 音频（`0x8086:0x281c`） |
| [`MbeSmcSensors/`](MbeSmcSensors/) | `MbeSmcSensors.kext v0.2.2` | 纯 IOKit（零 Lilu）MSR/RAPL + 华为 EC 传感器驱动（真实风扇转速、9 路温度、3 串电芯电压、适配器功率）+ 3 档功耗温控（静音 ≤10W / 均衡 15W / 性能 25W + 过温保护） |
| [`MbeHotkeys/`](MbeHotkeys/) | `MbeHotkeys.kext v0.3.1` | 纯 IOKit（零 Lilu）实体按键与 WMI 热键驱动（侧边音量±、电源键短按一键 S0ix 睡眠 / 长按关机菜单 + 2.5s 醒后防误睡、WMI `F9` Wi-Fi / `F10` 聚焦） |
| [`MbeIshSensor/`](MbeIshSensor/) | `MbeIshSensor.kext v0.2.2` + `MateBookSensors.app` | 纯 IOKit Intel ISH (`8086:51FC`) 传感器中枢驱动（VirtualSMC 1.3.9 原生 ALS 桥接 + 3 轴加速度计，低功耗 ~1.3 IRQs/s）与一体化菜单栏助手源码 |
| [`MbeGxfp5130/`](MbeGxfp5130/) | `MbeGxfp5130.kext v0.1.1` + `tools/MateBookFingerprint/` | 纯 IOKit 汇顶 Goodix `GXFP5130` (`ChicagoT 0x2510`) 内核驱动 + 零依赖用户态全栈（SIFT/SIGFM 比对、CLI、PAM、`AuthorizationPlugin`、Cocoa GUI、锁屏 Keybag 解锁、Windows PSK 导出） |
| [`MbeIpu6Cam/`](MbeIpu6Cam/) | `MbeIpu6Cam.kext v0.5.0` + `tools/MbeIpu6Camera/` | 纯 IOKit Intel IPU6EP (`8086:465D`) 前后双摄驱动（HI846 + S5K3L6 + 闲置 D3hot 省电）+ Metal 2 实时 SoftISP 守护 + 原生 `CMIOExtension` 源码（独立仓库：[yuanshuai2017/MbeIpu6Cam](https://github.com/yuanshuai2017/MbeIpu6Cam)，固件复用 `tools/MbeIpu6Camera/firmware/ipu6ep_fw.bin`） |
| [`OpenUSB4/`](OpenUSB4/) | `OpenUSB4.kext v0.8.0` | 原生 Intel Alder Lake USB4 / 雷电 4 软 CM（`TDM0 8086:463E`），双 Type-C 40 Gbps PCIe 隧道、热插拔与 S0ix 兼容（独立仓库：[yuanshuai2017/OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)） |
| [`AppleALC_Layout23/`](AppleALC_Layout23/) | 定制 `AppleALC.kext 1.9.9-mbe23` | Conexant `CX11970 (14F1:20D0)` MateBook E 2023 Layout 23（4ch SoftwareDSP 双 DAC 外放 + 3.5mm 耳机/麦）资源 XML 与构建脚本 |
| [`OhMyDSP_ADL/`](OhMyDSP_ADL/) | `OhMyDSP.kext 0.3.3-adl` | 基于 [itsyvintsyspider/OhMyDSP](https://github.com/itsyvintsyspider/OhMyDSP) 移植适配 Alder Lake-U (`8086:51CC`) cAVS 2.5 SOF 内置数字双麦的内核源码 |
| [`ACPI/`](ACPI/) | `SSDT-DEEPIDLE.aml`、`SSDT-LIDWAKE.aml` | S0ix 深度空闲与合盖唤醒（`LID0 GPE 0x6E`）定制 SSDT 源码（`.dsl`） |

## 外部独立 Fork / 关联仓库

- **核显与 MIPI DSI OLED 定制驱动**：[yuanshuai2017/WhateverXe-pathced](https://github.com/yuanshuai2017/WhateverXe-pathced)（主交付分支：[`exp/drr-wxx-power`](https://github.com/yuanshuai2017/WhateverXe-pathced/tree/exp/drr-wxx-power)，基于 [b00t0x/WhateverXe](https://github.com/b00t0x/WhateverXe)）
- **内屏 2.5K Retina HiDPI 工具**：[yuanshuai2017/universal-macos-hidpi](https://github.com/yuanshuai2017/universal-macos-hidpi)
- **S0ix Modern Standby 上游驱动**：[labrouss/S0ixStandby](https://github.com/labrouss/S0ixStandby)（`v0.10.14`）
- **IPU6EP 双摄独立源码仓**：[yuanshuai2017/MbeIpu6Cam](https://github.com/yuanshuai2017/MbeIpu6Cam)
- **USB4 / 雷电 4 独立源码仓**：[yuanshuai2017/OpenUSB4](https://github.com/yuanshuai2017/OpenUSB4)
