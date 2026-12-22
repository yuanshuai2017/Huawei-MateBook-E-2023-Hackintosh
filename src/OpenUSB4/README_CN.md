# OpenUSB4

[English](README.md) | **简体中文**

适用于 **Intel 集成雷电 4 / USB4** Native Host Interface（11 代 Tiger Lake 至酷睿 Ultra 2/3 代）的原生 macOS 软件连接管理器（SW CM）内核驱动。

最初在 **H3C MegaBook 14**（`Intel Core Ultra 5 228V`、macOS 26.7.3 Tahoe、OpenCore 1.0.8）上完成开发与全链路验证，现已在 Lunar Lake、Arrow Lake-S（Z890）、12 代 Alder Lake 等多代 Intel 平台上实机跑通。

## 核心特性

- **原生 Intel USB4 / 雷电 4 软件连接管理器（SW CM）接管** —— 无需修改 DSDT / `SSDT-XOSI.aml`：
  - 依次评估 `TDM0._PS0`、Platform-Wide `\_SB._OSC` 与 USB4 `\_SB._OSC`（`ctrl = 0x0f`），从 BIOS 完整接管 USB4 控制权
  - 自动配置 `ForcePower`（`VS_CAP_22`）、`LTR`（`VS_CAP_15`）以及 Control Ring 0 DMA 队列与 MSI 中断
- **统一多平台支持（Intel 11 代 ～ 酷睿 Ultra 2/3 代）**：
  - 在 `USB4Regs.hpp` 中通过统一的 `kUSB4PlatformTable` 集中维护各代 NHI 与雷电 PCIe 根端口（`TRP0`～`TRP3`）PCI ID 映射
  - 主动排除 10 代 Ice Lake（`8086:8a17` / `8086:8a0d`），避免与苹果原生 `IOThunderboltFamily.kext` 冲突
- **40 Gbps 双通道绑定与双向 PCIe 隧道**：
  - 自动解锁下行通道、启用 Gen3 × 2 双通道绑定（`40 Gb/s`），在全功能 Type-C 雷电 4 接口上建立 `HopID = 8` 双向 PCIe 隧道
  - 原生驱动外置 USB4 NVMe 硬盘盒（如祥硕 ASMedia `ASM2464PD` `174c:2463`），走系统原生 `IONVMeController`（`PCIe Gen3 x4`、`8.0 GT/s`，支持 TRIM 与 S.M.A.R.T.），实测多队列裸盘读取达 **`1802.3 MB/s`**（`QD=16`，`256 KiB` 块，跑满 128 GB OEM SK hynix 盘极限）
- **热插拔、双口切换与冷启动 / 重启免拔插**：
  - 在激活新端口前自动收缩空置兄弟 TRP 的陈旧 `Subordinate Bus` 寄存器，彻底避免双口换插时的 `IOPCIFamily` 总线冲突
  - 遵循 USB4 规范 §6.9，在休眠 / 关机拆除隧道及开机遇到 `CLd` 锁死时自动执行下行端口复位（`PORT_CS_19.DPR`），并支持无缝接管 BIOS 预启动 PCIe 隧道，实现冷启动 / 重启免拔插即用
  - 对下游路由器（`route != 0`）热插拔事件同步回发 `NOTIFY_ACK`（`PDF=4`），根治外接 Intel Titan Ridge（`8086:15ef`）等雷电 3 设备时的 4 Hz 热插拔重传/中断风暴
- **纯 MSI 事件驱动低功耗架构与 S0ix 睡眠 / 唤醒**：
  - 同步配置读写前直接硬件屏蔽 RX0 中断位，并移除无用的 TX 描述符中断标志，彻底消除虚假 MSI（稳态零冗余中断）
  - 两阶段自适应调度：开机/唤醒收敛后停止常驻轮询（空闲 `event_driven_idle` 为 60 秒零 DMA 纯内存检查，连接状态 `event_driven_active` 为 30 秒零中断安全兜底），插拔由硬件 MSI 毫秒级触发
  - 全场景 S0ix 深度低功耗支持：启用 `enablePCIPowerManagement(kPCIPMCSPowerStateD3)`，休眠前有序拆除 PCIe 隧道、停用 Control Ring 0、释放 `ForcePower`、将 NHI 置入 `D3hot`（`PMCSR = 0x000b`）并对称调用 `TDM0._PS3`；唤醒后恢复 `D0` + `TDM0._PS0` 与 `TRP` `DevCtl2.LTR_EN`，热拔出时自动通过 `DevCtl2.LTR_EN` 脉冲与空置 `TRP` 无损 `D3hot → D0` 清理 PMC 残留 LTR（Lunar Lake 实机 `S0ixStandby` 测得冷启首睡 **`SLP_S0` `99.7%`–`99.9%`**，双口热插拔并拔空后再睡依然保持 **`97.5%+`（有效 halt 窗口约 `99.5%`）**）
- **macOS 原生「系统信息 → 雷雳/USB4」显示（`SPThunderboltDataType`）**：
  - 在不触发系统 `IOThunderboltFamily` 冲突的前提下，发布原生 `IOThunderboltController` / `IOThunderboltSwitchUSB4` / `IOThunderboltPort` 拓扑节点，实时展示 `UID`、`Domain UUID`、插孔状态与 `40 Gb/s` 协商速率
- **紧急关闭开关**：
  - 必要时在 `boot-args` 中加入 `-openusb4_off`（同时向下兼容旧参数 `-lnlusb4_off`）即可完全跳过驱动加载

## 支持平台列表

| Intel 平台代际 | NHI PCI ID（`8086:...`） | 对应雷电根端口 `TRP0`～`TRP3` | 验证状态 |
| --- | --- | --- | --- |
| **Lunar Lake-M**（酷睿 Ultra 200V） | `a833`、`a834` | `a84e`、`a84f`、`a860`、`a837` | ✅ 已实机验证（`a833`，H3C MegaBook 14，macOS 26.7.3） |
| **Arrow Lake-S/H & Meteor Lake-P/H** | `7ec2`、`7ec3` | `7ec4`、`7ec5`、`7ec6`、`7ec7` | ✅ 已实机验证（`7ec2`，华硕 Z890 + 265K，macOS 15.8.1） |
| **Alder Lake**（12 代） | `463e`、`466d` | `466e`、`463f`、`462f`、`461f` | ✅ 已实机验证（`463e`，i7-12700H，macOS 26.7.3） |
| **Meteor Lake-M** | `7eb2` | `7eb4`、`7eb5` | 已内置（待社区实机反馈） |
| **Raptor Lake**（13/14 代） | `a73e`、`a76d` | `a76e`、`a73f`、`a72f`、`a71f` | 已内置（待社区实机反馈） |
| **Tiger Lake**（11 代 UP3/UP4/H） | `9a1b`、`9a1d`、`9a1f`、`9a21` | `9a23`～`9a29` / `9a2b`～`9a31` | 已内置（待社区实机反馈） |
| **Panther Lake-M/P**（酷睿 Ultra 3 代） | `e333`、`e334`、`e433`、`e434` | `e34e`/`e34f`/`e360`/`e337`、`e44e`/`e44f`/`e460`/`e437` | 已内置（待社区实机反馈） |

## 编译方法

需要安装 Xcode Command Line Tools（包含 `Kernel.framework` 的 `macOS SDK`）：

```bash
make clean && make
```

默认最低目标版本为 `MACOS_MIN=15.5`（兼容 macOS 15 Sequoia 及 macOS 26 Tahoe 等更新版本，且已启用 `-fno-use-cxa-atexit` 避免 OpenCore prelink 出现 `___cxa_atexit` 未定义符号）。如需指定版本可覆盖：

```bash
make clean && make MACOS_MIN=26.5
```

编译产物位于 `build/OpenUSB4.kext`。

## 安装方式（OpenCore）

1. 将编译好的 `build/OpenUSB4.kext` 复制到 `EFI/OC/Kexts/OpenUSB4.kext`。
2. 在 `EFI/OC/config.plist` 的 `Kernel -> Add` 中新增并启用 `OpenUSB4.kext`（如从旧版 `LNLUSB4.kext` 升级，请替换旧条目）。
3. **请勿**安装到 `/Library/Extensions`，也**不要**使用 `kmutil load` 写入 AuxKC。

## 代码结构

| 文件 | 职责说明 |
| --- | --- |
| `USB4Regs.hpp` | 统一 Intel NHI/TRP 平台映射表（`kUSB4PlatformTable`）、NHI MMIO / PCI 寄存器、USB4 Router/Port/Lane/PCIe 配置空间定义、CRC-32C 校验与 Hop 路径构造器 |
| `OpenUSB4.hpp` / `OpenUSB4.cpp` | 核心 `IOService` 驱动：ACPI `_PS0`/`_OSC`、Control Ring 0、主/下游路由器管理、双通道绑定、PCIe 隧道、热插拔、DPR 冷启动恢复与 S0ix 电源管理 |
| `TBReportNodes.hpp` / `TBReportNodes.cpp` | 面向 macOS `SPThunderboltReporter` 的轻量级原生 `IOThunderbolt*` 节点实现 |
| `OpenUSB4_info.c` / `Info.plist` | 内核扩展入口元数据（`io.github.yuanshuai2017.OpenUSB4`）与 PCI 匹配字典 |
| `STATUS.md` | 详细的实机开发进度日志与 EFI 同步说明 |

## 当前支持范围与已知限制

- **已实机验证**：USB4 链路管理、40 Gbps 双通道绑定、单级（`Depth = 1`）PCIe 隧道、双口热插拔/换插、冷启动/重启免拔插、S0ix 睡眠唤醒、原生「系统信息 → 雷雳/USB4」展示。
- **尚未实现（按需扩展）**：USB4 内部 DisplayPort 隧道（注：Type-C DP Alt Mode 走独立物理通道不受影响）、USB4 XDomain（雷电点对点网络）以及多级菊花链（`Depth >= 2`）。
- **第三方显卡驱动兼容说明**：若使用第三方 NVIDIA 驱动（如 NullMoth `NVRM`/`NVAccel`）且独显与雷电根端口同属 `PC00`，热插拔或唤醒触发 `IOPCIFamily` 重配置同桥 Root Port 时可能引发显卡挂死，该问题已在 [nullmoth/nvidia-macos-driver#769](https://github.com/nullmoth/nvidia-macos-driver/issues/769) 跟踪。

## 扩展更多平台指南

### 1. 新增其他 Intel 集成雷电 4 / USB4 平台

只需修改 **2 处**即可：

1. **`Info.plist`（`IOPCIMatch`）**：添加目标平台的 NHI PCI ID（格式 `0x<DeviceID>8086`，Class `0c0340`）。
2. **`USB4Regs.hpp`（`kUSB4PlatformTable`）**：新增一行 `{ vendorId, nhiDid, trpDid0, trpDid1, hrSwitchDid, modelName }`。`OpenUSB4::probe()`、`discoverTRPBridges()` 与 `TBReportNodes` 会自动查表生效。

### 2. AMD 锐龙 USB4（6000 / 7000 / 8000 / AI 300 系列）

- 在 `Info.plist` 与 `kUSB4PlatformTable` 中添加 AMD USB4 NHI（`1022:...`，Class `0c0340`）及其下游 PCIe 根端口映射。
- 对 Intel 专有 PCI 配置空间操作加厂商判断（仅在 `vendor == 0x8086` 时执行 `assertForcePower()` 的 `VS_CAP_22` 与 `configureLTR()` 的 `VS_CAP_15/16`）。

### 3. 移植前自检注意事项

- **确认系统未加载苹果自带 `IOThunderboltFamily`**（执行 `kextstat | grep IOThunderbolt`）：`TBReportNodes.cpp` 定义了 `IOThunderboltController` / `IOThunderboltSwitchUSB4` / `IOThunderboltPort` 供系统信息原生识别；若你的机器（常见于 10 代 Ice Lake 或台式机独立雷电卡）已经加载了官方 `IOThunderboltFamily.kext`，需要关闭或重命名 `TBReportNodes` 以免发生内核类名冲突。
- **仅支持 SW CM（软件连接管理器）**：老款强制运行在固件 ICM 模式的独立雷电 3 控制器（如 Alpine Ridge / Titan Ridge）架构不同，不适用本驱动。
- **调试安全建议**：在新平台测试时请保留 OpenCore 引导项中的 `-openusb4_off` 应急关闭开关，并始终通过 OpenCore EFI 注入，切勿使用 `kmutil load` 写入系统 AuxKC。

## 贡献者与致谢

- [@daliansky](https://github.com/daliansky) —— Arrow Lake-S（Z890）实机适配与验证、macOS 15 OpenCore prelink `___cxa_atexit` 修复、移除无用 TX 中断标志以及下游热插拔 `NOTIFY_ACK` 防风暴修复（PR #2）。
- [@bmwisbmw](https://github.com/bmwisbmw) —— 12 代 Alder Lake（`8086:463e`）实机验证与 NullMoth 兼容性排查反馈（Issue #1）。

<img width="820" height="602" alt="Snipaste_2026-12-12_19-20-34" src="https://github.com/user-attachments/assets/d7ca8cf9-f2ee-4108-bafa-255f9c9306ad" />
<img width="517" height="102" alt="Snipaste_2026-12-12_20-04-07" src="https://github.com/user-attachments/assets/9d1fddd7-812f-4eca-bfff-21cde795149a" />
