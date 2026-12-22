# MbeHotkeys (`v0.1.0`)

独立纯 IOKit 驱动（零 Lilu 依赖），负责 **Huawei MateBook E 2023 (`DRR-WXX`)** 的：
1. **平板机身物理按键**（`\_SB.HIDD` / `INTC1070` Intel 5 键阵列：`BTNL / BTNE / HDSM`，音量+ `0xC4/0xC5`、音量- `0xC6/0xC7`、电源/平板模式通知）；
2. **华为 EC WMI 热键**（`\_SB.WMI1` / `PNP0C14` `_UID=HWMI`，监听 `Notify(0xA0)` + `_WED(0xA0)`）；
3. **磁吸键盘背光控制**（`WMI1.WMAA` → `\GLIV` / `\SLIV`，`debug.mbehotkeys.kbd_bl` 0..3 档）；
4. **虚拟 `IOHIDDevice`**（输出标准 macOS Consumer Control 与键盘组合键事件）。

## 调试与开关
- 紧急禁用：`-mbehotkeysoff`
- 详细日志：`-mbehotkeysdbg`
- `sysctl -n debug.mbehotkeys.info`：查看 `HIDD` / `WMI1` 状态与最近 32 条实时按键事件码
- `sysctl -w debug.mbehotkeys.kbd_bl=0..3`：读取/调节键盘背光（免 sudo）
