#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build full MateBook E 2023 Goodix GXFP5130 Stack:
  1. MbeGxfp5130.kext  (pure IOKit, zero Lilu, eSPI Mailbox + 3-GPIO broker)
  2. mbe_gxfp_probe    (lightweight IOKit hardware probe CLI)
  3. mbe_gxfp               (full TLS-PSK capture, enrollment, verification & PSK CLI)
  4. pam_gxfp.so            (macOS PAM module for /etc/pam.d/sudo_local)
  5. MateBookFingerprint.app (native macOS AppKit GUI manager)
  6. MbeGxfpAuth.bundle     (macOS AuthorizationPlugin for GUI admin & lockscreen)
"""
import argparse
import concurrent.futures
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
VER = "0.1.1"
IDENT = "org.matebooke.MbeGxfp5130"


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


def ensure_mbedtls(mbedtls_src: Path, mbedtls_build: Path) -> tuple[Path, Path]:
    lib = mbedtls_build / "lib/libmbedtls_all.a"
    inc = mbedtls_src / "include"
    if lib.is_file() and inc.is_dir():
        return inc, lib
    if not mbedtls_src.is_dir():
        run(["git", "clone", "--depth", "1", "--branch", "v3.6.2",
             "https://github.com/Mbed-TLS/mbedtls.git", str(mbedtls_src)])
    if mbedtls_build.exists():
        shutil.rmtree(mbedtls_build)
    objdir = mbedtls_build / "obj"
    libdir = mbedtls_build / "lib"
    objdir.mkdir(parents=True)
    libdir.mkdir(parents=True)

    c_files = sorted((mbedtls_src / "library").glob("*.c"))
    base_cmd = [
        "xcrun", "clang", "-arch", "x86_64", "-mmacosx-version-min=14.0",
        "-O2", "-fPIC",
        "-I" + str(inc),
        "-I" + str(mbedtls_src / "library"),
        "-I" + str(mbedtls_src / "3rdparty/everest/include"),
        "-I" + str(mbedtls_src / "3rdparty/p256-m"),
        "-I" + str(mbedtls_src / "3rdparty/p256-m/p256-m"),
    ]

    def build_one(f: Path) -> str:
        o = objdir / (f.stem + ".o")
        subprocess.run(base_cmd + ["-c", str(f), "-o", str(o)], check=True)
        return str(o)

    with concurrent.futures.ThreadPoolExecutor(max_workers=8) as ex:
        objs = list(ex.map(build_one, c_files))
    subprocess.run(["ar", "rcs", str(lib)] + objs, check=True)
    return inc, lib


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--sdk", type=Path, default=default_sdk_path())
    p.add_argument("--out", type=Path, default=Path("/tmp/mbegxfp5130-build"))
    p.add_argument("--mbedtls-src", type=Path, default=Path("/tmp/mbedtls_src"))
    p.add_argument("--mbedtls-build", type=Path, default=Path("/tmp/mbedtls_build"))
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

    # ---- 1. Build MbeGxfp5130.kext ----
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

    bundle = out / "MbeGxfp5130.kext/Contents"
    (bundle / "MacOS").mkdir(parents=True, exist_ok=True)

    info_c = objdir / "MbeGxfp5130_kmod_info.c"
    info_c.write_text(
        "#include <mach/kmod.h>\n"
        "extern kern_return_t _start(kmod_info_t *, void *);\n"
        "extern kern_return_t _stop(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeGxfp5130_start(kmod_info_t *, void *);\n"
        "extern kern_return_t MbeGxfp5130_stop(kmod_info_t *, void *);\n"
        f'__attribute__((visibility("default"))) KMOD_EXPLICIT_DECL({IDENT}, "{VER}", _start, _stop)\n'
        "__private_extern__ kmod_start_func_t *_realmain = MbeGxfp5130_start;\n"
        "__private_extern__ kmod_stop_func_t *_antimain = MbeGxfp5130_stop;\n"
        "__private_extern__ int _kext_apple_cc = __APPLE_CC__;\n"
    )

    objs = [objdir / "MbeGxfp5130.o", objdir / "MbeGxfp5130_kmod_info.o"]
    run(base + ["-c", HERE / "MbeGxfp5130.cpp", "-o", objs[0]])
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

    exe = bundle / "MacOS/MbeGxfp5130"
    run([
        "xcrun", "ld", "-arch", "x86_64", "-kext", "-undefined", "dynamic_lookup",
        "-no_fixup_chains", "-macos_version_min", "10.6", "-o", exe,
        *objs, libkmod,
    ])
    run(["xcrun", "dsymutil", exe, "-o", out / "MbeGxfp5130.kext.dSYM"])
    run(["xcrun", "strip", "-S", exe])

    libs = {
        "com.apple.kpi.bsd": "10.0.0",
        "com.apple.kpi.iokit": "10.0.0",
        "com.apple.kpi.libkern": "10.0.0",
        "com.apple.kpi.mach": "10.0.0",
        "com.apple.iokit.IOACPIFamily": "1.0.0d1",
    }
    info = {
        "CFBundleDevelopmentRegion": "en",
        "CFBundleIdentifier": IDENT,
        "CFBundleExecutable": "MbeGxfp5130",
        "CFBundleName": "MbeGxfp5130",
        "CFBundlePackageType": "KEXT",
        "CFBundleVersion": VER,
        "CFBundleShortVersionString": VER,
        "OSBundleCompatibleVersion": VER,
        "OSBundleLibraries": libs,
        "IOKitPersonalities": {
            "MbeGxfp5130": {
                "CFBundleIdentifier": IDENT,
                "IOClass": "MbeGxfp5130",
                "IOProviderClass": "IOACPIPlatformDevice",
                "IONameMatch": "GXFP5130",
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

    # ---- 2. Build lightweight hardware probe CLI (mbe_gxfp_probe) ----
    probe_bin = out / "mbe_gxfp_probe"
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2",
        "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-I" + str(HERE),
        HERE / "mbe_gxfp_probe.cpp",
        "-framework", "IOKit", "-framework", "CoreFoundation",
        "-o", probe_bin,
    ])
    run(["codesign", "--force", "--sign", "-", probe_bin])

    # ---- 3. Build static libgxfp + gxfp_sigfm + mbe_gxfp + pam_gxfp.so ----
    mbed_inc, mbed_lib = ensure_mbedtls(a.mbedtls_src, a.mbedtls_build)
    gxfp_root = HERE / "vendor/gxfp"
    gxfp_c_srcs = sorted((gxfp_root / "src").rglob("*.c")) + [gxfp_root / "common/gxfp_tool.c"]
    uobjdir = out / "uobj"
    uobjdir.mkdir(parents=True, exist_ok=True)

    user_inc = [
        "-I" + str(HERE),
        "-I" + str(gxfp_root / "include"),
        "-I" + str(gxfp_root / "common"),
        "-I" + str(mbed_inc),
    ]
    u_cflags = [
        "xcrun", "clang", "-arch", "x86_64", "-std=c11", "-O2", "-fPIC",
        "-mmacosx-version-min=14.0", "-Wall", "-Wextra", "-Wno-unused-parameter",
        *user_inc,
    ]
    u_cxxflags = [
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-O2", "-fPIC",
        "-mmacosx-version-min=14.0", "-Wall", "-Wextra", "-Wno-unused-parameter",
        *user_inc,
    ]

    lib_objs = []
    for cf in gxfp_c_srcs:
        rel = cf.relative_to(gxfp_root).as_posix().replace("/", "_")
        o = uobjdir / (rel + ".o")
        run(u_cflags + ["-c", cf, "-o", o])
        lib_objs.append(o)

    for cppf in (gxfp_root / "src/io/gxfp_io_macos.cpp", HERE / "gxfp_sigfm.cpp"):
        o = uobjdir / (cppf.stem + ".o")
        run(u_cxxflags + ["-c", cppf, "-o", o])
        lib_objs.append(o)

    libgxfp = out / "libgxfp_macos.a"
    run(["ar", "rcs", libgxfp, *lib_objs])

    cli_bin = out / "mbe_gxfp"
    run(u_cxxflags + [
        HERE / "mbe_gxfp.cpp", libgxfp, mbed_lib,
        "-lpam", "-framework", "IOKit", "-framework", "CoreFoundation", "-lm",
        "-o", cli_bin,
    ])
    run(["codesign", "--force", "--sign", "-", cli_bin])

    pam_so = out / "pam_gxfp.so"
    run(u_cxxflags + [
        "-dynamiclib", "-undefined", "dynamic_lookup",
        "-install_name", "/usr/local/lib/pam/pam_gxfp.so",
        HERE / "pam_gxfp.cpp", libgxfp, mbed_lib,
        "-lpam", "-framework", "IOKit", "-framework", "CoreFoundation", "-lm",
        "-o", pam_so,
    ])
    run(["codesign", "--force", "--sign", "-", pam_so])

    # ---- 4. Build native macOS AppKit GUI (MateBookFingerprint.app) ----
    app_bundle = out / "MateBookFingerprint.app"
    app_contents = app_bundle / "Contents"
    app_macos = app_contents / "MacOS"
    app_macos.mkdir(parents=True, exist_ok=True)
    app_resources = app_contents / "Resources"
    app_resources.mkdir(parents=True, exist_ok=True)
    app_bin = app_macos / "MateBookFingerprint"
    run([
        "xcrun", "clang", "-arch", "x86_64", "-fobjc-arc", "-O2",
        "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter",
        HERE / "MateBookFingerprintApp/MateBookFingerprint.m",
        "-framework", "Cocoa",
        "-framework", "ApplicationServices",
        "-framework", "Carbon",
        "-framework", "IOKit",
        "-o", app_bin,
    ])

    # Generate crisp macOS AppIcon.icns (blue squircle + white SF Symbol touchid)
    iconset = out / "AppIcon.iconset"
    iconset.mkdir(parents=True, exist_ok=True)
    icon_gen = out / "gen_icon.swift"
    icon_gen.write_text(
        "import AppKit\n"
        "let outDir = CommandLine.arguments[1]\n"
        "let sizes: [(Int, String)] = [(16,\"16x16\"),(32,\"16x16@2x\"),(32,\"32x32\"),(64,\"32x32@2x\"),"
        "(128,\"128x128\"),(256,\"128x128@2x\"),(256,\"256x256\"),(512,\"256x256@2x\"),(512,\"512x512\"),(1024,\"512x512@2x\")]\n"
        "for (px, name) in sizes {\n"
        "  let rep = NSBitmapImageRep(bitmapDataPlanes: nil, pixelsWide: px, pixelsHigh: px, bitsPerSample: 8, samplesPerPixel: 4, hasAlpha: true, isPlanar: false, colorSpaceName: .deviceRGB, bytesPerRow: 0, bitsPerPixel: 0)!\n"
        "  NSGraphicsContext.saveGraphicsState()\n"
        "  NSGraphicsContext.current = NSGraphicsContext(bitmapImageRep: rep)\n"
        "  let s = CGFloat(px)\n"
        "  let inset = s * 0.08\n"
        "  let r = NSRect(x: inset, y: inset, width: s - inset*2, height: s - inset*2)\n"
        "  let path = NSBezierPath(roundedRect: r, xRadius: s * 0.21, yRadius: s * 0.21)\n"
        "  let grad = NSGradient(starting: NSColor(calibratedRed: 0.14, green: 0.56, blue: 0.98, alpha: 1.0), ending: NSColor(calibratedRed: 0.07, green: 0.28, blue: 0.80, alpha: 1.0))!\n"
        "  grad.draw(in: path, angle: -90)\n"
        "  if let sym = NSImage(systemSymbolName: \"touchid\", accessibilityDescription: nil) {\n"
        "    let cfg = NSImage.SymbolConfiguration(pointSize: s * 0.46, weight: .regular)\n"
        "    let tinted = sym.withSymbolConfiguration(cfg)!\n"
        "    let sz = tinted.size\n"
        "    let drawRect = NSRect(x: (s - sz.width)/2, y: (s - sz.height)/2, width: sz.width, height: sz.height)\n"
        "    let maskImg = NSImage(size: NSSize(width: s, height: s))\n"
        "    maskImg.lockFocus()\n"
        "    tinted.draw(in: drawRect)\n"
        "    NSColor.white.set()\n"
        "    NSRect(x: 0, y: 0, width: s, height: s).fill(using: .sourceAtop)\n"
        "    maskImg.unlockFocus()\n"
        "    maskImg.draw(in: NSRect(x: 0, y: 0, width: s, height: s))\n"
        "  }\n"
        "  NSGraphicsContext.restoreGraphicsState()\n"
        "  if let png = rep.representation(using: .png, properties: [:]) {\n"
        "    try? png.write(to: URL(fileURLWithPath: \"\\(outDir)/icon_\\(name).png\"))\n"
        "  }\n"
        "}\n"
    )
    has_icon = False
    try:
        run(["xcrun", "swift", icon_gen, iconset])
        run(["iconutil", "-c", "icns", iconset, "-o", app_resources / "AppIcon.icns"])
        has_icon = True
    except Exception:
        has_icon = False

    app_info = {
        "CFBundleDevelopmentRegion": "zh_CN",
        "CFBundleDisplayName": "MateBook 指纹",
        "CFBundleExecutable": "MateBookFingerprint",
        "CFBundleIdentifier": "org.matebooke.MateBookFingerprint",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "MateBookFingerprint",
        "CFBundlePackageType": "APPL",
        "CFBundleShortVersionString": VER,
        "CFBundleVersion": VER,
        "LSMinimumSystemVersion": "14.0",
        "NSHighResolutionCapable": True,
        "NSPrincipalClass": "NSApplication",
    }
    if has_icon:
        app_info["CFBundleIconFile"] = "AppIcon"
    (app_contents / "Info.plist").write_bytes(plistlib.dumps(app_info))
    run(["codesign", "--force", "--deep", "--sign", "-", app_bundle])

    # ---- 5. Build macOS AuthorizationPlugin (MbeGxfpAuth.bundle) ----
    auth_bundle = out / "MbeGxfpAuth.bundle"
    auth_contents = auth_bundle / "Contents"
    auth_macos = auth_contents / "MacOS"
    auth_macos.mkdir(parents=True, exist_ok=True)
    auth_bin = auth_macos / "MbeGxfpAuth"
    run([
        "xcrun", "clang++", "-arch", "x86_64", "-std=c++17", "-fobjc-arc", "-O2",
        "-bundle", "-mmacosx-version-min=14.0",
        "-Wall", "-Wextra", "-Wno-unused-parameter",
        HERE / "MbeGxfpAuthPlugin/MbeGxfpAuth.mm",
        "-framework", "Cocoa",
        "-framework", "QuartzCore",
        "-framework", "Security",
        "-framework", "SystemConfiguration",
        "-framework", "IOKit",
        "-framework", "CoreFoundation",
        "-o", auth_bin,
    ])
    auth_info = {
        "CFBundleDevelopmentRegion": "zh_CN",
        "CFBundleExecutable": "MbeGxfpAuth",
        "CFBundleIdentifier": "org.matebooke.MbeGxfpAuth",
        "CFBundleInfoDictionaryVersion": "6.0",
        "CFBundleName": "MbeGxfpAuth",
        "CFBundlePackageType": "BNDL",
        "CFBundleShortVersionString": VER,
        "CFBundleVersion": VER,
        "LSMinimumSystemVersion": "14.0",
    }
    (auth_contents / "Info.plist").write_bytes(plistlib.dumps(auth_info))
    run(["codesign", "--force", "--deep", "--sign", "-", auth_bundle])
    authd_plist = out / "org.matebooke.gxfp-authd.plist"
    shutil.copy2(HERE / "MbeGxfpAuthPlugin/org.matebooke.gxfp-authd.plist", authd_plist)
    lockwatch_plist = out / "org.matebooke.gxfp-lockwatch.plist"
    shutil.copy2(HERE / "MbeGxfpAuthPlugin/org.matebooke.gxfp-lockwatch.plist", lockwatch_plist)

    synced = []
    if not a.no_sync:
        RELEASE_DIR.mkdir(parents=True, exist_ok=True)
        for name in ("MbeGxfp5130.kext", "MbeGxfp5130.kext.dSYM", "MateBookFingerprint.app", "MbeGxfpAuth.bundle"):
            dst = RELEASE_DIR / name
            if dst.exists():
                shutil.rmtree(dst)
            shutil.copytree(out / name, dst)
            synced.append(str(dst))
        for bname in ("mbe_gxfp_probe", "mbe_gxfp", "pam_gxfp.so"):
            dst_b = RELEASE_DIR / bname
            shutil.copy2(out / bname, dst_b)
            os.chmod(dst_b, 0o755)
            synced.append(str(dst_b))
        for pl in (authd_plist, lockwatch_plist):
            dst_pl = RELEASE_DIR / pl.name
            shutil.copy2(pl, dst_pl)
            synced.append(str(dst_pl))
        if EFI_KEXTS_DIR.is_dir():
            dst_efi = EFI_KEXTS_DIR / "MbeGxfp5130.kext"
            if dst_efi.exists():
                shutil.rmtree(dst_efi)
            shutil.copytree(out / "MbeGxfp5130.kext", dst_efi)
            synced.append(str(dst_efi))

    print(json.dumps({
        "version": VER,
        "kext": str(out / "MbeGxfp5130.kext"),
        "probe_cli": str(probe_bin),
        "cli": str(cli_bin),
        "pam_module": str(pam_so),
        "gui_app": str(app_bundle),
        "auth_plugin": str(auth_bundle),
        "kext_sha256": hashlib.sha256(exe.read_bytes()).hexdigest(),
        "cli_sha256": hashlib.sha256(cli_bin.read_bytes()).hexdigest(),
        "pam_sha256": hashlib.sha256(pam_so.read_bytes()).hexdigest(),
        "gui_sha256": hashlib.sha256(app_bin.read_bytes()).hexdigest(),
        "auth_plugin_sha256": hashlib.sha256(auth_bin.read_bytes()).hexdigest(),
        "max_stack_bytes": max_stack,
        "max_stack_fn": max_stack_fn,
        "forbidden_symbols": "ZERO",
        "synced": synced,
    }, indent=2))


if __name__ == "__main__":
    main()
