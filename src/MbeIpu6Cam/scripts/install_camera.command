#!/bin/bash
# Huawei MateBook E 2023 (DRR-WXX) Intel IPU6EP Camera Installer
# Installs/updates:
#  1. /Library/Application Support/MbeIpu6Cam/{mbeipu_camd,mbeipu_cli,ipu6ep_fw.bin}
#  2. /Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist (Metal 2 SoftISP daemon)
#  3. /Applications/MbeIpu6Camera.app (Host app + native CMIOExtension camera extension)

set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"
SUPPORT_DIR="/Library/Application Support/MbeIpu6Cam"
PLIST_PATH="/Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist"
APP_DST="/Applications/MbeIpu6Camera.app"

find_item() {
  for p in \
    "$SCRIPT_DIR/$1" \
    "$ROOT_DIR/dist/$1" \
    "$ROOT_DIR/firmware/$1" \
    "$ROOT_DIR/../build/RELEASE/$1"
  do
    if [ -e "$p" ]; then echo "$p"; return 0; fi
  done
  return 1
}

CAMD_SRC="$(find_item mbeipu_camd || true)"
CLI_SRC="$(find_item mbeipu_cli || true)"
FW_SRC="$(find_item ipu6ep_fw.bin || true)"
APP_SRC="$(find_item MbeIpu6Camera.app || true)"

echo "================================================================"
echo " Huawei MateBook E 2023 Intel IPU6EP Camera Installer (v0.4.0)"
echo "================================================================"
echo "mbeipu_camd : ${CAMD_SRC:-NOT FOUND}"
echo "mbeipu_cli  : ${CLI_SRC:-NOT FOUND}"
echo "ipu6ep_fw   : ${FW_SRC:-NOT FOUND}"
echo "App bundle  : ${APP_SRC:-NOT FOUND}"
echo ""

if [ -z "$CAMD_SRC" ] || [ -z "$FW_SRC" ] || [ -z "$APP_SRC" ]; then
  echo "ERROR: Missing required binaries. Run 'python3 build.py' first or run from a Release package."
  exit 1
fi

KEXT_LINE="$(kextstat 2>/dev/null | grep -i MbeIpu6Cam || true)"
echo "Loaded kext : ${KEXT_LINE:-NONE}"
if ! echo "$KEXT_LINE" | grep -q "(0.4.0)"; then
  echo ""
  echo "WARNING: MbeIpu6Cam.kext v0.4.0 is NOT currently loaded!"
  echo "Copy MbeIpu6Cam.kext into EFI/OC/Kexts/, add it to config.plist, and reboot."
  echo "Continuing userspace installation anyway (daemon will auto-connect after reboot)..."
  echo ""
fi

echo "Requesting administrator password (sudo)..."
sudo -v || exit 1

echo "[1/5] Stopping any previous MbeIpu6Camera / mbeipu_camd..."
killall MbeIpu6Camera 2>/dev/null || true
sudo launchctl bootout system "$PLIST_PATH" 2>/dev/null || true
sudo killall mbeipu_camd 2>/dev/null || true

echo "[2/5] Installing mbeipu_camd & ipu6ep_fw.bin to $SUPPORT_DIR ..."
sudo mkdir -p "$SUPPORT_DIR"
sudo cp -f "$CAMD_SRC" "$SUPPORT_DIR/mbeipu_camd"
[ -n "$CLI_SRC" ] && sudo cp -f "$CLI_SRC" "$SUPPORT_DIR/mbeipu_cli"
sudo cp -f "$FW_SRC" "$SUPPORT_DIR/ipu6ep_fw.bin"
sudo chmod 755 "$SUPPORT_DIR/mbeipu_camd"
[ -n "$CLI_SRC" ] && sudo chmod 755 "$SUPPORT_DIR/mbeipu_cli"
sudo chmod 644 "$SUPPORT_DIR/ipu6ep_fw.bin"
sudo xattr -cr "$SUPPORT_DIR" 2>/dev/null || true

echo "[3/5] Installing & starting LaunchDaemon ($PLIST_PATH)..."
sudo tee "$PLIST_PATH" >/dev/null <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>org.matebooke.mbeipu.camd</string>
    <key>ProgramArguments</key>
    <array>
        <string>/Library/Application Support/MbeIpu6Cam/mbeipu_camd</string>
        <string>--fw</string>
        <string>/Library/Application Support/MbeIpu6Cam/ipu6ep_fw.bin</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
    <key>StandardOutPath</key>
    <string>/var/log/mbeipu_camd.log</string>
    <key>StandardErrorPath</key>
    <string>/var/log/mbeipu_camd.log</string>
</dict>
</plist>
EOF
sudo chown root:wheel "$PLIST_PATH"
sudo chmod 644 "$PLIST_PATH"
sudo rm -f /var/log/mbeipu_camd.log
sudo launchctl bootstrap system "$PLIST_PATH"

echo "[4/5] Installing $APP_DST & enabling systemextensionsctl developer mode..."
sudo rm -rf "$APP_DST"
sudo cp -R "$APP_SRC" "$APP_DST"
sudo xattr -cr "$APP_DST" 2>/dev/null || true
sudo systemextensionsctl developer on 2>&1 || true

sleep 2
echo ""
echo "=== mbeipu_camd status ==="
ls -la /var/run/mbeipu_camd.sock 2>&1 || true
cat /var/log/mbeipu_camd.log 2>&1 || true
echo ""

echo "[5/5] Launching MbeIpu6Camera.app (activating System Camera Extension)..."
open -a "$APP_DST" --args --activate-extension

echo ""
echo "================================================================"
echo " Done!"
echo " - If macOS asks for approval, open System Settings ->"
echo "   General -> Login Items & Extensions -> Camera Extensions"
echo "   (or Privacy & Security) and allow MateBook E Camera."
echo " - Then test Photo Booth / FaceTime / WeChat / Chrome!"
echo "================================================================"
