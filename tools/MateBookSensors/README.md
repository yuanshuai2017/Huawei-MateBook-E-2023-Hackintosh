# MateBook E 2023 传感器与硬件一体化菜单栏助手（MateBookSensors.app）

本目录包含 Huawei MateBook E 2023（`DRR-WXX`）配套原生菜单栏工具 **`MateBookSensors.app`** 及一键安装/卸载脚本。

内核驱动 **`MbeIshSensor.kext`（v0.2.2）** 已内置于总仓库 OpenCore EFI 中；进入 macOS 桌面后运行 `install.sh` 即可获得完整的传感器与外设菜单栏控制体验。

---

## 核心功能

- **四向重力自动旋转**：读取 Intel ISH (`8086:51FC`) 3 轴加速度计，EMA 低通滤波 + 滞回防抖 + 平放死区；支持外接显示器 / 磁吸键盘接入时自动暂停旋转，内置 `rotate_display` 并实时同步 `MateBookE2023Fix.kext` 触控坐标旋转（`debug.mbetouch.rotation`）。
- **双模式环境光自动亮度**：配合 `MbeIshSensor.kext` 内置的 VirtualSMC 1.3.9 原生 ALS 桥接（`AL!/ALI0/ALV0` + `ACPI0008` → `AppleSMCLMU` / `corebrightnessd`）实现系统原生自动亮度；同时支持一键切换 App 60Hz 快速平滑调光。
- **3 档功耗与散热控制**：对接 `MbeSmcSensors.kext`（`debug.mbesmc.power_mode`），实时显示整机功耗、PL1 上限、CPU 温度与风扇转速，支持一键切换 **静音省电 (≤10W) / 均衡流畅 (15W) / 高能性能 (25W)**。
- **F9 Wi-Fi 快捷键**：监听 `MbeHotkeys.kext` 发送的 WMI1 `0x0289` (`kVK_F19`) 热键，一键开关 `en0` Wi-Fi。
- **触摸屏快捷联动**：一键开关触摸屏、单指 iPad 滚动模式、原生多指触控板手势（MT2）。
- **低功耗稳态休眠**：自动旋转与 App 调光关闭且菜单未展开时，后台引擎进入条件变量休眠，空闲零多余轮询；内置紧凑型「查看驱动状态详情」弹窗，一览传感器、触控屏、OLED DCS 背光与功耗散热状态。

---

## 一键安装

在终端进入本目录并执行（普通用户即可，无需强制 `sudo`）：

```bash
bash install.sh
```

脚本会自动完成：
1. 停止旧版进程与 LaunchAgent（如有）；
2. 将 `MateBookSensors.app` 复制到 `/Applications/MateBookSensors.app` 并清除下载隔离属性；
3. 自动适配当前登录用户，生成并加载 `~/Library/LaunchAgents/org.matebooke.MateBookSensors.plist`（开机自启）；
4. 立即拉起菜单栏图标。

> **首次安装提示**：为避免桌面/键盘模式下首次启动意外旋屏，默认开启旋转锁（`~/.config/mbe-sensors/rotate.lock`）；在菜单栏勾选 **「自动旋转屏幕」** 即可启用四向自动旋转。

---

## 一键卸载

```bash
bash uninstall.sh
```

如需连同用户偏好配置（`~/.config/mbe-sensors`）一并清理：

```bash
bash uninstall.sh --purge
```

---

## 配套内核驱动与常用诊断

- **配套 Kext**：`EFI/OC/Kexts/MbeIshSensor.kext`（v0.2.2，纯 IOKit 零 Lilu 依赖，空闲硬件中断约 `1.3 次/秒`）
- **查看传感器状态**：
  ```bash
  sysctl -n debug.mbeish.info
  sysctl -n debug.mbeish.sensors
  ```
- **紧急启动参数（`boot-args`）**：
  - `-mbeishoff`：完全禁用 `MbeIshSensor.kext`
  - `-mbeish-no-vsmc`：仅禁用 VirtualSMC 原生光感桥接
  - `-mbeish-all-sensors`：调试模式，激活全部 4 路传感器（关闭低功耗硬件死区）
