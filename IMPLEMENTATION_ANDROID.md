# Android Port Architecture and Implementation / 平台移植与技术实现规范

[English](#english) | [简体中文](#简体中文)

---

<a name="english"></a>
## English

This document provides a technical overview of the architectural changes, hardware acceleration pipelines, and platform adaptations implemented in OBS for Android.

### 1. Hardware Video Acceleration Pipelines

#### 1.1 MediaCodec Hardware Encoding (`android-mediacodec`)
* **Direct Surface / GPU Texture Input**: libobs is extended with direct GPU texture encoding capabilities. Composited frames from the rendering pipeline are submitted directly to the MediaCodec input EGL Surface, avoiding per-frame CPU memory round-trips.
* **Shared EGL Context & Synchronization**: The encoder Surface uses an independent shared EGLContext with dual-direction GPU sync fences. Blocking `eglSwapBuffers` calls do not lock or stall the primary OBS rendering loop.
* **Rate Control & Quality Mapping**: Supports CBR, VBR, and CQ (Constant Quality) modes. Abstract quality presets (Automatic, Low, Medium, High) are dynamically mapped to the device component's complexity and quality ranges.
* **Session Lifetime & Robustness**: Implements generational session identifiers and protected state transitions to prevent obsolete asynchronous callbacks from interfering with newly initialized encoder instances.

#### 1.2 GPU Screen Capture (`android-screen`)
* **Native `AImageReader` GPU Pipeline & CPU Fallback**: `screen-capture.c` acquires `AHardwareBuffer` frames natively via `AImageReader (RGBA_8888)` and samples them as fenced `EGLImage` external textures (`gs_android_external_texture`), automatically falling back to CPU `AImageReader` readback (with unpremultiplied RGBA conversion) on sustained GPU capture failures.
* **Session Lifecycle & Direct JNI (`screen-jni.cpp` ↔ `ObsProjectionHost`)**: Complies with Android 14+ specifications by maintaining a single persistent `VirtualDisplay` instance per authorization. Screen rotations and resolution changes resize and rebind surfaces dynamically without re-prompting the user, while `ObsProjectionAudio` keeps system audio running continuously across surface rebuilds and drains callbacks before unload.
* **Automatic Alpha Preservation**: Integrates with Android 14+ `onCapturedContentResize` callbacks and preserves premultiplied alpha supplied by Android during transparent window compositing.

#### 1.3 WebView Browser Source (`android-browser`)
* **Unified `AImageReader` RGBA Pipeline**: Hosts Android System WebView inside an app-owned `VirtualDisplay` + `Presentation` (`PixelFormat.TRANSLUCENT`) backed by `AImageReader (RGBA_8888)` + `AHardwareBuffer` sampled via fenced `EGLImage` (`gs_android_external_texture`), preserving alpha transparency with zero CPU memory copying and desktop-aligned default CSS.
* **Direct JNI, Lifecycle & Page Permissions (`browser-jni.cpp` ↔ `ObsBrowserHost`)**: Pushes Web Audio/media PCM directly through JNI (preserving sample rates), supports Desktop Mode (Client Hints + `160 dpi` viewport), Fit Width, custom frame rate (`fps_custom`), scene lifecycle hooks (`shutdown`, `restart_when_active`), touch/pinch-to-zoom/right-click/wheel interaction, and all 6 OBS Browser page permission levels (`window.obsstudio` over HTTPS/loopback via `WebViewCompat.addWebMessageListener`).

#### 1.4 Camera2 GPU Zero-Copy & Unified Java Hosting (`android-camera`)
* **Unified Java Camera2 Bridge (`camera2-jni.cpp` ↔ `ObsCameraHost`)**: Replaces legacy NDK camera management with `ObsCameraHost`, isolating camera enumeration, executable mode tables, regular sessions, and constrained high-speed sessions per-camera on a dedicated Java `Handler` without linking `libcamera2ndk`.
* **GPU Passthrough, Defaults & Live Zoom**: Routes Camera2 frames from `AImageReader` through zero-copy GPU `EGLImage` passthrough by default (falling back to CPU YUV conversion when color overrides, deinterlacing, or async filters are active), defaults to `1920×1080` at fixed `30 fps` with compatible fallback, and exposes optical lens labels and uninterrupted live zoom ratio control.

#### 1.5 Shared Plugin Direct-JNI Architecture (`android-common/plugin-jni.hpp`)
* **Decoupled Plugin-to-Java Bridge**: Shared `android_jni::Env` and `GlobalClass` helpers allow `android-camera`, `android-screen`, `android-browser`, and `android-ndi` to talk directly to their Java hosts (`ObsCameraHost`, `ObsProjectionHost`, `ObsBrowserHost`, `ObsNdiHost`), leaving `libobs` (`obs-android.h`) focused strictly on runtime permission and foreground-state buses.

#### 1.6 OpenGL ES Rendering & 3D LUT Support (`libobs-opengl`)
* **GLES3 Volume Textures & Sync Safety**: Adds GLES3 `sampler3D` shader support (`obs_load_3d`) and BGRA volume-texture uploads with R/B channel swap for PNG LUTs, alongside Khronos-compliant `eglCreateSyncKHR` / fence fd lifecycle handling.

---

### 2. Media Streaming, Storage, and Ingestion

#### 2.1 Scoped Storage, In-Process FFmpeg Muxer & Remux
* **SAF & MediaStore Bridge**: Maps public paths (such as `Movies/OBS` and `Download/obs`) to seekable Android File Descriptors (FD) while preserving percent-encoded `content://` URIs.
* **In-Process FFmpeg Muxer (`android-inproc-mux`) & `obs-webrtc`**: Because Android sandboxing forbids spawning an external `obs-ffmpeg-mux` subprocess, muxing runs directly in-process—unlocking outbound `SRT`, `RIST`, `HLS`, and `WHIP` (WebRTC with system CA certs) alongside `MKV`, `FLV`, `MP4`, `MOV`, `MPEG-TS`, Custom FFmpeg output, Replay Buffer, and SAF-aware **Remux Recordings**.
* **Native Direct I/O & Capacity Probing**: Hybrid MP4/MOV writes directly into the granted FD in-place; POSIX `statvfs` is replaced with Android's `StatFs` enforcing a 50 MiB low-space safety floor.

#### 2.2 High-Speed UVC Ingestion
* **Dual-Backend & Decoupled Worker Threads**: Supports Built-in Native (`libusb`) and Android-hardened `libuvc 0.0.9` backends with pre-allocated ring buffer pools and zero-copy ownership handoffs.
* **Raw YUV, Planar MJPEG & H.264/HEVC Hardware Decode**: Assembles raw YUV (`YUYV` / `UYVY` / `NV12` / `P010`), decodes YCbCr/Gray MJPEG directly to planar YUV (with BGRA fallback), and hardware-decodes compressed UVC `H.264` / `HEVC` streams via `uvc-codec-dec` (MediaCodec).
* **Timestamp Smoother & Stall Watchdog**: Uses a critically damped 2nd-order PI batch timestamp smoother (`uvc-ts-smoother`) with a 2-frame latency budget (or opt-in unbuffered direct mode) plus an endpoint stall watchdog for automatic recovery.

---

### 3. Responsive Layout & Mobile UI Adaptations

#### 3.1 Responsive Landscape Engine (`OBSAndroidLayout`)
* **Breakpoint & Hysteresis**: Evaluates window geometry using Qt logical pixels (`952×552` breakpoint with a 48px hysteresis band). Smoothly transitions between a **compact landscape mode** (for smartphones, split-screen, and small floating windows) and a **spacious layout** (for tablets and large displays).
* **Space Optimization**: Compact mode adjusts list row heights from 48px to 32px and automatically collapses idle toolbars to maximize video canvas preview area.
* **Clamped Dialog Geometry & Edge-to-Edge Safe Insets (`fitLimit` & `ObsWindowInsetsHost`)**: Constrains properties dialogs to the visible window/screen intersection (hardened for nested layouts such as `obs-websocket`), enables `ExpandedClientAreaHint`, and computes safe insets covering system bars, cutouts, and rounded corners while excluding system gesture zones.

#### 3.2 Qt Window Coordinates, Startup Gating & IME Handling
* **Unified Window Geometry & Startup Gating**: Standardizes parent and preview coordinates using `getLocationInWindow`, and defers startup permission/projection/USB dialogs until the Qt main window surface is exposed (`OBSAndroidPermissionsAttachMainWindowReadyGate`).
* **Non-Blocking IME & Drag Dispatch (`qt-6.12.0-deadlock-protector.patch`)**: Filters redundant `showSoftInput` storms and replaces blocking `AndroidDeadlockProtector` + `BlockingQueuedConnection` calls in IME/drag/location QPA callbacks with bounded queued dispatch (paired with asynchronous drop dialogs in `OBSBasic` / `OBSRemux`) to prevent UI↔Qt deadlocks and `eglSurface()` `qFatal` aborts.

#### 3.3 External HDMI/DP Presentation, obs-websocket & Lua Scripting
* **External Display Presentation (`ObsPresentationHost`)**: Drives full-screen projectors directly on external HDMI/DP displays with saved display identity, while keeping draggable windowed projectors and Floating Stats above `OBSBasic` on activation.
* **Automation & Remote Control**: Bundles **obs-websocket**, **LuaJIT / `obslua`** (`libobs-scripting` + `libobslua` verified via APK `DT_NEEDED` checks), and the Android **Automatic Scene Switcher**.

#### 3.4 Notification Quick Actions, Floating Controls & Keep-Alive (`ObsForegroundService` / `ObsFloatingControlsHost`)
* **Background Event Loop & Watchdog**: Runs Qt's background event loop (`QT_BLOCK_EVENT_LOOPS_WHEN_SUSPENDED=0` / `android.app.background_running=true`) so foreground-service notification actions and floating controls execute immediately while OBS is backgrounded, routing background warnings to non-modal Android notifications instead of blocking Qt dialogs.
* **Dual-Window Floating Controls**: Uses separate fixed-size overlay windows for the `50dp` frosted bubble and expanded action pill (Stream, Record, Pause/Resume, Save Replay, Return to OBS, Collapse) to avoid SurfaceFlinger resize flicker, with idle edge-tucking (`0.38` low-profile opacity during screen capture on API ≤ 33, `0.66` on API 34+, or optional auto-hide).

---

### 4. Bundled Plugin Loading Chain

The order below is the real startup order; every step maps to code in this tree.

1. `scripts/android-plugin-bundle.py` — `generate` walks `assets/obs-plugins/*.so`, enforces the required set (`android-browser`, `android-mediacodec`, `android-capture`, `obs-ffmpeg`, `obs-outputs`, `obs-x264`), rejects anything that is not an AArch64 shared object, and writes one line per plugin. `verify` recomputes the same lines from a built APK and fails the build on mismatch.
2. `MANIFEST` — `assets/obs-plugins/MANIFEST`, one `<name>.so <sha256> <size>` line per bundled plugin. It is both the integrity contract and, through its own SHA-256, the on-disk name of the published bundle directory.
3. `AndroidRuntimeBootstrap` — `EnsureAndroidPluginBinaries()` runs in `OBSApp::loadAppModules()` before any module is loaded. It parses the MANIFEST (malformed, duplicate or empty entries are rejected). When a bundle must be extracted, each `.so` is streamed out with its SHA-256 and byte count checked against the MANIFEST, staged in `.staging-XXXXXX`, and published with a single `rename()` only after every file verified. **The reuse path has a narrower trust boundary:** an already published `bundled-plugins/<MANIFEST SHA-256>/` directory is accepted after checking only the `.complete` marker, that each entry is a regular non-symlink file, and that its size matches the MANIFEST. It is not re-hashed, so equal-length corruption or tampering in an existing directory can pass the reuse check; hashes are enforced only when extracting a new bundle.
4. `OBS_ANDROID_BUNDLED_PLUGIN_DIR` — the published `$OBS_ROOT_PATH/bundled-plugins/<MANIFEST SHA-256>` directory, exported after extraction under `.extract-lock`.
5. `PluginManager::loadAllPlugins` — `preLoad()` reads `modules.json` and applies the disabled list, then `obs_load_core_modules()` loads the core set from the bundle. The optional-plugin scan (`loadPlugins()`) runs only in the plugin manager's Full mode: `OBSApp::loadAppModules()` selects CoreOnly when safe mode or "disable third-party plugins" is active, and CoreOnly skips optional plugins entirely. In Full mode the bundle is scanned before `$OBS_ROOT_PATH/lib`, so a bundled plugin wins over a user-installed one with the same module name.
6. `obs_load_plugins` — libobs enumerates the directory (`find_modules_in_path` → `load_all_callback`), skips names that are already loaded, honours the disabled list, and records the failures that happen before init (open failure, incompatible version, unknown error) in `obs_module_failure_info`; the frontend logs those names and reports `PartialFailure` when the count is non-zero. A module that opens but then fails `obs_init_module()` is not counted there: it is registered as a disabled module flagged `OBS_MODULE_FAILED_TO_INITIALIZE`, so it never enters the failed-module list and does not by itself drive `PartialFailure`.

Kept behaviour: MANIFEST SHA-256 verification (extraction path only), atomic directory publication, the core/optional split (the CMake `OBS_MODULES_ENABLED` list becomes `obs_core_modules[]` and is loaded as core modules — never listed in the plugin manager, never user-disableable — while the remaining bundled modules are loaded as optional plugins that do appear there and honour the disabled state), the disabled state stored in `modules.json`, bundled-over-user precedence, and failure reporting that distinguishes counted pre-init failures from init failures flagged on disabled modules.

---

<a name="简体中文"></a>
## 简体中文

本文档系统阐述 OBS for Android 的核心架构改造、硬件加速管线以及 Android 平台关键特性的工程实现。

---

### 1. 硬件编解码与加速管线

#### 1.1 MediaCodec 硬件编码集成 (`android-mediacodec`)
* **Surface / GPU 纹理直连输入**：libobs 扩展了 GPU 纹理直连编码能力。渲染合成结果直接交由 EGL Surface 输入 MediaCodec 编码器，避免将完整图像逐帧回读至 CPU 内存再上传。
* **独立 EGL 共享上下文**：编码 Surface 采用独立的共享 EGLContext 和双向 GPU Fence 同步，耗时较长的 `eglSwapBuffers` 操作不阻塞主渲染合成线程。
* **码率与质量映射**：
  * 支持 CBR、VBR 和 CQ（恒定质量）模式；
  * 将界面中的“自动 / 低 / 中 / 高”质量档位动态映射到底层硬件报告的 complexity 与 quality 参数区间。
* **会话生命周期与鲁棒性**：
  * 采用代次识别（Session Generation）与状态保护锁，防止旧会话异步回调影响新创建的编码流程；
  * 编码停止时由最终活跃的输出通道统一下发 EOS，避免多路输出时过早关闭硬件编码器。

#### 1.2 GPU 屏幕采集 (`android-screen`)
* **原生 `AImageReader` GPU 管线与 CPU 回退**：`screen-capture.c` 直接通过 `AImageReader (RGBA_8888)` 获取 `AHardwareBuffer` 并经带 fence 同步的 `EGLImage`（`gs_android_external_texture`）接入 OBS 渲染管线；当 GPU 采集持续失败时自动切换至 CPU `AImageReader` 回读（含反预乘 RGBA 转换）。
* **生命周期与插件直连 JNI (`screen-jni.cpp` ↔ `ObsProjectionHost`)**：严格遵循 Android 14+ 规范，单次系统授权仅对应单个持久 `VirtualDisplay` 实例；屏幕旋转或分辨率变更时动态调整与重绑 Surface，不重复弹窗；`ObsProjectionAudio` 在投影面重建期间保持系统内录不断流，并在卸载前排空回调。
* **自动透明保留**：接入 Android 14+ `onCapturedContentResize` 回调，单应用窗口变化时自动匹配有效内容尺寸，并自动保留系统提供的预乘 Alpha 通道。

#### 1.3 WebView 浏览器源 (`android-browser`)
* **统一 `AImageReader` RGBA 管线**：在独立虚拟屏与 `Presentation`（`PixelFormat.TRANSLUCENT`）中托管系统 WebView，统一经 `AImageReader (RGBA_8888)` + `AHardwareBuffer` 和带 fence 同步的 `EGLImage` 采样，默认透明背景 CSS，零 CPU 内存拷贝即可保留完整透明通道。
* **插件直连 JNI、生命周期与页面权限 (`browser-jni.cpp` ↔ `ObsBrowserHost`)**：通过 JNI 直推网页音频（保留 Web Audio 原始采样率），支持桌面模式（Client Hints + 160 dpi 视口）、适应宽度、自定义帧率（`fps_custom`）、场景生命周期控制（`shutdown` / `restart_when_active`）、单指/双指缩放/右键/滚轮交互，以及基于 `WebViewCompat.addWebMessageListener` 的六档 `window.obsstudio` 页面权限。

#### 1.4 内置摄像头 GPU 零拷贝与统一 Java 宿主 (`android-camera`)
* **统一 Java Camera2 桥接 (`camera2-jni.cpp` ↔ `ObsCameraHost`)**：由 `ObsCameraHost` 统一负责相机枚举、可执行模式表查询、常规会话及受限高速会话调度，按相机隔离在专用 Java `Handler` 上，不再链接 `libcamera2ndk`。
* **GPU 直通、默认档位与实时变焦**：默认将 `AImageReader` 帧直通至 GPU 零拷贝 `EGLImage`（存在色彩覆盖、反交错、异步滤镜或设备不支持时自动回退 CPU 转换），默认首选 `1920×1080 @ 30 fps` 固定帧率并支持兼容回退，同时提供光学焦段标签与无中断实时变焦倍率调节。

#### 1.5 Android 插件共用 JNI 基础 (`android-common/plugin-jni.hpp`)
* **解耦插件直连架构**：通过共享 `android_jni::Env` 与 `GlobalClass` 工具，`android-camera`、`android-screen`、`android-browser` 与 `android-ndi` 均直接对接各自 Java 宿主（`ObsCameraHost`、`ObsProjectionHost`、`ObsBrowserHost`、`ObsNdiHost`），`libobs`（`obs-android.h`）仅保留权限与前后台状态总线。

#### 1.6 OpenGL ES 渲染与 3D LUT 支持 (`libobs-opengl`)
* **GLES3 体积纹理与同步安全**：补齐 GLES3 `sampler3D` 着色器支持（`obs_load_3d`）与 PNG LUT 的 BGRA R/B 通道交换上传，并按 Khronos 规范加固 `eglCreateSyncKHR` / fence 文件描述符生命周期管理。

---

### 2. 媒体流传输与存储适配

#### 2.1 存储、进程内 FFmpeg 封装器与重封装
* **SAF / MediaStore 桥接**：将公共文档路径（如 `Movies/OBS`、`Download/obs`）映射为系统可 seek 的文件描述符 (FD)，并完整保留 `content://` URI 的百分号编码。
* **进程内 FFmpeg 封装器 (`android-inproc-mux`) 与 `obs-webrtc`**：绕开 Android 沙箱禁止拉起 `obs-ffmpeg-mux` 子进程的限制，在进程内直接完成封装——支持 `SRT`、`RIST`、`HLS` 与 `WHIP`（WebRTC，接入系统 CA 证书）推流，以及 `MKV`、`FLV`、`MP4`、`MOV`、`MPEG-TS`、自定义 FFmpeg 录制、回放缓存和适配 SAF 的**录像重封装（Remux）**。
* **原生写入与容量检测**：Hybrid MP4/MOV 原地写入授权 FD；通过 `StatFs` 替代 `statvfs` 并设立 50 MiB 安全保护阈值。

#### 2.2 UVC 采集卡高速数据通道
* **双后端与双线程解耦**：支持内置原生（`libusb`）与 Android 加固版 `libuvc 0.0.9` 双后端，采用预分配环形缓冲池零拷贝交接所有权。
* **原生 YUV、平面 MJPEG 与 H.264/HEVC 硬解**：支持 `YUYV` / `UYVY` / `NV12` / `P010` 重组、YCbCr/灰度 MJPEG 直出平面 YUV（含 BGRA 回退）以及基于 MediaCodec 的 UVC `H.264` / `HEVC` 硬件解码（`uvc-codec-dec`）。
* **时间戳平滑与断流看门狗**：采用临界阻尼二阶 PI 批量帧时间戳平滑器（`uvc-ts-smoother`，默认 2 帧预算，可选低延迟直出）并内置端点卡死自动重连看门狗。

---

### 3. Qt 界面与移动端响应式布局

#### 3.1 手机与大屏横屏响应式布局 (`OBSAndroidLayout`)
* **逻辑像素断点与滞回保护**：
  * 基于 Qt 逻辑像素（而非绑定特定物理型号），当可用宽度 `< 952` 或高度 `< 552` 时自动进入**紧凑模式**；当窗口扩大至 `≥ 1000 × 600` 时恢复**宽松模式**；
  * 48px 滞回区间避免窗口微调与分屏缩放时的界面抖动。
* **手机横屏空间利用率优化**：
  * 紧凑模式下触控行高压缩为 32px，并自动折叠未选中状态的上下文工具栏，最大化视频画布预览面积。
* **弹窗边界约束与全面屏安全区 (`fitLimit` & `ObsWindowInsetsHost`)**：属性与设置对话框严格限制在窗口可视可用区内（加固 `obs-websocket` 等嵌套布局包裹）；主窗口启用 `ExpandedClientAreaHint`，计算覆盖状态栏、刘海挖孔与圆角的安全边距并排除系统手势区域。

#### 3.2 坐标几何、启动门控与输入法适配
* **统一坐标与启动门控**：统一采用 `getLocationInWindow` 对齐 Qt 界面与 Android 原生容器，并通过 `OBSAndroidPermissionsAttachMainWindowReadyGate` 将启动期系统权限、录屏与 USB 授权弹窗统一延后至主窗口表面就绪后放行。
* **非阻塞输入法与拖拽派发 (`qt-6.12.0-deadlock-protector.patch`)**：过滤多余 `showSoftInput` 请求，并将输入法/拖拽/位置 QPA 回调中的 `AndroidDeadlockProtector` + `BlockingQueuedConnection` 替换为有界队列派发（配合 `OBSBasic` / `OBSRemux` 异步拖放确认框），避免 UI↔Qt 互锁与 `eglSurface()` `qFatal` 闪退。

#### 3.3 外接 HDMI/DP 投影、obs-websocket 与 Lua 脚本
* **外接显示器投影 (`ObsPresentationHost`)**：通过 Android `Presentation` 直接驱动外接 HDMI/DP 显示器输出全屏投影并记忆显示器身份；窗口投影与独立悬浮统计窗口在主界面激活时保持置顶并支持拖拽。
* **远程控制与脚本自动化**：内置 **obs-websocket**、**LuaJIT / `obslua`**（`libobs-scripting` 与 `libobslua` 随包打包并通过 APK `DT_NEEDED` 校验）以及 Android **自动场景切换器**。

#### 3.4 通知栏快捷操作、悬浮窗与后台保活 (`ObsForegroundService` / `ObsFloatingControlsHost`)
* **后台事件循环与看门狗**：启用 Qt 后台事件循环（`QT_BLOCK_EVENT_LOOPS_WHEN_SUSPENDED=0` 与 `android.app.background_running=true`），使通知栏与悬浮窗快捷操作在后台即可立即响应，并将后台告警转为非模态系统通知避免阻塞。
* **双独立窗口悬浮控制**：悬浮球（`50dp` 磨砂球）与展开控制胶囊（直播/录制/暂停继续/保存回放/返回主界面/收起）采用双独立固定尺寸窗口，避免 SurfaceFlinger 缩放跳位，支持闲置吸边与录屏低透明避让（API ≤ 33 为 `0.38`，API 34+ 为 `0.66`，或按需勾选自动隐藏）。

---

### 4. 随包插件装载链

下面的顺序就是实际启动顺序，每一步都能在代码树里核对：

1. `scripts/android-plugin-bundle.py` —— `generate` 扫描 `assets/obs-plugins/*.so`，校验必需插件集合（`android-browser`、`android-mediacodec`、`android-capture`、`obs-ffmpeg`、`obs-outputs`、`obs-x264`），拒绝任何不是 AArch64 共享对象的文件，逐个插件写一行清单；`verify` 在构建出的 APK 上重算同样的行，不一致就让构建失败。
2. `MANIFEST` —— `assets/obs-plugins/MANIFEST`，每个随包插件一行 `<模块>.so <sha256> <字节数>`；它既是完整性契约，又通过自身 SHA-256 决定发布目录在磁盘上的名字。
3. `AndroidRuntimeBootstrap` —— `EnsureAndroidPluginBinaries()` 在 `OBSApp::loadAppModules()` 里、任何模块装载之前执行：解析 MANIFEST（格式错误、重复项、空清单一律拒绝）。**只有需要解包时**才逐文件流式校验 SHA-256 与字节数，先解到 `.staging-XXXXXX`，全部校验通过后才用一次 `rename()` 原子发布。**复用路径的信任边界更窄**：已发布的 `bundled-plugins/<MANIFEST 的 SHA-256>/` 目录只检查 `.complete` 标记、每项是否为非符号链接的普通文件、以及大小是否与 MANIFEST 一致，**不会重新计算哈希** —— 因此已有目录里等长的损坏或篡改能通过复用检查；哈希只在解包新 bundle 时强制。保留 MANIFEST 校验与原子目录发布：解包路径上残缺的 bundle 不会被发布，复用路径则以上述边界为准。
4. `OBS_ANDROID_BUNDLED_PLUGIN_DIR` —— 发布目录 `$OBS_ROOT_PATH/bundled-plugins/<MANIFEST 的 SHA-256>`，在 `.extract-lock` 保护下解包成功后导出到环境变量。
5. `PluginManager::loadAllPlugins` —— `preLoad()` 读取 `modules.json` 并落地禁用列表，`obs_load_core_modules()` 从 bundle 装载核心模块。可选插件扫描（`loadPlugins()`）只在插件管理器的 Full 模式下运行：`OBSApp::loadAppModules()` 在安全模式或「禁用第三方插件」时选择 CoreOnly，而 CoreOnly 完全跳过可选插件。Full 模式下随包目录先于 `$OBS_ROOT_PATH/lib` 扫描，因此同名模块随包优先于用户自装。
6. `obs_load_plugins` —— libobs 侧 `find_modules_in_path` → `load_all_callback` 遍历目录，跳过已装载的同名模块、遵守禁用列表，并把**初始化之前**的失败（打开失败、版本不兼容、未知错误）记进 `obs_module_failure_info`；前端逐条打日志，计数非零时返回 `PartialFailure`。能打开但 `obs_init_module()` 失败的模块**不计入**该结构：它会被登记为标记 `OBS_MODULE_FAILED_TO_INITIALIZE` 的禁用模块，因此不会进入失败模块清单，也不会单独触发 `PartialFailure`。

保留项：MANIFEST SHA-256 校验（只在解包路径执行）与原子目录发布、核心/可选分类（CMake 的 `OBS_MODULES_ENABLED` 会生成 `obs_core_modules[]`，按核心模块装载 —— 不进插件管理器、不受用户禁用配置影响；其余随包模块按可选插件装载，会出现在插件管理器里并遵守禁用状态）、`modules.json` 里的禁用状态、随包优先于用户插件、失败记录（`obs_module_failure_info` 只收初始化之前的失败，初始化失败改为禁用模块上的标记）。
