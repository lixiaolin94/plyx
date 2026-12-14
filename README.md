# PLyx (`org.plyx.runtime`)

![Version](https://img.shields.io/badge/version-v0.0.1--beta.1-orange)
![Hardware](https://img.shields.io/badge/hardware-PICO%20Space%20Pro%20ONLY-red)
![Platform](https://img.shields.io/badge/host%20OS-macOS%20%7C%20Windows%20%7C%20Linux-blue)
![License](https://img.shields.io/badge/license-MIT%20%2B%20Upstream%20OSS-brightgreen)

**专为 PICO Space Pro（骁龙 8 Elite Gen 5 / Adreno 840 / PICO OS 6）打造的《Half-Life: Alyx》ARM64 原生独立运行时（`v0.0.1-beta.1`）**——原创双进程宿主/平台架构结合上游开源图形与 XR 组件（Mesa Turnip、xrizer、gbe_fork、OpenXR Loader），无需 PC 串流，直接在头显本地以原生性能畅玩正版《Half-Life: Alyx》。

> [!IMPORTANT]
> **严格硬件支持范围：仅支持 PICO Space Pro（PICO OS 6）**  
> 本项目深度适配 PICO Space Pro 的 SM8850P / Adreno 840（18 MiB GMEM）、双目 Micro-OLED 眼动追踪与 PICO OS 6 OpenXR 运行时。**明确不支持其他任何 VR 头显**（包括 PICO 4 / 4 Ultra / Neo 系列、Meta Quest 系列等）。

> [!NOTE]
> **正版、版权与非官方免责声明**  
> PLyx 是独立开源社区项目，**与 Valve Corporation 或 PICO / ByteDance 无任何官方关联、背书或赞助**；*Half-Life: Alyx*、*Source 2* 与 *Steam* 为 Valve Corporation 的注册商标。  
> PLyx 仅提供开源运行时框架（见 [LICENSE](LICENSE) 与 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)），**本仓库与发行 APK 均不包含任何 Valve 版权游戏资源（贴图、模型、音频、地图、二进制或版权 Logo）**。使用前你必须拥有已购买《Half-Life: Alyx》（Steam AppID `546560`）的个人 Steam 账号，并通过官方工具自行下载正版 ARM64 资源。
> *关于 `gbe_fork`（LGPL-3.0）*：由于 Android / PICO OS 6 上不存在原生 ARM64 Steam 客户端，PLyx 使用开源离线 SteamAPI 桥接库 `gbe_fork` 仅用于向用户自备的正版离线资源提供本地单机接口与存档路径，项目明确不支持任何非正版来源。

## 目录（Table of Contents）

- [核心特性](#核心特性highlights)
- [快速上手（macOS / Windows / Linux 全平台教程）](#快速上手macos--windows--linux-全平台教程)
  - [前置准备：开启 PICO Space Pro 开发者模式与 ADB](#前置准备开启-pico-space-pro-开发者模式与-adb)
  - [第 1 步：安装 adb 与 DepotDownloader](#第-1-步安装-adb-与-depotdownloader)
  - [第 2 步：下载自己的正版 Steam ARM64 游戏资源](#第-2-步下载自己的正版-steam-arm64-游戏资源)
  - [第 3 步：推送游戏资源到头显 /sdcard/PLyx/game/](#第-3-步推送游戏资源到头显-sdcardplyxgame)
  - [第 4 步：安装 PLyx Beta APK 并授予运行权限](#第-4-步安装-plyx-beta-apk-并授予运行权限)
  - [第 5 步：手柄速查、画质微调与常见问题（FAQ）](#第-5-步手柄速查画质微调与常见问题faq)
- [系统架构与仓库导览](#系统架构与仓库导览)
- [从源码构建与开发](#从源码构建与开发)
- [演进路线图](#演进路线图)
- [参与贡献与致谢](#参与贡献与致谢)

---

## 核心特性（Highlights）

- **Adreno 840 眼动注视点渲染（ETFR）**：实时接入 PICO Space Pro 眼动追踪（`XR_EXT_eye_gaze_interaction`）与自研 Mesa Turnip 细粒度 GMEM 分块（`mode=4`, `t288`, `ignz=1`, LRZ 开启）及 `2×2` 外围着色率上限（`TU_FDM_MAX_FRAG_AREA=2`）；默认 **`64%` (`1656×1536` / 单眼) × `2× MSAA` @ `72 Hz`** + 硬件 `XR_FB_composition_layer_settings` (`sharpen_mode=normal`)，彻底消除外围 `4×4` 块状锯齿。
- **Mesa `ir3` NPC 眼部着色器越界修复**：自研补丁 [`02-ir3-ubo-indirect-robust-oob.patch`](runtime/turnip/patches/02-ir3-ubo-indirect-robust-oob.patch) 在 `ir3_nir_analyze_ubo_ranges.c` 中为无 `ACCESS_IN_BOUNDS` 保证的动态 UBO 访存保留硬件 `ldc` 越界保护，彻底修复近距离剧情中 NPC 眼球异常闪烁问题。
- **原创 Bionic OpenXR 宿主与低延迟 IPC**：极简双进程边界，单次 DMA-BUF / `AHardwareBuffer` 零拷贝合成与无锁 48 kHz 浮点音频环（ALSA → AAudio）；完整 `6DoF` 追踪 + `35 ms` 刚体手腕角速度估算（重力手套拉取与投掷精准顺手）、施密特迟滞防抖、长按 PICO Home 原生居中。
- **R3 武器轮盘与 PICO 手柄深度调优**：`xrizer` Active-Profile 隔离彻底消除 R3 武器轮盘跨配置串绑；启动器自动生成影子绑定将暂停键重映射至左手 `≡` 菜单键，左手 `Y` 键不再误触暂停。
- **精细化体验打磨**：Micro-OLED 纯黑零漏光 25 Hz 平滑呼吸加载页（程序化文字渲染，不内置版权贴图，自动跟随头显中/英文语言同步切换界面与字幕，进入 3D 后零 HUD 开销）；PICO OS 6 双层 3D 空间图标（原创矢量 `#813010` 锈红底色 + 银色 `λ` 前景 + SDF 深度贴图）。
- **外部存档零丢失保障**：所有游戏存档独立保存在外部目录 `/sdcard/PLyx/game/hlvr/save/`（本地保存，不通过 Steam 云同步），内置原子 SHA-256 校验迁移与防误删保护，升级或重装 APK 绝不丢档。

---

## 快速上手（macOS / Windows / Linux 全平台教程）

部署耗时参考：**下载 ~68 GB 游戏资源约 1–3 小时**（视宽带速率而定），**USB 3.0 推送至头显约 15–30 分钟**。支持 **macOS（Apple Silicon / Intel）、Windows（PowerShell x64 / ARM64）与 Linux（x64 / ARM64）** 任意电脑完成部署。

> **空间要求**：电脑本地需至少 **80 GB** 可用空间；PICO Space Pro 头显内部存储需至少 **75 GB** 可用空间（连上 ADB 后可用 `adb shell df -h /sdcard` 确认）。

### 前置准备：开启 PICO Space Pro 开发者模式与 ADB

1. 戴上 **PICO Space Pro**，进入 **设置 → 通用 → 关于本机**，连续点击 **软件版本号** 7 次开启 **开发者选项**。
2. 返回 **设置 → 开发者选项**，打开 **USB 调试**。
3. 使用一根 **USB 3.0 数据线** 将头显连接到电脑，戴上头显在弹窗中勾选「始终允许」并点击 **允许 USB 调试**。

> **无线 ADB 小技巧（传输完大文件后日常更新 APK 免插线）**：  
> 保持 USB 连接，执行 `adb tcpip 5555`，再用 `adb shell ip -f inet addr show wlan0` 查看头显局域网 IP；拔掉数据线后执行 `adb connect <头显IP>:5555` 即可无线连接（切回 USB 模式可执行 `adb usb`；请勿在公共 Wi-Fi 下开启无线调试）。*首次推送 68 GB 游戏资源强烈建议使用 USB 3.0 数据线。*

---

### 第 1 步：安装 `adb` 与 `DepotDownloader`

请根据你的电脑操作系统展开对应指令（已固定 `DepotDownloader_3.4.0` 官方发行包并自动识别 CPU 架构）：

<details open>
<summary><strong>macOS（Apple Silicon / Intel）</strong></summary>

```bash
# 1) 安装官方最新版 Android Platform Tools (adb)
brew install --cask android-platform-tools

# 2) 下载官方 DepotDownloader (自动识别 Apple Silicon arm64 / Intel x64)
mkdir -p ~/.local/bin
DD_ARCH=$([ "$(uname -m)" = "arm64" ] && echo "arm64" || echo "x64")
DD_TMP="$(mktemp -d)"
curl -fL "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-macos-${DD_ARCH}.zip" -o "$DD_TMP/dd.zip"
unzip -o "$DD_TMP/dd.zip" -d "$DD_TMP"
install -m 755 "$DD_TMP/DepotDownloader" ~/.local/bin/DepotDownloader
rm -rf "$DD_TMP"
export PATH="$HOME/.local/bin:$PATH"

# 验证安装成功
adb version
DepotDownloader --version
```

</details>

<details>
<summary><strong>Windows（PowerShell）</strong></summary>

打开 **Windows 终端 / PowerShell**（无需管理员权限）：

```powershell
# 1) 通过 winget 安装官方 adb（Android Platform Tools）
winget install --id Google.PlatformTools -e

# 2) 下载并解压官方 DepotDownloader（自动识别 x64 / ARM64）
$ddDir = "$env:USERPROFILE\Tools\DepotDownloader"
$ddArch = if ($env:PROCESSOR_ARCHITECTURE -eq "ARM64") { "arm64" } else { "x64" }
New-Item -ItemType Directory -Force -Path $ddDir | Out-Null
Invoke-WebRequest -UseBasicParsing `
  -Uri "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-windows-$ddArch.zip" `
  -OutFile "$ddDir\DepotDownloader.zip"
Expand-Archive -Path "$ddDir\DepotDownloader.zip" -DestinationPath $ddDir -Force

# 将工具目录临时加入当前 PowerShell PATH（若仍提示找不到 adb，请重新打开 PowerShell 窗口）
$env:PATH = "$ddDir;$env:LOCALAPPDATA\Microsoft\WinGet\Links;$env:PATH"

# 验证安装成功
adb version
DepotDownloader.exe --version
```

</details>

<details>
<summary><strong>Linux（x64 / ARM64）</strong></summary>

> **注意**：部分 Linux 发行版软件源自带的 `adb` 版本较旧（29.x），不支持 `--no-incremental`。下方直接安装 Google 官方最新 `platform-tools`（≥ 34.x）：

```bash
# 1) 安装基础解压工具（Ubuntu/Debian: sudo apt install -y curl unzip；Arch: sudo pacman -S --needed curl unzip）
#    并下载 Google 官方最新 platform-tools (adb >= 34.x)
mkdir -p ~/.local/bin ~/.local/share
PT_TMP="$(mktemp -d)"
curl -fL "https://dl.google.com/android/repository/platform-tools-latest-linux.zip" -o "$PT_TMP/pt.zip"
unzip -o "$PT_TMP/pt.zip" -d "$HOME/.local/share/"
rm -rf "$PT_TMP"

# 2) 下载官方 DepotDownloader (自动识别 x64 / arm64)
DD_ARCH=$([ "$(uname -m)" = "aarch64" ] && echo "arm64" || echo "x64")
DD_TMP="$(mktemp -d)"
curl -fL "https://github.com/SteamRE/DepotDownloader/releases/download/DepotDownloader_3.4.0/DepotDownloader-linux-${DD_ARCH}.zip" -o "$DD_TMP/dd.zip"
unzip -o "$DD_TMP/dd.zip" -d "$DD_TMP"
install -m 755 "$DD_TMP/DepotDownloader" ~/.local/bin/DepotDownloader
rm -rf "$DD_TMP"

# 加入当前终端 PATH（可写入 ~/.bashrc 或 ~/.zshrc 永久生效）
export PATH="$HOME/.local/share/platform-tools:$HOME/.local/bin:$PATH"

# 验证安装成功（adb 版本应 >= 34.x）
adb version
DepotDownloader --version
```

> **Linux USB 权限（如 `adb devices` 显示 `no permissions`）**：用 `lsusb` 查看 PICO 头显的 4 位十六进制厂商 ID（通常为 `2d40`），添加到 udev 规则后重新插拔即可：  
> `echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="2d40", MODE="0666", GROUP="plugdev"' | sudo tee /etc/udev/rules.d/51-android.rules && sudo udevadm control --reload-rules && sudo udevadm trigger`

</details>

---

### 第 2 步：下载自己的正版 Steam ARM64 游戏资源

Valve 官方为 Linux ARM64 独立发布了原生的《Half-Life: Alyx》Depot（AppID `546560`）。为确保与 `v0.0.1-beta.1` 完全兼容，下方命令固定了已实测验证的 **Manifest ID**（请先切换到**仓库目录之外**且拥有至少 **80 GB** 可用空间的目录执行）：

- **Depot `546561`**（Manifest `8549600223822564366`）：公共游戏资产（地图、VPK、音频、含简体中文 / 繁体中文 / 英文的完整语言与字幕资源，约 68 GB）
- **Depot `546564`**（Manifest `6315778923541000898`）：Linux ARM64 原生可执行文件与 Source 2 引擎库（`game/bin/linuxsteamrtarm64/`、`game/hlvr/bin/linuxsteamrtarm64/`）

执行后终端会提示输入你的 **Steam 密码** 与 **Steam Guard 验证码**（如需手机扫码登录，可在命令后追加 `-qr`；请勿在公共电脑上使用 `-remember-password`），文件将下载至 `./hlvr-arm64/game/`。

**macOS / Linux：**

```bash
# 请将 YOUR_STEAM_USER 替换为你的 Steam 账号名（不要保留尖括号），并在仓库目录之外执行
# 1) 下载公共游戏资源 Depot 546561（约 68 GB）
DepotDownloader -app 546560 -depot 546561 -manifest 8549600223822564366 \
  -username YOUR_STEAM_USER -remember-password -dir ./hlvr-arm64

# 2) 下载 Linux ARM64 引擎与二进制 Depot 546564
DepotDownloader -app 546560 -depot 546564 -manifest 6315778923541000898 \
  -username YOUR_STEAM_USER -remember-password -dir ./hlvr-arm64
```

**Windows（PowerShell）：**

```powershell
# 请将 YOUR_STEAM_USER 替换为你的 Steam 账号名（可把 .\hlvr-arm64 改为 D:\Games\hlvr-arm64 等大空间盘符）
# 1) 下载公共游戏资源 Depot 546561（约 68 GB）
DepotDownloader.exe -app 546560 -depot 546561 -manifest 8549600223822564366 `
  -username YOUR_STEAM_USER -remember-password -dir .\hlvr-arm64

# 2) 下载 Linux ARM64 引擎与二进制 Depot 546564
DepotDownloader.exe -app 546560 -depot 546564 -manifest 6315778923541000898 `
  -username YOUR_STEAM_USER -remember-password -dir .\hlvr-arm64
```

> **语言提示**：简中 / 繁中 / 英文界面与字幕已内置在公共 Depot `546561` 中。PLyx 启动时会自动读取 PICO 系统语言并匹配简体中文（`schinese`）、繁体中文（`tchinese`）或英文（`english`），无需手动修改配置文件。

---

### 第 3 步：推送游戏资源到头显 `/sdcard/PLyx/game/`

将 `./hlvr-arm64/game` 目录通过 **USB 3.0** 推送到头显 `/sdcard/PLyx/`（三平台统一推送至父目录 `/sdcard/PLyx/`，首次与覆盖推送均精确落盘至 `/sdcard/PLyx/game/`，不会多套一层目录）：

**macOS / Linux：**

```bash
# 确认头显已连接（状态应为 device）且 /sdcard 剩余空间 >= 75 GB
adb devices
adb shell df -h /sdcard

# 创建父目录并推送 game/ 至 /sdcard/PLyx/game/
adb shell mkdir -p /sdcard/PLyx
adb push ./hlvr-arm64/game /sdcard/PLyx/

# 验证核心文件就位
adb shell ls -la /sdcard/PLyx/game /sdcard/PLyx/game/hlvr/gameinfo.gi /sdcard/PLyx/game/bin/linuxsteamrtarm64/hlvr
```

**Windows（PowerShell）：**

```powershell
# 确认头显已连接（状态应为 device）且 /sdcard 剩余空间 >= 75 GB
adb devices
adb shell df -h /sdcard

# 创建父目录并推送 game\ 至 /sdcard/PLyx/game/
adb shell mkdir -p /sdcard/PLyx
adb push .\hlvr-arm64\game /sdcard/PLyx/

# 验证核心文件就位
adb shell ls -la /sdcard/PLyx/game /sdcard/PLyx/game/hlvr/gameinfo.gi /sdcard/PLyx/game/bin/linuxsteamrtarm64/hlvr
```

推送完成后，头显目录结构应为：

```text
/sdcard/PLyx/game/
├── bin/
│   └── linuxsteamrtarm64/       # ARM64 核心可执行文件 hlvr 与引擎库
├── core/                        # Source 2 核心资源与着色器
├── hlvr/
│   ├── bin/linuxsteamrtarm64/   # hlvr 游戏逻辑库
│   ├── gameinfo.gi              # 游戏清单文件（必须存在）
│   ├── pak01_*.vpk              # 游戏 VPK 资源包
│   └── save/                    # 独立外部存档目录（卸载/重装 APK 绝不丢失）
└── hlvr.sh
```

> **存档安全**：你的全部进度均保存在外部目录 `/sdcard/PLyx/game/hlvr/save/`。卸载、重装或升级 PLyx APK 都不会删除此目录，你可以随时用 `adb pull /sdcard/PLyx/game/hlvr/save ./my-alyx-saves` 备份存档。

---

### 第 4 步：安装 PLyx Beta APK 并授予运行权限

下载 Release 中的 **`PLyx-0.0.1-beta.1-release.apk`**（100% 开源、不含任何 Valve 专有二进制，`android:debuggable="false"`；首次启动时自动从你自己的 `/sdcard/PLyx/game/` 缓存 ARM64 引擎库）或使用本地自行编译的 `build/dist/PLyx-0.0.1-beta.1-release.apk`，在 **macOS / Windows PowerShell / Linux** 均可直接执行以下命令：

```bash
# 0) 确认游戏未在运行（无输出 = 安全可安装；若有 PID 输出，请先在头显中正常退出后再覆盖安装）
adb shell "pidof org.plyx.runtime hlvr || true"

# 1) 安装 APK（务必保留 --no-incremental，避免 adb 因同目录 .idsig 触发增量安装异常）
adb install -r --no-incremental PLyx-0.0.1-beta.1-release.apk

# 2) 一次性授予眼动追踪、手部追踪与外部存储访问权限（已在 PICO Space Pro / PICO OS 6 实测全部返回 0）
adb shell pm grant org.plyx.runtime com.picovr.permission.EYE_TRACKING
adb shell pm grant org.plyx.runtime com.picovr.permission.HAND_TRACKING
adb shell pm grant org.plyx.runtime android.permission.READ_EXTERNAL_STORAGE
adb shell pm grant org.plyx.runtime android.permission.WRITE_EXTERNAL_STORAGE
adb shell appops set org.plyx.runtime MANAGE_EXTERNAL_STORAGE allow
```

**启动游戏**：安装与授权完成后，戴上 PICO Space Pro，直接打开系统 **资源库**，即可在应用列表中看到带有 `#813010` 锈红双层 3D `λ` 立体图标的 **`PLyx`**，点击即可进入游戏！

---

### 第 5 步：手柄速查、画质微调与常见问题（FAQ）

#### 手柄核心键位速查（默认右手主武器）

完整 45 项动作映射与阈值细节请参阅 [docs/CONTROLLER_BINDINGS.md](docs/CONTROLLER_BINDINGS.md)：

| 操作 | PICO Space Pro 按键 | 说明 |
|---|---|---|
| **暂停 / 游戏主菜单** | **左手 `≡` 菜单键** | 已通过影子绑定映射至左手 `≡`（原左 `Y` 已解绑，彻底防误触） |
| **移动 / 瞬移** | **左手摇杆推动** | 全向支持含 45° 斜向；推住瞄准瞬移弧线、旋转定朝向、松开瞬移（游戏设置可切连续移动） |
| **蹲站 / 身高切换** | **左手摇杆按下（`L3`）** | 站立/蹲伏高度快速切换 |
| **副手道具交互** | **左手 `X` 键** | 副手医疗笔注射、手雷/Xen 手雷引信、激光开关 |
| **武器轮盘 / 快切** | **右手摇杆按住（`R3`）** | 垂直按住右摇杆弹出环形武器轮盘，手腕指向目标松开即可切换 |
| **开火 / 抓取 / 重力手套** | **左右扳机（Trigger） & 侧握（Grip）** | 右手扳机射击；任意手扳机或侧握抓取物体、锁定重力手套并轻甩手腕隔空拉取 |
| **退弹匣 / 折膛** | **右手 `A` 键** | 退下手枪/冲锋枪弹匣、折开霰弹枪膛、或主手医疗笔/手雷引信 |
| **上膛 / 滑套 / 次要火力** | **右手 `B` 键** | 释放滑套上膛、次要开火；**快速双击 `B`** 切换连发模式 |
| **重置朝向居中** | **长按右手 PICO Home 键** | 宿主原生检测重置，保持地面高度 `Y = 0` 不变 |

#### 可选画质参数微调（本地 Debug 构建）

PLyx 默认以 **`64%` (`1656×1536`) × `2× MSAA` + `2×2` 细腻外围 ETFR @ `72 Hz`** 运行。公开发行的 `PLyx-0.0.1-beta.1-release.apk` 以生产安全模式构建（`android:debuggable="false"`）；如需通过 `run-as org.plyx.runtime` 写入实验性覆盖参数，可使用 `./build.sh debug` 编译本地调试版 `PLyx-0.0.1-beta.1-debug.apk`（未来正式版将移至启动页设置入口）：

```bash
# 切换至 72% x 4x MSAA（注：提升中心分辨率与 MSAA 会增加 GPU 负载，此处将外围降为 4x4 换取帧率预算）
adb shell "run-as org.plyx.runtime sh -c 'printf 72 > files/render_percent; printf 4 > files/s5_msaa; printf 4 > files/s5_fdm_max_frag_area'"

# 一键恢复官方默认（64% x 2x MSAA + 2x2 细腻外围）
adb shell "run-as org.plyx.runtime rm -f files/render_percent files/s5_msaa files/s5_fdm_max_frag_area"
```

更多可选覆盖参数（`sharpen_mode`、`s5_fdm_max_tile_dim`、`s5_grip_pitch_deg` 等）详见 [docs/ADRENO840_NOTES.md](docs/ADRENO840_NOTES.md) 与 [docs/CONTROLLER_BINDINGS.md](docs/CONTROLLER_BINDINGS.md)。

#### 常见问题（Troubleshooting FAQ）

- **启动提示找不到资源 / 闪退**：运行 `adb shell ls /sdcard/PLyx/game/hlvr/gameinfo.gi`，确认没有多套一层 `/sdcard/PLyx/game/game/`，并重新执行第 4 步的 `pm grant` 与 `appops set ... MANAGE_EXTERNAL_STORAGE allow`。
- **眼动注视点未跟随视线**：确认已在 PICO 系统设置中完成眼动追踪校准，并执行了 `adb shell pm grant org.plyx.runtime com.picovr.permission.EYE_TRACKING`。
- **首次进入地图加载略慢**：首次运行会编译并缓存 Vulkan 着色器与管线缓存至应用私有目录，后续二次加载将显著提速。
- **在资源库找不到应用**：确认安装时使用了 `adb install -r --no-incremental` 且未报错；可运行 `adb shell pm path org.plyx.runtime` 确认包已安装，并在资源库翻页查找 **`PLyx`**。

---

## 系统架构与仓库导览

PLyx 将 Android Bionic 宿主与 ARM64 glibc 游戏进程洁净隔离在双进程 IPC 边界两侧（详尽设计见 [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)）：

```text
┌─────────────────── Host Process (Android / Bionic APK) ────────────────────┐
│ org.plyx.runtime/.PicoHostActivity ("PLyx") | #813010 3D Icon              │
│ Khronos OpenXR Loader + PICO Runtime | VkCompositor (1x DMA-BUF Blit)      │
│ XrSessionHost: Frame Loop, 6DoF Poses/Actions/Eye Gaze -> SHM              │
│ Pure-Black 25 Hz Breathing Loading HUD (zh/en, vector text) | Audio -> AAudio│
└────────▲────────── AF_UNIX (SCM_RIGHTS fd, sync_file) + SHM ───────────────┘
         │
┌────────┴───────── Guest Process (ARM64 glibc via ld-linux) ────────────────┐
│ 用户自备 Valve 正版未修改 hlvr + 70+ Source 2 引擎库（首次启动从 /sdcard 同步）│
│ runtime/steam:    libsteam_api.so    -> gbe_fork (离线单机 AppID 546560)    │
│ runtime/turnip:   libvulkan_freedreno -> 自研 Mesa Turnip (A840 ETFR + ir3)│
│ runtime/platform: libpico_exec.so    -> 静态 PIE seccomp/SIGSYS 加载器      │
│                   libpico_platform.so -> KGSL / SDL2 / 4-Worker 异步管线    │
│ android/audio:    libasound.so.2     -> 洁净自研 ALSA -> AAudio 共享内存桥   │
│ runtime/openvr:   xrizer vrclient.so -> OpenVR -> Remote OpenXR + 影子绑定  │
└────────────────────────────────────────────────────────────────────────────┘
```

### 顶层目录职责

| 目录 / 文件 | 职责说明 |
|---|---|
| `VERSION` | 统一版本真值源（`0.0.1-beta.1` / `versionCode=1`），开发迭代期间固定不变，仅在显式发版（如 `0.0.1-beta.2`）时递增 |
| `build.sh` | 顶层一键构建入口（`./build.sh release` / `./build.sh debug` / `./build.sh runtime`） |
| `android/` | Android Bionic 宿主 APK（`org.plyx.runtime`）、OpenXR 桥接、ALSA→AAudio 音频桥、`run_plyx.sh` 启动器、3D 空间图标、离线单测与打包契约校验 |
| `runtime/steam/` | 离线单机版 `gbe_fork`（`libsteam_api.so`，AppID `546560`）构建脚本与 ABI 校验器 |
| `runtime/turnip/` | 上游 Mesa Turnip（Adreno 840 ETFR / LRZ / `ir3` OOB UBO 修复）交叉编译模板、补丁与 ELF/ISA 校验器 |
| `runtime/platform/` | 洁净自研 `libpico_exec.so`（静态 PIE `SIGSYS` 启动器）与 `libpico_platform.so`（KGSL / SDL2 / 异步管线） |
| `runtime/openvr/` | `xrizer` OpenVR→Remote OpenXR 转换层（`vrclient.so`）IPC 后端补丁与槽位覆盖校验 |
| `tools/` | 机械仓库 Linter（`lint_repo.py` + `test_lint_repo.py`）、安全安装守护（`install_apk_safe.sh`）、资源库校验（`verify_device_launchpad.sh`）与 `tools/qa/` 离线 ELF/遥测审计及真机 QA 套件 |
| `docs/` | [系统架构](docs/ARCHITECTURE.md)、[源码构建指南](docs/BUILDING.md)、[手柄 45 项键位参考](docs/CONTROLLER_BINDINGS.md)、[Adreno 840 技术笔记](docs/ADRENO840_NOTES.md)、[P0–P5 路线图](docs/ROADMAP.md) |
| `.env.example` | 本地开发环境变量模板（复制为 gitignored `.env.local` 可选配置本地 `ADB_SERIAL` / SDK 路径；构建 Release APK 无需 `HLVR_ROOT`） |

---

## 从源码构建与开发

源码构建支持 **macOS 与 Linux**（Windows 开发者请使用 **WSL2**），**构建 Release APK 完全无需本地 Valve 游戏资产（无需 `HLVR_ROOT`）**。完整工具链要求（Android NDK r29、Build-Tools 35、JDK 21、Zig、Rust、Meson）、版本策略与离线校验门禁请参阅 **[docs/BUILDING.md](docs/BUILDING.md)**：

```bash
# 1) （可选）配置本地路径（gitignored，不影响仓库洁净）
cp .env.example .env.local

# 2) 运行 12 项机械 Linter 双态自检（离线，无需头显）
python3 tools/test_lint_repo.py

# 3) 一键构建 100% 开源无 Valve 二进制的 Release APK -> build/dist/PLyx-0.0.1-beta.1-release.apk
./build.sh release

# （可选）构建本地 Debug QA APK（android:debuggable="true"，支持 run-as 调试）
./build.sh debug
```

> **版本锁定策略**：根文件 [`VERSION`](VERSION) 在整个开发周期内固定锁定为 `0.0.1-beta.1`（`versionCode=1`），并与 `AndroidManifest.xml`、`build.gradle.kts` 及 `android/build_apk.sh` 受 Linter 强同步校验，仅在正式发版节点（如 `0.0.1-beta.2`）显式递增。
> **发布打包洁净检查**：导出源码压缩包或推送公共仓库前，请通过 `rsync --exclude-from=.gitignore` 导出至干净目录并对导出目录运行 `python3 tools/lint_repo.py`，确保不含 `.env.local`、`build/`、`third_party/`、游戏资产或签名密钥。
> **工程门禁与真机安全安装**：仓库工程规范与洁净度约束已机械化内嵌于 [tools/lint_repo.py](tools/lint_repo.py)（提交前确保 `python3 tools/test_lint_repo.py` 通过）；向 PICO Space Pro 安装 APK 请优先使用 [tools/install_apk_safe.sh](tools/install_apk_safe.sh)（自动检测游戏运行中禁止覆盖、校验存档 SHA-256 并验证资源库图标）。

---

## 演进路线图

完整硬件真值表与对抗式架构评审见 **[docs/ROADMAP.md](docs/ROADMAP.md)**：

- **P0（已随 `v0.0.1-beta.1` 落地）**：`64% × 2× MSAA + 2×2` 细腻外围 ETFR、Mesa `ir3` NPC 眼部 UBO 修复、纯黑 25 Hz 呼吸加载页、`#813010` 3D 空间图标；持续推进 Adreno 840 硬件 `mode=5` FDM 与 `0.00 ms` `REC709` 色彩扩展。
- **P1（90 Hz 流畅高刷档）**：参数化 `vr_target_fps`、帧等待超时与 `wake_lead_ms`，验证稳定的 `90 Hz` 配对重启预设。
- **P2（启动前极简设置入口 + 电量/加载守护）**：零游戏内按键劫持，在启动页角落提供低打扰 `⚙ 设置` 切换画质/刷新率预设 + 15% 低电预警 + 加载期 `BOOST` 提速。
- **P3（眼动辅助重力手套）**：副手专属 `<= 8°` 有界眼动磁性辅助抓取（`grip_pose`），绝不干扰主手瞄准。
- **P4（宽频线性马达精调）**：4 槽触觉环形队列 + PICO 原生 `XR_EXT_haptic_parametric`。
- **P5（实验性裸手手势沙盒）**：基于 `XR_EXT_hand_tracking` + `XR_EXT_hand_interaction` 的纯可选开关，拿起手柄自动切回。

---

## 参与贡献与致谢

欢迎针对 PICO Space Pro 的性能优化、驱动补丁、OpenXR 扩展适配与文档改进提交 PR。提交前请务必通过 `python3 tools/test_lint_repo.py` 与 `./build.sh release`。

### 许可证与致谢（License & Acknowledgements）

PLyx 原创宿主、平台与工具代码采用 **[MIT 许可证](LICENSE)** 开源；打包或依赖的上游开源组件（Mesa Turnip、xrizer、gbe_fork、Khronos OpenXR-SDK）保留其各自许可证与对应源码条款，详见 **[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)**。向所有上游开源项目与社区先驱致敬：

- **[xrizer](https://github.com/Supreeeme/xrizer)** — 开源 Rust OpenVR → OpenXR 转换层
- **[Mesa Turnip](https://gitlab.freedesktop.org/mesa/mesa)** — 面向 Qualcomm Adreno GPU 的开源 Vulkan 驱动
- **[gbe_fork](https://github.com/Detanup01/gbe_fork)** — 开源离线单机 SteamAPI 实现
- **[Khronos OpenXR-SDK](https://github.com/KhronosGroup/OpenXR-SDK)** — 开源 OpenXR Loader 与标准头文件
- **社区先驱项目** — 致敬包括 **Qualyx** 在内的早期探索者，率先验证了 Valve 原生 ARM64《Half-Life: Alyx》在独立骁龙 XR 一体机上直接运行的技术可行性
