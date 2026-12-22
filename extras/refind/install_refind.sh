#!/usr/bin/env bash
set -euo pipefail

# Huawei MateBook E 2023 (DRR-WXX) - Optional OLED Fast-Clear rEFInd Installer
# Auto-detects local GPT Partition UUIDs (DiskUUID) and writes refind.conf.
# Zero hardcoded partition UUIDs, zero external dependencies (pure bash + diskutil + PlistBuddy).

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
TEMPLATE="$SCRIPT_DIR/refind.conf.template"
REFIND_BIN="$SCRIPT_DIR/refind_x64.efi"

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "[ERROR] 请在 macOS 下运行此脚本。"
    exit 1
fi

if [[ $EUID -ne 0 ]]; then
    echo "[ERROR] 需要管理员权限挂载 EFI 分区，请使用: sudo bash $0"
    exit 1
fi

if [[ ! -f "$REFIND_BIN" || ! -f "$TEMPLATE" ]]; then
    echo "[ERROR] 缺少 refind_x64.efi 或 refind.conf.template，请在 extras/refind 目录下运行。"
    exit 1
fi

TEMP_MOUNTED=()
cleanup() {
    for dev in "${TEMP_MOUNTED[@]:-}"; do
        [[ -n "$dev" ]] && diskutil unmount "$dev" >/dev/null 2>&1 || true
    done
}
trap cleanup EXIT

plist_get() {
    local plist_file="$1"
    local key="$2"
    /usr/libexec/PlistBuddy -c "Print :$key" "$plist_file" 2>/dev/null || true
}

echo "=== 正在扫描本机 GPT EFI 分区 (ESP) ==="

# Find all partitions with Content == EFI
EFI_DEVS=()
while IFS= read -r line; do
    dev="$(echo "$line" | awk '{print $NF}')"
    if [[ "$dev" =~ ^disk[0-9]+s[0-9]+$ ]]; then
        EFI_DEVS+=("$dev")
    fi
done < <(diskutil list | awk '$2 == "EFI" {print}')

if [[ ${#EFI_DEVS[@]} -eq 0 ]]; then
    echo "[ERROR] 未检测到任何 GPT EFI 分区。"
    exit 1
fi

OC_DEV=""
OC_MNT=""
OC_UUID=""
WIN_DEV=""
WIN_MNT=""
WIN_UUID=""

TMP_PLIST="$(mktemp /tmp/mbe_diskinfo.XXXXXX.plist)"
trap 'rm -f "$TMP_PLIST"; cleanup' EXIT

for dev in "${EFI_DEVS[@]}"; do
    diskutil info -plist "$dev" > "$TMP_PLIST"
    part_uuid="$(plist_get "$TMP_PLIST" "DiskUUID")"
    mnt="$(plist_get "$TMP_PLIST" "MountPoint")"
    was_mounted=1

    if [[ -z "$mnt" ]]; then
        was_mounted=0
        if diskutil mount "$dev" >/dev/null 2>&1; then
            TEMP_MOUNTED+=("$dev")
            diskutil info -plist "$dev" > "$TMP_PLIST"
            mnt="$(plist_get "$TMP_PLIST" "MountPoint")"
        else
            echo "  - /dev/$dev : 挂载失败，跳过"
            continue
        fi
    fi

    has_oc="否"
    has_win="否"
    if [[ -f "$mnt/EFI/OC/OpenCore.efi" ]]; then
        has_oc="是"
        if [[ -z "$OC_DEV" ]]; then
            OC_DEV="$dev"
            OC_MNT="$mnt"
            OC_UUID="$part_uuid"
        fi
    fi
    if [[ -f "$mnt/EFI/Microsoft/Boot/bootmgfw.efi" ]]; then
        has_win="是"
        if [[ -z "$WIN_DEV" ]]; then
            WIN_DEV="$dev"
            WIN_MNT="$mnt"
            WIN_UUID="$part_uuid"
        fi
    fi

    echo "  - /dev/$dev | GPT UUID: ${part_uuid:-未知} | 挂载点: $mnt | OpenCore: $has_oc | Windows: $has_win"
done

echo ""
if [[ -z "$OC_DEV" || -z "$OC_UUID" ]]; then
    echo "[ERROR] 未在任何 EFI 分区中发现 \\EFI\\OC\\OpenCore.efi。"
    echo "        请先将总仓库的 EFI/ 文件夹复制到本机 EFI 分区后再运行本脚本。"
    exit 1
fi

echo "将执行以下安装计划："
echo "  - 安装目标 EFI 分区 : /dev/$OC_DEV ($OC_MNT)"
echo "  - macOS OpenCore    : GPT UUID = $OC_UUID"
if [[ -n "$WIN_UUID" ]]; then
    echo "  - Windows Boot Mgr  : GPT UUID = $WIN_UUID (位于 /dev/$WIN_DEV)"
else
    echo "  - Windows Boot Mgr  : 未检测到（仅生成 macOS 启动项）"
fi
echo ""

if [[ "${1:-}" != "--yes" ]]; then
    read -r -p "确认安装 OLED 纯黑快清版 rEFInd 到 /dev/$OC_DEV？[y/N] " ans
    if [[ "$ans" != "y" && "$ans" != "Y" ]]; then
        echo "已取消。"
        exit 0
    fi
fi

# 1. Backup pure OpenCore BOOTx64.efi if not already backed up
mkdir -p "$OC_MNT/EFI/BOOT" "$OC_MNT/EFI/refind"
if [[ -f "$OC_MNT/EFI/BOOT/BOOTx64.efi" && ! -f "$OC_MNT/EFI/BOOT/BOOTx64_OC.efi.bak" ]]; then
    cur_sha="$(shasum -a 256 "$OC_MNT/EFI/BOOT/BOOTx64.efi" | awk '{print $1}')"
    new_sha="$(shasum -a 256 "$REFIND_BIN" | awk '{print $1}')"
    if [[ "$cur_sha" != "$new_sha" ]]; then
        cp -p "$OC_MNT/EFI/BOOT/BOOTx64.efi" "$OC_MNT/EFI/BOOT/BOOTx64_OC.efi.bak"
        echo "[INFO] 已备份原版 OpenCore BOOTx64.efi -> EFI/BOOT/BOOTx64_OC.efi.bak"
    fi
fi

# 2. Generate refind.conf with detected GPT UUIDs
TMP_CONF="$(mktemp /tmp/mbe_refind.XXXXXX.conf)"
trap 'rm -f "$TMP_PLIST" "$TMP_CONF"; cleanup' EXIT

sed "s/__OC_EFI_PART_UUID__/$OC_UUID/g" "$TEMPLATE" > "$TMP_CONF"

if [[ -n "$WIN_UUID" ]]; then
    awk -v win_uuid="$WIN_UUID" '
    /__WIN_MENUENTRY__/ {
        print ""
        print "menuentry \"Windows\" {"
        print "    ostype Windows"
        print "    graphics on"
        print "    icon \\EFI\\refind\\themes\\rEFInd-minimal-dark\\icons_dark\\os_win11.png"
        print "    volume " win_uuid
        print "    loader \\EFI\\Microsoft\\Boot\\bootmgfw.efi"
        print "}"
        next
    }
    { print }
    ' "$TMP_CONF" > "${TMP_CONF}.out"
else
    grep -v '__WIN_MENUENTRY__' "$TMP_CONF" > "${TMP_CONF}.out"
fi
mv "${TMP_CONF}.out" "$TMP_CONF"

# 3. Install to both EFI/refind and EFI/BOOT (for UEFI fallback boot path compatibility)
cp -f "$REFIND_BIN" "$OC_MNT/EFI/refind/refind_x64.efi"
cp -f "$REFIND_BIN" "$OC_MNT/EFI/BOOT/BOOTx64.efi"
cp -f "$TMP_CONF" "$OC_MNT/EFI/refind/refind.conf"
cp -f "$TMP_CONF" "$OC_MNT/EFI/BOOT/refind.conf"

rm -rf "$OC_MNT/EFI/refind/icons" "$OC_MNT/EFI/refind/themes" "$OC_MNT/EFI/BOOT/icons" "$OC_MNT/EFI/BOOT/themes"
cp -R "$SCRIPT_DIR/icons" "$OC_MNT/EFI/refind/icons"
cp -R "$SCRIPT_DIR/themes" "$OC_MNT/EFI/refind/themes"
cp -R "$SCRIPT_DIR/icons" "$OC_MNT/EFI/BOOT/icons"
cp -R "$SCRIPT_DIR/themes" "$OC_MNT/EFI/BOOT/themes"

echo ""
echo "[OK] OLED 纯黑快清版 rEFInd 已安装至 /dev/$OC_DEV！"
echo ""
echo "生成的 refind.conf 启动项摘要："
grep -E '^(menuentry|    volume|    loader)' "$TMP_CONF"
echo ""
echo "可选优化：如希望从 rEFInd 点选 macOS 后直接无感进系统（跳过 OpenCore 二级选单），"
echo "可将 EFI/OC/config.plist 中 Misc -> Boot 的 ShowPicker 设为 false、Timeout 设为 0。"
echo "如需随时切回纯 OpenCore，运行: sudo bash $SCRIPT_DIR/uninstall_refind.sh"
