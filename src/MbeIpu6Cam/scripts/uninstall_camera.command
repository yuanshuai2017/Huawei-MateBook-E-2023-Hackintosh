#!/bin/bash
# Huawei MateBook E 2023 (DRR-WXX) Intel IPU6EP Camera Userspace Uninstaller

set -u
SUPPORT_DIR="/Library/Application Support/MbeIpu6Cam"
PLIST_PATH="/Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist"
APP_DST="/Applications/MbeIpu6Camera.app"

echo "================================================================"
echo " Huawei MateBook E 2023 Intel IPU6EP Camera Uninstaller"
echo "================================================================"
echo "Requesting administrator password (sudo)..."
sudo -v || exit 1

echo "[1/4] Stopping MbeIpu6Camera.app & mbeipu_camd daemon..."
killall MbeIpu6Camera 2>/dev/null || true
sudo launchctl bootout system "$PLIST_PATH" 2>/dev/null || true
sudo killall mbeipu_camd 2>/dev/null || true

echo "[2/4] Removing LaunchDaemon & support files..."
sudo rm -f "$PLIST_PATH" /var/run/mbeipu_camd.sock /var/log/mbeipu_camd.log
sudo rm -rf "$SUPPORT_DIR"

echo "[3/4] Removing $APP_DST (macOS will automatically deactivate its System Extension)..."
sudo rm -rf "$APP_DST"

echo "[4/4] Done."
echo "Note: To fully remove the kernel driver, remove MbeIpu6Cam.kext from EFI/OC/Kexts/ and config.plist."
