> 本文档由 AI 生成，未经人工审查。

# OBS for Android（FCL 采集定制版）

本仓库基于 [Keee7/OBS-for-Android](https://github.com/Keee7/OBS-for-Android)（OBS Studio 33.0.3 的 Android 移植，其上游为 [cunminF/OBS_for_Android](https://github.com/cunminF/OBS_for_Android)），并移植了 [Sakyvo/OBS-PT](https://github.com/Sakyvo/OBS-PT) 的部分录制相关改动。主要新增「FCL 游戏源」，与配套的 [FCL-OBS 分支](https://github.com/Relyonovo/FoldCraftLauncher)配合，采集 Minecraft Java 版（由 FCL 启动）的游戏画面与系统音频。

- 应用包名：`com.obsproject.studio`
- 当前版本：0.3.1（versionCode 40）
- 支持架构：`arm64-v8a`
- 系统要求：Android 10（API 29）及以上

## 本分支改动

### FCL 游戏源

OBS 中新增视频与音频来源「FCL 游戏源」（模块 ID `android_fcl_capture`）。

- 帧来源：配套 FCL 分支在游戏渲染的 `eglSwapBuffers` 处取帧。
- 零拷贝路径：FCL 通过共享内存（`AHardwareBuffer` + mmap）与 Binder（`ContentProvider`，authority `com.obsproject.studio.fclcapture`）把帧句柄交给 OBS，并附带 GPU fence 同步。
- 控制与兜底通道：保留 TCP `127.0.0.1:39187`，用于 OBS 下发帧率、宽度上限等控制参数，并在零拷贝不可用时传输回读帧。
- 来源属性：
  - 采集帧率（FPS）：1–60，默认 30。
  - 采集分辨率上限（宽）：320–1920，默认 1280。
  - 采集系统音频：默认开启，首次使用会请求屏幕录制授权；仅采集 FCL 进程（uid）的播放音频。
  - 直采（实验）：默认开启，可省去一次全屏拷贝；颜色或方向异常时关闭。
  - 直采时垂直翻转：默认开启；方向异常时切换。
  - 状态：显示连接状态、采集分辨率、接收帧率与音频状态。

### 录制

- 移植 OBS-PT 的录制停止看门狗：硬件编码器停止握手超过 30 秒时强制结束录制。
- 移植 OBS-PT 的录制编码器偏好：新建设置在设备支持时优先选择硬件 HEVC，推流编码器仍为 H.264。

### MediaCodec 编码器

- 新增 `Input (experimental)` 选项：`Auto (Surface)`（默认）与 `CPU ByteBuffer (YUV)`。
- 新增 `H.264 profile` 选项：`Auto (encoder default)`、`Baseline`、`Main`、`High`。
- 部分设备上，H.264 硬件编码使用 Surface 输入会产生黑带或画面损坏；将 `Input (experimental)` 切换为 `CPU ByteBuffer (YUV)` 后可正常编码。该现象与码率模式和帧率无关。

### 界面

- Android 的 ☰ 菜单新增「关闭预览 / 开启预览」入口。关闭后仅停止预览绘制，编码与输出不受影响。

### 其余能力

屏幕与单应用采集、WebView 浏览器源、UVC 与 Camera2 采集、NDI、媒体源、obs-websocket、Lua 脚本、进程内封装与 SRT/RIST/WHIP/HLS 推流等能力沿用上游，详见 [Keee7/OBS-for-Android](https://github.com/Keee7/OBS-for-Android)。

## 配套软件

需同时安装配套的 [FoldCraftLauncher（FCL-OBS 分支）](https://github.com/Relyonovo/FoldCraftLauncher)。原版 FCL 不包含采集桥。

## 构建与安装

本仓库当前未发布 Release 资产，APK 通过 GitHub Actions 获取：

1. 打开 Actions → `Build Android APK` → `Run workflow` 手动触发。
2. 完成后在运行记录的 Artifacts 中下载 `obs-android-apk-<commit-sha>.zip`，解压后安装。

其它触发方式：推送 `v*` tag（构建、签名并创建 Release，需配置签名 Secrets）、主线提交信息包含 `[build-apk]` 且改动命中路径过滤、非草稿 PR、每周定时缓存预热。

签名规则：

- 未配置 `ANDROID_KEYSTORE_BASE64`、`ANDROID_KEYSTORE_PASSWORD`、`ANDROID_KEY_ALIAS`、`ANDROID_KEY_PASSWORD` 时，手动构建与 PR 构建使用仓库内 `scripts/signing/debug.keystore`（别名 `androiddebugkey`，口令 `android`）。
- tag 构建或手动勾选创建 Release 时必须配置上述 Secrets，否则构建失败。
- debug 签名与正式签名不同，不能互相覆盖安装。

本地构建参见 [BUILDING.md](BUILDING.md)。

## 使用

1. 安装本仓库的 OBS APK 与配套 FCL APK。
2. 在 FCL 中启动 Minecraft 并进入游戏。
3. 在 OBS 场景中添加来源「FCL 游戏源」。
4. 按需设置采集帧率与分辨率上限；需要 60 帧时，将「采集帧率（FPS）」设为 60。
5. 需要系统音频时，勾选「采集系统音频」并完成系统屏幕录制授权。
6. 查看来源属性中的「状态」，确认 FCL 已连接且正常收帧。

编码建议：

- 推流使用 `Android Hardware H.264`。若出现黑带或画面损坏，将 `Input (experimental)` 改为 `CPU ByteBuffer (YUV)`。
- 录制使用 `Android Hardware HEVC (H.265)` 或 `obs_x264`。

## 已知限制

- 「FCL 游戏源」仅与配套的 FCL 分支配合工作。
- 采集实现依赖 FCL 的 EGL 渲染桥；目前仅在 GL4ES（Krypton Wrapper）渲染路径下验证，其他渲染器（Vulkan、Zink 等）未验证。
- 系统音频复用 OBS 的 MediaProjection 授权，且仅采集 FCL 进程音频；与屏幕采集源共用 MediaProjection 时可能无法同时工作。
- 硬件编码行为取决于设备 SoC 与驱动；H.264 Surface 输入的画面损坏问题可通过 CPU ByteBuffer 输入规避。
- debug 签名包与正式签名包不能互相覆盖安装；卸载会清除应用数据，升级前请先备份配置。

## 文档与许可

- 构建说明：[BUILDING.md](BUILDING.md)
- 架构与实现：[IMPLEMENTATION_ANDROID.md](IMPLEMENTATION_ANDROID.md)
- OBS-PT 移植说明：[MERGE_NOTES.md](MERGE_NOTES.md)
- 使用教程：[docs/tutorial/README.md](docs/tutorial/README.md)
- 上游项目：Keee7/OBS-for-Android、cunminF/OBS_for_Android、Sakyvo/OBS-PT、OBS Studio
- 许可证：GPL-2.0-or-later，见 [LICENSE](LICENSE) 与 [NOTICE.md](NOTICE.md)。本项目为独立移植版本，与 OBS Project 无关联。
