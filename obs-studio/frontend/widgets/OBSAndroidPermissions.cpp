/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPermissions.hpp"

#ifdef __ANDROID__

#include <QJniEnvironment>
#include <QJniObject>
#include <utility/AndroidJniContext.hpp>

/* 第三条腿要的东西：<QGuiApplication> 给 applicationState / applicationStateChanged
 * （Qt 6 把它们从 QCoreApplication 搬到了 QGuiApplication），<QObject> 给 QObject::connect
 * （两处坑写在下面那次 connect 的注释里），<atomic> 给那个跨线程布尔。 */
#include <QEvent>
#include <QGuiApplication>
#include <QObject>
#include <QPointer>
#include <QTimer>
#include <QWidget>
#include <QWindow>

#include <atomic>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <obs.hpp>

/* Java 侧宿主（frontend/cmake/android/java/com/obsproject/studio/ObsPermissionHost.java） */
static const char kPermissionClass[] = "com/obsproject/studio/ObsPermissionHost";

static QString callDescribe(const QJniObject &ctx)
{
	const QJniObject s = QJniObject::callStaticObjectMethod(kPermissionClass, "describe",
								"(Landroid/content/Context;)Ljava/lang/String;",
								ctx.object<jobject>());
	return s.isValid() ? s.toString() : QStringLiteral("无法调用 describe（目标类可能未打入 APK）");
}

bool obsAndroidPermissionsRequestStartup(QString *detail)
{
	const QJniObject act = obsAndroidActivity();
	if (!act.isValid()) {
		const QString line = QStringLiteral("无法发起权限申请：获取 QtNative.activity() 失败");
		if (detail)
			*detail = line;
		blog(LOG_WARNING, "OBSAndroidPermissions[Android]: %s", line.toUtf8().constData());
		return false;
	}

	const jboolean posted = QJniObject::callStaticMethod<jboolean>(kPermissionClass, "requestStartup",
								       "(Landroid/app/Activity;)Z",
								       act.object<jobject>()) != 0;
	/* describe 里的"待申请/动作"才是这次到底弹了框还是本来就全有的判据；posted 只表示没拿到 Activity。 */
	const QString line = QStringLiteral("requestStartup=%1 %2")
				     .arg(posted ? QStringLiteral("true") : QStringLiteral("false"))
				     .arg(callDescribe(act));
	if (detail)
		*detail = line;
	blog(posted ? LOG_INFO : LOG_WARNING, "OBSAndroidPermissions[Android]: %s", line.toUtf8().constData());
	return posted;
}

QString obsAndroidPermissionsStatus()
{
	return callDescribe(obsAndroidActivity());
}

/* 相机权限总线（libobs ↔ ObsPermissionHost） */

/* 为什么这一格必须由前端来填：插件 .so 只链 libobs、没有 JavaVM，而 CAMERA 授予态只有 Java 的
 * Context 问得到（Camera2 NDK 里没有 checkSelfPermission）。总线本体在 libobs/obs-android.h，
 * 前端在这里把两条腿接上。
 *
 * 两条腿都把 Activity 当 Context 传：checkSelfPermission 是 Context 的方法，用 Activity 调合法；
 * 而 requestCamera 里的 requestPermissions/runOnUiThread 只能在 Activity 上有，所以不能退到
 * appContext()。拿不到 Activity 时两处都按失败走（Java 侧 ctx/act 判空 → false / -1），
 * 不会抛 JNI 异常 —— 这也是这张表可以是文件级 const、退出时不忙着注销的原因。 */
static bool cameraHasPermission(void *param)
{
	(void)param;
	const QJniObject act = obsAndroidActivity();
	return QJniObject::callStaticMethod<jboolean>(kPermissionClass, "hasCameraPermission",
						      "(Landroid/content/Context;)Z",
						      act.object<jobject>()) != 0;
}

static int cameraRequestPermission(void *param)
{
	(void)param;
	const QJniObject act = obsAndroidActivity();
	return (int)QJniObject::callStaticMethod<jint>(kPermissionClass, "requestCamera",
						       "(Landroid/app/Activity;)I",
						       act.object<jobject>());
}

/* 前后台 → "此刻该不该占着相机" */

/* 为什么这一格也要前端来填（跟权限那两条不是一个理由）：Camera2 的 Activity 生命周期只有
 * Java/Qt 那侧看得见 —— 插件是纯 C、没有 Activity 回调，而 Android 的政策是"你的窗口停了
 * 就该把相机放下"，不放的代价是下次进应用直接 ACAMERA_ERROR_CAMERA_IN_USE。
 *
 * 为什么**缓存**而不是一问就去读 applicationState()：这条腿是在**视频线程**上被 camera2_video_tick
 * 读的，而 QGuiApplication::applicationState() 属于平台插件的 GUI 线程状态。
 * 所以只在 UI 线程收到 applicationStateChanged 时写一次这个原子量，别的线程只读。 */
static std::atomic<bool> g_captureAllowed{true};

static bool cameraCaptureAllowed(void *param)
{
	(void)param;
	return g_captureAllowed.load();
}

/* 交还的判据是"面停了" = Hidden/Suspended（Android 的 onStop），**不含 Inactive**（onPause 那一格）。
 * 只按"Active 才算持有"会漏掉一种情况：Qt 可能连发 state=4 → 2 后停在 2，而应用仍在前台，
 * 这时相机被交还、g_captureAllowed 再没翻回 true，用户看到的是一个不报错的黑源。
 * 换成现在的判据后：HOME → 2 然后 0（交还照旧发生）；对话框/下拉栏/重启意图抢焦点 → 停在 2
 * （画面不断）；回前台 → 4（重开）。
 *
 * 单独提成一个函数、不写两遍：下面冷启动起头那一处也用它，判据只有一份。 */
static bool stateAllowsCapture(Qt::ApplicationState state)
{
	return (state == Qt::ApplicationActive || state == Qt::ApplicationInactive);
}

static void onAndroidApplicationChanged(Qt::ApplicationState state)
{
	const bool allowed = stateAllowsCapture(state);
	const bool was = g_captureAllowed.exchange(allowed);
	if (state == Qt::ApplicationActive)
		obs_android_audio_notify_route_change();
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: 应用状态 state=%d，允许采集 %d → %d", (int)state, (int)was,
	     (int)allowed);
}

static const struct obs_android_camera_host kCameraHost = {
	nullptr,
	cameraHasPermission,
	cameraRequestPermission,
	cameraCaptureAllowed,
};

void obsAndroidPermissionsRegisterCameraBus()
{
	/* 头里那句"注册是幂等的"靠这个 bool 兜住：总线本身是覆盖写，重复注册没事，
	 * 但下面那次 connect 会**累加** —— 连接归 sender（App，活到进程结束）所有，
	 * 没有 context 对象替我们解绑，所以只允许接一次。 */
	static bool s_bus_registered = false;
	if (s_bus_registered)
		return;
	s_bus_registered = true;

	obsAndroidRegisterLibobsJniContext();

	/* 先按"现在这一刻"的态起头，再挂信号：注册发生在建窗口之后（OBSBasic 构造里），
	 * 那时可能还没 Active，
	 * 用同一个判据之后 Inactive 也算可持有，
	 * 万一将来又在建窗口之前注册，这一句也让第一拍就是对的。 */
	g_captureAllowed.store(stateAllowsCapture(QGuiApplication::applicationState()));
	/* 两个坑：
	 *  ① Qt 6 没有全局 connect()（不加限定名只在 QObject 派生类的成员函数里捡得到，
	 *     本文件这个是自由函数）⇒ 写 QObject::connect，与 dialogs/OBSAbout.cpp:71 同形。
	 *  ② 三连参那个"无 context"重载在这一版里根本不存在：前端这个 TU 的 DEFINES 里有
	 *     QT_ENABLE_STRICT_MODE_UP_TO=0xFF0000（build-fe-x86_64-plugins/build.ninja），
	 *     而 strict mode ≥ 6.7.0 就把 QT_NO_CONTEXTLESS_CONNECT 定义出来
	 *     （QtCore/qtconfigmacros.h:211-215），于是 qobject.h:275-283 那整个重载被 #ifndef 掉
	 *     —— 报的是 "no matching function for call to 'connect'"。⇒ 必须显式给 context。
	 * context 给 qGuiApp 本身：App 活到进程结束，这条连接就跟着它活到进程结束，
	 * 与上面那个 bool 记的"只注册一次"是同一笔账。形状抄 frontend/OBSApp.cpp:1681-1682。
	 * 用 qGuiApp 而不是 qApp：qApp 每装一个模块重定义一次（QtCore/QtGui/QtWidgets 各一份），
	 * 静态类型取决于本次编译最后展开了哪个头；qGuiApp 只在 qguiapplication.h:34 定义，就是 QGuiApplication*。 */
	QObject::connect(qGuiApp, &QGuiApplication::applicationStateChanged, qGuiApp,
			 &onAndroidApplicationChanged);

	obs_android_set_camera_host(&kCameraHost);
	blog(LOG_INFO, "OBSAndroidPermissions[Android]: 相机权限和采集状态回调已注册，初始允许采集=%d",
	     (int)g_captureAllowed.load());
}

/* User-facing Activity entry points stay in the frontend. */
static const char kProjectionClass[] = "com/obsproject/studio/ObsProjectionHost";

/* 主窗口首个 QtSurface 暴露前，统一拦截可能遮挡 QtActivity 的系统授权弹窗（运行时权限 / 录屏 / USB），
 * 避免 QAndroidPlatformOpenGLWindow::eglSurface() 在等待 surfaceCreated 时永久阻塞。 */
static std::mutex g_readyMutex;
static bool g_mainWindowReady = false;
static std::vector<std::function<void()>> g_deferredTasks;
static std::set<std::string> g_deferredKeys;

static void notifyMainWindowReady()
{
	std::vector<std::function<void()>> pending;
	{
		std::lock_guard<std::mutex> lock(g_readyMutex);
		if (g_mainWindowReady)
			return;
		g_mainWindowReady = true;
		pending.swap(g_deferredTasks);
		g_deferredKeys.clear();
	}

	obsAndroidPermissionsRequestStartup();
	for (auto &task : pending) {
		if (task)
			task();
	}
}

namespace {
class MainWindowExposeGate final : public QObject {
public:
	explicit MainWindowExposeGate(QWindow *window) : QObject(window), m_window(window) {}

protected:
	bool eventFilter(QObject *watched, QEvent *event) override
	{
		if (watched == m_window && event->type() == QEvent::Expose && m_window && m_window->isExposed()) {
			m_window->removeEventFilter(this);
			deleteLater();
			/* 投递到下一轮事件循环，确保本次 Expose 触发的首帧 syncBackingStore() 已返回。 */
			QTimer::singleShot(0, qGuiApp, [] { notifyMainWindowReady(); });
		}
		return false;
	}

private:
	QPointer<QWindow> m_window;
};
} // namespace

void obsAndroidPermissionsAttachMainWindowReadyGate(QWidget *mainWindow)
{
	QWindow *win = mainWindow ? mainWindow->windowHandle() : nullptr;
	if (!win || win->isExposed()) {
		QTimer::singleShot(0, qGuiApp, [] { notifyMainWindowReady(); });
		return;
	}
	win->installEventFilter(new MainWindowExposeGate(win));
}

bool obsAndroidPermissionsDeferUntilMainWindowReady(const char *dedupKey, std::function<void()> task)
{
	std::lock_guard<std::mutex> lock(g_readyMutex);
	if (g_mainWindowReady)
		return false;
	const std::string key = dedupKey ? std::string(dedupKey) : std::string();
	if (key.empty() || g_deferredKeys.insert(key).second)
		g_deferredTasks.push_back(std::move(task));
	return true;
}

static int launchScreenConsentNow()
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return -1;
	return QJniObject::callStaticMethod<jint>(kProjectionClass, "requestConsent",
						"(Landroid/content/Context;)I", ctx.object<jobject>());
}

static int screenRequestConsent(void *param)
{
	(void)param;
	if (obsAndroidPermissionsDeferUntilMainWindowReady("screen_consent", [] {
		    const int r = launchScreenConsentNow();
		    blog(LOG_INFO, "OBSAndroidPermissions[Android]: 主窗口就绪后派发延后的录屏授权请求（返回值=%d）", r);
	    })) {
		return 1;
	}
	return launchScreenConsentNow();
}

static bool screenOpenDevSettings(void *)
{
	const QJniObject ctx = obsAndroidContext();
	if (!ctx.isValid())
		return false;
	return QJniObject::callStaticMethod<jboolean>(kProjectionClass, "openDeveloperOptions",
						      "(Landroid/content/Context;)Z", ctx.object<jobject>()) != 0;
}

static const struct obs_android_screen_host kScreenHost = {
	nullptr,
	screenRequestConsent,
	screenOpenDevSettings,
};

void obsAndroidPermissionsRegisterScreenBus()
{
	obs_android_set_screen_host(&kScreenHost);
}

#endif // __ANDROID__
