# OBS for Android × OBS-PT 移植说明

> **本文档由 AI 生成，未经人工审查。**

## 1. 基线与来源

| 角色 | 仓库 | 版本 | 说明 |
| --- | --- | --- | --- |
| 底版 | `Keee7/OBS-for-Android` | OBS Studio 33.0.3 | Android 原生移植，`obs-studio/` 为完整内嵌源码树 |
| 移植源 | `Sakyvo/OBS-PT` | OBS-PT 1.3.0，基于 OBS Studio **27.2.4** | Windows 桌面 Fork，面向 PotPvP 录制 |

两侧版本相差六个大版本（27.2.4 → 33.0.3），且目录结构不同（`UI/` 与 `frontend/`）。因此不以文件路径覆盖方式合并，改为按功能移植：仅提取 PT 的独立改动，重新适配到 33 的代码结构。

## 2. 逐项对照

| PT 中的能力 | 判定 | 说明 |
| --- | --- | --- |
| 增强 RTMP（HEVC/AV1 推流） | 不需移植 | 33 已含 `rtmp-hevc.c`、`obs-hevc.c`、`obs-av1.c`、`obs-nal.c` |
| 混合 MP4 录制 | 不需移植 | 33 已含 `hybrid_mp4` 容器与 `mp4-mux.c` |
| `array-serializer` 可 seek | 不需移植 | 33 上游实现已支持 |
| NVENC / AMD AMF（HEVC、AV1） | 不可移植 | 均为桌面显卡驱动接口，Android 编码由 MediaCodec 承担 |
| 虚拟摄像头 | 不可移植 | Windows 专有管线 |
| NSIS 安装器、更新器、扁平布局 | 不可移植 | Android 由 APK 与系统分发机制承担 |
| DShow 采集、窗口/进程音频、CheatBreakerZ 注入捕获 | 不可移植 | 依赖 Windows 窗口与进程 API |
| 界面设置页、托盘、欢迎向导 | 不可移植 | 33 的 `frontend/` 已重构为 `components/`、`settings/`、`widgets/` 分层，Android 另有布局策略 |
| 中文文案 | 弱 | PT 共改写 13 条，其中 9 条仅将“OBS Studio”替换为“OBS-PT”，无实质措辞优化，故不引入 |
| 录制停止看门狗 | **已移植** | 见 3.1 |
| 录制优先硬件 HEVC | **已移植** | 见 3.2 |
| 音频路由（`audio_mix_root` + 路由面板） | 暂缓 | 核心逻辑约 50 行，但配套面板为 1600 行 Qt 代码；Android 端已有音轨分配入口，需求待确认后再评估 |

## 3. 已移植内容

### 3.1 录制停止看门狗

来源：PT `UI/window-basic-main.cpp`（`fix: bound amd recording stop wait`）。

硬件编码器停止时可能无法排空队列，表现为界面长期停留在“正在停止录制”，只能杀进程。改动在 `RecordStopping()` 启动 30 秒单次定时器，超时且输出仍处于活动状态时调用 `StopRecording(true)` 强制停止；`RecordingStop()` 中取消定时器。

涉及文件：`obs-studio/frontend/widgets/OBSBasic_Recording.cpp`、`obs-studio/frontend/widgets/OBSBasic.hpp`。

### 3.2 录制优先硬件 HEVC

来源：PT 的编码器偏好（录制走硬件 HEVC，推流保留 H.264）。

`InitBasicConfigDefaults2()` 在 Android 分支增加判定：设备存在 `android_mediacodec_hevc` 且通过硬件 CBR 能力检查时，新建配置的录制编码器默认使用 HEVC；推流编码器维持 H.264，以保证平台兼容性。

该设置仅影响新建配置，已有配置不被改写。

涉及文件：`obs-studio/frontend/widgets/OBSBasic.cpp`。

## 4. 构建与验证

本仓库沿用 Keee7 的 GitHub Actions 工作流 `.github/workflows/build-apk.yml`：

- `pull_request` 事件使用仓库内 `scripts/signing/debug.keystore` 签名，产物可直接安装，用于验证。
- `workflow_dispatch` 勾选签名时需要四个 Secrets：`ANDROID_KEYSTORE_BASE64`、`ANDROID_KEYSTORE_PASSWORD`、`ANDROID_KEY_ALIAS`、`ANDROID_KEY_PASSWORD`；未配置时仅产出未签名 APK，不可安装。
- 单次构建超时上限由 90 分钟放宽至 240 分钟：本仓库无历史缓存，首次构建需从源码编译 FFmpeg 等第三方依赖，90 分钟不足以完成。缓存命中后的增量构建约 30 至 50 分钟。

本地编译需要 Linux 主机、Android NDK、Qt for Android 与 Android SDK，未在移动设备上验证。

## 5. 提交记录

| 提交 | 内容 |
| --- | --- |
| `chore: import Keee7/OBS-for-Android 33.0.3 as merge base` | 基线导入，未改动上游文件 |
| `feat(recording): force-stop watchdog when the stop handshake stalls` | 3.1 |
| `feat(output): prefer hardware HEVC for recording on Android` | 3.2 |
