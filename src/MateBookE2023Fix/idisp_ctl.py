#!/usr/bin/env python3
"""Live hot-control CLI for MBE2023iDispCtl (zero reboot required).

Usage:
  sudo python3 idisp_ctl.py probe
  sudo python3 idisp_ctl.py dump_codec     # dump real Address 2 (0x8086:0x281c) NID/Pin/Sense topology
  sudo python3 idisp_ctl.py dump_engine    # inspect live AppleHDAHDMI_DPDriver engines & widget caps
  sudo python3 idisp_ctl.py retry_activate # live retry activateAudioEngines() without reboot
  sudo python3 idisp_ctl.py patch_widget 0x03 0x001a07f0 3  # hot-patch live widget rateCaps/dipType
  sudo python3 idisp_ctl.py unmute_pin 0x0a  # live enable OutEn + unmute pin amp
  sudo python3 idisp_ctl.py verb 0x02 0x781 0x03  # send raw HDA verb to Address 2 codec
  sudo python3 idisp_ctl.py attach         # live attach Address 2 iDisp codec without reboot
  sudo python3 idisp_ctl.py spa 1          # 0=off, 1=on, 2=cycle
  sudo python3 idisp_ctl.py scf 4          # 0=6M, 1=12M, 2=24M, 3=48M, 4=96M
  sudo python3 idisp_ctl.py rd 0xc80
  sudo python3 idisp_ctl.py wr 0xc84 0x00010004
  sudo python3 idisp_ctl.py pcird 0x48
  sudo python3 idisp_ctl.py pciwr 0x48 0x0
  sudo python3 idisp_ctl.py hda_reset
"""
import ctypes
import subprocess
import sys

cf = ctypes.CDLL("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
iokit = ctypes.CDLL("/System/Library/Frameworks/IOKit.framework/IOKit")

c_void_p = ctypes.c_void_p
c_char_p = ctypes.c_char_p
c_uint32 = ctypes.c_uint32
c_int32 = ctypes.c_int32
c_long = ctypes.c_long

kCFStringEncodingUTF8 = 0x08000100
kCFNumberSInt64Type = 4

cf.CFStringCreateWithCString.argtypes = [c_void_p, c_char_p, c_uint32]
cf.CFStringCreateWithCString.restype = c_void_p
cf.CFNumberCreate.argtypes = [c_void_p, c_long, c_void_p]
cf.CFNumberCreate.restype = c_void_p
cf.CFDictionaryCreateMutable.argtypes = [c_void_p, c_long, c_void_p, c_void_p]
cf.CFDictionaryCreateMutable.restype = c_void_p
cf.CFDictionarySetValue.argtypes = [c_void_p, c_void_p, c_void_p]
cf.CFRelease.argtypes = [c_void_p]

kCFTypeDictionaryKeyCallBacks = c_void_p.in_dll(cf, "kCFTypeDictionaryKeyCallBacks")
kCFTypeDictionaryValueCallBacks = c_void_p.in_dll(cf, "kCFTypeDictionaryValueCallBacks")

iokit.IOServiceNameMatching.argtypes = [c_char_p]
iokit.IOServiceNameMatching.restype = c_void_p
iokit.IOServiceGetMatchingService.argtypes = [c_uint32, c_void_p]
iokit.IOServiceGetMatchingService.restype = c_uint32
iokit.IORegistryEntrySetCFProperties.argtypes = [c_uint32, c_void_p]
iokit.IORegistryEntrySetCFProperties.restype = c_int32
iokit.IOObjectRelease.argtypes = [c_uint32]


def cf_str(s: str):
    return cf.CFStringCreateWithCString(None, s.encode("utf-8"), kCFStringEncodingUTF8)


def cf_num(v: int):
    val = ctypes.c_int64(v)
    return cf.CFNumberCreate(None, kCFNumberSInt64Type, ctypes.byref(val))


def parse_int(s: str) -> int:
    return int(s, 0)


def main():
    if len(sys.argv) < 2:
        print(__doc__.strip())
        sys.exit(1)

    op = sys.argv[1]
    off = None
    val = None

    if op in ("probe", "dump_codec", "dump_engine", "retry_activate", "attach"):
        pass
    elif op == "unmute_pin":
        if len(sys.argv) < 3:
            sys.exit("Usage: unmute_pin <nid>")
        val = parse_int(sys.argv[2])
    elif op == "patch_widget":
        if len(sys.argv) < 4:
            sys.exit("Usage: patch_widget <nid> <rateCaps> [dipType]")
        nid = parse_int(sys.argv[2]) & 0xFF
        dip = (parse_int(sys.argv[4]) & 0xFF) if len(sys.argv) >= 5 else 0
        off = (dip << 16) | nid
        val = parse_int(sys.argv[3]) & 0xFFFFFFFF
    elif op == "hda_reset":
        val = parse_int(sys.argv[2]) if len(sys.argv) >= 3 else 0
    elif op in ("spa", "scf"):
        if len(sys.argv) < 3:
            sys.exit(f"Missing value for {op}")
        val = parse_int(sys.argv[2])
    elif op in ("rd", "pcird"):
        if len(sys.argv) < 3:
            sys.exit(f"Missing offset for {op}")
        off = parse_int(sys.argv[2])
    elif op == "verb":
        if len(sys.argv) < 5:
            sys.exit("Usage: verb <nid> <verb> <param>")
        nid = parse_int(sys.argv[2])
        v = parse_int(sys.argv[3])
        p = parse_int(sys.argv[4])
        off = ((nid & 0xFF) << 16) | (v & 0xFFFF)
        val = p & 0xFFFF
    elif op in ("wr", "pciwr"):
        if len(sys.argv) < 4:
            sys.exit(f"Missing offset/value for {op}")
        off = parse_int(sys.argv[2])
        val = parse_int(sys.argv[3])
    else:
        sys.exit(f"Unknown op: {op}")

    matching = iokit.IOServiceNameMatching(b"MBE2023iDispCtl")
    svc = iokit.IOServiceGetMatchingService(0, matching)
    if not svc:
        sys.exit("MBE2023iDispCtl service not found in IORegistry (need MateBookE2023Fix >= v1.5.2).")

    d = cf.CFDictionaryCreateMutable(
        None,
        0,
        ctypes.byref(kCFTypeDictionaryKeyCallBacks),
        ctypes.byref(kCFTypeDictionaryValueCallBacks),
    )
    refs = [d]

    def put_str(k, v):
        ck, cv = cf_str(k), cf_str(v)
        cf.CFDictionarySetValue(d, ck, cv)
        refs.extend([ck, cv])

    def put_num(k, v):
        ck, cv = cf_str(k), cf_num(v)
        cf.CFDictionarySetValue(d, ck, cv)
        refs.extend([ck, cv])

    put_str("op", op)
    if off is not None:
        put_num("off", off)
    if val is not None:
        put_num("val", val)

    kr = iokit.IORegistryEntrySetCFProperties(svc, d)
    iokit.IOObjectRelease(svc)
    for r in reversed(refs):
        cf.CFRelease(r)

    if kr != 0:
        sys.exit(f"IORegistryEntrySetCFProperties failed: 0x{kr & 0xffffffff:08x} (run with sudo!)")

    out = subprocess.check_output(["ioreg", "-r", "-n", "MBE2023iDispCtl", "-w0"], text=True)
    for line in out.splitlines():
        if any(k in line for k in ("Seq", "LastOp", "LastResult")):
            print(line.strip())


if __name__ == "__main__":
    main()
