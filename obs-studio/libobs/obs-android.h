/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include "obs-defs.h"
#include "util/c99defs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Android MediaCodecInfo.CodecProfileLevel values. */
static inline int obs_android_hevc_main10_profile(bool pq)
{
	return pq ? 4096 : 2;
}

/* Android 无 root 的 USB / 音频设备通路。
 *
 * 约束：插件是纯 C 的 .so，只链 libobs，拿不到 Qt 也没有 JavaVM；而 USB 设备只能
 * 由 Java 侧 UsbManager 打开（openDevice → getFileDescriptor）才有 fd，音频输入清单
 * 只能由 Java 侧 AudioManager 读到（且 Android 10 起读输入设备属性要 RECORD_AUDIO）。
 * 所以中间需要一条总线：App 启动时把一组回调注册进 libobs，插件通过 libobs 调用它们。
 *
 * 为什么放在 libobs 而不是让插件自己反向找宿主：libobs 是插件唯一的公共依赖，
 * 由 libobs 转接在链接期就能解析，不依赖运行期符号查找。
 *
 * 线程约定：get_devices 可能在 libobs 的视频线程（源的 update/activate）或
 * UI 线程（obs_get_source_properties）上被调，实现方必须自己保证线程安全，并且
 * **不得阻塞等用户点授权弹窗** —— 那是异步的，见 obs_android_usb_request_permission()。
 */

#define OBS_ANDROID_USB_NAME_LEN 64
#define OBS_ANDROID_USB_LABEL_LEN 160

/** 一个 USB 设备的快照。字段全是值类型，为的是让回调把数据拷进调用者的缓冲，
 *  不用操心跨语言的对象生命周期。 */
struct obs_android_usb_device {
	/** UsbDevice.getDeviceName()，形如 /dev/bus/usb/001/002，也是 open 的键 */
	char name[OBS_ANDROID_USB_NAME_LEN];
	/** 给人看的名字，形如 "1d6b:0103 USB Camera（未授权）" */
	char label[OBS_ANDROID_USB_LABEL_LEN];
	/** UsbManager.hasPermission() */
	bool has_permission;
	/** 设备本身或任一接口为 USB_CLASS_VIDEO (0x0E)，用于 UVC 自动选设备时过滤非视频外设 */
	bool is_video;
};

enum obs_android_usb_presence {
	OBS_ANDROID_USB_UNKNOWN,
	OBS_ANDROID_USB_PRESENT,
	OBS_ANDROID_USB_ABSENT,
};

/** App（壳）注册进来的回调表。任何一项都可以是 NULL，libobs 的包装函数会按"失败"处理。 */
struct obs_android_usb_host {
	void *param;

	/** 填 out[0..max-1]，返回实际设备数（>=0），拿不到时返回 -1。 */
	int (*get_devices)(void *param, struct obs_android_usb_device *out, int max);

	/** 0=已经有权限，1=已弹出系统授权框（结果异步，之后重新 get_devices 看变化），-1=失败。 */
	int (*request_permission)(void *param, const char *name);

	/** UsbDeviceConnection.getFileDescriptor() 的结果；失败返回 -1（含用户拒授权）。 */
	int (*open_fd)(void *param, const char *name);

	/** 关掉 open_fd 拿到的连接。libusb 侧不需要它，但 fd 泄漏在 Android 上会占住设备。 */
	void (*close_fd)(void *param, int fd);
	enum obs_android_usb_presence (*get_presence)(void *param, const char *name);
};

/** App 启动时调用；传 NULL 可注销（壳在 obs_shutdown 之后、退出前调）。 */
EXPORT void obs_android_set_usb_host(const struct obs_android_usb_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有设备"和"根本没接线"。 */
EXPORT bool obs_android_usb_ready(void);

/** 包装函数：总线没注册时一律返回失败值，调用方不必每次判空。 */
EXPORT int obs_android_usb_enum_devices(struct obs_android_usb_device *out, int max);
EXPORT int obs_android_usb_request_permission(const char *name);
EXPORT int obs_android_usb_open(const char *name);
EXPORT void obs_android_usb_close(int fd);
EXPORT enum obs_android_usb_presence obs_android_usb_device_presence(const char *name);

/* A USB change signals each registered auto-reset event.
 * Remove the event before destroying it. Consumers still verify the snapshot. */
struct os_event_data;
EXPORT void obs_android_usb_add_change_event(struct os_event_data *event);
EXPORT void obs_android_usb_remove_change_event(struct os_event_data *event);

enum obs_android_usb_change {
	OBS_ANDROID_USB_TOPOLOGY_CHANGED,
	OBS_ANDROID_USB_PERMISSION_CHANGED,
	OBS_ANDROID_USB_LEASE_RETURNED,
	OBS_ANDROID_USB_CHANGE_COUNT,
};

struct obs_android_usb_revisions {
	uint64_t value[OBS_ANDROID_USB_CHANGE_COUNT];
};

EXPORT void obs_android_usb_notify_change(enum obs_android_usb_change change);
EXPORT struct obs_android_usb_revisions obs_android_usb_get_revisions(void);

/* ------------------------------------------------------------------------- */
/* Android 音频输入设备总线（与 USB 总线同构，但少两条腿）                  */
/* ------------------------------------------------------------------------- */

/* 为什么音频也要一条总线：AAudio 是纯 C 的 API，能"用哪台设备"只有一个 int deviceId，
 * 而**这个 id 只能从 Java 的 AudioDeviceInfo.getId() 拿**（AAudio 自己不枚举设备）。
 * 插件想要"下拉框里列出内置麦克风/耳机麦/USB 声卡"，就必须有人替它问 Framework。
 *
 * 与 USB 总线的两处差别，所以没有照抄回调表：
 *   1) 音频没有 fd —— AAudio 自己会 openDevice，桥只负责"给 id"；
 *   2) 音频没有按设备授权 —— RECORD_AUDIO 是一次性运行时权限，所以这里问的是
 *      "这个权限有没有"（Android 10 起没它就读不到输入设备的属性），
 *      而不是 USB 那种"对某台设备 requestPermission"。 */

#define OBS_ANDROID_AUDIO_PRODUCT_LEN 64
#define OBS_ANDROID_AUDIO_LABEL_LEN 160

/** 一台音频输入设备的快照。id 就是 AAudioStreamBuilder_setDeviceId() 要的 int。 */
struct obs_android_audio_device {
	/** AudioDeviceInfo.getId()，直接喂 AAudioStreamBuilder_setDeviceId()。
	 *  注意 0 在本工程里是"交给系统选"的哨兵值（AAudio 的 AAUDIO_UNSPECIFIED 也是 0），
	 *  而 Framework 并没有规定端口号不能是 0 —— 所以插件把 id<=0 的条目挡在下拉框外，
	 *  见 plugins/android-audio/aaudio-input.c 的 aaudio_properties。 */
	int32_t id;
	/** AudioDeviceInfo.getType()。AAudio.h 里 AAudio_DeviceType 的注释自述"values are
	 *  copied from JAVA SDK device types"，所以同一个数字两边通用。 */
	int32_t type;
	/** AudioDeviceInfo.isSource()：这台能不能采集（getDevices 已按 INPUTS 过滤，
	 *  留着是因为全双工设备会同时出现在两侧）。 */
	bool is_source;
	/** AudioDeviceInfo.isSink()：这台能不能作为音频监听输出。 */
	bool is_sink;
	/** AudioDeviceInfo.getProductName()：设备自己上报的字符串，宿主侧已滤掉分隔符 */
	char product[OBS_ANDROID_AUDIO_PRODUCT_LEN];
	/** 给人看的一行（类型名 + 产品名 + id），属性页直接当条目文本用 */
	char label[OBS_ANDROID_AUDIO_LABEL_LEN];
};

/** App（壳）注册进来的音频宿主回调表。任何一项都可以是 NULL，包装函数按"失败"处理。 */
struct obs_android_audio_host {
	void *param;

	/** 填 out[0..max-1]，返回实际设备数（>=0，0 是合法值），拿不到时返回 -1。 */
	int (*get_devices)(void *param, struct obs_android_audio_device *out, int max);

	/** RECORD_AUDIO 是否已授予。没授予时 get_devices 往往仍能返回条目但属性是空的，
	 *  所以这条要单独问，插件才能把"没权限"和"没设备"说成两句话。 */
	bool (*has_capture_permission)(void *param);

	/** 枚举音频输出设备（AudioManager.GET_DEVICES_OUTPUTS），用于音频监听选择目标设备。 */
	int (*get_output_devices)(void *param, struct obs_android_audio_device *out, int max);
	/** 匹配 USB 设备路径对应的音频输入 ID，无法确认时返回 -1。 */
	int (*find_usb_input)(void *param, const char *usb_device);
	/** 返回音频设备/路由变更版本号，未提供时返回 0。 */
	uint64_t (*get_route_revision)(void *param);
};

/** App 启动时调用；传 NULL 可注销。 */
EXPORT void obs_android_set_audio_host(const struct obs_android_audio_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有输入设备"和"根本没接线"。 */
EXPORT bool obs_android_audio_ready(void);

EXPORT int obs_android_audio_enum_devices(struct obs_android_audio_device *out, int max);
EXPORT int obs_android_audio_enum_output_devices(struct obs_android_audio_device *out, int max);
EXPORT int obs_android_audio_find_usb_input(const char *usb_device);
/** 总线未注册时也返回 false："问不到"不等于"有权限"，调用方先判 obs_android_audio_ready()。 */
EXPORT bool obs_android_audio_has_permission(void);

typedef void (*obs_android_audio_route_cb)(void *param);
EXPORT void obs_android_audio_notify_route_change(void);
EXPORT uint64_t obs_android_audio_route_revision(void);
EXPORT void obs_android_audio_add_route_callback(obs_android_audio_route_cb cb, void *param);
EXPORT void obs_android_audio_remove_route_callback(obs_android_audio_route_cb cb, void *param);

/* ------------------------------------------------------------------------- */
/* 内置摄像头（权限与前后台生命周期总线）                                      */
/* ------------------------------------------------------------------------- */

/* 为什么这条总线还保留在 libobs：
 *   1) CAMERA 运行时权限的查询/申请只能在前端 Activity 上做；
 *   2) 前后台切换（Qt ApplicationState）也只有前端看得见。
 * 至于 Camera2 的设备枚举、能力查询、会话启停与实时变焦，已由插件通过 libobs 提供
 * 的 JavaVM + AppContext 直接调用 Java ObsCameraHost 完成，不再经 libobs 转发。 */
struct obs_android_camera_host {
	void *param;

	/** CAMERA 运行时权限是否已授予。 */
	bool (*has_capture_permission)(void *param);

	/** 0=本来就有，1=已发起申请（结果异步，之后再问一次 has_capture_permission），
	 *  -1=失败，含"已被系统永久拒绝、再问也不会弹框"。 */
	int (*request_permission)(void *param);

	/** 此刻该不该**持有**相机设备 —— 与权限正交：权限是"能不能开"，这一格是"现在该不该占着"。
	 * **未注册/未填这一格时返回 true**（fail-open），与上面 has_capture_permission 的
	 * fail-closed 刻意相反。 */
	bool (*capture_allowed)(void *param);
};

/** App 启动时调用；传 NULL 可注销。 */
EXPORT void obs_android_set_camera_host(const struct obs_android_camera_host *host);

/** 总线是否已注册 —— 冒烟用它区分"没有相机"和"根本没接线"。 */
EXPORT bool obs_android_camera_ready(void);

/** 总线未注册时也返回 false："问不到"不等于"有权限"，调用方先判 obs_android_camera_ready()。 */
EXPORT bool obs_android_camera_has_permission(void);
EXPORT int obs_android_camera_request_permission(void);

/** 总线未注册、或没填 capture_allowed 时返回 true —— 见结构体里那段"后果不对称"的说明。 */
EXPORT bool obs_android_camera_capture_allowed(void);

/* ------------------------------------------------------------------------- */
/* Screen capture Activity entry points. Projection resources are owned by android-screen. */
struct obs_android_screen_host {
	void *param;
	/* 0 = already granted, 1 = request launched, -1 = failed. */
	int (*request_consent)(void *param);
	bool (*open_dev_settings)(void *param);
};

EXPORT void obs_android_set_screen_host(const struct obs_android_screen_host *host);
EXPORT bool obs_android_screen_ready(void);
EXPORT int obs_android_screen_request_consent(void);
EXPORT bool obs_android_screen_open_dev_settings(void);

/* File descriptors returned by this host transfer to libobs (fclose owns them). */
EXPORT void obs_android_set_storage_open(int (*open_document)(const char *, const char *));
EXPORT int obs_android_storage_open(const char *uri, const char *mode);
typedef void (*obs_android_storage_entry_cb)(const char *display_name, const char *uri, void *opaque);
EXPORT void obs_android_set_storage_list(bool (*list_dir)(const char *, obs_android_storage_entry_cb, void *));
EXPORT bool obs_android_storage_list(const char *uri, obs_android_storage_entry_cb cb, void *opaque);
/* create returns true with a NULL URI for ordinary filesystem directories.
 * Otherwise the caller owns the URI (bfree) and must publish or discard it. */
EXPORT void obs_android_set_replay_storage(bool (*create)(const char *, const char *, char **),
					   bool (*finish)(const char *, bool));
EXPORT bool obs_android_create_replay_document(const char *directory, const char *name, char **uri);
EXPORT bool obs_android_finish_replay_document(const char *uri, bool publish);
/* Android process VM & Application Context, set by the frontend before loading modules. */
EXPORT void obs_android_set_java_vm(void *vm);
EXPORT void *obs_android_get_java_vm(void);
EXPORT void obs_android_set_app_context(void *app_context);
EXPORT void *obs_android_get_app_context(void);

#ifdef __cplusplus
}
#endif
