#!/usr/bin/env python3
"""Build standalone MateBookE2023Fix.kext (x86_64 Lilu plugin) without Xcode.app."""
import argparse
import hashlib
import json
import plistlib
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent
WORKSPACE = ROOT.parent


def run(cmd):
    subprocess.run([str(x) for x in cmd], check=True, cwd=ROOT)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--sdk", type=Path, default=WORKSPACE / "WhateverXe-DRR/MacKernelSDK")
    p.add_argument("--lilu", type=Path, default=WORKSPACE / "WhateverXe-DRR/Lilu.kext")
    p.add_argument("--output", type=Path, default=Path("/tmp/mbe23-build"))
    p.add_argument("--release", action="store_true")
    a = p.parse_args()

    out = a.output.resolve()
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True, exist_ok=True)

    sdk = a.sdk.resolve()
    lilu = a.lilu.resolve() / "Contents/Resources"

    # Trigger OneDrive materialization if libkmod.a is a cloud placeholder
    libkmod = sdk / "Library/x86_64/libkmod.a"
    _ = libkmod.read_bytes()[:16]

    name = "MateBookE2023Fix"
    version = "1.8.6"
    ident = "org.matebooke." + name
    sources = sorted((ROOT / name).glob("*.cpp")) + [lilu / "Library/plugin_start.cpp"]

    bundle = out / (name + ".kext") / "Contents"
    (bundle / "MacOS").mkdir(parents=True, exist_ok=True)
    objdir = out / "obj"
    objdir.mkdir(exist_ok=True)

    base = [
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17",
        ("-O2" if a.release else "-O0"), "-g",
        "-fapple-kext", "-fno-exceptions", "-fno-rtti", "-fno-stack-protector",
        "-fno-builtin", "-fno-asynchronous-unwind-tables", "-mno-red-zone",
        "-fstack-usage", "-nostdinc",
        "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE",
        "-D__APPLE__", "-D__MACH__", "-DAPPLE", "-DNeXT",
        "-DAPPLE_KEXT_ASSERTIONS=1",
        "-fno-common", "-fasm-blocks",
        "-mmmx", "-msse", "-msse2", "-msse3", "-mssse3", "-mfpmath=sse",
        "-ftree-vectorize", "-fno-non-call-exceptions",
        "-mmacosx-version-min=10.6",
        "-I" + str(sdk / "Headers"),
        "-I" + str(lilu),
        "-I" + str(ROOT / name),
        "-Wall", "-Wextra", "-Wno-unused-parameter",
        "-Wno-deprecated-declarations", "-Wno-vla", "-Wno-ossharedptr-misuse",
        "-fdebug-compilation-dir=.",
        "-ffile-prefix-map=" + str(ROOT) + "=/MateBookE2023Fix",
        "-ffile-prefix-map=" + str(sdk) + "=/MacKernelSDK",
        "-ffile-prefix-map=" + str(lilu) + "=/Lilu",
        "-DPRODUCT_NAME=" + name,
        "-DMODULE_VERSION=" + version,
    ]
    if not a.release:
        base.append("-DDEBUG=1")

    objects = []
    max_stack = 0
    for src in sources:
        obj = objdir / (src.stem + ".o")
        run(base + ["-c", src, "-o", obj])
        objects.append(obj)
        su = obj.with_suffix(".su")
        if su.exists():
            for line in su.read_text().splitlines():
                parts = line.split("\t")
                if len(parts) >= 2:
                    sz = int(parts[1])
                    if sz > max_stack:
                        max_stack = sz
                    if sz > 1024:
                        raise RuntimeError(f"Stack frame too large ({sz}B): {line}")

    exe = bundle / "MacOS" / name
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext",
        "-undefined", "dynamic_lookup", "-no_fixup_chains",
        "-macos_version_min", "10.6",
        "-o", exe, *objects, libkmod,
    ])

    libs = {
        "com.apple.kpi.bsd": "10.0.0",
        "com.apple.kpi.dsep": "10.0.0",
        "com.apple.kpi.iokit": "10.0.0",
        "com.apple.kpi.libkern": "10.0.0",
        "com.apple.kpi.mach": "10.0.0",
        "com.apple.kpi.unsupported": "10.0.0",
        "com.apple.iokit.IOPCIFamily": "1.1",
        "com.apple.iokit.IOACPIFamily": "1.0.0d1",
        "as.vit9696.Lilu": "1.2.0",
    }
    info = {
        "CFBundleIdentifier": ident,
        "CFBundleExecutable": name,
        "CFBundleName": name,
        "CFBundlePackageType": "KEXT",
        "CFBundleVersion": version,
        "CFBundleShortVersionString": version,
        "OSBundleCompatibleVersion": version,
        "OSBundleRequired": "Root",
        "OSBundleLibraries": libs,
        "IOKitPersonalities": {
            ident: {
                "CFBundleIdentifier": ident,
                "IOClass": name,
                "IOMatchCategory": name,
                "IOProviderClass": "IOResources",
                "IOResourceMatch": "IOKit",
            }
        },
    }
    (bundle / "Info.plist").write_bytes(plistlib.dumps(info))

    run(["xcrun", "dsymutil", exe, "-o", out / (name + ".kext.dSYM")])
    run(["xcrun", "strip", "-S", exe])

    symbols = subprocess.check_output(["xcrun", "nm", str(exe)], text=True)
    assert " _kmod_info" in symbols, "missing _kmod_info"
    assert " __realmain" in symbols and " __start" in symbols, "missing kext start symbols"

    unresolved = subprocess.check_output(["xcrun", "nm", "-u", str(exe)], text=True)
    forbidden = ["___cxa_atexit", "chkstk_darwin", "___memcpy_chk", "___memmove_chk", "DispatchE5IORPC"]
    bad = [x for x in forbidden if x in unresolved]
    if bad:
        raise RuntimeError(f"FORBIDDEN KERNEL SYMBOLS FOUND: {bad}")

    sha = hashlib.sha256(exe.read_bytes()).hexdigest()
    print(json.dumps({
        "kext": str(out / (name + ".kext")),
        "version": version,
        "configuration": "RELEASE" if a.release else "DEBUG",
        "sha256": sha,
        "max_stack_bytes": max_stack,
        "forbidden_symbols": "ZERO",
    }, indent=2))


if __name__ == "__main__":
    main()
