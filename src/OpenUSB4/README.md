# OpenUSB4

**English** | [简体中文](README_CN.md)

Native macOS Software Connection Manager (SW CM) kernel extension for **Intel integrated Thunderbolt 4 / USB4** Native Host Interface controllers (11th Gen Tiger Lake through Core Ultra Series 2/3, formerly `LNLUSB4`).

Developed on **H3C MegaBook 14** (`Intel Core Ultra 5 228V`, macOS 26.7.3 Tahoe, OpenCore 1.0.8) and verified across multiple Intel generations (Lunar Lake, Arrow Lake-S / Z890, Alder Lake).

## Features

- **Native Intel USB4 / TB4 SW CM Bring-up** — No DSDT/SSDT `XOSI` edits required:
  - Evaluates `TDM0._PS0`, Platform-Wide `\_SB._OSC`, and USB4 `\_SB._OSC` (`ctrl = 0x0f`)
  - Configures `ForcePower` (`VS_CAP_22`), `LTR` (`VS_CAP_15`), and Control Ring 0 DMA + MSI interrupts
- **Unified Multi-Platform Support (Intel 11th Gen – Core Ultra Series 2/3)**:
  - Table-driven NHI & Thunderbolt PCIe Root Port (`TRP0`–`TRP3`) mapping in `USB4Regs.hpp` (`kUSB4PlatformTable`)
  - Automatically excludes 10th Gen Ice Lake (`8086:8a17` / `8086:8a0d`) to avoid colliding with Apple's native `IOThunderboltFamily.kext`
- **40 Gbps Dual-Lane Bonding & Bidirectional PCIe Tunneling**:
  - Automatically unlocks downstream lanes, enables Gen3 x2 Dual-Lane Bonding (`40 Gb/s`), and builds `HopID = 8` bidirectional PCIe tunnels
  - Drives external USB4 NVMe enclosures (e.g. ASMedia `ASM2464PD` `174c:2463`) natively via `IONVMeController` (`PCIe Gen3 x4`, `8.0 GT/s`, TRIM & S.M.A.R.T.), verified up to **`1802.3 MB/s`** raw sequential read (`QD=16`, `256 KiB` blocks) on a 128 GB OEM SK hynix NVMe SSD
- **Hot-Plug, Port-Swap & Cold-Boot Recovery**:
  - Automatic empty-TRP `Subordinate Bus` shrinking to prevent `IOPCIFamily` bus collisions across port swaps
  - USB4 §6.9 Downstream Port Reset (`PORT_CS_19.DPR`) on shutdown/sleep and boot-time `CLd` recovery + pre-boot PCIe tunnel adoption (cold-boot / reboot works without replugging)
  - Downstream router `NOTIFY_ACK` (`PDF=4`) handling prevents 4 Hz HotPlug retransmission storms on attached Thunderbolt 3 devices (e.g. Intel Titan Ridge `8086:15ef`)
- **Pure MSI Event-Driven Power Optimization & S0ix Sleep / Wake**:
  - Hardware-level RX0 interrupt masking around synchronous config accesses and TX-interrupt-free control ring eliminates spurious MSIs (`0` steady-state spurious IRQs)
  - Adaptive two-phase timer drops continuous polling after boot/wake settlement (`event_driven_idle`: 60 s zero-DMA pure-RAM check; `event_driven_active`: 30 s zero-MSI safety watchdog)
  - Full S0ix deep-idle compliance: registers `enablePCIPowerManagement(kPCIPMCSPowerStateD3)`, tears down tunnels, stops Control Ring 0, drops `ForcePower`, transitions NHI to `D3hot` (`PMCSR = 0x000b`), and evaluates `TDM0._PS3` before sleep; restores `D0` + `TDM0._PS0` + `TRP` `DevCtl2.LTR_EN` on wake, and resets stale `TRP` LTR (`DevCtl2.LTR_EN` pulse + lossless `D3hot -> D0` bounce) on hot-unplug (verified **`99.7%`–`99.9%` `SLP_S0` residency** on cold sleep and **`97.5%+` / `99.5%` halt-window** after dual-port hot-unplug on Lunar Lake with `S0ixStandby`)
- **Native macOS System Information (`SPThunderboltDataType`)**:
  - Publishes native `IOThunderboltController` / `IOThunderboltSwitchUSB4` / `IOThunderboltPort` topology without triggering `IOThunderboltFamily` conflicts
- **Emergency Kill Switch**:
  - Add `-openusb4_off` (or legacy `-lnlusb4_off`) to `boot-args` to disable loading in an emergency

## Supported Platforms

| Intel Generation | NHI PCI IDs (`8086:...`) | Paired TRP PCI IDs (`TRP0`–`TRP3`) | Status |
| --- | --- | --- | --- |
| **Lunar Lake-M** (Core Ultra 200V) | `a833`, `a834` | `a84e`, `a84f`, `a860`, `a837` | Verified (`a833`, H3C MegaBook 14, macOS 26.7.3) |
| **Arrow Lake-S/H & Meteor Lake-P/H** | `7ec2`, `7ec3` | `7ec4`, `7ec5`, `7ec6`, `7ec7` | Verified (`7ec2`, ASUS Z890 + 265K, macOS 15.8.1) |
| **Alder Lake** (12th Gen) | `463e`, `466d` | `466e`, `463f`, `462f`, `461f` | Verified (`463e`, i7-12700H, macOS 26.7.3) |
| **Meteor Lake-M** | `7eb2` | `7eb4`, `7eb5` | Built-in (awaiting community test) |
| **Raptor Lake** (13th/14th Gen) | `a73e`, `a76d` | `a76e`, `a73f`, `a72f`, `a71f` | Built-in (awaiting community test) |
| **Tiger Lake** (11th Gen UP3/UP4/H) | `9a1b`, `9a1d`, `9a1f`, `9a21` | `9a23`–`9a29` / `9a2b`–`9a31` | Built-in (awaiting community test) |
| **Panther Lake-M/P** (Core Ultra Series 3) | `e333`, `e334`, `e433`, `e434` | `e34e`/`e34f`/`e360`/`e337`, `e44e`/`e44f`/`e460`/`e437` | Built-in (awaiting community test) |

## Build

Requires Xcode Command Line Tools (`macOS SDK` with `Kernel.framework`).

```bash
make clean && make
```

Default minimum target is `MACOS_MIN=15.5` (compatible with macOS 15 Sequoia and newer, including macOS 26 Tahoe). You can override it if needed:

```bash
make clean && make MACOS_MIN=26.5
```

The built kext is placed at `build/OpenUSB4.kext`.

## Installation (OpenCore)

1. Copy `build/OpenUSB4.kext` into `EFI/OC/Kexts/OpenUSB4.kext`.
2. Add an entry for `OpenUSB4.kext` under `Kernel -> Add` in `EFI/OC/config.plist` (if upgrading from `LNLUSB4.kext`, replace the old entry).
3. Do **not** install into `/Library/Extensions` or load via `kmutil load` / AuxKC.

## Architecture Overview

| File | Role |
| --- | --- |
| `USB4Regs.hpp` | Unified Intel NHI/TRP platform table (`kUSB4PlatformTable`), NHI MMIO/PCI registers, USB4 Router/Port/Lane/PCIe config space definitions, CRC-32C & Hop builders |
| `OpenUSB4.hpp` / `OpenUSB4.cpp` | Core `IOService` driver: ACPI `_PS0`/`_OSC`, Control Ring 0, Host/Downstream Router CM, Lane Bonding, PCIe Tunneling, Hot-Plug, DPR Recovery, S0ix PM |
| `TBReportNodes.hpp` / `TBReportNodes.cpp` | Lightweight `IOThunderbolt*` reporting classes for macOS `SPThunderboltReporter` |
| `OpenUSB4_info.c` / `Info.plist` | Kext module entry metadata (`io.github.yuanshuai2017.OpenUSB4`) and PCI match dictionary |
| `STATUS.md` | Detailed hardware bring-up log and EFI sync notes |

## Current Scope & Limitations

- Verified protocols: USB4 link management, 40 Gbps dual-lane bonding, single-depth (`Depth = 1`) PCIe tunneling, hot-plug/swap, cold-boot/reboot without replugging, S0ix wake, and native System Information reporting.
- Not yet implemented: USB4 internal DisplayPort tunneling (Type-C DP Alt Mode works independently), USB4 XDomain (Thunderbolt Networking), and multi-hop daisy chains (`Depth >= 2`).
- Known upstream compatibility note: Users running third-party NVIDIA drivers (e.g. NullMoth `NVRM`/`NVAccel`) on systems sharing the same PCI root bridge (`PC00`) may encounter a GPU hang when `IOPCIFamily` reconfigures sibling bridges during Thunderbolt hot-plug or wake; tracked upstream at [nullmoth/nvidia-macos-driver#769](https://github.com/nullmoth/nvidia-macos-driver/issues/769).

## Adding New Platforms (Intel / AMD)

### 1. New Intel Integrated USB4 / TB4 Controllers

Only **two places** need an entry:

1. **`Info.plist` (`IOPCIMatch`)**: Add the NHI PCI ID (`0x<DID>8086`, class `0c0340`).
2. **`USB4Regs.hpp` (`kUSB4PlatformTable`)**: Add one row mapping `{ vendorId, nhiDid, trpDid0, trpDid1, hrSwitchDid, modelName }`. `OpenUSB4::probe()`, `discoverTRPBridges()`, and `TBReportNodes` read from this table automatically.

### 2. AMD Ryzen USB4 (6000 / 7000 / 8000 / AI 300 Series)

- Add the AMD USB4 NHI PCI ID (`1022:...`, class `0c0340`) to `Info.plist` and `kUSB4PlatformTable`.
- Guard Intel-specific vendor PCI config registers (`assertForcePower()` on `VS_CAP_22` and `configureLTR()` on `VS_CAP_15/16`) so they only run when `vendor == 0x8086`.

### 3. Compatibility Checklist

- **Check `IOThunderboltFamily` is not loaded** (`kextstat | grep IOThunderbolt`): `TBReportNodes.cpp` defines `IOThunderboltController` / `IOThunderboltSwitchUSB4` / `IOThunderboltPort` so macOS `SPThunderboltReporter` works natively. If Apple's `IOThunderboltFamily.kext` is already loaded on your machine (common on 10th Gen Ice Lake or desktop discrete TB cards), disable or rename `TBReportNodes` to avoid kernel class-name collisions.
- **SW CM only**: Legacy discrete controllers locked in Firmware Connection Manager (ICM) mode (e.g. Alpine Ridge / Titan Ridge) are not supported.
- **Safety tip**: Keep `-openusb4_off` handy in OpenCore `boot-args` when testing on new hardware, and always inject via OpenCore EFI rather than `kmutil load`.

## Contributors & Acknowledgements

- [@daliansky](https://github.com/daliansky) — Arrow Lake-S (Z890) real-hardware verification, `-fno-use-cxa-atexit` OpenCore prelink fix for macOS 15, TX IRQ cleanup, and downstream HotPlug `NOTIFY_ACK` storm fix (PR #2).
- [@bmwisbmw](https://github.com/bmwisbmw) — 12th Gen Alder Lake (`8086:463e`) real-hardware verification and NullMoth compatibility investigation (Issue #1).

<img width="820" height="602" alt="Snipaste_2026-12-12_19-20-34" src="https://github.com/user-attachments/assets/d7ca8cf9-f2ee-4108-bafa-255f9c9306ad" />
<img width="517" height="102" alt="Snipaste_2026-12-12_20-04-07" src="https://github.com/user-attachments/assets/9d1fddd7-812f-4eca-bfff-21cde795149a" />
