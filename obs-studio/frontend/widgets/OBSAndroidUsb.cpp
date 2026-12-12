/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidUsb.hpp"

#ifdef __ANDROID__

#include <obs.h> // obs_android_set_usb_host / struct obs_android_usb_device

#include <QByteArray>
#include <QJniEnvironment>
#include <QStringList>
#include <QJniObject>
#include "OBSAndroidPermissions.hpp"
#include <utility/AndroidJniContext.hpp>

#include <cstring>
#include <string>

/* Java 侧的桥类（frontend/cmake/android/java/com/obsproject/studio/ObsUsbHost.java）
 * 全是 public static 方法，所以只用 QJniObject::callStaticObjectMethod / callStaticMethod。 */
static const char kUsbHostClass[] = "com/obsproject/studio/ObsUsbHost";

static void JNICALL onUsbChanged(JNIEnv *, jclass, jint change)
{
	obs_android_usb_notify_change(static_cast<obs_android_usb_change>(change));
}

static QString jstringToQString(const QJniObject &s)
{
	if (!s.isValid())
		return QString();
	return s.toString();
}

static void copyField(char *dst, size_t dstLen, const QString &src)
{
	if (!dst || dstLen == 0)
		return;
	const QByteArray utf8 = src.toUtf8();
	const size_t cap = dstLen - 1;
	size_t n = (size_t)utf8.size() < cap ? (size_t)utf8.size() : cap;
	if (n < (size_t)utf8.size()) {
		/* Avoid splitting a multi-byte UTF-8 sequence at the truncation boundary. */
		while (n > 0 && ((unsigned char)utf8[n] & 0xC0) == 0x80)
			--n;
	}
	memcpy(dst, utf8.constData(), n);
	dst[n] = '\0';
}

/* --- obs_android_usb_host 回调：把 Java 的返回串拆成固定长结构体 ---------------- */

static int jbGetDevices(void *param, struct obs_android_usb_device *out, int max)
{
	(void)param;
	const QJniObject snap = QJniObject::callStaticObjectMethod(kUsbHostClass, "snapshot", "()Ljava/lang/String;");
	if (!snap.isValid())
		return -1;

	const QString joined = jstringToQString(snap);
	if (joined.isEmpty())
		return 0; // 没有设备是正常状态，不是错误

	const QStringList entries = joined.split(QLatin1Char(';'), Qt::SkipEmptyParts);
	int n = 0;
	for (const QString &e : entries) {
		if (n >= max)
			break;
		const QStringList f = e.split(QLatin1Char('|'));
		if (f.size() < 3)
			continue; // 协议被 Java 侧改坏了，宁可不给也不猜
		copyField(out[n].name, sizeof(out[n].name), f.at(0));
		copyField(out[n].label, sizeof(out[n].label), f.at(1));
		out[n].has_permission = f.at(2) == QLatin1String("1");
		out[n].is_video = f.size() >= 4 && f.at(3) == QLatin1String("1");
		n++;
	}
	return n;
}

static int launchUsbPermissionNow(const char *name)
{
	return QJniObject::callStaticMethod<jint>(kUsbHostClass, "requestPermission", "(Ljava/lang/String;)I",
						  QJniObject::fromString(QString::fromUtf8(name)).object<jstring>());
}

static int jbRequestPermission(void *param, const char *name)
{
	(void)param;
	if (!name || !*name)
		return -1;
	const std::string devName(name);
	const std::string key = std::string("usb:") + devName;
	if (obsAndroidPermissionsDeferUntilMainWindowReady(key.c_str(), [devName] {
		    const int r = launchUsbPermissionNow(devName.c_str());
		    blog(LOG_INFO, "OBSAndroidUsb[Android]: 主窗口就绪后派发延后的 USB 授权请求（设备=%s，返回值=%d）",
			 devName.c_str(), r);
	    })) {
		return 1;
	}
	return launchUsbPermissionNow(name);
}

static int jbOpenFd(void *param, const char *name)
{
	(void)param;
	return QJniObject::callStaticMethod<jint>(kUsbHostClass, "openFd", "(Ljava/lang/String;)I",
						  QJniObject::fromString(QString::fromUtf8(name)).object<jstring>());
}

static void jbCloseFd(void *param, int fd)
{
	(void)param;
	QJniObject::callStaticMethod<void>(kUsbHostClass, "closeFd", "(I)V", fd);
}

static obs_android_usb_presence jbGetPresence(void *, const char *name)
{
	const auto path = QJniObject::fromString(QString::fromUtf8(name));
	const jint presence = QJniObject::callStaticMethod<jint>(kUsbHostClass, "devicePresence", "(Ljava/lang/String;)I",
							     path.object<jstring>());
	switch (presence) {
	case OBS_ANDROID_USB_PRESENT:
	case OBS_ANDROID_USB_ABSENT:
		return static_cast<obs_android_usb_presence>(presence);
	default:
		return OBS_ANDROID_USB_UNKNOWN;
	}
}

/* 生命周期约定与相机总线（kCameraHost）相同：文件级 const、退出时不注销。四条腿里拿不到
 * Java 对象/类时全部按失败值返回（-1 / 空表），不会在拆链途中抛 JNI 异常 —— 这就是
 * 这张表可以不为退出专门注销的原因。 */
static const struct obs_android_usb_host kUsbHost = {
	nullptr,
	jbGetDevices,
	jbRequestPermission,
	jbOpenFd,
	jbCloseFd,
	jbGetPresence,
};

bool obsAndroidUsbRegisterBus(QString *detail)
{
	/* 与相机/屏幕总线同一个幂等形状：总线本身是覆盖写，重复注册没事，但"只接一次"用
	 * 这个 bool 兜住，日志也只打一遍。 */
	static bool s_bus_registered = false;
	if (s_bus_registered) {
		if (detail)
			*detail = QStringLiteral("USB 回调已注册");
		return true;
	}
	s_bus_registered = true;

	const QJniObject ctx = obsAndroidAppContext();
	if (!ctx.isValid()) {
		const QString line = QStringLiteral("USB 宿主接口初始化失败：无法获取 Android Context");
		if (detail)
			*detail = line;
		blog(LOG_WARNING, "OBSAndroidUsb[Android]: %s", line.toUtf8().constData());
		return false;
	}

	const jboolean ok = QJniObject::callStaticMethod<jboolean>(kUsbHostClass, "install",
								   "(Landroid/content/Context;)Z", ctx.object<jobject>());
	if (!ok) {
		const QString line = QStringLiteral("USB 初始化失败，ObsUsbHost.install() 返回 false");
		if (detail)
			*detail = line;
		blog(LOG_WARNING, "OBSAndroidUsb[Android]: %s", line.toUtf8().constData());
		return false;
	}

	obs_android_set_usb_host(&kUsbHost);
	QJniEnvironment env;
	jclass cls = env.findClass(kUsbHostClass);
	static const JNINativeMethod method = {"nativeOnUsbChanged", "(I)V", reinterpret_cast<void *>(onUsbChanged)};
	if (!cls || env->RegisterNatives(cls, &method, 1) != JNI_OK) {
		env.checkAndClearExceptions();
		blog(LOG_WARNING, "OBSAndroidUsb: USB events unavailable; capture sources will check device snapshots");
	}

	/* 现调探针（与屏幕总线注册处同一个思路）：这一轮还没有任何采集源来问，所以
	 * "native → libobs 总线 → JNI → Java snapshot 走得通"这件事只有靠这一发有一手证据。
	 * 打出 ready=1 且设备数 >=0 就说明总线指针对了、JNI 方法名签名对了、类真在 APK 里。 */
	struct obs_android_usb_device devs[8];
	const int n = obs_android_usb_enum_devices(devs, 8);
	QStringList lines;
	for (int i = 0; i < n; i++)
		lines << QStringLiteral("%1(%2 权限=%3)")
				 .arg(QString::fromUtf8(devs[i].label))
				 .arg(QString::fromUtf8(devs[i].name))
				 .arg(devs[i].has_permission ? QStringLiteral("有") : QStringLiteral("无"));
	const QString line = QStringLiteral("USB 设备回调已注册，ready=%1，枚举返回=%2%3")
				     .arg(obs_android_usb_ready() ? 1 : 0)
				     .arg(n)
				     .arg(lines.isEmpty() ? QStringLiteral("") : QStringLiteral("：") + lines.join(QStringLiteral("，")));
	if (detail)
		*detail = line;
	blog(n < 0 ? LOG_WARNING : LOG_INFO, "OBSAndroidUsb: %s", line.toUtf8().constData());
	return true;
}

#endif // __ANDROID__
