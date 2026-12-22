#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build standalone MbeHotkeys.kext (pure IOKit, zero Lilu dependency)."""
import argparse
import hashlib
import os
import plistlib
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
WORKSPACE = HERE.parent
RELEASE_DIR = WORKSPACE / "MateBookE2023Fix/build/RELEASE"
VER = "0.3.1"
IDENT = "org.matebooke.MbeHotkeys"


def default_sdk_path() -> Path:
    env_sdk = os.environ.get("MACKERNELSDK")
    if env_sdk:
        return Path(env_sdk)
    for cand in (
        HERE / "MacKernelSDK",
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
    p.add_argument("--out", type=Path, default=Path("/tmp/mbehotkeys-build"))
    p.add_argument("--no-sync", action="store_true")
    a = p.parse_args()

    sdk = a.sdk.resolve()
    out = a.out.resolve()
    libkmod = sdk / "Library/x86_64/libkmod.a"
    if not (sdk / "Headers").is_dir() or not libkmod.is_file():
        sys.exit(f"MacKernelSDK not found at {sdk}")

    _ = libkmod.read_bytes()[:16]

    if out.exists():
        shutil.rmtree(out)
    objdir = out / "obj"
    objdir.mkdir(parents=True, exist_ok=True)

    base = [
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2", "-g",
        "-fapple-kext", "-fno-exceptions", "-fno-rtti",
        "-fno-stack-protector", "-fno-builtin", "-fno-asynchronous-unwind-tables",
        "-mno-red-zone", "-fstack-usage", "-nostdinc",
        "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE",
        "-D__APPLE__", "-D__MACH__", "-DAPPLE", "-DNeXT",
        "-DAPPLE_KEXT_ASSERTIONS=1", "-fno-common",
        "-mmacosx-version-min=10.12",
        "-I" + str(sdk / "Headers"),
        "-I" + str(HERE),
        "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-deprecated-declarations",
        "-Wframe-larger-than=1024", "-fdebug-compilation-dir=.",
    ]
    cflags = ["xcrun", "clang", "-std=c11"] + [
        x for x in base[2:]
        if x not in ("-std=c++17", "-fapple-kext", "-fno-rtti", "-fno-exceptions")
    ]

    bundle = out / "MbeHotkeys.kext/Contents"
    (bundle / "MacOS").mkdir(parents=True, exist_ok=True)

    info_c = objdir / "MbeHotkeys_kmod_info.c"
    info_c.write_text(
        "#include <mach/kmod.h>\n"
        "extern kern_return_t _start(kmod_info_t *, void *);\n"
        "extern kern_return_t _stop(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeHotkeys_start(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeHotkeys_stop(kmod_info_t *, void *);\n"
        f'__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL({IDENT}, "{VER}", _start, _stop)\n'
        "__private_extern__ kmod_start_func_t *_realmain = MbeHotkeys_start;\n"
        "__private_extern__ kmod_stop_func_t *_antimain = MbeHotkeys_stop;\n"
        "__private_extern__ int _kext_apple_cc = __APPLE_CC__;\n"
    )

    objs = [objdir / "MbeHotkeys.o", objdir / "MbeHotkeys_kmod_info.o"]
    run(base + ["-c", HERE / "MbeHotkeys.cpp", "-o", objs[0]])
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

    exe = bundle / "MacOS/MbeHotkeys"
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext", "-undefined", "dynamic_lookup",
        "-no_fixup_chains", "-macos_version_min", "10.12", "-o", exe,
        *objs, libkmod,
    ])
    run(["xcrun", "dsymutil", exe, "-o", out / "MbeHotkeys.kext.dSYM"])
    run(["xcrun", "strip", "-S", exe])

    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": IDENT,
        "CFBundleExecutable": "MbeHotkeys",
        "CFBundleName": "MbeHotkeys",
        "CFBundlePackageType": "KEXT",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "OSBundleCompatibleVersion": VER,
        "OSBundleLibraries": {
            "com.apple.iokit.IOACPIFamily": "1.0.0d1",
            "com.apple.iokit.IOHIDFamily": "2.0.0",
            "com.apple.kpi.bsd": "10.0.0",
            "com.apple.kpi.iokit": "10.0.0",
            "com.apple.kpi.libkern": "10.0.0",
            "com.apple.kpi.mach": "10.0.0",
        },
        "IOKitPersonalities": {
            "MbeHiddDriver": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbeHiddDriver",
                "IOMatchCategory": "MbeHiddDriver",
                "IOProviderClass": "IOACPIPlatformDevice",
                "IONameMatch": ["INTC1070"],
                "IOProbeScore": 1000,
            },
            "MbeWmiDriver": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbeWmiDriver",
                "IOMatchCategory": "MbeWmiDriver",
                "IOProviderClass": "IOACPIPlatformDevice",
                "IONameMatch": ["PNP0C14"],
                "IOProbeScore": 1000,
            },
            "MbePs2Driver": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbePs2Driver",
                "IOMatchCategory": "MbePs2Driver",
                "IOProviderClass": "IOACPIPlatformDevice",
                "IONameMatch": ["MSFT0001", "PNP0303"],
                "IOProbeScore": 1000,
            },
        },
    }
    (bundle / "Info.plist").write_bytes(plistlib.dumps(info))

    syms = subprocess.check_output(["xcrun", "nm", "-u", str(exe)], text=True)
    forbidden = ("___cxa_atexit", "DispatchE5IORPC", "___stack_chk", "___float")
    for bad in forbidden:
        if bad in syms:
            raise RuntimeError(f"Forbidden undefined symbol found: {bad}")

    sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    print(f"Built {bundle.parent} OK: max_stack={max_stack}B ({max_stack_fn}), sha256={sha}")

    if not a.no_sync:
        RELEASE_DIR.mkdir(parents=True, exist_ok=True)
        dst_kext = RELEASE_DIR / "MbeHotkeys.kext"
        if dst_kext.exists():
            shutil.rmtree(dst_kext)
        shutil.copytree(bundle.parent, dst_kext)
        zip_path = RELEASE_DIR / f"MbeHotkeys-{VER}.zip"
        if zip_path.exists():
            zip_path.unlink()
        subprocess.run(
            ["zip", "-qr", str(zip_path), "MbeHotkeys.kext"],
            check=True, cwd=out, env={**os.environ, "COPYFILE_DISABLE": "1"}
        )
        print(f"Synced to {dst_kext} and {zip_path}")


if __name__ == "__main__":
    main()
