#!/bin/bash
# 一键安装并启动 Huawei MateBook E 2023 传感器菜单栏助手 (MateBookSensors.app)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
SRC="$HERE/MateBookSensors.app"
if [ ! -d "$SRC" ]; then
  SRC="$HERE/../../build/RELEASE/MateBookSensors.app"
fi
if [ ! -d "$SRC" ]; then
  echo "❌ 未找到 MateBookSensors.app，请先运行 build.py"
  exit 1
fi

pkill -x MateBookSensors 2>/dev/null || true
rm -rf /Applications/MateBookSensors.app
ditto "$SRC" /Applications/MateBookSensors.app
xattr -dr com.apple.quarantine /Applications/MateBookSensors.app 2>/dev/null || true
open /Applications/MateBookSensors.app

echo "✅ 已安装并启动 /Applications/MateBookSensors.app"
echo "可在顶部菜单栏切换自动旋转、自动亮度、外屏/磁吸键盘锁定及开机自启。"
