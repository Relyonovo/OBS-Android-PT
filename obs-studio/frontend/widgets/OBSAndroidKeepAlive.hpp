/* SPDX-License-Identifier: GPL-2.0-or-later */
// 3-5（plan.md §五）：把"OBS 有没有输出在跑"翻译成 Android 前台服务的起停。
// 与 OBSAndroidDisplay 同一类宿主桥，方向相反：那个是把 Surface 递给 obs_display，
// 这个是把 Qt 侧的 Streaming/Recording 信号递给 Java 的 Service。
#pragma once

#include <QString>
#include <functional>

enum ObsAndroidNotifActionFlags : int {
	OBS_ANDROID_NOTIF_FLAG_STREAMING = 1 << 0,
	OBS_ANDROID_NOTIF_FLAG_RECORDING = 1 << 1,
	OBS_ANDROID_NOTIF_FLAG_RECORDING_PAUSED = 1 << 2,
	OBS_ANDROID_NOTIF_FLAG_RECORDING_PAUSEABLE = 1 << 3,
	OBS_ANDROID_NOTIF_FLAG_REPLAY_ACTIVE = 1 << 4,
};

enum ObsAndroidNotifAction : int {
	OBS_ANDROID_NOTIF_ACTION_START_STREAM = 1,
	OBS_ANDROID_NOTIF_ACTION_STOP_STREAM = 2,
	OBS_ANDROID_NOTIF_ACTION_START_RECORD = 3,
	OBS_ANDROID_NOTIF_ACTION_STOP_RECORD = 4,
	OBS_ANDROID_NOTIF_ACTION_PAUSE_RECORD = 5,
	OBS_ANDROID_NOTIF_ACTION_RESUME_RECORD = 6,
	OBS_ANDROID_NOTIF_ACTION_SAVE_REPLAY = 7,
};

// 同步当前 OBS 语言到 Java 前台保活服务与悬浮窗宿主，使文案与 OBS 界面语言保持一致。
void obsAndroidKeepAliveSetLocale(const char *locale);

// 控制通知栏是否展示快捷操作按钮。
void obsAndroidKeepAliveSetQuickActionsEnabled(bool enabled);

// 同步 QtActivity 前后台状态给 Java 侧，避免应用已在前台时重复 startActivity 触发无谓重入。
void obsAndroidKeepAliveSetAppForeground(bool active);

// 注册通知栏/悬浮窗快捷操作回调（Java 主线程触发，调用方负责投递回 Qt GUI 线程）。
bool obsAndroidKeepAliveRegisterActions(std::function<void(int)> handler);

// running=true → 起前台服务（state 进通知栏文案，如 "streaming"/"recording"/"streaming+recording"）；
// running=false → 停。幂等：重复 true 仅在文案或快捷操作状态位变化时刷通知，重复 false 不再惊动 Java。
// 返回是否让 Java 侧接受了这次请求，同时报告是否有活跃的相机或麦克风源。
bool obsAndroidKeepAliveSetRunning(bool running, const char *state, bool &captureActive, int actionFlags = 0);
void obsAndroidKeepAliveShutdown();

// 一行状态快照（起停请求数 / running / wakelock / 最后一次错误），给日志与冒烟用。
QString obsAndroidKeepAliveStatus();

// 根据设置与当前推流/录制/回放缓存/屏幕采集状态控制 Activity 的 FLAG_KEEP_SCREEN_ON。
void obsAndroidKeepAliveSetScreenOn(bool enabled, bool outputActive, bool reapply = false);

// 悬浮窗快捷控制（Issue #53）：权限查询/申请、状态同步与退出清理。
bool obsAndroidFloatingControlsSupportsSingleAppCapture();
bool obsAndroidFloatingControlsCanDraw();
void obsAndroidFloatingControlsRequestPermission();
void obsAndroidFloatingControlsSync(bool enabled, bool hideOnScreenCapture, int actionFlags);
void obsAndroidFloatingControlsShutdown();
