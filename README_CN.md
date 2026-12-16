> ⚠️ **声明**：本文档由 AI 生成，未经人工审查。

<div align="center">

  <p align="center">
    <a href="https://obsproject.com" target="_blank" rel="noopener noreferrer">
      <img src="assets/obs-logo.png" width="60" height="60" alt="OBS Studio Logo" style="vertical-align: middle;" />
    </a>
    &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;
    <a href="https://www.android.com" target="_blank" rel="noopener noreferrer">
      <img src="assets/android-logo.svg" width="60" height="60" alt="Android Logo" style="vertical-align: middle;" />
    </a>
  </p>

  <h1>OBS for Android</h1>

  <p>
    <b>Android 平台直播推流与本地录制工具</b><br />
    <sub>基于 OBS Studio 33.0.3 · MediaCodec 零拷贝 · 进程内全格式封装（SRT/RIST/WHIP/HLS）· obs-websocket 与 Lua 脚本</sub>
  </p>

  <p>
    <a href="https://github.com/Keee7/OBS-for-Android/releases"><img src="https://img.shields.io/github/v/release/Keee7/OBS-for-Android?style=flat-square&color=2563EB&label=Release" alt="Release" /></a>
    <a href="https://github.com/Keee7/OBS-for-Android/actions/workflows/build-apk.yml"><img src="https://img.shields.io/github/actions/workflow/status/Keee7/OBS-for-Android/build-apk.yml?branch=main&style=flat-square&label=Build" alt="Build Status" /></a>
    <img src="https://img.shields.io/badge/Platform-Android%2010%2B%20(API%2029%2B)-3DDC84?style=flat-square&logo=android&logoColor=white" alt="Platform" />
    <img src="https://img.shields.io/badge/Arch-arm64--v8a-4F46E5?style=flat-square" alt="Architecture" />
    <img src="https://img.shields.io/badge/OBS%20Studio-v33.x-302E31?style=flat-square&logo=obsstudio&logoColor=white" alt="OBS Baseline" />
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-GPL--2.0--or--later-10B981?style=flat-square" alt="License" /></a>
  </p>

  <p>
    <a href="README.md"><b>English</b></a> &nbsp;•&nbsp;
    <a href="README_CN.md"><b>简体中文</b></a> &nbsp;•&nbsp;
    <a href="https://github.com/Keee7/OBS-for-Android/releases"><b>下载安装包</b></a>
  </p>

</div>

---

社区维护的 [OBS Studio](https://github.com/obsproject/obs-studio)（`v33` 基线）Android 移植版本，基于 [cunminF/OBS_for_Android](https://github.com/cunminF/OBS_for_Android) 构建。为 Android 手机与平板提供完整的场景合成、多源硬件采集、本地 Hybrid MP4/MOV 录制与直播推流工作流。

## 核心特色功能

### 视频管线、HDR 与编码

| 模块 | 能力摘要 |
| --- | --- |
| **MediaCodec 硬件编码** | 支持 H.264、HEVC（Android 13+ HDR 下支持 Main10）、AV1（推流与 Hybrid MP4）及 VP9（Hybrid MP4），采用零拷贝 Surface 输入，支持 `CBR` / `VBR` / `CQ`，默认开箱启用硬件编码。 |
| **进程内封装、重封装与多协议推流** | 内置 Android 进程内 FFmpeg 封装器，支持 `RTMP(S)`、`SRT`、`RIST`、`WHIP`（WebRTC）与 `HLS` 推流，支持 `Hybrid MP4/MOV`、`MKV`、`FLV`、`MP4`、`MOV`、`MPEG-TS` 与自定义 FFmpeg 录制、回放缓存及适配 SAF 的**录像重封装**。 |
| **全色彩范围与智能回退** | 支持按色彩空间与码率模式探测 `常规 (Limited)` / `扩展 (Full)` 色彩范围；硬件不支持时自动衔接 ByteBuffer YUV（`NV12` / `I420`）或软件编码器并映射码率参数。 |
| **软件与音频编码器** | 内置 `obs_x264`、`ffmpeg_x265`（`3.6`，8/10-bit）与 `ffmpeg_aom_av1`（`3.10.0`），音频支持 `FFmpeg AAC` 与 **FDK-AAC**（`libfdk_aac`）。 |
| **10-bit HDR 管线** | 支持 Rec. 2100 PQ/HLG 合成、`P010` 硬件编解码与 `I010` 软编路径，并在 Hybrid MP4 中保留完整 HDR 元数据。 |

### 采集、音频与媒体拉流

| 模块 | 能力摘要 |
| --- | --- |
| **屏幕与单应用采集** | MediaProjection 原生 `AImageReader` GPU 零拷贝采集（持续失败时自动回退 CPU），支持旋转/投影面重建期间保持系统内录不中断、Android 14+ 单应用窗口自适应、自定义分辨率/铺满与帧率（实时显示协商帧率）及系统触摸光标快捷控制（ADB/Shizuku 自动开关）。 |
| **WebView 浏览器源** | 基于系统 WebView 的 GPU 纹理采集（`AImageReader` RGBA + `AHardwareBuffer`），默认透明背景 CSS，支持桌面模式、网页/本地 HTML、自定义 CSS、场景生命周期控制、自定义帧率、六档 `window.obsstudio` 页面权限、触控/双指缩放/滚轮交互及 JNI 直推“通过 OBS 控制音频”。 |
| **USB 与相机采集** | 双后端 USB UVC 采集（内置原生 + Android 加固版 `libuvc 0.0.9`；支持 `YUYV`、`UYVY`、`NV12`、`P010`、`RGB24`、`BGR24`、**平面 YUV MJPEG 硬解**、**H.264/HEVC MediaCodec 硬件解码**、大载荷 Bulk 相机、低延迟帧平滑、自动匹配 UAC 音频与断流重连）、**内置 Camera2 GPU 零拷贝直通**（统一 Java `ObsCameraHost` 宿主、默认 1080p/30fps、高速会话、光学焦段标签与无中断实时变焦）与 Nikon Z 系列 PTP 实时取景。 |
| **NDI® 局域网收发（BYOR）** | 原生 NDI® 输入源（`NsdManager` 自动发现与手动 IP、支持 NDI\|HX 硬解）与主程序 NDI® 输出，支持应用内导入官方 Android `libndi.so`。 |
| **媒体、播放列表与网络拉流** | **媒体源**与**媒体播放列表**（支持 SAF 文件夹展开、随机播放、可见性行为与默认 MediaCodec 硬解）；支持文档 URI 与 `HTTP(S)`、`HLS`、`DASH`、`RTSP(S)`、`RTMP(S)`、`SRT`、`RIST`、`UDP`/`RTP`/`TCP` 流。 |
| **AAudio 音频输入** | 原生低延迟 AAudio 引擎，适配机身麦克风、有线耳机与 USB 声卡/采集卡伴音输入。 |

### Android 适配、快捷控制与自动化

| 模块 | 能力摘要 |
| --- | --- |
| **通知栏与悬浮窗快捷控制** | 支持前台服务通知栏快捷操作按钮与可选 `SYSTEM_ALERT_WINDOW` 全局悬浮球/展开胶囊（直播、录制、暂停/继续、保存回放、返回主界面），带闲置贴边、录屏低透明避让及后台非阻塞告警通知。 |
| **手机 / 平板自适应界面** | 基于 Qt `6.12` 的响应式布局（逻辑宽高 `< 952×552` 自动切换手机紧凑模式，大屏展开完整工作区），支持全面屏挖孔与系统手势安全区适配、自由拖拽合并标签页、**悬浮统计窗口**、分屏、自由小窗与软键盘输入。 |
| **外接 HDMI/DP 投影输出** | 支持通过 Android `Presentation` 向外接 HDMI/DP 显示器输出全屏投影（记忆显示器身份），并支持屏幕内窗口投影自由拖拽。 |
| **obs-websocket 与 Lua 脚本** | 内置 **obs-websocket** 远程控制、**LuaJIT / `obslua`** 脚本引擎（`工具 → 脚本`）与**自动场景切换器**。 |
| **局部脏区界面渲染** | Android RHI BackingStore 局部脏区合并上传配合快照化 `VolumeMeter` / `MediaControls` / `AbsoluteSlider` 局部重绘，降低空闲与高音量混音时的 UI 重绘开销。 |
| **共享存储录制与重封装** | 通过 MediaStore / SAF 文件描述符桥接，直接将录像与重封装成片写入 `Movies/OBS` 或 `Download/obs` 等公共目录。 |

## 界面预览

<div align="center">

<p><b>平板模式</b> — 完整多停靠栏工作区</p>

<img src="assets/screenshot-tablet.webp" alt="OBS for Android 平板横屏工作区预览" width="92%" />

<br /><br />

<p><b>手机横屏</b> — 自适应紧凑布局</p>

<img src="assets/screenshot-phone.webp" alt="OBS for Android 手机横屏紧凑界面预览" width="92%" />

</div>

## 运行环境

* **目标架构与系统**：`arm64-v8a`，Android 10+（API 29+），目标 API 35（编译 API 36）。
* **运行依赖**：浏览器源依赖 Android 系统 WebView；硬件编码档位与 10-bit HDR 渲染目标取决于设备 SoC 与 GPU 驱动能力。

## 快速上手

1. **安装应用**：从 [Releases](https://github.com/Keee7/OBS-for-Android/releases) 下载 APK 并执行 `adb install -r path/to/obs-android.apk`，或参考 [BUILDING.md](BUILDING.md) 自行编译。
2. **推荐初始配置**：
   * **视频**：`1920×1080` @ `60 FPS`，`SDR BT.709`（启用 10-bit HDR 时，在 **设置 → 高级 → 视频** 选择 `Rec. 2100 (PQ)` 或 `Rec. 2100 (HLG)`，配合 `P010` + `MediaCodec HEVC Main10` 或 `I010` + `x265` / `libaom`）。
   * **输出**：推流选择 `Android MediaCodec H.264`（`CBR`）；录像建议 `Hybrid MP4`，保存至共享存储目录（如 `/storage/emulated/0/Movies/OBS` 或 `Download/obs`）。
3. **添加来源**：
   * 按需添加 **屏幕采集（MediaProjection）**、**UVC 摄像头（Android USB）**、**内置摄像头（Camera2）**、**Nikon Webcam（Z 系列）** 或 **安卓浏览器**。
   * 拉取网络流时，添加 **媒体源** 并取消勾选 **本地文件**，填入 `HTTP(S)`、`HLS`、`DASH`、`RTSP`、`RTMP`、`SRT` 或 `RIST` 地址（必要时在 **FFmpeg 选项** 中传入如 `rtsp_transport=tcp`）。

<details>
<summary><b>可选：通过 ADB Logcat 验证硬件编码状态</b></summary>

```sh
adb logcat -v threadtime -d -s 'OBS-MediaCodec:*'
```

确认日志输出 `event=started hardware=true software=false input=Surface`、`event=first-packet headers=valid keyframe=1`，且 `event=summary` / `event=progress` 帧数与字节计数正常增长。

</details>

## 已知限制

* **HDR / 10-bit**：依赖 GPU 对 16-bit 归一化纹理与浮点渲染目标的支持；界面预览与 Android 屏幕采集仍按配置的 SDR 白电平以 SDR 混入场景，P010 USB 采集需采集卡硬件支持。
* **浏览器源**：支持单指触控滚动、双指缩放、右键点击与滚轮事件；跨域网页音频路由到 OBS 混音器需服务端支持 CORS。
* **推流服务**：Twitch / YouTube OAuth 快捷登录已禁用，请使用“自定义”或“WHIP”服务手动填写 `RTMP(S)`、`SRT`、`RIST`、`WHIP` 或 `HLS` 推流参数。

## 文档与开源许可

* **使用教程**：[docs/tutorial/README.md](docs/tutorial/README.md) — 安装权限、界面导览、音视频来源、推流录制、HDR/NDI 进阶与排查指南
* **构建指南**：[BUILDING.md](BUILDING.md) — GitHub Actions、Linux/WSL 与 Windows 构建说明
* **架构实现**：[IMPLEMENTATION_ANDROID.md](IMPLEMENTATION_ANDROID.md) — EGL/MediaCodec、MediaProjection、UVC、SAF 存储与 Qt 界面架构细节
* **参与贡献**：[CONTRIBUTING.md](CONTRIBUTING.md) — 问题反馈与贡献规范
* **开源声明**：[NOTICE.md](NOTICE.md) — 第三方依赖许可证与商标声明

本项目遵循 **GPL-2.0-or-later** 许可证（[LICENSE](LICENSE)），为社区维护的独立移植版本，与 OBS Project 无关。
