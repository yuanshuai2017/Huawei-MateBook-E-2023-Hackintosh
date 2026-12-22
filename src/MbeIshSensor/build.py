#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build MbeIshSensor.kext (Phase 2, pure IOKit + VirtualSMC 1.3.9 ALS, zero Lilu)
and MateBookSensors.app + rotate_display (Phase 3 menu bar companion)."""
import argparse
import hashlib
import json
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parent.parent
RELEASE_DIR = HERE.parent / "build/RELEASE"
EFI_KEXTS_DIR = WORKSPACE / "EFI_DSI_Stage1/EFI/OC/Kexts"
VER = "0.2.2"
IDENT = "org.matebooke.MbeIshSensor"
APP_IDENT = "org.matebooke.MateBookSensors"


def default_sdk_path() -> Path:
    env_sdk = os.environ.get("MACKERNELSDK")
    if env_sdk:
        return Path(env_sdk)
    for cand in (
        HERE / "MacKernelSDK",
        HERE.parent / "MacKernelSDK",
        WORKSPACE / "WhateverXe-DRR/MacKernelSDK",
    ):
        if (cand / "Headers").is_dir():
            return cand
    return WORKSPACE / "WhateverXe-DRR/MacKernelSDK"


def run(cmd):
    subprocess.run([str(x) for x in cmd], check=True, cwd=HERE)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--sdk", type=Path, default=default_sdk_path())
    p.add_argument("--out", type=Path, default=Path("/tmp/mbeish-build"))
    p.add_argument("--no-sync", action="store_true", help="Do not sync artifacts to build/RELEASE or EFI")
    a = p.parse_args()

    sdk = a.sdk.resolve()
    out = a.out.resolve()
    libkmod = sdk / "Library/x86_64/libkmod.a"
    if not (sdk / "Headers").is_dir() or not libkmod.is_file():
        sys.exit(f"MacKernelSDK not found at {sdk}")

    # Materialize OneDrive placeholder if needed
    _ = libkmod.read_bytes()[:16]

    if out.exists():
        shutil.rmtree(out)
    objdir = out / "obj"
    objdir.mkdir(parents=True, exist_ok=True)

    # ---- 1. Build MbeIshSensor.kext ----
    base = [
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2", "-g",
        "-fapple-kext", "-fno-exceptions", "-fno-rtti",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-mno-red-zone", "-fstack-usage", "-nostdinc",
        "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE",
        "-D__APPLE__", "-D__MACH__", "-DAPPLE", "-DNeXT",
        "-DAPPLE_KEXT_ASSERTIONS=1", "-fno-common",
        "-mmacosx-version-min=10.6",
        "-I" + str(sdk / "Headers"),
        "-I" + str(HERE),
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-deprecated-declarations",
        "-Wframe-larger-than=1024", "-fdebug-compilation-dir=.",
    ]
    cflags = ["xcrun", "clang", "-std=c11"] + [
        x for x in base[2:]
        if x not in ("-std=c++17", "-fapple-kext", "-fno-rtti", "-fno-exceptions")
    ]

    bundle = out / "MbeIshSensor.kext/Contents"
    (bundle / "MacOS").mkdir(parents=True, exist_ok=True)

    info_c = objdir / "MbeIshSensor_kmod_info.c"
    info_c.write_text(
        "#include <mach/kmod.h>\n"
        "extern kern_return_t _start(kmod_info_t *, void *);\n"
        "extern kern_return_t _stop(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeIshSensor_start(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeIshSensor_stop(kmod_info_t *, void *);\n"
        f'__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL({IDENT}, "{VER}", _start, _stop)\n'
        "__private_extern__ kmod_start_func_t *_realmain = MbeIshSensor_start;\n"
        "__private_extern__ kmod_stop_func_t *_antimain = MbeIshSensor_stop;\n"
        "__private_extern__ int _kext_apple_cc = __APPLE_CC__;\n"
    )

    objs = [objdir / "MbeIshSensor.o", objdir / "MbeIshSensor_kmod_info.o"]
    run(base + ["-c", HERE / "MbeIshSensor.cpp", "-o", objs[0]])
    run(cflags + ["-c", info_c, "-o", objs[1]])

    max_stack = 0
    max_stack_fn = ""
    for obj in objs:
        su = obj.with_suffix(".su")
        if su.exists():
            for line in su.read_text().splitlines():
                parts = line.split("\t")
                if len(parts) >= 2:
                    sz = int(parts[1])
                    if sz > max_stack:
                        max_stack = sz
                        max_stack_fn = parts[0]
                    if sz > 1024:
                        raise RuntimeError(f"Stack frame too large ({sz}B): {line}")

    exe = bundle / "MacOS/MbeIshSensor"
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext", "-undefined", "dynamic_lookup",
        "-no_fixup_chains", "-macos_version_min", "10.6", "-o", exe,
        *objs, libkmod,
    ])
    run(["xcrun", "dsymutil", exe, "-o", out / "MbeIshSensor.kext.dSYM"])
    run(["xcrun", "strip", "-S", exe])

    libs = {
        "as.vit9696.VirtualSMC": "1.0.0",
        "com.apple.kpi.bsd": "10.0.0",
        "com.apple.kpi.iokit": "10.0.0",
        "com.apple.kpi.libkern": "10.0.0",
        "com.apple.kpi.mach": "10.0.0",
        "com.apple.iokit.IOPCIFamily": "1.1",
        "com.apple.iokit.IOACPIFamily": "1.0.0d1",
    }
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": IDENT,
        "CFBundleExecutable": "MbeIshSensor",
        "CFBundleName": "MbeIshSensor",
        "CFBundlePackageType": "KEXT",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "OSBundleCompatibleVersion": VER,
        "OSBundleLibraries": libs,
        "IOKitPersonalities": {
            "MbeIshSensor": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbeIshSensor",
                "IOProviderClass": "IOPCIDevice",
                "IOPCIMatch": "0x51fc8086",
                "IOProbeScore": 1000,
            }
        },
    }
    (bundle / "Info.plist").write_bytes(plistlib.dumps(info))

    syms = subprocess.check_output(["xcrun", "nm", "-u", str(exe)], text=True)
    forbidden = (
        "___cxa_atexit",
        "chkstk_darwin",
        "___memcpy_chk",
        "___memmove_chk",
        "___snprintf_chk",
        "strnlen",
        "DispatchE5IORPC",
        "Lilu",
    )
    bad = [x for x in forbidden if x in syms]
    if bad:
        sys.exit(f"Forbidden/non-KPI symbols imported: {bad}")

    # ---- 2. Build MateBookSensors.app + rotate_display (Phase 3) ----
    app_src = HERE / "MateBookSensorsApp"
    app_bundle = out / "MateBookSensors.app"
    app_macos = app_bundle / "Contents/MacOS"
    app_macos.mkdir(parents=True, exist_ok=True)

    rot_bin = app_macos / "rotate_display"
    run([
        "xcrun", "clang", "-arch", "x86_64", "-O2", "-Wall", "-Wextra",
        "-mmacosx-version-min=14.0",
        app_src / "rotate_display.c",
        "-framework", "CoreFoundation", "-framework", "CoreGraphics", "-framework", "IOKit",
        "-o", rot_bin,
    ])

    app_bin = app_macos / "MateBookSensors"
    run([
        "xcrun", "clang", "-arch", "x86_64", "-O2", "-fobjc-arc", "-Wall", "-Wextra",
        "-mmacosx-version-min=14.0",
        app_src / "MateBookSensors.m",
        "-framework", "Carbon", "-framework", "Cocoa", "-framework", "CoreGraphics", "-framework", "IOKit", "-lm",
        "-o", app_bin,
    ])

    app_plist = {
        "CFBundleDevelopmentRegion": "zh_CN",
        "CFBundleIdentifier": APP_IDENT,
        "CFBundleExecutable": "MateBookSensors",
        "CFBundleName": "MateBookSensors",
        "CFBundleDisplayName": "MateBook Sensors",
        "CFBundlePackageType": "APPL",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "LSMinimumSystemVersion": "14.0",
        "LSUIElement": True,
        "NSHighResolutionCapable": True,
    }
    (app_bundle / "Contents/Info.plist").write_bytes(plistlib.dumps(app_plist))
    run(["codesign", "--force", "--deep", "--sign", "-", app_bundle])

    synced = []
    if not a.no_sync:
        RELEASE_DIR.mkdir(parents=True, exist_ok=True)
        for name in ("MbeIshSensor.kext", "MbeIshSensor.kext.dSYM", "MateBookSensors.app"):
            dst = RELEASE_DIR / name
            if dst.exists():
                shutil.rmtree(dst)
            shutil.copytree(out / name, dst)
            synced.append(str(dst))
        installer = app_src / "安装传感器助手.command"
        if installer.is_file():
            dst_inst = RELEASE_DIR / installer.name
            shutil.copy2(installer, dst_inst)
            os.chmod(dst_inst, 0o755)
            synced.append(str(dst_inst))
        if EFI_KEXTS_DIR.is_dir():
            dst_efi = EFI_KEXTS_DIR / "MbeIshSensor.kext"
            if dst_efi.exists():
                shutil.rmtree(dst_efi)
            shutil.copytree(out / "MbeIshSensor.kext", dst_efi)
            synced.append(str(dst_efi))

    print(json.dumps({
        "kext": str(out / "MbeIshSensor.kext"),
        "app": str(app_bundle),
        "version": VER,
        "kext_sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "app_sha256": hashlib.sha256(app_bin.read_bytes()).hexdigest(),
        "rotate_sha256": hashlib.sha256(rot_bin.read_bytes()).hexdigest(),
        "max_stack_bytes": max_stack,
        "max_stack_fn": max_stack_fn,
        "forbidden_symbols": "ZERO",
        "synced": synced,
    }, indent=2))


if __name__ == "__main__":
    main()
