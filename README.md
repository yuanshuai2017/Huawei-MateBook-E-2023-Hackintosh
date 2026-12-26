# Huawei MateBook E 2023 Hackintosh

**English** | [简体中文](README_CN.md)

> OpenCore EFI, custom kexts, user-space tools, and full driver source code for **macOS 26.7.1 Tahoe** on **Huawei MateBook E 2023 (`DRR-WXX`, Intel Core i7-1260U / Iris Xe)**.
>
> ⚠️ **Before Booting**: [`EFI/OC/config.plist`](EFI/OC/config.plist) contains sanitized placeholder SMBIOS values. Generate your own `MacBookPro16,2` serial, MLB, UUID, and ROM with GenSMBIOS, and test on a **USB drive EFI** first.

---

## 1. System & Driver Versions

| Item | Specification / Version |
|---|---|
| **Device** | Huawei MateBook E 2023 (`DRR-WXX`, SSID `1EC9:3E65`) |
| **CPU / RAM / iGPU** | Intel Core i7-1260U (Alder Lake-U, 2P+8E) · 16 GB 5200 MHz · Intel Iris Xe (`8086:46AA`, 96 EU) |
| **OS & Bootloader** | macOS 26.7.1 Tahoe (`Build 25G241`) · OpenCore `1.0.8` (pure OpenCore default) · SMBIOS `MacBookPro16,2` |
| **Core Drivers** | `WhateverXe` `0.8.7` (`Stage2-v3-AB2r47-S0ixP1`) + `AMFIAnchor` `0.1.2` · `MateBookE2023Fix` `1.8.6` · `MbeSmcSensors` `0.2.2` · `MbeHotkeys` `0.3.1` · `MbeIshSensor` `0.2.2` · `MbeIpu6Cam` `0.5.0` · `MbeGxfp5130` `0.1.1` · `OpenUSB4` `0.8.0` · `S0ixStandby` `0.10.14` · `AppleALC` `1.9.9-mbe23` + `SimpleHDA` `1.0.0` + `OhMyDSP` `0.3.3-adl` · `ForbiddenItlwm` `0.7.0-beta.4` + `BTLEAdvFixup` `0.9.13` |

## 2. Hardware & Implemented Features

| Subsystem | Hardware | Status & Features |
|---|---|---|
| **CPU & Power** | Core i7-1260U / Huawei EC | ✅ `MbeSmcSensors` (pure IOKit): 3 power modes (Quiet `≤10W` / Balanced `15W` / Performance `25W` + thermal protection), real EC fan RPM / 9 temp sensors / 3-cell voltages; **`~1.94–2.17 W`** single-screen battery idle |
| **iGPU & OLED Display** | Iris Xe (`8086:46AA`) · 12.6" `2560×1600` MIPI DSI OLED | ✅ Full Metal / OpenGL / OpenCL & H.264/HEVC decode (incl. Gen12 RCS↔CCS `GDRST=0x2` peer-engine reset recovery); Dual-Link Command-Mode VESA-DSC adoption, **12-bit DCS (`0x51`) TE-synced dimming** & 0-nit sleep, `0°/90°/180°/270°` rotation, 5-tile 2.5K Retina HiDPI |
| **External Display & Audio** | Dual Type-C DP Alt Mode · ADL-P iDisp (`8086:281c`) | ✅ Independent dual-port 4K hot-plug & port swap; priority early DC9 exit (`~65 ms` ahead of `HDEF`) + `audio-codec-info` restore — stable HDMI/DP audio across cold boot, hot-plug, Clamshell, and S0ix wake |
| **Sleep & Wake** | Intel S0ix Modern Standby (`S0i2.0`) | ✅ `S0ixStandby` + Display 13 DC9 release (`-wex-d13-sleep-wells`) + `SSDT-DEEPIDLE` / `SSDT-LIDWAKE`: **CC7 99% / PC10 99% / S0i2.0** (`113.94s` continuous residency verified), lid-close sleep, **lid-open instant wake** (`~0.8s`, zero corruption), Clamshell mode |
| **Thunderbolt 4 / USB4** | Dual Type-C (`TDM0 8086:463E`) | ✅ **`OpenUSB4.kext` v0.8.0**: dual-port **40 Gbps PCIe tunneling**, hot-plug, pure MSI low-power mode, S0ix compatible, native System Info tree |
| **Dual Cameras** | Intel IPU6EP (`8086:465D`) · HI846 + S5K3L6 | ✅ **`MbeIpu6Cam` v0.5.0** (pure IOKit) + Metal 2 GPU SoftISP + native `CMIOExtension` (FaceTime / Photo Booth / Zoom / Chrome / OBS); idle **`D3hot` saves `~0.31 W`** with instant no-reauth wake; [`tools/MbeIpu6Camera/`](tools/MbeIpu6Camera/) |
| **Fingerprint** | Goodix `GXFP5130` (`ChicagoT 0x2510`) | ✅ **`MbeGxfp5130` v0.1.1** (pure IOKit) + zero-dep stack: **Windows Hello + macOS shared PSK coexistence**, `sudo` PAM, Touch ID-style admin prompt, native lockscreen unlock with full MobileKeyBag unlock; [`tools/MateBookFingerprint/`](tools/MateBookFingerprint/) |
| **Audio & Dual Mic** | Conexant `CX11970` + 2× `FS2119` · cAVS 2.5 DMIC | ✅ Custom `AppleALC` (`alcid=23`) + `SimpleHDA` + `MateBookE2023Fix` (dual FS2119 SmartPA I2C0/GPIO + 54 hidden I2S verbs + 3.5mm jack + S0ix wake restore); ported `OhMyDSP v0.3.3-adl` 48 kHz internal dual mic ([`tools/OhMyDSP_DMIC/`](tools/OhMyDSP_DMIC/)) |
| **Keyboard, Trackpad & Touch** | Magnetic Keyboard (`12d1:10b8 IF2`) · OLED Touch (`IF0`) | ✅ `MateBookE2023Fix v1.8.6` + `VoodooInput` (no `VoodooI2C`): USB anti-hang, S0ix wake `HS02` restore, 1–5 finger MT2 gestures, top-row hotkeys (`F3`/Voice/`F7`/`F8`/`F11`); hybrid touch engine (iPad 1-finger inertial scroll, hold/tap-and-drag, 650 ms right-click, 2–5 finger gestures, 4-way rotation sync) |
| **Sensors, Buttons & App** | Intel ISH (`8086:51FC`) · Side Volume/Power | ✅ `MbeIshSensor v0.2.2` (`~1.3 IRQs/s` idle): VirtualSMC native Auto-Brightness + 4-way gravity auto-rotation; `MbeHotkeys v0.3.1`: side Volume ±, short-press Power S0ix sleep / long-press shutdown dialog, `F9` Wi-Fi / `F10` Spotlight; [`tools/MateBookSensors/`](tools/MateBookSensors/) |
| **Wi-Fi & Bluetooth** | Intel AX201 (`8086:51F0`) · BT 5.2 (`8087:0026`) | ✅ `ForbiddenItlwm` + `BTLEAdvFixup` + `IntelBluetoothFirmware` + `BlueToolFixup`: native macOS Wi-Fi menu, Classic audio & BLE mouse/keyboard working |

<details>
<summary>📸 <b>Screenshots (About This Mac / 2.5K HiDPI / Thunderbolt 4 / Sensors / Fingerprint / Portrait Rotation)</b></summary>
<br>
<table>
  <tr>
    <td align="center"><img src="docs/images/01-about-this-mac.jpg" width="420" alt="About This Mac"/><br><sub>About This Mac (i7-1260U / Iris Xe / Tahoe 26.7.1)</sub></td>
    <td align="center"><img src="docs/images/02-display-hidpi-brightness.jpg" width="420" alt="2.5K HiDPI & Auto-Brightness"/><br><sub>2.5K OLED 5-Tile Retina HiDPI & Native Auto-Brightness</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/images/03-thunderbolt-usb4.jpg" width="420" alt="Thunderbolt / USB4 40 Gb/s"/><br><sub>System Information → Thunderbolt / USB4 (40 Gb/s Dual-Port)</sub></td>
    <td align="center"><img src="docs/images/04-sensors-menubar.jpg" width="420" alt="MateBookSensors Menu Bar"/><br><sub>MateBookSensors.app (Rotation / Auto-Brightness / Touch / 3-Mode Power)</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/images/05-fingerprint-manager.jpg" width="420" alt="MateBookFingerprint Manager"/><br><sub>MateBookFingerprint.app (Goodix GXFP5130 + Shared 32B PSK)</sub></td>
    <td align="center"><img src="docs/images/06-touchid-prompt.jpg" width="420" alt="Touch ID Admin Prompt"/><br><sub>Touch ID-Style Admin Authorization Prompt (MbeGxfpAuth)</sub></td>
  </tr>
  <tr>
    <td colspan="2" align="center"><img src="docs/images/07-portrait-rotation.jpg" width="320" alt="90-Degree Portrait Rotation"/><br><sub>Native 90° Gravity Portrait Rotation on 2.5K OLED</sub></td>
  </tr>
</table>
</details>

## 3. Known Limitations & Important Notes

1. **S0ix Ceiling**: Huawei BIOS locks `PWRM LPM_EN=0x1` to `S0i2.0` (no S0i3). PC10 99% + S0i2.0 is the hardware ceiling on this model.
2. **macOS Updates & `-btleadv`**: Per upstream `ForbiddenItlwm` / `BTLEAdvFixup` requirements, **temporarily remove `-btleadv`** from `boot-args` before running a macOS update, then add it back afterward. Update upstream `WhateverXe-Graphics` `.pkg` in lockstep with macOS updates.
3. **Graphics & Input Boundaries**: No FairPlay DRM or DP MST daisy-chaining (upstream `WhateverXe`); M-Pencil stylus is not supported on the 2023 model; AirDrop / Continuity is unverified and treated as unavailable.
4. **Fingerprint & Rear Camera**: Cold-boot first login requires a password (same as real MacBooks) and Apple Pay / native Touch ID Settings require an Apple SEP; rear camera is fixed-focus by default (`vcm=350`, manual slider in `MbeIpu6Camera.app`) and rear flash is not exposed.
5. **Do Not Mix**: Never enable `WhateverGreen.kext`, `IntelBTPatcher.kext`, `IntelBluetoothInjector.kext`, or `AMFIPass.kext` alongside this EFI.

## 4. Quick Start

1. **Configure SMBIOS & Boot**: Copy [`EFI/`](EFI/) to a USB/ESP partition and fill in your own `MacBookPro16,2` `SystemSerialNumber`, `MLB`, `SystemUUID`, and `ROM` in [`EFI/OC/config.plist`](EFI/OC/config.plist).
2. **Install Graphics & HiDPI**:
   - Install the latest `.pkg` from [b00t0x/WhateverXe-Graphics Releases](https://github.com/b00t0x/WhateverXe-Graphics/releases) and reboot (zero SSV modification).
   - Enable 2.5K internal Retina HiDPI via [yuanshuai2017/universal-macos-hidpi](https://github.com/yuanshuai2017/universal-macos-hidpi):
     ```bash
     sudo bash universal-hidpi.sh --on --internal --force
     ```
3. **Install Audio HAL & Internal Mic**:
   - Install the official HAL `.pkg` from [laobamac/SimpleHDA Releases](https://github.com/laobamac/SimpleHDA/releases) if needed.
   - Follow [`tools/OhMyDSP_DMIC/README.md`](tools/OhMyDSP_DMIC/README.md) to install `sof-adl.ri`, `dmic-p10.ipc`, `ohmydspd`, and `OhMyDSP.driver`.
4. **Install User-Space Suites**:
   ```bash
   # Sensors, Auto-Rotation, 3-Mode Power & F9 Wi-Fi Menu Bar App
   cd tools/MateBookSensors && bash install.sh

   # Intel IPU6EP Dual Cameras (approve "MateBook E Camera" once in System Settings -> Login Items & Extensions -> Camera Extensions)
   cd tools/MbeIpu6Camera && sudo bash install.sh

   # Goodix GXFP5130 Fingerprint (see tools/MateBookFingerprint/README.md for Windows Hello shared-PSK export)
   cd tools/MateBookFingerprint && sudo bash install.sh
   ```
5. **Optional — OLED Fast-Clear rEFInd**: For dual-boot users, run `cd extras/refind && sudo bash install_refind.sh` (auto-detects local GPT partition UUIDs; run `uninstall_refind.sh` to revert to pure OpenCore). Emergency disable boot-args: `-mbe23off`, `-mbeipuoff`, `-mbeishoff`, `-mbefpoff`, `-openusb4_off`, `-ohmydspoff`.

## 5. Repository Layout, Source Repos & Credits

- **Layout**: [`EFI/`](EFI/) (sanitized pure OpenCore & kexts) · [`tools/`](tools/) (user-space installers & OhMyDSP components) · [`extras/refind/`](extras/refind/) (optional OLED rEFInd + dynamic UUID script) · [`src/`](src/) (in-tree source index: [`src/README.md`](src/README.md))
- **GPU & MIPI DSI**: [`yuanshuai2017/WhateverXe-pathced`](https://github.com/yuanshuai2017/WhateverXe-pathced/tree/exp/drr-wxx-power) (upstream: [`b00t0x/WhateverXe`](https://github.com/b00t0x/WhateverXe) · [`WhateverXe-Graphics`](https://github.com/b00t0x/WhateverXe-Graphics) · [`AMFIAnchor`](https://github.com/b00t0x/AMFIAnchor)) · [`yuanshuai2017/universal-macos-hidpi`](https://github.com/yuanshuai2017/universal-macos-hidpi)
- **Standalone Driver Repos**: [`yuanshuai2017/MbeIpu6Cam`](https://github.com/yuanshuai2017/MbeIpu6Cam) (IPU6EP Dual Camera) · [`yuanshuai2017/OpenUSB4`](https://github.com/yuanshuai2017/OpenUSB4) (USB4 / TB4)
- **In-Tree Custom Sources**: [`src/MateBookE2023Fix/`](src/MateBookE2023Fix/) · [`src/MbeSmcSensors/`](src/MbeSmcSensors/) · [`src/MbeHotkeys/`](src/MbeHotkeys/) · [`src/MbeIshSensor/`](src/MbeIshSensor/) · [`src/MbeGxfp5130/`](src/MbeGxfp5130/) · [`src/AppleALC_Layout23/`](src/AppleALC_Layout23/) · [`src/OhMyDSP_ADL/`](src/OhMyDSP_ADL/) · [`src/ACPI/`](src/ACPI/)
- **Credits**: [Acidanthera](https://github.com/acidanthera) · [`b00t0x`](https://github.com/b00t0x) · [`labrouss/S0ixStandby`](https://github.com/labrouss/S0ixStandby) · [`retropineaple/ForbiddenItlwm`](https://github.com/retropineaple/ForbiddenItlwm) · [OpenIntelWireless](https://github.com/OpenIntelWireless) · [`laobamac/SimpleHDA`](https://github.com/laobamac/SimpleHDA) · [`itsyvintsyspider/OhMyDSP`](https://github.com/itsyvintsyspider/OhMyDSP) · [`thesofproject/sof-bin`](https://github.com/thesofproject/sof-bin) · Linux `DRM/i915` & `linux-firmware` · `gxfpmoc` · MbedTLS · rEFInd
