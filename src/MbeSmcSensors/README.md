# MbeSmcSensors (`v0.2.2`)

独立纯 IOKit + VirtualSMC 1.3.9 硬件传感器、闻泰 EC (`WTEC`) 遥测与三档功耗温控驱动，专为 **Huawei MateBook E 2023 (`DRR-WXX`, i7-1260U)** 设计。

- **零 Lilu 依赖 / 零跳板池占用**（独立 kext，不耦合进 `MateBookE2023Fix.kext`）
- **开机默认静音省电（模式 `0`，≤10W）**：不启动任何后台喂狗定时器，零空闲唤醒，保持 EC 原生静音省电墙
- **三档按需切换 + 温控回落保护**（已接入 `MateBookSensors.app` 菜单栏一键免密切换）：
  - **模式 `0` — 静音省电（默认，≤10W）**：关闭 `IMOK` 喂狗 + 钳位 `MCHBAR` 至 `10W / 15W`
  - **模式 `1` — 均衡流畅（15W，适合外接 4K 双屏）**：30s 定时调用 `\_SB.IETM.IMOK(1)` 置位 `WTEC.DTTF = 1` + 钳位 `MCHBAR` 至 `15W / 22W`（CPU ≥ 82°C 自动回落至 12W）
  - **模式 `2` — 高能性能（25W，重负载爆发）**：30s 定时 `IMOK(1)` + `MCHBAR` 放开至 `25W / 29W`（CPU ≥ 85°C 或主板 `TCPU` ≥ 68°C 自动回落至 18W）
  - 接入 `IOService` 电源状态管理，休眠前自动停表、唤醒 3 秒后自动恢复（仅模式 `1`/`2`）
- **可取代 0 实例的 `SMCProcessor.kext` 与 `SMCSuperIO.kext`**

## 暴露的 Apple SMC Keys

| 分类 | SMC Keys | 数据源 |
| :--- | :--- | :--- |
| **CPU 温度** | `TC0P`, `TC0D`, `TC0E`, `TC0F`, `TC0C` (`sp78`) | Intel MSR `0x1A2` / `0x1B1` / `0x19C` |
| **CPU / GPU 功耗** | `PCPT`, `PCPC`, `PCPG` (`flt `, W) | Intel RAPL MSR `0x606` / `0x611` / `0x639` / `0x641` |
| **板载与电池温度** | `TB0T`/`TB1T`/`TB2T` (电池), `Ts0P` (机身), `TM0P` (内存), `TH0A` (SSD), `TPCD` (VRM), `Ta0P` (主板), `TCGC` (充电器) | `WMI1.WMAA` → `\GTMP` / `\GBAI` |
| **风扇转速** | `FNum=1`, `F0Ac`, `F0Mn=0`, `F0Mx=6500`, `F0ID="System Fan"` (`fpe2`/`{fds`) | `WMI1.WMAA` → `\GFNS(0)` |
| **电池电气** | `VBAT`, `IBAT`, `PBAT` (`flt `) | `WMI1.WMAA` → `\GBAI` |

## 编译与开关

```bash
python3 build.py
```

- 紧急禁用整个驱动：`-mbesmcoff`
- 锁定仅允许模式 `0`（禁用 `IMOK`）：`-mbesmc-no-imok`
- 调试日志 boot-arg：`-mbesmcdbg`
- 运行时 `sysctl` 接口：
  - `sysctl debug.mbesmc.power_mode`（`0`/`1`/`2`，非 root 可写，供 `MateBookSensors.app` 一键切换）
  - `sysctl -n debug.mbesmc.brief`（单行紧凑遥测，供菜单栏 UI 读取）
  - `sysctl -n debug.mbesmc.info`（完整 CPU / RAPL / PL1 / PERF_LIMIT / 风扇 / 9 路温度 / 电池三电芯遥测）
  - `sysctl -n debug.mbesmc.cstate`（只读：实时 Package `C2..C10` 增量/累计计数器、PCH `PWRM` LTR 与 PCI PM 状态）
  - `sysctl debug.mbesmc.mmio_pl1_mw`（root 调试：自定义 `MCHBAR + 0x59A0` PL1，5000..28000 mW）
  - `sysctl debug.mbesmc.ec_fwmd` / `debug.mbesmc.ec_turbo`（root 调试：EC 风扇/Turbo 档位）
- **推荐配套 boot-arg**：`cstates=0x14b`（在伪装桌面 `Cpuid1Data=0x0A0655` 时解锁 Alder Lake-U 原生 `C1/C1E/C6/C8/C10` MWAIT 状态，实测解锁 `Core C7` + `LLC flushed` + `Package C3/C6`，单屏静置功耗降至 `1.94~2.17 W`）。
