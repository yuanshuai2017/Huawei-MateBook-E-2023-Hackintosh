# 内置数字双麦用户态组件（OhMyDSP + Intel SOF 固件）

本目录归档了 Huawei MateBook E 2023（Alder Lake-U `8086:51CC` cAVS 2.5）内置数字双麦（DMIC）所需的用户态组件，完全遵循上游 [itsyvintsyspider/OhMyDSP](https://github.com/itsyvintsyspider/OhMyDSP) 的标准安装方式（内核驱动 `OhMyDSP.kext v0.3.3-adl` 已内置在总仓库 `EFI/OC/Kexts/` 中）。

## 文件清单
- `sof-adl.ri`：Intel 官方签名 Alder Lake SOF 固件（来自 [thesofproject/sof-bin](https://github.com/thesofproject/sof-bin/releases) `v2026.09.2`）
- `LICENCE.Intel`：Intel SOF 固件官方再分发许可协议
- `dmic-p10.ipc`：PDM0 48 kHz 双麦拓扑文件
- `ohmydspd`：OhMyDSP 固件加载与状态守护进程
- `OhMyDSP.driver`：macOS CoreAudio HAL 插件

## 原版标准安装步骤

在终端进入 `tools/OhMyDSP_DMIC` 目录后，依次执行以下命令：

```bash
# 1. 复制 SOF 固件、拓扑与守护进程到 /Library/Application Support/OhMyDSP/
sudo mkdir -p "/Library/Application Support/OhMyDSP"
sudo cp sof-adl.ri LICENCE.Intel dmic-p10.ipc ohmydspd "/Library/Application Support/OhMyDSP/"
sudo chown root:wheel "/Library/Application Support/OhMyDSP/ohmydspd"
sudo chmod 755 "/Library/Application Support/OhMyDSP/ohmydspd"

# 2. 创建并加载系统级 LaunchDaemon
sudo tee /Library/LaunchDaemons/com.ohmydsp.daemon.plist >/dev/null <<'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>Label</key>
    <string>com.ohmydsp.daemon</string>
    <key>ProgramArguments</key>
    <array>
        <string>/Library/Application Support/OhMyDSP/ohmydspd</string>
    </array>
    <key>RunAtLoad</key>
    <true/>
    <key>KeepAlive</key>
    <true/>
</dict>
</plist>
EOF
sudo chown root:wheel /Library/LaunchDaemons/com.ohmydsp.daemon.plist
sudo chmod 644 /Library/LaunchDaemons/com.ohmydsp.daemon.plist
sudo launchctl bootstrap system /Library/LaunchDaemons/com.ohmydsp.daemon.plist

# 3. 安装 CoreAudio HAL 插件并重启音频服务
sudo cp -R OhMyDSP.driver /Library/Audio/Plug-Ins/HAL/
sudo killall coreaudiod
```

重启电脑进入桌面后等待约 15 秒，打开 **系统设置 → 声音 → 输入**，选择 **`Internal Microphone (DMIC)`** 即可正常录音。

## 卸载步骤

```bash
sudo launchctl bootout system/com.ohmydsp.daemon 2>/dev/null || true
sudo rm -f /Library/LaunchDaemons/com.ohmydsp.daemon.plist
sudo rm -rf "/Library/Application Support/OhMyDSP" /Library/Audio/Plug-Ins/HAL/OhMyDSP.driver
sudo killall coreaudiod
```

## 应急开关
如需临时禁用内置双麦驱动，可在 `config.plist` 的 `boot-args` 中加入 `-ohmydspoff`。
