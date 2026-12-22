# OLED 纯黑快清补丁版 rEFInd（可选双系统引导美化）

默认主仓库的 `EFI/` 采用**纯 OpenCore 引导**（`ShowPicker = true`、`Timeout = 5`），开箱即可兼容所有单/双系统环境。

如果你使用 **macOS + Windows 11 双系统**，希望获得适配 MateBook E 2023 **2560×1600 16:10 OLED** 的原生高分纯黑选单，可以按本说明一键安装此可选引导套件：

## 特性亮点
- **OLED 纯黑极简主题（`rEFInd-minimal-dark`）**：纯 `#000000` 背景，与华为 BIOS Logo、macOS 及 Windows 11 启动过渡无缝融合。
- **快清补丁版 `refind_x64.efi`（基于 rEFInd 0.14.1）**：跳过高分 2560×1600 GOP 帧缓冲的慢速 VRAM 回读，按键切换光标零卡顿。
- **动态探测本机 GPT 分区 UUID**：绝不硬编码任何分区 UUID，安装脚本会自动扫描本机 EFI 分区，识别 `\EFI\OC\OpenCore.efi` 与 `\EFI\Microsoft\Boot\bootmgfw.efi` 所在的真实 GPT `DiskUUID`（支持单 ESP 与双 ESP 双系统）并生成专属 `refind.conf`。

## 一键安装（macOS 下执行）

```bash
cd extras/refind
sudo bash install_refind.sh
```

脚本会自动：
1. 扫描本机所有 GPT EFI 分区并定位 OpenCore 与 Windows Boot Manager；
2. 将现有的纯 OpenCore `EFI/BOOT/BOOTx64.efi` 备份为 `EFI/BOOT/BOOTx64_OC.efi.bak`；
3. 安装补丁版 `refind_x64.efi`、图标/主题与按本机 GPT UUID 生成的 `refind.conf` 至 `EFI/refind/` 与 `EFI/BOOT/`。

> **可选无缝体验**：安装 rEFInd 后，若希望选完 macOS 直接无感进入系统（不显示二次 OpenCore 选单），可将 `EFI/OC/config.plist` 中的 `Misc -> Boot -> ShowPicker` 改为 `false`、`Timeout` 改为 `0`。

## 一键卸载还原为纯 OpenCore

```bash
cd extras/refind
sudo bash uninstall_refind.sh
```
