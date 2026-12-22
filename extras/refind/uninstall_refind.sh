#!/usr/bin/env bash
set -euo pipefail

# Restore pure OpenCore BOOTx64.efi and remove rEFInd from the OpenCore ESP.

if [[ "$(uname -s)" != "Darwin" ]]; then
    echo "[ERROR] 请在 macOS 下运行此脚本。"
    exit 1
fi

if [[ $EUID -ne 0 ]]; then
    echo "[ERROR] 需要管理员权限挂载 EFI 分区，请使用: sudo bash $0"
    exit 1
fi

TEMP_MOUNTED=()
TMP_PLIST="$(mktemp /tmp/mbe_diskinfo.XXXXXX.plist)"
cleanup() {
    rm -f "$TMP_PLIST"
    for dev in "${TEMP_MOUNTED[@]:-}"; do
        [[ -n "$dev" ]] && diskutil unmount "$dev" >/dev/null 2>&1 || true
    done
}
trap cleanup EXIT

plist_get() {
    /usr/libexec/PlistBuddy -c "Print :$2" "$1" 2>/dev/null || true
}

EFI_DEVS=()
while IFS= read -r line; do
    dev="$(echo "$line" | awk '{print $NF}')"
    [[ "$dev" =~ ^disk[0-9]+s[0-9]+$ ]] && EFI_DEVS+=("$dev")
done < <(diskutil list | awk '$2 == "EFI" {print}')

OC_DEV=""
OC_MNT=""
for dev in "${EFI_DEVS[@]:-}"; do
    diskutil info -plist "$dev" > "$TMP_PLIST"
    mnt="$(plist_get "$TMP_PLIST" "MountPoint")"
    if [[ -z "$mnt" ]]; then
        if diskutil mount "$dev" >/dev/null 2>&1; then
            TEMP_MOUNTED+=("$dev")
            diskutil info -plist "$dev" > "$TMP_PLIST"
            mnt="$(plist_get "$TMP_PLIST" "MountPoint")"
        else
            continue
        fi
    fi
    if [[ -f "$mnt/EFI/OC/OpenCore.efi" ]]; then
        OC_DEV="$dev"
        OC_MNT="$mnt"
        break
    fi
done

if [[ -z "$OC_DEV" ]]; then
    echo "[ERROR] 未找到包含 \\EFI\\OC\\OpenCore.efi 的 EFI 分区。"
    exit 1
fi

echo "将在 /dev/$OC_DEV ($OC_MNT) 上卸载 rEFInd 并还原纯 OpenCore 引导。"
if [[ "${1:-}" != "--yes" ]]; then
    read -r -p "确认继续？[y/N] " ans
    if [[ "$ans" != "y" && "$ans" != "Y" ]]; then
        echo "已取消。"
        exit 0
    fi
fi

if [[ -f "$OC_MNT/EFI/BOOT/BOOTx64_OC.efi.bak" ]]; then
    mv -f "$OC_MNT/EFI/BOOT/BOOTx64_OC.efi.bak" "$OC_MNT/EFI/BOOT/BOOTx64.efi"
    echo "[OK] 已还原 EFI/BOOT/BOOTx64.efi（来自 BOOTx64_OC.efi.bak）"
else
    echo "[WARN] 未找到 BOOTx64_OC.efi.bak，请手动将仓库 EFI/BOOT/BOOTx64.efi 复制回 EFI 分区。"
fi

rm -rf "$OC_MNT/EFI/refind" \
       "$OC_MNT/EFI/BOOT/refind.conf" \
       "$OC_MNT/EFI/BOOT/icons" \
       "$OC_MNT/EFI/BOOT/themes" \
       "$OC_MNT/EFI/BOOT/vars" \
       "$OC_MNT/EFI/BOOT/BOOTx64_refind_orig.efi.bak"

echo "[OK] 已清理 rEFInd 相关文件。如先前修改过 OpenCore 配置，请记得将 ShowPicker 恢复为 true、Timeout 设为 5。"
