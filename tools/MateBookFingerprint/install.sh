#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Huawei MateBook E 2023 (DRR-WXX) Goodix GXFP5130 (ChicagoT 0x2510)
# One-click installer for macOS userspace fingerprint stack, GUI app, PAM & Touch ID-style auth plugin.

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "请使用管理员权限运行："
    echo "  sudo bash \"$0\""
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Detect active GUI console user dynamically (never hardcode any username/UID)
CONSOLE_USER="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
if [[ -z "${CONSOLE_USER}" || "${CONSOLE_USER}" == "root" || "${CONSOLE_USER}" == "loginwindow" ]]; then
    CONSOLE_USER="${SUDO_USER:-}"
fi
CONSOLE_UID=""
if [[ -n "${CONSOLE_USER}" && "${CONSOLE_USER}" != "root" ]]; then
    CONSOLE_UID="$(id -u "${CONSOLE_USER}" 2>/dev/null || true)"
fi

echo "============================================================"
echo " MateBook E 2023 指纹驱动配套软件一键安装 (Goodix GXFP5130)"
echo "============================================================"

# 1. Check kernel driver status (non-fatal so user can install before rebooting)
if sysctl -n debug.mbegxfp.diag >/dev/null 2>&1; then
    echo "[✓] 检测到内核驱动 MbeGxfp5130.kext 已加载"
else
    echo "[!] 暂未检测到 MbeGxfp5130.kext（请确认已在 OpenCore EFI/OC/Kexts 中加载并重启）"
    echo "    将继续安装用户态组件，重启加载驱动后即可直接使用。"
fi

# 2. Stop existing services/processes cleanly before replacing files
echo "[1/5] 停止旧版服务（如存在）..."
launchctl bootout system/org.matebooke.gxfp-authd 2>/dev/null || true
if [[ -n "${CONSOLE_UID}" ]]; then
    launchctl bootout "gui/${CONSOLE_UID}/org.matebooke.gxfp-lockwatch" 2>/dev/null || true
fi
pkill -f "/Applications/MateBookFingerprint.app/Contents/MacOS/MateBookFingerprint" 2>/dev/null || true

# 3. Install CLI tools & PAM module
echo "[2/5] 安装 CLI 工具与 PAM 模块..."
install -d -m 0755 -o root -g wheel /usr/local/bin /usr/local/lib/pam
install -m 0755 -o root -g wheel "${SCRIPT_DIR}/bin/mbe_gxfp"       /usr/local/bin/mbe_gxfp
install -m 0755 -o root -g wheel "${SCRIPT_DIR}/bin/mbe_gxfp_probe" /usr/local/bin/mbe_gxfp_probe
install -m 0755 -o root -g wheel "${SCRIPT_DIR}/bin/pam_gxfp.so"    /usr/local/lib/pam/pam_gxfp.so

# 4. Install GUI App & AuthorizationPlugin bundle
echo "[3/5] 安装 MateBook 指纹 App 与系统授权插件..."
rm -rf /Applications/MateBookFingerprint.app
COPYFILE_DISABLE=1 cp -R "${SCRIPT_DIR}/app/MateBookFingerprint.app" /Applications/MateBookFingerprint.app
chown -R root:wheel /Applications/MateBookFingerprint.app
xattr -dr com.apple.quarantine /Applications/MateBookFingerprint.app 2>/dev/null || true

install -d -m 0755 -o root -g wheel /Library/Security/SecurityAgentPlugins
rm -rf /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle
COPYFILE_DISABLE=1 cp -R "${SCRIPT_DIR}/plugin/MbeGxfpAuth.bundle" /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle
chown -R root:wheel /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle
chmod -R go-w /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle
xattr -dr com.apple.quarantine /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle 2>/dev/null || true

# Ensure ad-hoc code signatures remain valid after archive/git checkout
for target in \
    /usr/local/bin/mbe_gxfp \
    /usr/local/bin/mbe_gxfp_probe \
    /usr/local/lib/pam/pam_gxfp.so \
    /Applications/MateBookFingerprint.app \
    /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle; do
    if ! codesign --verify --deep --strict "${target}" >/dev/null 2>&1; then
        codesign --force --deep --sign - "${target}" >/dev/null 2>&1 || true
    fi
done

# 5. Install & bootstrap LaunchDaemon (on-demand socket, 0 idle CPU) & LaunchAgent (lockscreen watcher)
echo "[4/5] 注册并启动系统服务（零待机功耗）..."
install -d -m 0755 -o root -g wheel /Library/LaunchDaemons /Library/LaunchAgents
install -m 0644 -o root -g wheel "${SCRIPT_DIR}/launchd/org.matebooke.gxfp-authd.plist"     /Library/LaunchDaemons/org.matebooke.gxfp-authd.plist
install -m 0644 -o root -g wheel "${SCRIPT_DIR}/launchd/org.matebooke.gxfp-lockwatch.plist" /Library/LaunchAgents/org.matebooke.gxfp-lockwatch.plist

launchctl bootstrap system /Library/LaunchDaemons/org.matebooke.gxfp-authd.plist
if [[ -n "${CONSOLE_UID}" ]]; then
    launchctl bootstrap "gui/${CONSOLE_UID}" /Library/LaunchAgents/org.matebooke.gxfp-lockwatch.plist 2>/dev/null || true
fi

# Refresh SecurityAgent so it picks up MbeGxfpAuth.bundle cleanly
pkill -f SecurityAgentHelper 2>/dev/null || true
pkill -x SecurityAgent 2>/dev/null || true

# 6. Configure PAM sudo_local + safe authorizationdb wrapping (auto-backs up Apple originals)
echo "[5/5] 配置 sudo 指纹与系统授权策略（自动备份原版配置）..."
/usr/local/bin/mbe_gxfp pam-enable 15 8 2 >/dev/null
/usr/local/bin/mbe_gxfp authdb-enable all >/dev/null
# Ensure native loginwindow lockscreen UI (keeps MobileKeyBag & desktop widgets working)
defaults write /Library/Preferences/com.apple.loginwindow screenUnlockMode -int 1
/usr/local/bin/mbe_gxfp info >/dev/null 2>&1 || true

echo ""
echo "============================================================"
echo " 安装完成！"
echo "============================================================"
echo "接下来只需 3 步即可开始使用："
echo "  1. 配置 TLS-PSK 密钥（二选一）："
echo "     - Windows + macOS 双系统共存（推荐，不破坏 Windows Hello）："
echo "       进 Windows 双击 win-export/导出Windows指纹PSK.bat 得到 psk_raw32.bin，"
echo "       回到 macOS 在「MateBook 指纹」点「导入 PSK…」选中该文件。"
echo "     - 纯 macOS 单系统（不保留 Windows Hello）："
echo "       终端执行一次：sudo /usr/local/bin/mbe_gxfp psk-init"
echo "  2. 打开「应用程序 → MateBook 指纹」点击「重新录入指纹」录入 12 次。"
echo "  3. 如需锁屏刷指纹解锁（且保持桌面时钟/日历小组件正常）："
echo "     - 在「MateBook 指纹」点「绑定解锁凭据…」输入登录密码（本机 AES-256 加密保存）；"
echo "     - 在「系统设置 → 隐私与安全性 → 辅助功能」添加并打开「MateBook 指纹」开关。"
echo ""
echo "卸载与还原：sudo bash \"${SCRIPT_DIR}/uninstall.sh\""

# Launch GUI app for the active desktop user
if [[ -n "${CONSOLE_USER}" && "${CONSOLE_USER}" != "root" && -n "${CONSOLE_UID}" ]]; then
    launchctl asuser "${CONSOLE_UID}" sudo -u "${CONSOLE_USER}" open /Applications/MateBookFingerprint.app 2>/dev/null || true
fi
