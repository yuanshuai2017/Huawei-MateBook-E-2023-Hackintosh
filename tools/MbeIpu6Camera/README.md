# MateBook E 2023 Intel IPU6EP 摄像头用户态安装包

本目录包含 Huawei MateBook E 2023（DRR-WXX）原生双摄像头所需的全部用户态组件（独立开源源码仓：[yuanshuai2017/MbeIpu6Cam](https://github.com/yuanshuai2017/MbeIpu6Cam)）。

内核驱动 `MbeIpu6Cam.kext` 已内置在总仓库的 OpenCore EFI 中；进入 macOS 桌面后，运行一次本目录的一键安装脚本即可让 **Photo Booth、FaceTime、微信、QQ、Chrome、Safari、Zoom、OBS** 等所有应用原生调用前后双摄像头。

---

## 一键安装

在终端进入本目录并执行：

```bash
sudo bash install.sh
```

脚本会自动完成以下全部工作：
1. 安装低功耗守护进程 `mbeipu_camd`（Metal 2 核显 SoftISP，空闲仅 ~0.6 wakeups/s）与 Intel IPU6EP 固件到 `/Library/Application Support/MbeIpu6Cam/`；
2. 注册并启动系统级后台服务 `/Library/LaunchDaemons/org.matebooke.mbeipu.camd.plist`（开机自启）；
3. 安装 `/Applications/MbeIpu6Camera.app`（内嵌原生 `CMIOExtension` 系统相机扩展）并开启 `systemextensionsctl developer on`；
4. 自动拉起 `MbeIpu6Camera.app` 发起系统相机扩展激活。

**最后只需手动点一次允许**：
- 打开 **系统设置 → 通用 → 登录项与扩展 → 相机扩展**（旧版在 **隐私与安全性** 底部），打开 **MateBook E Camera** 开关即可。
- 批准后即可关掉 `MbeIpu6Camera.app`，以后所有软件直接原生调用 **MateBook E Front Camera（HI846）** 与 **MateBook E Rear Camera（S5K3L6）**，平时无需打开该 App。

---

## 一键卸载

```bash
sudo bash uninstall.sh
```

会自动停止并清理守护进程、LaunchDaemon、固件及 `/Applications/MbeIpu6Camera.app`（macOS 会随 App 移除自动卸载对应系统相机扩展）。

---

## 关于固件 `firmware/ipu6ep_fw.bin`

- **已随包内置，无需从 Windows 提取**：`firmware/ipu6ep_fw.bin`（466,944 B，SHA-256 `60105304e5b66a5a85aac7541b31dc71740240c6dc1a144036b4b72ef2fb1ba1`）直接来自 Linux 官方上游 [`linux-firmware`](https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git)（`intel/ipu/ipu6ep_fw.bin`），依据 Intel 官方二进制固件再分发许可（见 [firmware/LICENSE.intel-ipu6](firmware/LICENSE.intel-ipu6)）原样随包分发。
- 如需自行从上游重新下载校验，可执行一行命令：
  ```bash
  curl -L -o firmware/ipu6ep_fw.bin "https://git.kernel.org/pub/scm/linux/kernel/git/firmware/linux-firmware.git/plain/intel/ipu/ipu6ep_fw.bin" && shasum -a 256 firmware/ipu6ep_fw.bin
  ```

---

## 环境前提与快速核验

- **OpenCore 要求**：已加载 `MbeIpu6Cam.kext`、`DisableIoMapper = true`、`csr-active-config` 允许 `systemextensionsctl developer on`（例如 `03080000`），并具备 `AMFIAnchor`（用于本地自签名系统扩展）。
- **验证系统摄像头已注册**：
  ```bash
  systemextensionsctl list
  system_profiler SPCameraDataType
  ```
- **验证闲置 IPU0 自动进入 D3hot 省电**：
  ```bash
  sysctl -n debug.mbeipu.info
  ```
  闲置时应显示 `pm: state=D3 inD3=1 cmd=0x0000 pmcsr=0x000b`。
- **紧急关闭开关**：若排错需临时禁用内核驱动，可在 `boot-args` 中加入 `-mbeipuoff`（或仅禁用闲置 D3hot：`-mbeipu-no-d3`）。
