#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Huawei MateBook E 2023 (DRR-WXX) — MateBookSensors.app One-Click Installer
# Usage: bash install.sh  (supports both normal user and sudo)

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
APP_SRC="${SCRIPT_DIR}/MateBookSensors.app"
APP_DST="/Applications/MateBookSensors.app"
LABEL="org.matebooke.MateBookSensors"

if [[ ! -d "${APP_SRC}" ]]; then
    echo "错误：未找到 ${APP_SRC}"
    echo "请在完整的 tools/MateBookSensors 目录内运行本脚本。"
    exit 1
fi

# Dynamically resolve target GUI user, UID, and HOME (never hardcode username)
if [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
    TARGET_USER="${SUDO_USER:-$(stat -f '%Su' /dev/console 2>/dev/null || true)}"
    if [[ -z "${TARGET_USER}" || "${TARGET_USER}" == "root" || "${TARGET_USER}" == "loginwindow" ]]; then
        echo "错误：无法识别当前桌面登录用户，请直接以普通用户身份运行："
        echo "  bash \"$0\""
        exit 1
    fi
    TARGET_UID="$(id -u "${TARGET_USER}")"
    TARGET_HOME="$(dscl . -read "/Users/${TARGET_USER}" NFSHomeDirectory 2>/dev/null | awk '{print $2}')"
    TARGET_HOME="${TARGET_HOME:-/Users/${TARGET_USER}}"
else
    TARGET_USER="$(id -un)"
    TARGET_UID="$(id -u)"
    TARGET_HOME="${HOME}"
fi

AGENT_DIR="${TARGET_HOME}/Library/LaunchAgents"
PLIST_DST="${AGENT_DIR}/${LABEL}.plist"

echo "================================================================"
echo " Huawei MateBook E 2023 — MateBookSensors.app 一键安装"
echo "================================================================"
echo "目标用户: ${TARGET_USER} (UID ${TARGET_UID})"
echo

if sysctl -n debug.mbeish.info >/dev/null 2>&1; then
    echo "[✓] 检测到内核驱动 MbeIshSensor.kext 已加载"
else
    echo "[!] 暂未检测到 MbeIshSensor.kext（请确认已使用包含该驱动的 OpenCore EFI 启动）"
    echo "    脚本仍将继续完成安装，重启加载驱动后即可自动生效。"
fi

echo "[1/4] 停止旧版 MateBookSensors（如正在运行）..."
launchctl bootout "gui/${TARGET_UID}/${LABEL}" 2>/dev/null || true
pkill -x MateBookSensors 2>/dev/null || true
sleep 0.3

echo "[2/4] 安装到 ${APP_DST} ..."
if [[ -w "/Applications" ]]; then
    rm -rf "${APP_DST}"
    COPYFILE_DISABLE=1 cp -R "${APP_SRC}" "${APP_DST}"
    xattr -dr com.apple.quarantine "${APP_DST}" 2>/dev/null || true
else
    echo "    /Applications 需要管理员权限，正在通过 sudo 写入..."
    sudo rm -rf "${APP_DST}"
    sudo COPYFILE_DISABLE=1 cp -R "${APP_SRC}" "${APP_DST}"
    sudo xattr -dr com.apple.quarantine "${APP_DST}" 2>/dev/null || true
fi

echo "[3/4] 写入开机自启 LaunchAgent: ${PLIST_DST} ..."
mkdir -p "${AGENT_DIR}"
cat > "${PLIST_DST}" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>Label</key>
	<string>${LABEL}</string>
	<key>ProgramArguments</key>
	<array>
		<string>${APP_DST}/Contents/MacOS/MateBookSensors</string>
	</array>
	<key>RunAtLoad</key>
	<true/>
	<key>KeepAlive</key>
	<false/>
	<key>ProcessType</key>
	<string>Interactive</string>
</dict>
</plist>
EOF

if [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
    chown "${TARGET_USER}:staff" "${AGENT_DIR}" "${PLIST_DST}" 2>/dev/null || true
fi
chmod 644 "${PLIST_DST}"

echo "[4/4] 立即启动 MateBookSensors..."
if [[ "${EUID:-$(id -u)}" -eq 0 ]]; then
    launchctl bootstrap "gui/${TARGET_UID}" "${PLIST_DST}" 2>/dev/null || \
        sudo -u "${TARGET_USER}" open -a "${APP_DST}" 2>/dev/null || true
else
    launchctl bootstrap "gui/${TARGET_UID}" "${PLIST_DST}" 2>/dev/null || \
        open -a "${APP_DST}" 2>/dev/null || true
fi

echo
echo "安装完成！请查看屏幕右上角菜单栏图标。"
echo "提示："
echo "  · 首次安装默认锁定自动旋转，在菜单栏勾选「自动旋转屏幕」即可开启四向重力旋转。"
echo "  · 菜单栏同时集成：原生/App 60Hz 自动亮度、3 档功耗切换、触摸屏手势开关与 F9 Wi-Fi 快捷键。"
