#!/bin/bash
# Collect Huawei MateBook E 2023 Intel IPU6EP Camera Diagnostics

set -u
TS="$(date +%Y%m%d_%H%M%S)"
REPORT="$HOME/Desktop/MbeIpu6Cam_Diag_${TS}.txt"

echo "Collecting MbeIpu6Cam Diagnostics -> $REPORT"
{
  echo "=== Huawei MateBook E 2023 Intel IPU6EP Camera Diagnostics ($TS) ==="
  echo "macOS: $(sw_vers -productName) $(sw_vers -productVersion) ($(sw_vers -buildVersion))"
  echo ""
  echo "=== 1. kextstat ==="
  kextstat | grep -iE "MbeIpu6|WhateverXe|MateBook" || true
  echo ""
  echo "=== 2. sysctl debug.mbeipu.info ==="
  sysctl -n debug.mbeipu.info 2>&1 || true
  echo ""
  echo "=== 3. mbeipu_camd & Extension processes ==="
  ps aux | grep -iE "mbeipu|MbeIpu6|cmio\.registerassistant" | grep -v grep || true
  ls -la /var/run/mbeipu_camd.sock 2>&1 || true
  echo ""
  echo "=== 4. /var/log/mbeipu_camd.log ==="
  cat /var/log/mbeipu_camd.log 2>&1 || true
  echo ""
  echo "=== 5. systemextensionsctl list ==="
  systemextensionsctl list 2>&1 || true
  echo ""
  echo "=== 6. system_profiler SPCameraDataType ==="
  system_profiler SPCameraDataType 2>&1 || true
  echo ""
  echo "=== 7. Extension codesign & entitlements ==="
  codesign -d --entitlements - /Applications/MbeIpu6Camera.app/Contents/Library/SystemExtensions/org.matebooke.MbeIpu6Camera.Extension.systemextension 2>&1 || true
  echo ""
  echo "=== 8. Recent sysextd logs (last 5m) ==="
  log show --last 5m --predicate 'process == "sysextd" OR subsystem == "com.apple.sx"' --style compact 2>&1 | tail -n 80 || true
  echo ""
  echo "=== 9. Recent cmio & MbeIpu6 logs (last 5m) ==="
  log show --last 5m --predicate 'subsystem == "org.matebooke.MbeIpu6Camera.Extension" OR eventMessage CONTAINS "MbeIpu6" OR eventMessage CONTAINS "matebooke" OR subsystem == "com.apple.cmio"' --style compact 2>&1 | tail -n 120 || true
} | tee "$REPORT"

echo ""
echo "Saved diagnostic report to: $REPORT"
