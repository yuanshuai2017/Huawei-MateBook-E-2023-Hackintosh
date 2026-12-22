#!/usr/bin/env python3
"""Build custom AppleALC.kext (with Intel 0x51CC + CX11970 MateBook E 2023 layout 23) without Xcode.app."""
import hashlib
import json
import plistlib
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parent
WORKSPACE = ROOT.parent
ALC_SRC = Path("/tmp/AppleALC-DRR")
SDK = WORKSPACE / "WhateverXe-DRR/MacKernelSDK"
LILU = WORKSPACE / "WhateverXe-DRR/Lilu.kext/Contents/Resources"
OUT = Path("/tmp/applealc-build")


def run(cmd):
    subprocess.run([str(x) for x in cmd], check=True)


def main():
    if OUT.exists():
        shutil.rmtree(OUT)
    OUT.mkdir(parents=True)

    libkmod = SDK / "Library/x86_64/libkmod.a"
    _ = libkmod.read_bytes()[:16]

    kmod_glue = OUT / "kmod_glue.cpp"
    kmod_glue.write_text(
        '#include <mach/kmod.h>\n'
        'extern "C" {\n'
        'extern kern_return_t _start(kmod_info_t *, void *);\n'
        'extern kern_return_t _stop(kmod_info_t *, void *);\n'
        'extern kern_return_t AppleALC_kern_start(kmod_info_t *, void *);\n'
        'extern kern_return_t AppleALC_kern_stop(kmod_info_t *, void *);\n'
        '__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL(as.vit9696.AppleALC, "1.9.9", _start, _stop)\n'
        '__attribute__((visibility("hidden"))) kmod_start_func_t *_realmain = AppleALC_kern_start;\n'
        '__attribute__((visibility("hidden"))) kmod_stop_func_t *_antimain = AppleALC_kern_stop;\n'
        '__attribute__((visibility("hidden"))) int _kext_apple_cc = __APPLE_CC__;\n'
        '}\n'
    )

    sources = [
        ALC_SRC / "AppleALC/kern_start.cpp",
        ALC_SRC / "AppleALC/kern_alc.cpp",
        ALC_SRC / "AppleALC/kern_resources.cpp",
        ALC_SRC / "AppleALC/ALCUserClient/ALCUserClient.cpp",
        ALC_SRC / "AppleALC/ALCUserClientProvider/ALCUserClientProvider.cpp",
        LILU / "Library/plugin_start.cpp",
        kmod_glue,
    ]

    objdir = OUT / "obj"
    objdir.mkdir()
    bundle = OUT / "AppleALC.kext/Contents"
    (bundle / "MacOS").mkdir(parents=True)

    base = [
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2", "-g",
        "-fapple-kext", "-fno-exceptions", "-fno-rtti", "-fno-stack-protector",
        "-fno-builtin", "-fno-asynchronous-unwind-tables", "-mno-red-zone",
        "-nostdinc",
        "-DKERNEL", "-DKERNEL_PRIVATE", "-DDRIVER_PRIVATE",
        "-D__APPLE__", "-D__MACH__", "-DAPPLE", "-DNeXT",
        "-DAPPLE_KEXT_ASSERTIONS=1", "-DHAVE_ANALOG_AUDIO=1",
        "-fno-common", "-fasm-blocks",
        "-mmmx", "-msse", "-msse2", "-msse3", "-mssse3", "-mfpmath=sse",
        "-ftree-vectorize", "-fno-non-call-exceptions",
        "-mmacosx-version-min=10.6",
        "-I" + str(SDK / "Headers"),
        "-I" + str(LILU),
        "-I" + str(ALC_SRC / "AppleALC"),
        "-I" + str(ALC_SRC / "AppleALC/ALCUserClient"),
        "-I" + str(ALC_SRC / "AppleALC/ALCUserClientProvider"),
        "-Wno-unused-parameter", "-Wno-deprecated-declarations",
        "-Wno-vla", "-Wno-ossharedptr-misuse",
        "-DPRODUCT_NAME=AppleALC",
        "-DMODULE_VERSION=1.9.9",
    ]

    objects = []
    for s in sources:
        obj = objdir / (s.stem + ".o")
        run(base + ["-c", s, "-o", obj])
        objects.append(obj)

    exe = bundle / "MacOS/AppleALC"
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext",
        "-undefined", "dynamic_lookup", "-no_fixup_chains",
        "-macos_version_min", "10.6",
        "-o", exe, *objects, libkmod,
    ])
    run(["xcrun", "strip", "-S", exe])

    # Build Info.plist by merging AppleALC-Info.plist + PinConfigs HDAConfigDefault
    info_raw = (ALC_SRC / "AppleALC/AppleALC-Info.plist").read_text()
    info_raw = (
        info_raw
        .replace("$(EXECUTABLE_NAME)", "AppleALC")
        .replace("$(PRODUCT_BUNDLE_IDENTIFIER)", "as.vit9696.AppleALC")
        .replace("$(PRODUCT_NAME:rfc1034identifier)", "AppleALC")
        .replace("$(PRODUCT_NAME)", "AppleALC")
        .replace("$(MODULE_VERSION)", "1.9.9")
    )
    info = plistlib.loads(info_raw.encode())
    pc = plistlib.load((ALC_SRC / "Resources/PinConfigs.kext/Contents/Info.plist").open("rb"))
    info["IOKitPersonalities"]["as.vit9696.AppleALC"]["HDAConfigDefault"] = (
        pc["IOKitPersonalities"]["as.vit9696.AppleALC"]["HDAConfigDefault"]
    )
    (bundle / "Info.plist").write_bytes(plistlib.dumps(info))

    symbols = subprocess.check_output(["xcrun", "nm", str(exe)], text=True)
    assert " _kmod_info" in symbols and " __realmain" in symbols and " __start" in symbols
    unresolved = subprocess.check_output(["xcrun", "nm", "-u", str(exe)], text=True)
    bad = [x for x in ["___cxa_atexit", "chkstk_darwin", "___memcpy_chk", "___memmove_chk", "DispatchE5IORPC"] if x in unresolved]
    if bad:
        raise RuntimeError(f"FORBIDDEN SYMBOLS IN AppleALC: {bad}")

    dst = ROOT / "build/RELEASE/AppleALC.kext"
    if dst.exists():
        shutil.rmtree(dst)
    shutil.copytree(OUT / "AppleALC.kext", dst)

    print(json.dumps({
        "kext": str(dst),
        "version": "1.9.9-mbe23",
        "sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "size_bytes": exe.stat().st_size,
        "forbidden_symbols": "ZERO",
    }, indent=2))


if __name__ == "__main__":
    main()
