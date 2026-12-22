#!/bin/bash
# Huawei MateBook E 2023 (DRR-WXX) Intel IPU6EP Camera One-Click Installer
# Usage: sudo bash install.sh

set -euo pipefail

if [ "${EUID:-$(id -u)}" -ne 0 ]; then
  echo "请使用管理员权限运行："
  echo "  sudo bash \"$0\""
  exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
SUPPORT_DIR="/Library/Application Support/MbeIpu6Cam"
PLIST_SRC="$SCRIPT_DIR/org.matebooke.mbeipu.camd.plist"
PLIST_DST="/Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist"
CAMD_SRC="$SCRIPT_DIR/mbeipu_camd"
FW_SRC="$SCRIPT_DIR/firmware/ipu6ep_fw.bin"
APP_SRC="$SCRIPT_DIR/MbeIpu6Camera.app"
APP_DST="/Applications/MbeIpu6Camera.app"
SOCK_PATH="/var/run/mbeipu_camd.sock"
CONSOLE_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || true)}"

echo "================================================================"
echo " Huawei MateBook E 2023 Intel IPU6EP 摄像头一键安装"
echo "================================================================"

for req in "$CAMD_SRC" "$FW_SRC" "$PLIST_SRC" "$APP_SRC"; do
  if [ ! -e "$req" ]; then
    echo "错误：缺少必要文件 $req"
    echo "请确认在完整的 tools/MbeIpu6Camera 目录内运行本脚本。"
    exit 1
  fi
done

if ! kextstat 2>/dev/null | grep -qi "org.matebooke.MbeIpu6Cam"; then
  echo "[提示] 当前系统尚未加载 MbeIpu6Cam.kext（请确认已使用包含该驱动的 OpenCore EFI 启动）。"
  echo "       脚本仍会继续完成用户态安装，换用正确 EFI 重启后将自动生效。"
  echo ""
fi

echo "[1/5] 停止旧版服务与前端 App..."
killall MbeIpu6Camera 2>/dev/null || true
launchctl bootout system "$PLIST_DST" 2>/dev/null || true
killall mbeipu_camd 2>/dev/null || true
rm -f "$SOCK_PATH"

echo "[2/5] 安装守护进程与 IPU6EP 固件到 $SUPPORT_DIR ..."
mkdir -p "$SUPPORT_DIR"
cp -f "$CAMD_SRC" "$SUPPORT_DIR/mbeipu_camd"
cp -f "$FW_SRC" "$SUPPORT_DIR/ipu6ep_fw.bin"
chown -R root:wheel "$SUPPORT_DIR"
chmod 755 "$SUPPORT_DIR" "$SUPPORT_DIR/mbeipu_camd"
chmod 644 "$SUPPORT_DIR/ipu6ep_fw.bin"
xattr -cr "$SUPPORT_DIR" 2>/dev/null || true

echo "[3/5] 注册并启动系统级 LaunchDaemon..."
cp -f "$PLIST_SRC" "$PLIST_DST"
chown root:wheel "$PLIST_DST"
chmod 644 "$PLIST_DST"
xattr -cr "$PLIST_DST" 2>/dev/null || true
rm -f /var/log/mbeipu_camd.log
launchctl bootstrap system "$PLIST_DST"

for _ in 1 2 3 4 5 6; do
  [ -S "$SOCK_PATH" ] && break
  sleep 0.5
done

echo "[4/5] 安装 $APP_DST 并开启系统扩展开发者模式..."
rm -rf "$APP_DST"
ditto --norsrc "$APP_SRC" "$APP_DST"
find "$APP_DST" -name "._*" -o -name ".DS_Store" -delete 2>/dev/null || true
xattr -cr "$APP_DST" 2>/dev/null || true
chmod -R a+rX "$APP_DST"
codesign --verify --deep --strict "$APP_DST" 2>&1 || true

if ! systemextensionsctl developer on 2>&1; then
  echo "[提示] systemextensionsctl developer on 未成功，请确认 OpenCore 的 csr-active-config 已关闭对应 SIP 位（如 03080000）。"
fi

echo "[5/5] 拉起 MbeIpu6Camera.app 请求激活系统相机扩展..."
if [ -n "$CONSOLE_USER" ] && [ "$CONSOLE_USER" != "root" ]; then
  sudo -u "$CONSOLE_USER" open -a "$APP_DST" --args --activate-extension
else
  open -a "$APP_DST" --args --activate-extension
fi

echo ""
echo "=== 后台服务状态 ==="
[ -S "$SOCK_PATH" ] && echo "Socket : $SOCK_PATH (OK)" || echo "Socket : 尚未就绪（可查看 /var/log/mbeipu_camd.log）"
if [ -f /var/log/mbeipu_camd.log ]; then
  tail -n 5 /var/log/mbeipu_camd.log
fi
echo ""
echo "================================================================"
echo " 安装完成！最后只需手动批准一次系统相机扩展："
echo "   打开「系统设置 → 通用 → 登录项与扩展 → 相机扩展」"
echo "   （旧版系统在「隐私与安全性」底部），打开 MateBook E Camera 开关即可。"
echo ""
echo " 批准后可关闭 MbeIpu6Camera.app，之后 Photo Booth / FaceTime /"
echo " 微信 / QQ / Chrome / Safari 等应用均可原生直接调用前后双摄！"
echo "================================================================"
