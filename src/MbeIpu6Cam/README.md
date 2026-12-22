# MbeIpu6Cam — Native macOS Intel IPU6EP Dual-Camera Driver Stack

[简体中文](README_CN.md) | **English**

A complete, open-source, **pure-IOKit** macOS camera driver stack for **Intel IPU6EP** (`8086:465D`, Alder Lake-U/P) MIPI CSI-2 cameras, developed and hardware-verified on the **Huawei MateBook E 2023 (DRR-WXX, Core i7-1260U)** running **macOS Tahoe 26.7.1 (Build 25G241)**.

It exposes both the front and rear MIPI cameras as **native system-wide macOS cameras** via Apple's `CMIOExtension` framework — working directly in **Photo Booth, FaceTime, Safari, Chrome, WeChat, QQ, Zoom, OBS**, and other standard macOS apps — powered by a **Metal 2 Compute Shader SoftISP** with zero idle power draw.

---

## Verified Hardware

| Component | Hardware Details | Status |
| :--- | :--- | :--- |
| **Host Platform** | Huawei MateBook E 2023 (`DRR-WXX`), Intel Core i7-1260U (Alder Lake-U) | Verified |
| **ISP / CSI-2 Controller** | Intel IPU6EP (`PCI 00:05.0`, `8086:465D`, SSID `1EC9:3E65`, `\_SB.PC00.IPU0`) | Verified (`secureMode=1`, CSE Auth PASS) |
| **Front Camera** | SK Hynix **HI846** (`\_SB.PC00.LNK0`, `HYV0846`, `I2C1@0x20`, `DSC0`, `IMGCLK #2`, CSI Port 1 / 4 lanes, `3280×2464` `SGBRG10`) | Verified (`720p` / `1080p` @ 30 fps) |
| **Rear Camera** | Samsung **S5K3L6** (`\_SB.PC00.LNK1`, `SSE5364`, `I2C5@0x10`, `DSC1`, `IMGCLK #1`, CSI Port 2 / 4 lanes, `2072×1552` `SGRBG10`) | Verified (`720p` / `1080p` @ 30 fps) |
| **Rear VCM Focus** | Dongwoon **DW9714** (`I2C5@0x0C`, 10-bit DAC) | Verified (live focus control) |
| **PMIC / Clock / GPIO** | Intel **INT3472** discrete (`\_SB.PC00.DSC0` & `\_SB.PC00.DSC1`) | Verified (live ACPI `_CRS`/`_DSM`/`CLDB`/`SSDB`) |
| **GPU SoftISP** | Metal 2 Compute Shaders (`MTLCreateSystemDefaultDevice` on Iris Xe / WhateverXe) | Verified (`~0.1%` CPU idle, smooth 30 fps) |

---

## Architecture

Instead of relying on Intel's closed-source PSYS pipeline, `MbeIpu6Cam` uses the open **ISYS** (Input System) CSI-2 receiver to capture clean 10-bit Bayer RAW frames into a zero-copy triple-buffered DMA ring, then debayers and color-processes them on the GPU in real time:

```text
+-------------------------------------------------------------------+
|  macOS Apps (Photo Booth, FaceTime, Chrome, Safari, WeChat, Zoom) |
+---------------------------------+---------------------------------+
                                  | CoreMediaIO / AVFoundation
+---------------------------------v---------------------------------+
|  org.matebooke.MbeIpu6Camera.Extension.systemextension            |
|  - Native sandboxed CMIOExtension (cmioextension.sb)              |
|  - Exposes "MateBook E Front Camera" & "MateBook E Rear Camera"   |
+---------------------------------+---------------------------------+
                                  | UNIX domain socket (/private/var/run/mbeipu_camd.sock)
+---------------------------------v---------------------------------+
|  mbeipu_camd (LaunchDaemon, root)                                 |
|  - Metal 2 Compute SoftISP: BLC -> Malvar-He-Cutler 5x5 Debayer   |
|    -> Gray-World AWB -> 3x3 CCM -> sRGB -> BT.709 NV12            |
|  - Real-time AE/AGC exposure & gain loop, VCM focus control       |
|  - Automatic hardware power-down when no clients are streaming    |
+---------------------------------+---------------------------------+
                                  | IOKit UserClient + IOConnectMapMemory64 (48 MB zero-copy ring)
+---------------------------------v---------------------------------+
|  MbeIpu6Cam.kext (Pure IOKit PCI Kext, ZERO Lilu dependency)      |
|  - Live ACPI parser (IPU0 / LNK0 / LNK1 / DSC0 / DSC1 / FLM1)     |
|  - Self-contained LPSS DesignWare I2C + Alder Lake PCH GPIO       |
|  - IPU6EP $CPD parser, PSYS/ISYS 2-level MMU, Buttress CSE auth   |
|  - MCD D-PHY + CSI-2 RX + ISYS SYSCOM streaming engine            |
+-------------------------------------------------------------------+
```

### Key Design Highlights

- **Pure IOKit, Zero Lilu Dependency:** Matches `IOPCIMatch = 0x465d8086` directly without touching Lilu's trampoline pool.
- **Strict Kernel Hygiene:** Built Xcode-free with Acidanthera `MacKernelSDK`; enforced `max_stack <= 1024 B` (currently `504 B`), zero forbidden/non-KPI symbols, and `-mbeipuoff` emergency boot-arg kill switch.
- **Self-Contained I2C & GPIO:** Directly wakes LPSS DesignWare I2C controllers from D3 (`0x204` reset release) and drives Alder Lake PCH GPIO pads via `_SB` ACPI helpers — no VoodooI2C dependency.
- **Zero Idle Power Draw:** When the last camera client closes, `mbeipu_camd` stops the sensor, powers down MCD D-PHY, halts the ISYS SP, and turns off ISYS power rails cleanly.

---

## Requirements

1. **Bootloader & Kernel:**
   - OpenCore with `MbeIpu6Cam.kext` added under `Kernel -> Add`.
   - `DisableIoMapper = true` (current DMA ring uses physical addresses mapped through IPU6's own internal 2-level MMU).
2. **macOS System Extension Approval (Ad-hoc Signed):**
   - Because `MbeIpu6Camera.app` and its embedded `CMIOExtension` are ad-hoc signed (no paid Apple Developer ID), the target system needs:
     - `csr-active-config` with SIP disabled enough for `systemextensionsctl developer on` (e.g., `03080000`), and
     - AMFI support for local entitlements (e.g., `AMFIAnchor` or `amfi=0x80`).
3. **Metal 2 GPU:**
   - Working Metal-capable GPU (e.g., Intel Iris Xe via WhateverXe) for `mbeipu_camd` Metal SoftISP.

---

## Build from Source (No Xcode Required)

Only Apple Command Line Tools (`clang++`, `ld`, `codesign`, `python3`) and Acidanthera's [`MacKernelSDK`](https://github.com/acidanthera/MacKernelSDK) are required:

```bash
git clone https://github.com/acidanthera/MacKernelSDK.git
python3 build.py --sdk ./MacKernelSDK --package
```

Build outputs are placed in `dist/` (including `MbeIpu6Cam.kext`, `mbeipu_camd`, `mbeipu_cli`, `MbeIpu6Camera.app`, and `MbeIpu6Cam-0.4.0.zip`).

---

## Installation

1. **Install the Kernel Extension:**
   - Copy `MbeIpu6Cam.kext` to `EFI/OC/Kexts/MbeIpu6Cam.kext`.
   - Add an entry for `MbeIpu6Cam.kext` in `EFI/OC/config.plist` (`Kernel -> Add`) and reboot.
2. **Install the Userspace Daemon & System Camera Extension:**
   - Double-click `scripts/install_camera.command` (or run it from the release zip).
   - It installs `mbeipu_camd` + `ipu6ep_fw.bin` into `/Library/Application Support/MbeIpu6Cam/`, starts the `org.matebooke.mbeipu.camd` LaunchDaemon, copies `MbeIpu6Camera.app` to `/Applications/`, runs `systemextensionsctl developer on`, and requests Camera Extension activation.
3. **Approve the Camera Extension:**
   - Open **System Settings → General → Login Items & Extensions → Camera Extensions** (or **Privacy & Security**) and enable **MateBook E Camera**.
4. **Use Native Cameras:**
   - Open **Photo Booth**, **FaceTime**, **Chrome**, **Safari**, **WeChat**, or **QQ** — both **MateBook E Front Camera** and **MateBook E Rear Camera** appear natively! You do not need to keep `MbeIpu6Camera.app` open after activation.

To uninstall userspace components cleanly, run `scripts/uninstall_camera.command`.

---

## Boot Arguments & Diagnostics

| Boot-arg / Tool | Purpose |
| :--- | :--- |
| `-mbeipuoff` | Emergency kill switch — disables `MbeIpu6Cam.kext` before touching PCI/ACPI/I2C hardware. |
| `-mbeipu-acpi-only` | Parse ACPI topology only without powering on sensors or I2C. |
| `sysctl -n debug.mbeipu.info` | Inspect detected IPU6, LNK0/LNK1 sensors, INT3472 GPIOs, and probe status. |
| `sysctl -n debug.mbeipu.fw` | Inspect CSE authentication, ISYS SYSCOM, D-PHY, and streaming logs. |
| `scripts/collect_diag.command` | One-click diagnostic bundle saved to Desktop (`kextstat`, `sysctl`, `mbeipu_camd.log`, `systemextensionsctl`, `sysextd`, `com.apple.cmio`). |
| `mbeipu_cli` | Low-level CLI for CSE auth testing and raw Bayer 10-bit dump (`raw10` / `.pgm`). |

---

## Porting to Other Intel IPU6 Laptops

The IPU6EP core (`MbeIpu6Fw.cpp`, `MbeIpu6Regs.h`, MMU, Buttress CSE auth, MCD D-PHY, ISYS SYSCOM, Metal 2 SoftISP, and `CMIOExtension`) is modular and reusable across Alder Lake / Raptor Lake IPU6EP laptops:
- Update ACPI sensor HIDs / I2C addresses / CSI lane topology in `MbeIpu6Cam.cpp` (most are already parsed dynamically from ACPI `SSDB`/`CLDB`/`_CRS`).
- Add your sensor register tables and exposure/gain formulas in `MbeIpu6SensorTables.h`.
- Replace `firmware/ipu6ep_fw.bin` with the matching firmware (`ipu6ep_fw.bin` / `ipu6epmtl_fw.bin` / `ipu6_fw.bin`) if targeting a different IPU6 generation.

---

## Credits & References

- Linux mainline `drivers/media/pci/intel/ipu6` (ISYS, Buttress, MMU, SYSCOM, MCD D-PHY register sequences)
- [`matebook-e-cameras`](https://github.com/dmitry-s-k/matebook-e-cameras) (MateBook E 2023 INT3472, HI846, S5K3L6, DW9714 bring-up reference)
- `linux-firmware` (`intel/ipu/ipu6ep_fw.bin`)
- Acidanthera `MacKernelSDK`
- `libcamera` SoftISP design inspiration

## License

All source code in this repository is licensed under the **MIT License** (see [LICENSE](LICENSE)).  
`firmware/ipu6ep_fw.bin` is redistributed unmodified under Intel's binary firmware redistribution terms (see [firmware/LICENSE.intel-ipu6](firmware/LICENSE.intel-ipu6)).
