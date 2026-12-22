#!/usr/bin/env python3
"""Generate tuned CPUFriendDataProvider.kext for Huawei MateBook E 2023 (i7-1260U, MacBookPro16,2).

Derives directly from Apple's stock MacBookPro16,2 (Mac-5F9802EFE386AA28.plist)
X86PlatformPlugin profile so ThermalConfiguration / DarkWakeServices / SleepPolicy
remain 100% native for macOS Tahoe 26, and applies targeted i7-1260U (9W UP4)
battery efficiency tuning:
  - CPUFloor: 1000 -> 400 MHz
  - LFM:      800  -> 400 MHz (ratio 0x04)
  - EPP:      0x80 -> 0x98 (Balance Power)
  - perf-bias: 0x7 -> 0x0A (power-saving bias)
  - lpm_ratio: 0x18 (2400 MHz) -> 0x12 (1800 MHz Low Power Mode cap)
  - power_reduced_playback: True
"""
import argparse
import plistlib
import struct
from pathlib import Path

STOCK_PLIST = Path(
    "/System/Library/Extensions/IOPlatformPluginFamily.kext/Contents/PlugIns/"
    "X86PlatformPlugin.kext/Contents/Resources/Mac-5F9802EFE386AA28.plist"
)


def patch_kv_u64(buf: bytearray, key: bytes, new_val: int) -> tuple[int, int]:
    needle = key + b"\x00"
    idx = buf.find(needle, 0x1A00)
    if idx < 0:
        raise RuntimeError(f"Key {key!r} not found in FrequencyVector")
    val_type = struct.unpack_from("<I", buf, idx + 16)[0]
    if val_type != 0:
        raise RuntimeError(f"Key {key!r} is not integer type (type={val_type})")
    old_val = struct.unpack_from("<Q", buf, idx + 20)[0]
    struct.pack_into("<Q", buf, idx + 20, new_val)
    return old_val, new_val


def patch_frequency_vector(raw: bytes, lfm_ratio: int, epp: int, perf_bias: int, lpm_ratio: int) -> bytes:
    buf = bytearray(raw)
    ver, old_lfm = struct.unpack_from("<2I", buf, 0)
    if ver != 2:
        raise RuntimeError(f"Unexpected FrequencyVector version {ver}")
    struct.pack_into("<I", buf, 4, lfm_ratio)
    old_epp, _ = patch_kv_u64(buf, b"epp", epp)
    old_pb, _ = patch_kv_u64(buf, b"perf-bias", perf_bias)
    old_lpm, _ = patch_kv_u64(buf, b"lpm_ratio", lpm_ratio)
    print(
        f"  Patched FV: LFM {old_lfm*100}->{lfm_ratio*100}MHz, "
        f"EPP 0x{old_epp:02x}->0x{epp:02x}, "
        f"perf-bias 0x{old_pb:x}->0x{perf_bias:x}, "
        f"lpm_ratio {old_lpm*100}->{lpm_ratio*100}MHz"
    )
    return bytes(buf)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--lfm", type=int, default=4, help="LFM ratio (4 = 400 MHz)")
    p.add_argument("--epp", type=lambda s: int(s, 0), default=0x98, help="HWP EPP (0x00..0xFF, default 0x98)")
    p.add_argument("--perf-bias", type=lambda s: int(s, 0), default=0x0A, help="Energy Perf Bias (0..15, default 0x0A)")
    p.add_argument("--lpm-ratio", type=int, default=18, help="Low Power Mode ratio cap (18 = 1800 MHz)")
    p.add_argument("--cpu-floor", type=int, default=400, help="CPUFloor in MHz (default 400)")
    p.add_argument(
        "--out",
        type=Path,
        default=Path(__file__).resolve().parent.parent
        / "EFI_DSI_Stage1/EFI/OC/Kexts/CPUFriendDataProvider.kext/Contents/Info.plist",
    )
    a = p.parse_args()

    with STOCK_PLIST.open("rb") as f:
        stock = plistlib.load(f)

    prof = stock["IOPlatformPowerProfile"]
    old_floor = prof.get("CPUFloor")
    prof["CPUFloor"] = a.cpu_floor
    prof["power_reduced_playback"] = True
    print(f"CPUFloor: {old_floor} -> {a.cpu_floor} MHz, power_reduced_playback=True")

    fvs = prof["FrequencyVectors"]
    prof["FrequencyVectors"] = [
        patch_frequency_vector(fv, a.lfm, a.epp, a.perf_bias, a.lpm_ratio) for fv in fvs
    ]

    freq_data_bytes = plistlib.dumps(stock, fmt=plistlib.FMT_XML)

    info_plist = {
        "CFBundleIdentifier": "org.matebooke.driver.CPUFriendDataProvider",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "CPUFriendDataProvider",
        "CFBundlePackageType": "KEXT",
        "CFBundleShortVersionString": "1.1.0",
        "CFBundleVersion": "1.1.0",
        "IOKitPersonalities": {
            "CPUFriendDataProvider": {
                "CFBundleIdentifier": "com.apple.driver.AppleACPIPlatform",
                "IOClass": "AppleACPICPU",
                "IONameMatch": "processor",
                "IOProbeScore": 1100,
                "IOProviderClass": "IOACPIPlatformDevice",
                "cf-frequency-data": freq_data_bytes,
            }
        },
        "NSHumanReadableCopyright": "MateBook E 2023 (i7-1260U) Power Profile based on MacBookPro16,2",
        "OSBundleRequired": "Root",
    }

    a.out.parent.mkdir(parents=True, exist_ok=True)
    with a.out.open("wb") as f:
        plistlib.dump(info_plist, f, fmt=plistlib.FMT_XML)
    print(f"Wrote {a.out} ({len(freq_data_bytes)} B cf-frequency-data)")


if __name__ == "__main__":
    main()
