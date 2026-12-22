#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Clean uninstaller for MateBook E 2023 Goodix GXFP5130 userspace stack.
# Restores 100% of Apple's original authorizationdb, sudo_local, and loginwindow settings.

set -euo pipefail

if [[ "${EUID}" -ne 0 ]]; then
    echo "请使用管理员权限运行："
    echo "  sudo bash \"$0\" [--purge]"
    exit 1
fi

PURGE_DATA=0
for arg in "$@"; do
    if [[ "${arg}" == "--purge" ]]; then
        PURGE_DATA=1
    fi
done

CONSOLE_USER="$(stat -f '%Su' /dev/console 2>/dev/null || true)"
if [[ -z "${CONSOLE_USER}" || "${CONSOLE_USER}" == "root" || "${CONSOLE_USER}" == "loginwindow" ]]; then
    CONSOLE_USER="${SUDO_USER:-}"
fi
CONSOLE_UID=""
if [[ -n "${CONSOLE_USER}" && "${CONSOLE_USER}" != "root" ]]; then
    CONSOLE_UID="$(id -u "${CONSOLE_USER}" 2>/dev/null || true)"
fi

echo "============================================================"
echo " 正在卸载 MateBook E 2023 指纹组件并还原系统认证策略..."
echo "============================================================"

# 1. Restore authorizationdb & PAM sudo_local
if [[ -x /usr/local/bin/mbe_gxfp ]]; then
    echo "[1/4] 还原 Apple 原生 authorizationdb 规则与 sudo_local..."
    /usr/local/bin/mbe_gxfp authdb-disable all >/dev/null 2>&1 || true
    /usr/local/bin/mbe_gxfp pam-disable >/dev/null 2>&1 || true
fi
defaults delete /Library/Preferences/com.apple.loginwindow screenUnlockMode 2>/dev/null || true

# 2. Unload & remove launchd services
echo "[2/4] 停止并移除系统服务..."
launchctl bootout system/org.matebooke.gxfp-authd 2>/dev/null || true
if [[ -n "${CONSOLE_UID}" ]]; then
    launchctl bootout "gui/${CONSOLE_UID}/org.matebooke.gxfp-lockwatch" 2>/dev/null || true
fi
pkill -f "/Applications/MateBookFingerprint.app/Contents/MacOS/MateBookFingerprint" 2>/dev/null || true
rm -f /Library/LaunchDaemons/org.matebooke.gxfp-authd.plist
rm -f /Library/LaunchAgents/org.matebooke.gxfp-lockwatch.plist
rm -f /var/run/mbegxfp-auth.sock /tmp/mbegxfp-authd.err

# 3. Remove App, AuthorizationPlugin, PAM module & CLI tools
echo "[3/4] 移除应用、授权插件、PAM 模块与 CLI..."
rm -rf /Applications/MateBookFingerprint.app
rm -rf /Library/Security/SecurityAgentPlugins/MbeGxfpAuth.bundle
rm -f /usr/local/lib/pam/pam_gxfp.so
rm -f /usr/local/bin/mbe_gxfp /usr/local/bin/mbe_gxfp_probe

pkill -f SecurityAgentHelper 2>/dev/null || true
pkill -x SecurityAgent 2>/dev/null || true

# 4. Optionally purge local fingerprint database (/var/db/mbegxfp)
if [[ "${PURGE_DATA}" -eq 1 ]]; then
    echo "[4/4] 已指定 --purge，彻底清空 /var/db/mbegxfp/（含 PSK 与指纹模板）..."
    rm -rf /var/db/mbegxfp
else
    echo "[4/4] 已保留 /var/db/mbegxfp/ 中的个人 PSK 与指纹模板（如需彻底清空请加 --purge 参数）"
fi

echo ""
echo "卸载与系统认证策略还原完成！（如需完全移除内核驱动，请从 OpenCore EFI/OC/Kexts 中禁用 MbeGxfp5130.kext）"
