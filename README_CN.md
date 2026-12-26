# Huawei MateBook E 2023 Hackintosh

[English](README.md) | **简体中文**

> **macOS 26.7.1 Tahoe** OpenCore EFI、自研内核驱动、配套工具与完整源码，适配 **华为 MateBook E 2023（`DRR-WXX`，i7-1260U / Iris Xe）**。
>
> ⚠️ **使用前必读**：[`EFI/OC/config.plist`](EFI/OC/config.plist) 已清空真实三码，请务必先用 GenSMBIOS 生成你自己的 `MacBookPro16,2` 三码，并优先在 **U 盘 EFI** 上测试。

---

## 1. 平台配置与核心版本

| 项目 | 规格 / 版本 |
|---|---|
| **整机机型** | Huawei MateBook E 2023（`DRR-WXX`，SSID `1EC9:3E65`） |
| **处理器 / 内存 / 核显** | Intel Core i7-1260U（Alder Lake-U，2P+8E）· 16 GB 5200 MHz · Intel Iris Xe（`8086:46AA`，96 EU） |
| **系统与引导** | macOS 26.7.1 Tahoe（`Build 25G241`）· OpenCore `1.0.8`（默认纯 OpenCore）· SMBIOS `MacBookPro16,2` |
| **驱动版本** | `WhateverXe` `0.8.7`（`Stage2-v3-AB2r47-S0ixP1`）+ `AMFIAnchor` `0.1.2` · `MateBookE2023Fix` `1.8.6` · `MbeSmcSensors` `0.2.2` · `MbeHotkeys` `0.3.1` · `MbeIshSensor` `0.2.2` · `MbeIpu6Cam` `0.5.0` · `MbeGxfp5130` `0.1.1` · `OpenUSB4` `0.8.0` · `S0ixStandby` `0.10.14` · `AppleALC` `1.9.9-mbe23` + `SimpleHDA` `1.0.0` + `OhMyDSP` `0.3.3-adl` · `ForbiddenItlwm` `0.7.0-beta.4` + `BTLEAdvFixup` `0.9.13` |

## 2. 硬件支持与已实现功能

| 硬件模块 | 规格 | 已实现功能 |
|---|---|---|
| **CPU 与功耗温控** | Core i7-1260U / 华为 EC | ✅ `MbeSmcSensors`（纯 IOKit）：3 档功耗温控（静音 `≤10W` / 均衡 `15W` / 性能 `25W` + 过温保护），华为 EC 真实风扇转速 / 9 路温度 / 3 串电芯电压；电池单屏待机 **`~1.94–2.17 W`** |
| **核显与 OLED 内屏** | Iris Xe（`8086:46AA`）· 12.6" `2560×1600` MIPI DSI OLED | ✅ Metal / OpenGL / OpenCL 加速 + H.264/HEVC 硬解（含 Gen12 RCS↔CCS 共享复位域 `GDRST=0x2` 自愈）；双链路 Command-Mode VESA-DSC 接管、**12-bit DCS（`0x51`）TE 同步调光**与 0-nit 息屏、`0°/90°/180°/270°` 四向旋转、2.5K 5 格 Retina HiDPI |
| **外接显示与音频** | 双 Type-C DP Alt Mode · ADL-P iDisp（`8086:281c`） | ✅ 双口独立 4K 热插拔与换口；`HDEF` 唤醒前约 `65 ms` 提前退出 DC9 + 恢复 `audio-codec-info`，空插热插、换口、合盖与 S0ix 睡醒全场景 HDMI/DP 音频稳定有声 |
| **S0ix 深度睡眠** | Intel Modern Standby（`S0i2.0`） | ✅ `S0ixStandby` + Display 13 DC9 释放（`-wex-d13-sleep-wells`）+ `SSDT-DEEPIDLE` / `SSDT-LIDWAKE`：**CC7 99% / PC10 99% / S0i2.0**（单次连续驻留实测 `113.94s`），合盖即睡、**开盖无需按键直醒**（`~0.8s` 零花屏）、插电外屏原生 Clamshell 合盖模式 |
| **雷电 4 / USB4** | 双 Type-C（`TDM0 8086:463E`） | ✅ **`OpenUSB4.kext` v0.8.0**：双口 **40 Gbps PCIe 隧道**、热插拔、纯 MSI 低功耗与 S0ix 兼容，原生点亮「系统信息 → 雷雳/USB4」 |
| **前后双摄像头** | Intel IPU6EP（`8086:465D`）· 前 HI846 / 后 S5K3L6 | ✅ **`MbeIpu6Cam` v0.5.0**（纯 IOKit）+ Metal 2 实时 SoftISP + 原生 `CMIOExtension`（FaceTime / Photo Booth / 微信 / Zoom / OBS 直调）；闲置自动 **`D3hot` 再降 `~0.31 W`**，再次打开秒醒免重认证；[`tools/MbeIpu6Camera/`](tools/MbeIpu6Camera/) |
| **电源键指纹** | 汇顶 `GXFP5130`（`ChicagoT 0x2510`） | ✅ **`MbeGxfp5130` v0.1.1**（纯 IOKit）+ 零依赖用户态全栈：**Windows Hello + macOS 双系统共享 PSK 免重录**、`sudo` PAM、仿 Touch ID 管理员弹窗、原生锁屏解锁（完整解开 MobileKeyBag）；[`tools/MateBookFingerprint/`](tools/MateBookFingerprint/) |
| **扬声器与内置双麦** | Conexant `CX11970` + 2× `FS2119` · cAVS 2.5 DMIC | ✅ 定制 `AppleALC`（`alcid=23`）+ `SimpleHDA` + `MateBookE2023Fix`（双 FS2119 功放 I2C0/GPIO + 54 条隐藏 I2S Verbs + 3.5mm 耳机/麦 + S0ix 睡醒恢复）；移植 `OhMyDSP v0.3.3-adl` 打通 48 kHz 内置数字双麦（[`tools/OhMyDSP_DMIC/`](tools/OhMyDSP_DMIC/)） |
| **磁吸键盘、触控板与触控屏** | 原装磁吸键盘（`12d1:10b8 IF2`）· OLED 触屏（`IF0`） | ✅ `MateBookE2023Fix v1.8.6` + `VoodooInput`（零 `VoodooI2C`）：防挂死、S0ix 睡醒 `HS02` 恢复、1–5 指原生手势、顶排功能键（`F3`/语音/`F7`/`F8`/`F11`）；触屏双路混合引擎（iPad 单指惯性滚动、停顿/轻点拖拽、650 ms 长按右键、2–5 指手势、四向旋转同步） |
| **传感器、侧边按键与助手** | Intel ISH（`8086:51FC`）· 侧边音量/电源键 | ✅ `MbeIshSensor v0.2.2`（静置 `~1.3 IRQs/s`）：VirtualSMC 原生自动亮度 + 四向重力自动旋转；`MbeHotkeys v0.3.1`：物理音量±、电源键短按一键 S0ix 睡眠 / 长按关机菜单、`F9` Wi-Fi / `F10` 聚焦；配菜单栏 [`tools/MateBookSensors/`](tools/MateBookSensors/) |
| **Wi-Fi 与蓝牙** | Intel AX201（`8086:51F0`）· BT 5.2（`8087:0026`） | ✅ `ForbiddenItlwm` + `BTLEAdvFixup` + `IntelBluetoothFirmware` + `BlueToolFixup`：原生 macOS Wi-Fi 菜单、经典蓝牙音频与 BLE 键鼠配对正常 |

<details>
<summary>📸 <b>查看实机截图（关于本机 / 2.5K HiDPI / 雷雳4 / 菜单栏助手 / 指纹认证 / 竖屏旋转）</b></summary>
<br>
<table>
  <tr>
    <td align="center"><img src="docs/images/01-about-this-mac.jpg" width="420" alt="关于本机"/><br><sub>关于本机（i7-1260U / Iris Xe / Tahoe 26.7.1）</sub></td>
    <td align="center"><img src="docs/images/02-display-hidpi-brightness.jpg" width="420" alt="2.5K HiDPI 与自动亮度"/><br><sub>2.5K OLED 5 格 Retina HiDPI 与原生自动调节亮度</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/images/03-thunderbolt-usb4.jpg" width="420" alt="雷雳 / USB4 40 Gb/s"/><br><sub>「系统信息 → 雷雳/USB4」（双口 40 Gb/s 原生识别）</sub></td>
    <td align="center"><img src="docs/images/04-sensors-menubar.jpg" width="420" alt="MateBookSensors 菜单栏"/><br><sub>MateBookSensors.app（旋转 / 自动亮度 / 触屏 / 3 档功耗与风扇）</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/images/05-fingerprint-manager.jpg" width="420" alt="MateBookFingerprint 指纹管理"/><br><sub>MateBookFingerprint.app（汇顶 GXFP5130 + 32B 共享 PSK）</sub></td>
    <td align="center"><img src="docs/images/06-touchid-prompt.jpg" width="420" alt="仿触控 ID 权限弹窗"/><br><sub>仿触控 ID 管理员权限认证弹窗（MbeGxfpAuth）</sub></td>
  </tr>
  <tr>
    <td colspan="2" align="center"><img src="docs/images/07-portrait-rotation.jpg" width="320" alt="90° 竖屏旋转"/><br><sub>2.5K OLED 原生 90° 重力感应竖屏旋转</sub></td>
  </tr>
</table>
</details>

## 3. 已知限制与注意事项

1. **S0ix 上限**：华为 BIOS `PWRM LPM_EN=0x1` 仅开放 `S0i2.0`（未开放 S0i3），当前 PC10 99% + S0i2.0 已达硬件上限。
2. **系统更新必读（`-btleadv`）**：按 `ForbiddenItlwm` / `BTLEAdvFixup` 上游要求，执行 macOS 更新前务必临时从 `boot-args` 中移除 `-btleadv`，升级完进桌面后再加回；系统升级后需同步更新上游 `WhateverXe-Graphics` `.pkg`。
3. **核显与外设边界**：不支持 FairPlay DRM 与 DP MST 菊花链（`WhateverXe` 上游限制）；2023 款暂不支持 M-Pencil 压感笔；AirDrop / 连续互通暂按不可用标注。
4. **指纹与后摄细节**：重启/冷启动首次登录需手输一次密码（与真 MacBook 一致），Apple Pay 与系统设置原生「触控 ID」强绑定 SEP 不可用；后置摄像头默认定焦（`vcm=350`，可在 `MbeIpu6Camera.app` 手动调焦），后置闪光灯暂未开放。
5. **禁止混用**：严禁同时启用 `WhateverGreen.kext`、`IntelBTPatcher.kext`、`IntelBluetoothInjector.kext`、`AMFIPass.kext`。

## 4. 快速使用指南

1. **写入 SMBIOS 并制作引导盘**：将 [`EFI/`](EFI/) 复制到 U 盘或目标 ESP 分区，用 GenSMBIOS 为 `MacBookPro16,2` 生成 `SystemSerialNumber`、`MLB`、`SystemUUID`、`ROM` 填入 [`EFI/OC/config.plist`](EFI/OC/config.plist)。
2. **安装核显驱动与 2.5K HiDPI**：
   - 前往 [b00t0x/WhateverXe-Graphics Releases](https://github.com/b00t0x/WhateverXe-Graphics/releases) 下载最新 `.pkg` 安装并重启（不修改系统快照）。
   - 使用 [yuanshuai2017/universal-macos-hidpi](https://github.com/yuanshuai2017/universal-macos-hidpi) 开启内屏 5 格 Retina HiDPI：
     ```bash
     sudo bash universal-hidpi.sh --on --internal --force
     ```
3. **安装声卡 HAL 与内置双麦**：
   - 如需系统侧 HAL 插件，前往 [laobamac/SimpleHDA Releases](https://github.com/laobamac/SimpleHDA/releases) 安装官方 HAL `.pkg`。
   - 按 [`tools/OhMyDSP_DMIC/README.md`](tools/OhMyDSP_DMIC/README.md) 中的标准步骤放置 `sof-adl.ri`、`dmic-p10.ipc`、`ohmydspd` 与 `OhMyDSP.driver`。
4. **一键安装自研用户态套件**：
   ```bash
   # 传感器、重力自动旋转、3 档功耗与 F9 Wi-Fi 菜单栏助手
   cd tools/MateBookSensors && bash install.sh

   # Intel IPU6EP 前后双摄（跑完后在「系统设置 → 通用 → 登录项与扩展 → 相机扩展」打开一次 MateBook E Camera 开关）
   cd tools/MbeIpu6Camera && sudo bash install.sh

   # 汇顶 GXFP5130 电源键指纹（Windows Hello 双系统共享 PSK 步骤见 tools/MateBookFingerprint/README.md）
   cd tools/MateBookFingerprint && sudo bash install.sh
   ```
5. **可选 — OLED 纯黑快清版 rEFInd**：双系统用户可运行 `cd extras/refind && sudo bash install_refind.sh`（自动探测本机 GPT 分区 UUID，`uninstall_refind.sh` 可一键还原纯 OpenCore）。各模块应急禁用参数：`-mbe23off`、`-mbeipuoff`、`-mbeishoff`、`-mbefpoff`、`-openusb4_off`、`-ohmydspoff`。

## 5. 目录结构、源码仓与致谢

- **目录结构**：[`EFI/`](EFI/)（脱敏纯 OpenCore 与 kext）· [`tools/`](tools/)（用户态一键套件与 OhMyDSP 组件）· [`extras/refind/`](extras/refind/)（可选 OLED rEFInd 与动态 UUID 脚本）· [`src/`](src/)（完整自研源码索引：[`src/README.md`](src/README.md)）
- **核显与 MIPI DSI**：[`yuanshuai2017/WhateverXe-pathced`](https://github.com/yuanshuai2017/WhateverXe-pathced/tree/exp/drr-wxx-power)（上游：[`b00t0x/WhateverXe`](https://github.com/b00t0x/WhateverXe) · [`WhateverXe-Graphics`](https://github.com/b00t0x/WhateverXe-Graphics) · [`AMFIAnchor`](https://github.com/b00t0x/AMFIAnchor)）· [`yuanshuai2017/universal-macos-hidpi`](https://github.com/yuanshuai2017/universal-macos-hidpi)
- **独立驱动源码仓**：[`yuanshuai2017/MbeIpu6Cam`](https://github.com/yuanshuai2017/MbeIpu6Cam)（IPU6EP 双摄）· [`yuanshuai2017/OpenUSB4`](https://github.com/yuanshuai2017/OpenUSB4)（USB4 / 雷电 4）
- **仓库内自研源码**：[`src/MateBookE2023Fix/`](src/MateBookE2023Fix/) · [`src/MbeSmcSensors/`](src/MbeSmcSensors/) · [`src/MbeHotkeys/`](src/MbeHotkeys/) · [`src/MbeIshSensor/`](src/MbeIshSensor/) · [`src/MbeGxfp5130/`](src/MbeGxfp5130/) · [`src/AppleALC_Layout23/`](src/AppleALC_Layout23/) · [`src/OhMyDSP_ADL/`](src/OhMyDSP_ADL/) · [`src/ACPI/`](src/ACPI/)
- **致谢**：[Acidanthera](https://github.com/acidanthera) · [`b00t0x`](https://github.com/b00t0x) · [`labrouss/S0ixStandby`](https://github.com/labrouss/S0ixStandby) · [`retropineaple/ForbiddenItlwm`](https://github.com/retropineaple/ForbiddenItlwm) · [OpenIntelWireless](https://github.com/OpenIntelWireless) · [`laobamac/SimpleHDA`](https://github.com/laobamac/SimpleHDA) · [`itsyvintsyspider/OhMyDSP`](https://github.com/itsyvintsyspider/OhMyDSP) · [`thesofproject/sof-bin`](https://github.com/thesofproject/sof-bin) · Linux `DRM/i915` & `linux-firmware` · `gxfpmoc` · MbedTLS · rEFInd
