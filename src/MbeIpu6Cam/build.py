#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build full MateBook E 2023 Intel IPU6EP Camera Stack (Phase 3):
  1. MbeIpu6Cam.kext (pure IOKit, zero Lilu, triple-buffer zero-copy ring)
  2. mbeipu_cli (diagnostic & raw capture CLI)
  3. mbeipu_camd (root Metal 2 SoftISP + AE/AGC + UNIX socket daemon)
  4. MbeIpu6Camera.app + embedded CMIOExtension (.systemextension)
"""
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
LOCAL_RELEASE_DIR = HERE.parent / "build/RELEASE"
RELEASE_DIR = LOCAL_RELEASE_DIR if (HERE.parent / "MateBookE2023Fix").is_dir() else (HERE / "dist")
VER = "0.5.1"
IDENT = "org.matebooke.MbeIpu6Cam"
APP_IDENT = "org.matebooke.MbeIpu6Camera"
EXT_IDENT = "org.matebooke.MbeIpu6Camera.Extension"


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
    return HERE / "MacKernelSDK"


def run(cmd):
    subprocess.run([str(x) for x in cmd], check=True, cwd=HERE)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--sdk",
        type=Path,
        default=default_sdk_path(),
        help="Path to Acidanthera MacKernelSDK (or set MACKERNELSDK env var)",
    )
    p.add_argument("--out", type=Path, default=Path("/tmp/mbeipu6cam-build"))
    p.add_argument("--no-sync", action="store_true", help="Do not copy artifacts to dist/ or build/RELEASE")
    p.add_argument("--package", action="store_true", help="Also build a ready-to-install Release zip archive")
    a = p.parse_args()

    sdk = a.sdk.resolve()
    out = a.out.resolve()
    libkmod = sdk / "Library/x86_64/libkmod.a"
    if not (sdk / "Headers").is_dir() or not libkmod.is_file():
        sys.exit(f"MacKernelSDK not found at {sdk}\nClone https://github.com/acidanthera/MacKernelSDK and pass --sdk <path> or set MACKERNELSDK.")

    # Ensure archive is readable before invoking ld
    _ = libkmod.read_bytes()[:16]

    if out.exists():
        shutil.rmtree(out)
    objdir = out / "obj"
    objdir.mkdir(parents=True, exist_ok=True)

    # ---- 1. Build MbeIpu6Cam.kext ----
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

    bundle = out / "MbeIpu6Cam.kext/Contents"
    (bundle / "MacOS").mkdir(parents=True, exist_ok=True)

    info_c = objdir / "MbeIpu6Cam_kmod_info.c"
    info_c.write_text(
        "#include <mach/kmod.h>\n"
        "extern kern_return_t _start(kmod_info_t *, void *);\n"
        "extern kern_return_t _stop(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeIpu6Cam_start(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeIpu6Cam_stop(kmod_info_t *, void *);\n"
        f'__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL({IDENT}, "{VER}", _start, _stop)\n'
        "__private_extern__ kmod_start_func_t *_realmain = MbeIpu6Cam_start;\n"
        "__private_extern__ kmod_stop_func_t *_antimain = MbeIpu6Cam_stop;\n"
        "__private_extern__ int _kext_apple_cc = __APPLE_CC__;\n"
    )

    objs = [
        objdir / "MbeIpu6Cam.o",
        objdir / "MbeIpu6Fw.o",
        objdir / "MbeIpu6Cam_kmod_info.o",
    ]
    run(base + ["-c", HERE / "MbeIpu6Cam.cpp", "-o", objs[0]])
    run(base + ["-c", HERE / "MbeIpu6Fw.cpp", "-o", objs[1]])
    run(cflags + ["-c", info_c, "-o", objs[2]])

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

    exe = bundle / "MacOS/MbeIpu6Cam"
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext", "-undefined", "dynamic_lookup",
        "-no_fixup_chains", "-macos_version_min", "10.6", "-o", exe,
        *objs, libkmod,
    ])
    run(["xcrun", "dsymutil", exe, "-o", out / "MbeIpu6Cam.kext.dSYM"])
    run(["xcrun", "strip", "-S", exe])

    libs = {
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
        "CFBundleExecutable": "MbeIpu6Cam",
        "CFBundleName": "MbeIpu6Cam",
        "CFBundlePackageType": "KEXT",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "OSBundleCompatibleVersion": VER,
        "OSBundleLibraries": libs,
        "IOKitPersonalities": {
            "MbeIpu6Cam": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbeIpu6Cam",
                "IOProviderClass": "IOPCIDevice",
                "IOPCIMatch": "0x465d8086",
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

    # ---- 2. Build userspace x86_64 CLI tool (mbeipu_cli) ----
    cli = out / "mbeipu_cli"
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2",
        "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-I" + str(HERE),
        HERE / "mbeipu_cli.cpp",
        "-framework", "IOKit", "-framework", "CoreFoundation",
        "-o", cli,
    ])

    # ---- 3. Build userspace Metal 2 SoftISP daemon (mbeipu_camd) ----
    camd = out / "mbeipu_camd"
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2",
        "-fobjc-arc", "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-I" + str(HERE),
        HERE / "mbeipu_camd.mm",
        "-framework", "Foundation", "-framework", "IOKit", "-framework", "Metal",
        "-o", camd,
    ])

    # ---- 4. Build MbeIpu6Camera.app + embedded CMIOExtension (.systemextension) ----
    app_bundle = out / "MbeIpu6Camera.app"
    app_contents = app_bundle / "Contents"
    app_macos = app_contents / "MacOS"
    ext_bundle = app_contents / "Library/SystemExtensions" / f"{EXT_IDENT}.systemextension"
    ext_contents = ext_bundle / "Contents"
    ext_macos = ext_contents / "MacOS"
    app_macos.mkdir(parents=True, exist_ok=True)
    ext_macos.mkdir(parents=True, exist_ok=True)

    ext_bin = ext_macos / EXT_IDENT
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2",
        "-fobjc-arc", "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-deprecated-declarations",
        "-I" + str(HERE),
        HERE / "MbeIpu6CamExtension.mm",
        "-framework", "Foundation", "-framework", "CoreMedia",
        "-framework", "CoreMediaIO", "-framework", "CoreVideo",
        "-o", ext_bin,
    ])

    ext_plist = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": EXT_IDENT,
        "CFBundleExecutable": EXT_IDENT,
        "CFBundleName": "MateBook E IPU6 Camera Extension",
        "CFBundleDisplayName": "MateBook E IPU6 Camera Extension",
        "CFBundlePackageType": "SYSX",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "LSMinimumSystemVersion": "14.0",
        "CMIOExtension": {
            "CMIOExtensionMachServiceName": EXT_IDENT,
        },
        "NSSystemExtensionUsageDescription": "Provides Huawei MateBook E 2023 Intel IPU6EP Front & Rear Cameras to macOS.",
    }
    (ext_contents / "Info.plist").write_bytes(plistlib.dumps(ext_plist))

    app_bin = app_macos / "MbeIpu6Camera"
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2",
        "-fobjc-arc", "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-deprecated-declarations",
        "-I" + str(HERE),
        HERE / "MbeIpu6CameraApp.mm",
        "-framework", "Cocoa", "-framework", "AVFoundation",
        "-framework", "CoreMedia", "-framework", "CoreVideo",
        "-framework", "SystemExtensions",
        "-o", app_bin,
    ])

    app_plist = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": APP_IDENT,
        "CFBundleExecutable": "MbeIpu6Camera",
        "CFBundleName": "MbeIpu6Camera",
        "CFBundleDisplayName": "MateBook E Camera",
        "CFBundlePackageType": "APPL",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "LSMinimumSystemVersion": "14.0",
        "NSHighResolutionCapable": True,
        "NSPrincipalClass": "NSApplication",
        "NSSystemExtensionUsageDescription": "Installs the MateBook E 2023 Intel IPU6EP Camera Extension.",
    }
    (app_contents / "Info.plist").write_bytes(plistlib.dumps(app_plist))

    # Write entitlements and ad-hoc sign (nested extension first, then host app).
    # macOS com.apple.cmio.registerassistantservice strictly requires:
    #   1. Info.plist["CMIOExtension"]["CMIOExtensionMachServiceName"] is a non-empty string
    #   2. Extension entitlements["com.apple.security.application-groups"] contains a group
    #      that is a prefix of CMIOExtensionMachServiceName (and cmioextension.sb grants
    #      mach-register for "<group>.*").
    ext_ent = objdir / "ext.entitlements"
    ext_ent.write_bytes(plistlib.dumps({
        "com.apple.security.app-sandbox": True,
        "com.apple.security.application-groups": [APP_IDENT],
    }))
    app_ent = objdir / "app.entitlements"
    app_ent.write_bytes(plistlib.dumps({
        "com.apple.developer.system-extension.install": True,
        "com.apple.security.application-groups": [APP_IDENT],
    }))
    run(["codesign", "--force", "--sign", "-", "--entitlements", ext_ent, ext_bundle])
    run(["codesign", "--force", "--sign", "-", "--entitlements", app_ent, app_bundle])

    synced = []
    if not a.no_sync:
        RELEASE_DIR.mkdir(parents=True, exist_ok=True)
        for name in ("MbeIpu6Cam.kext", "MbeIpu6Cam.kext.dSYM", "MbeIpu6Camera.app"):
            dst = RELEASE_DIR / name
            if dst.exists():
                shutil.rmtree(dst)
            shutil.copytree(out / name, dst)
            synced.append(str(dst))
        for bname in ("mbeipu_cli", "mbeipu_camd"):
            dst_b = RELEASE_DIR / bname
            shutil.copy2(out / bname, dst_b)
            synced.append(str(dst_b))
        fw_src = HERE / "firmware/ipu6ep_fw.bin"
        if fw_src.is_file():
            dst_fw = RELEASE_DIR / "ipu6ep_fw.bin"
            shutil.copy2(fw_src, dst_fw)
            synced.append(str(dst_fw))

    pkg_zip = None
    if a.package:
        stage = out / f"MbeIpu6Cam-{VER}"
        if stage.exists():
            shutil.rmtree(stage)
        stage.mkdir(parents=True)
        for dname in ("MbeIpu6Cam.kext", "MbeIpu6Camera.app"):
            shutil.copytree(out / dname, stage / dname)
        for bname in ("mbeipu_cli", "mbeipu_camd"):
            shutil.copy2(out / bname, stage / bname)
        fw_src = HERE / "firmware/ipu6ep_fw.bin"
        if fw_src.is_file():
            shutil.copy2(fw_src, stage / "ipu6ep_fw.bin")
        scripts_dir = HERE / "scripts"
        if scripts_dir.is_dir():
            for sc in sorted(scripts_dir.glob("*.command")):
                dst_sc = stage / sc.name
                shutil.copy2(sc, dst_sc)
                os.chmod(dst_sc, 0o755)
        zip_target = (RELEASE_DIR if not a.no_sync else out) / f"MbeIpu6Cam-{VER}.zip"
        if zip_target.exists():
            zip_target.unlink()
        run(["ditto", "-c", "-k", "--keepParent", stage, zip_target])
        pkg_zip = str(zip_target)

    print(json.dumps({
        "version": VER,
        "kext": str(out / "MbeIpu6Cam.kext"),
        "cli": str(cli),
        "camd": str(camd),
        "app": str(app_bundle),
        "extension": str(ext_bundle),
        "synced": synced,
        "package_zip": pkg_zip,
        "kext_sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "camd_sha256": hashlib.sha256(camd.read_bytes()).hexdigest(),
        "ext_sha256": hashlib.sha256(ext_bin.read_bytes()).hexdigest(),
        "app_sha256": hashlib.sha256(app_bin.read_bytes()).hexdigest(),
        "max_stack_bytes": max_stack,
        "max_stack_fn": max_stack_fn,
        "forbidden_symbols": "ZERO",
    }, indent=2))


if __name__ == "__main__":
    main()
