#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Huawei MateBook E 2023 (DRR-WXX) — MateBookSensors.app One-Click Uninstaller
# Usage: bash uninstall.sh [--purge]

set -euo pipefail

APP_DST="/Applications/MateBookSensors.app"
LABEL="org.matebooke.MateBookSensors"
PURGE=0
if [[ "${1:-}" == "--purge" ]]; then
    PURGE=1
fi

# Dynamically resolve target GUI user, UID, and HOME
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

PLIST_DST="${TARGET_HOME}/Library/LaunchAgents/${LABEL}.plist"
CFG_DIR="${TARGET_HOME}/.config/mbe-sensors"

echo "================================================================"
echo " Huawei MateBook E 2023 — MateBookSensors.app 一键卸载"
echo "================================================================"

echo "[1/3] 停止运行中的 MateBookSensors 并注销开机自启..."
launchctl bootout "gui/${TARGET_UID}/${LABEL}" 2>/dev/null || true
pkill -x MateBookSensors 2>/dev/null || true
sleep 0.2

echo "[2/3] 删除 LaunchAgent 配置: ${PLIST_DST} ..."
rm -f "${PLIST_DST}"

echo "[3/3] 移除 ${APP_DST} ..."
if [[ -e "${APP_DST}" ]]; then
    if [[ -w "/Applications" ]]; then
        rm -rf "${APP_DST}"
    else
        sudo rm -rf "${APP_DST}"
    fi
fi

if [[ "${PURGE}" -eq 1 ]]; then
    echo "[附加] 已按 --purge 清理用户配置目录: ${CFG_DIR}"
    rm -rf "${CFG_DIR}"
else
    echo "提示：用户偏好目录 ${CFG_DIR} 已保留（如需一并删除请运行 bash uninstall.sh --purge）。"
fi

echo
echo "卸载完成！"
echo "提示：如需同时停用内核传感器驱动，请从 EFI/OC/Kexts/ 和 config.plist 中移除 MbeIshSensor.kext（或加 boot-arg -mbeishoff）。"
