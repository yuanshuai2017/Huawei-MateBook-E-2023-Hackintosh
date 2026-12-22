# MateBook E 2023 (DRR-WXX) 汇顶 GXFP5130 指纹套件

适用于 **Huawei MateBook E 2023 (DRR-WXX, i7-1260U)** 黑苹果的 **汇顶 Goodix `GXFP5130` (`ChicagoT 0x2510`)** 完整用户态与系统认证套件（配套纯 IOKit 内核驱动 `MbeGxfp5130.kext`）。

- 零外部运行时依赖（静态链接 MbedTLS 3.6.2 + 纯 C++17 SIFT/SIGFM 匹配，无需 Homebrew / OpenCV）
- 零后台常驻轮询（`launchd` Socket 按需拉起 + 锁屏事件监听，桌面与睡眠态 0 功耗）
- 支持 **Windows Hello + macOS 双系统共享同一套 32 字节 TLS-PSK**，切系统无需重新录入

---

## 目录说明

- `install.sh` / `uninstall.sh` — 一键安装与一键干净卸载还原脚本
- `app/MateBookFingerprint.app` — 原生 Cocoa 图形管理软件（实时 `36×160` 指纹预览、录入/追加/测试、阈值调整、功能开关）
- `bin/mbe_gxfp` / `bin/mbe_gxfp_probe` — 命令行管理工具与硬件诊断探针
- `bin/pam_gxfp.so` — macOS PAM 模块（通过 `/etc/pam.d/sudo_local` 接入 `sudo`，不改系统默认 `/etc/pam.d/sudo`）
- `plugin/MbeGxfpAuth.bundle` — macOS 原生 `AuthorizationPlugin`（仿 Touch ID 毛玻璃卡片，支持系统设置与软件管理员权限弹窗）
- `launchd/` — 按需 Socket 守护配置与原生锁屏事件监听配置（自动适配当前登录用户）
- `win-export/` — Windows 零依赖导出共享 PSK 工具（双系统共存专用）

---

## 一键安装

> 前提：OpenCore `EFI/OC/Kexts/` 已放入并启用 `MbeGxfp5130.kext`（v0.1.1+）。

```bash
cd tools/MateBookFingerprint
sudo bash install.sh
```

安装完成后按以下 3 步初始化即可使用：

1. **配置 TLS-PSK 密钥（二选一）**：
   - **Windows + macOS 双系统共存（推荐）**：进 Windows 双击 `win-export/导出Windows指纹PSK.bat` 导出 `psk_raw32.bin`，回到 macOS 打开 **MateBook 指纹** 点击 **「导入 PSK…」** 选择该文件（不覆盖 Windows Hello 密钥槽，双系统永久共存）。
   - **纯 macOS 单系统**：终端执行一次 `sudo /usr/local/bin/mbe_gxfp psk-init` 自动生成并写入新密钥。
2. **录入指纹**：打开 **应用程序 → MateBook 指纹**，点击 **「重新录入指纹」** 按提示轻触电源键 12 次（可再点「追加新手指」录入多根手指），并点「测试识别」确认分数。
3. **启用锁屏指纹解锁（同步解开 MobileKeyBag 与桌面小组件）**：
   - 在 **MateBook 指纹** 中点击 **「绑定解锁凭据…」** 输入当前 macOS 登录密码（使用本机 `IOPlatformUUID` + 传感器 PSK 派生密钥做 AES-256-CBC + HMAC-SHA256 加密存放于 `/var/db/mbegxfp/creds/`，`0600 root:wheel`）；
   - 打开 **系统设置 → 隐私与安全性 → 辅助功能**，添加并打开 **「MateBook 指纹」** 右侧开关。

---

## 已实现功能与已知限制

### 已实现
- **终端 `sudo` 刷指纹提权**：出现极简单行提示 `请按指纹:`，轻触电源键通过后自动清行执行；按 `Ctrl+C` 或超时退回密码，SSH 远程自动跳过。
- **软件管理员权限弹窗刷指纹**：安装软件、解锁系统设置等场景弹出仿 Touch ID 卡片，轻触电源键放行；点「使用密码…」或回车随时切回苹果原版密码框。
- **锁屏 / 息屏唤醒刷指纹解锁**：保持 Apple 原生 `use-login-window-ui` 锁屏界面不黑屏，解锁后由 `loginwindow` 自动调用 `MKBUnlockDevice` 解开 MobileKeyBag（`MKBGetDeviceLockState(NULL) == 0`），桌面「时钟」「日历」等小组件正常实时刷新。

### 已知限制（Apple 硬件/系统限制）
- **重启/冷启动后的首次开机登录**必须输入密码（真 MacBook 原生 Touch ID 同样要求，用于解密登录钥匙串与磁盘密钥）；登录进桌面后的息屏/锁屏/睡眠唤醒均可刷指纹。
- **Apple Pay / App Store 付款 / Safari 密码自动填充 / 系统设置原生「触控 ID」面板**强绑定 Apple SEP 芯片硬件签名，黑苹果无法伪造。

---

## 一键卸载与还原

```bash
# 卸载组件并 100% 还原 Apple 原生认证策略（保留个人指纹模板）
sudo bash uninstall.sh

# 彻底卸载并同时清空 /var/db/mbegxfp 下的 PSK 与指纹数据
sudo bash uninstall.sh --purge
```
