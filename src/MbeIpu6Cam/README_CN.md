# MbeIpu6Cam — macOS 原生 Intel IPU6EP 前后双摄像头驱动栈

**简体中文** | [English](README.md)

一套完整开源、**纯 IOKit（零 Lilu 依赖）** 的 macOS **Intel IPU6EP**（`8086:465D`，Alder Lake-U/P）MIPI CSI-2 摄像头驱动栈，已在 **Huawei MateBook E 2023（DRR-WXX，i7-1260U）+ macOS Tahoe 26.7.1（Build 25G241）** 实机完整跑通。

通过 Apple 原生 **`CMIOExtension`** 相机系统扩展框架，将前后置 MIPI 摄像头注册为系统级原生设备，可直接被 **Photo Booth、FaceTime、微信、QQ、Safari、Chrome、Zoom、OBS** 等任意 macOS 软件调用，并由 **Metal 2 核显 Compute Shader SoftISP** 实时完成去马赛克、自动曝光、白平衡与色彩处理，闲置自动断电零功耗。

---

## 实机已验证硬件

| 模块 | 硬件规格 | 状态 |
| :--- | :--- | :--- |
| **验证机型** | Huawei MateBook E 2023（`DRR-WXX`），Intel Core i7-1260U（Alder Lake-U） | 已验证 |
| **ISP / CSI-2 控制器** | Intel IPU6EP（`PCI 00:05.0`，`8086:465D`，SSID `1EC9:3E65`，`\_SB.PC00.IPU0`） | 已验证（`secureMode=1`，CSE 认证通过） |
| **前置摄像头** | SK Hynix **HI846**（`\_SB.PC00.LNK0` / `HYV0846`，`I2C1@0x20`，`DSC0`，`IMGCLK #2`，CSI Port 1 / 4-lane，`3280×2464` `SGBRG10`） | 已验证（720p / 1080p 30fps） |
| **后置摄像头** | Samsung **S5K3L6**（`\_SB.PC00.LNK1` / `SSE5364`，`I2C5@0x10`，`DSC1`，`IMGCLK #1`，CSI Port 2 / 4-lane，`2072×1552` `SGRBG10`） | 已验证（720p / 1080p 30fps） |
| **后置对焦马达** | Dongwoon **DW9714**（`I2C5@0x0C`，10-bit VCM） | 已验证（实时调焦） |
| **电源 / 时钟 / GPIO** | Intel **INT3472** 分立电源管理（`\_SB.PC00.DSC0` & `\_SB.PC00.DSC1`） | 已验证（实时解析 ACPI `_CRS`/`_DSM`/`CLDB`/`SSDB`） |
| **GPU SoftISP** | Metal 2 Compute Shader（WhateverXe Iris Xe 核显实时渲染） | 已验证（空闲 CPU ~0.1%，30fps 流畅） |

---

## 系统架构

本驱动完全绕开 Intel 闭源 PSYS 管线，仅使用开源 **ISYS（Input System）** 接收器通过三缓冲零拷贝 DMA 环采集 10-bit Bayer RAW 帧，再在用户态核显 Metal 2 上完成实时成像并输出标准系统视频流：

```text
+-------------------------------------------------------------------+
|  macOS 原生软件（Photo Booth、FaceTime、微信、QQ、Chrome、Safari） |
+---------------------------------+---------------------------------+
                                  | CoreMediaIO / AVFoundation
+---------------------------------v---------------------------------+
|  org.matebooke.MbeIpu6Camera.Extension.systemextension            |
|  - 原生沙盒 CMIOExtension（cmioextension.sb）                      |
|  - 系统级暴露 "MateBook E Front Camera" & "MateBook E Rear Camera" |
+---------------------------------+---------------------------------+
                                  | UNIX Socket (/private/var/run/mbeipu_camd.sock)
+---------------------------------v---------------------------------+
|  mbeipu_camd（系统级 LaunchDaemon）                                |
|  - Metal 2 SoftISP：黑电平校正 -> Malvar-He-Cutler 5x5 Debayer    |
|    -> 灰世界 AWB -> 3x3 CCM -> sRGB -> BT.709 NV12                |
|  - 实时自动曝光 / 增益控制（AE/AGC）、DW9714 VCM 对焦控制          |
|  - 无客户端连接时自动停流、关闭 D-PHY、暂停 SP 并关闭 ISYS 电源     |
+---------------------------------+---------------------------------+
                                  | IOKit UserClient + IOConnectMapMemory64（48 MB 零拷贝环）
+---------------------------------v---------------------------------+
|  MbeIpu6Cam.kext（纯 IOKit PCI 驱动，零 Lilu 依赖）                |
|  - 实时 ACPI 拓扑解析（IPU0 / LNK0 / LNK1 / DSC0 / DSC1 / FLM1）   |
|  - 内置无依赖 LPSS DesignWare I2C（自动 D3 唤醒）+ PCH GPIO 控制   |
|  - IPU6EP $CPD 解析、PSYS/ISYS 二级 MMU 页表、Buttress CSE 认证    |
|  - MCD D-PHY + CSI-2 RX + ISYS SYSCOM 连续帧采集引擎               |
+-------------------------------------------------------------------+
```

### 核心特点

- **纯 IOKit、零 Lilu 依赖**：直接按 `IOPCIMatch = 0x465d8086` 匹配 PCI 设备，不占用 Lilu 跳板池。
- **严格内核安全规范**：免 Xcode 编译（基于 Acidanthera `MacKernelSDK`），强制校验内核栈帧 `<= 1024 B`（当前最大 `504 B`）、零禁用符号，并提供 `-mbeipuoff` 紧急关闭开关。
- **零 VoodooI2C 依赖**：驱动内部自带 DesignWare I2C D3 唤醒与复位释放（`0x204`）及 Alder Lake PCH GPIO 硬件控制。
- **闲置零功耗**：当所有使用摄像头的软件退出后，自动停止传感器、关闭 D-PHY、停机 ISYS SP 并切断 ISYS 电源轨。

---

## 环境要求

1. **OpenCore 配置**：
   - 将 `MbeIpu6Cam.kext` 放入 `EFI/OC/Kexts/` 并在 `config.plist` 的 `Kernel -> Add` 中启用。
   - `DisableIoMapper = true`（当前 DMA 环直接通过物理页 + IPU6 内部二级 MMU 映射）。
2. **系统相机扩展权限（自签名）**：
   - 因本开源项目采用本地自签名（无付费 Apple 开发者证书），需要：
     - `csr-active-config` 允许 `systemextensionsctl developer on`（例如 `03080000`）；
     - 启用 AMFI 兼容（如 `AMFIAnchor` 或 `amfi=0x80`）。
3. **Metal 2 核显**：
   - 需要正常驱动的 Metal 核显（如 WhateverXe）以运行 `mbeipu_camd` 的 Metal 2 SoftISP。

---

## 免 Xcode 从源码编译

仅需 Apple Command Line Tools（`clang++`、`ld`、`codesign`、`python3`）与 Acidanthera 的 [`MacKernelSDK`](https://github.com/acidanthera/MacKernelSDK)：

```bash
git clone https://github.com/acidanthera/MacKernelSDK.git
python3 build.py --sdk ./MacKernelSDK --package
```

编译产物会输出到 `dist/`（含 `MbeIpu6Cam.kext`、`mbeipu_camd`、`mbeipu_cli`、`MbeIpu6Camera.app` 以及一键安装包 `MbeIpu6Cam-0.4.0.zip`）。

---

## 安装与使用

1. **安装内核驱动**：
   - 将 `MbeIpu6Cam.kext` 复制到 `EFI/OC/Kexts/`，添加到 `config.plist` 并重启电脑。
2. **安装用户态服务与原生相机扩展**：
   - 双击运行 `scripts/install_camera.command`（或 Release 压缩包里的同名脚本）。
   - 脚本会自动安装 `mbeipu_camd` 和 `ipu6ep_fw.bin` 到 `/Library/Application Support/MbeIpu6Cam/`，注册开机自启 LaunchDaemon，复制 `MbeIpu6Camera.app` 到 `/Applications/`，开启 `systemextensionsctl developer on` 并发起系统相机扩展激活。
3. **在系统设置中批准一次**：
   - 打开 **系统设置 → 通用 → 登录项与扩展 → 相机扩展**（或 **隐私与安全性** 底部），允许 **MateBook E Camera**。
4. **正常使用**：
   - 批准后即可直接打开 **Photo Booth、FaceTime、微信、QQ、Chrome、Safari** 等任意软件调用 **MateBook E Front Camera** 与 **MateBook E Rear Camera**，平时无需打开 `MbeIpu6Camera.app`。

如需卸载用户态组件，运行 `scripts/uninstall_camera.command` 即可。

---

## 启动参数与排错工具

| 参数 / 工具 | 作用 |
| :--- | :--- |
| `-mbeipuoff` | 紧急关闭开关，彻底跳过 IPU6 驱动初始化（防止极端情况下影响启动）。 |
| `-mbeipu-acpi-only` | 仅解析 ACPI 资源，不对摄像头上电或做 I2C 探测。 |
| `sysctl -n debug.mbeipu.info` | 查看 IPU6、前后传感器、INT3472 与探测状态摘要。 |
| `sysctl -n debug.mbeipu.fw` | 查看 CSE 认证、ISYS SYSCOM、D-PHY 与实时推流日志。 |
| `scripts/collect_diag.command` | 一键生成诊断报告到桌面（含 `kextstat`、`sysctl`、`mbeipu_camd.log`、`systemextensionsctl`、`sysextd` 与 `com.apple.cmio` 日志）。 |
| `mbeipu_cli` | 底层调试工具，支持单独测试 CSE 认证和导出原始 10-bit Bayer RAW（`.raw` / `.pgm`）。 |

---

## 适配其他 Intel IPU6 笔记本

本项目的 IPU6EP 内核引擎（`MbeIpu6Fw.cpp`、`MbeIpu6Regs.h`、MMU、CSE 认证、MCD D-PHY、ISYS SYSCOM、Metal 2 SoftISP 和 `CMIOExtension`）高度模块化，其他 Alder Lake / Raptor Lake IPU6 机型可按以下步骤移植：
- 在 `MbeIpu6Cam.cpp` 中核对传感器的 ACPI HID / I2C 地址 / CSI Lane 拓扑（大部分已自动从 ACPI `SSDB`/`CLDB`/`_CRS` 动态解析）；
- 在 `MbeIpu6SensorTables.h` 中添加对应传感器的初始化寄存器表与曝光/增益控制公式；
- 如芯片代数不同，替换 `firmware/` 下对应的 `linux-firmware` IPU6 固件文件。

---

## 致谢与参考

- Linux 主线 `drivers/media/pci/intel/ipu6`（ISYS、Buttress、MMU、SYSCOM、MCD D-PHY 硬件序列参考）
- [`matebook-e-cameras`](https://github.com/dmitry-s-k/matebook-e-cameras)（MateBook E 2023 INT3472、HI846、S5K3L6、DW9714 传感器参考）
- `linux-firmware`（`intel/ipu/ipu6ep_fw.bin`）
- Acidanthera `MacKernelSDK`
- `libcamera` SoftISP 设计思路

## 开源协议

本项目全部原创源码采用 **MIT License** 开源（详见 [LICENSE](LICENSE)）。  
`firmware/ipu6ep_fw.bin` 为 Intel 官方未修改二进制固件，依据 Intel 二进制固件再分发许可随附（详见 [firmware/LICENSE.intel-ipu6](firmware/LICENSE.intel-ipu6)）。
