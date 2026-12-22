#!/bin/bash
# Huawei MateBook E 2023 (DRR-WXX) Intel IPU6EP Camera One-Click Uninstaller
# Usage: sudo bash uninstall.sh

set -euo pipefail

if [ "${EUID:-$(id -u)}" -ne 0 ]; then
  echo "请使用管理员权限运行："
  echo "  sudo bash \"$0\""
  exit 1
fi

SUPPORT_DIR="/Library/Application Support/MbeIpu6Cam"
PLIST_DST="/Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist"
APP_DST="/Applications/MbeIpu6Camera.app"

echo "================================================================"
echo " Huawei MateBook E 2023 Intel IPU6EP 摄像头一键卸载"
echo "================================================================"

echo "[1/3] 停止前端 App 与后台守护进程..."
killall MbeIpu6Camera 2>/dev/null || true
launchctl bootout system "$PLIST_DST" 2>/dev/null || true
killall mbeipu_camd 2>/dev/null || true

echo "[2/3] 清理 LaunchDaemon、守护进程、固件与日志..."
rm -f "$PLIST_DST" /var/run/mbeipu_camd.sock /var/log/mbeipu_camd.log
rm -rf "$SUPPORT_DIR"

echo "[3/3] 移除 $APP_DST（macOS 将自动停用并清理对应系统相机扩展）..."
rm -rf "$APP_DST"

echo ""
echo "卸载完成！"
echo "提示：如需同时停用内核驱动，请从 EFI/OC/Kexts/ 和 config.plist 中移除 MbeIpu6Cam.kext。"
