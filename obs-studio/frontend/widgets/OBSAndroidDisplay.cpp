/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidDisplay.hpp"

#ifdef __ANDROID__

#include <QCoreApplication>
#include <QJniEnvironment>
#include <QObject>
#include <QPointer>
#include <QStringList>
#include <QWindow>
#include <utility/AndroidJniContext.hpp>
#include <QtGlobal>

#include <android/log.h>
#include <android/native_window_jni.h>

#include <cstdarg>
#include <cstdio>
#include <mutex>
#include <unordered_map>

#include <obs.hpp>

namespace {
constexpr char displayHostClass[] = "com/obsproject/studio/ObsDisplayHost";
constexpr char presentationHostClass[] = "com/obsproject/studio/ObsPresentationHost";

struct DisplayTarget {
	QPointer<QObject> context;
	OBSAndroidDisplay *display;
};

std::mutex targetsMutex;
std::unordered_map<qint64, DisplayTarget> targets;
qint64 nextId = 0;

template<typename Fn>
void dispatchToQtMainThread(jlong id, Fn &&fn)
{
	std::lock_guard lock(targetsMutex);
	if (targets.find(id) == targets.end())
		return;
	QCoreApplication *app = QCoreApplication::instance();
	if (!app || QCoreApplication::closingDown())
		return;

	// Post to QCoreApplication (lifetime-stable on the Qt main thread) rather than a
	// per-window QObject pointer, so destroying the widget concurrently on the Qt thread
	// can never race with invokeMethod(). Re-lookup by id on the Qt main thread.
	QMetaObject::invokeMethod(
		app,
		[id, fn = std::forward<Fn>(fn)]() mutable {
			OBSAndroidDisplay *display;
			{
				std::lock_guard innerLock(targetsMutex);
				const auto target = targets.find(id);
				if (target == targets.end())
					return;
				display = target->second.display;
			}
			fn(display);
		},
		Qt::QueuedConnection);
}

void nativeSurfaceChanged(JNIEnv *, jclass, jlong id, jobject surface, jint generation)
{
	// Keep the Java Surface alive across the JNI -> Qt main thread handoff.
	// The Android UI thread must never wait for the Qt or OBS render thread.
	dispatchToQtMainThread(id, [surface = QJniObject(surface), generation](OBSAndroidDisplay *display) {
		display->surfaceChanged(surface, generation);
	});
}

void nativePresentationSurfaceChanged(JNIEnv *, jclass, jlong id, jobject surface, jint width, jint height,
				      jint generation)
{
	dispatchToQtMainThread(id, [surface = QJniObject(surface), width, height, generation](OBSAndroidDisplay *display) {
		display->surfaceChanged(surface, generation, QSize(width, height));
	});
}

void nativePresentationDismissed(JNIEnv *, jclass, jlong id)
{
	dispatchToQtMainThread(id, [](OBSAndroidDisplay *display) { display->dismissed(); });
}

bool registerSurfaceCallback()
{
	static const bool registered = [] {
		QJniEnvironment env;
		return env.registerNativeMethods(displayHostClass, {
			{ "nativeSurfaceChanged", "(JLandroid/view/Surface;I)V",
			  reinterpret_cast<void *>(nativeSurfaceChanged) },
		});
	}();
	return registered;
}

bool registerPresentationCallbacks()
{
	static const bool registered = [] {
		QJniEnvironment env;
		return env.registerNativeMethods(presentationHostClass, {
			{ "nativeSurfaceChanged", "(JLandroid/view/Surface;III)V",
			  reinterpret_cast<void *>(nativePresentationSurfaceChanged) },
			{ "nativeDisplayDismissed", "(J)V",
			  reinterpret_cast<void *>(nativePresentationDismissed) },
		});
	}();
	return registered;
}
} // namespace

QList<ObsAndroidExternalDisplay> obsAndroidExternalDisplays()
{
	QList<ObsAndroidExternalDisplay> result;
	const QJniObject act = obsAndroidActivity();
	if (!act.isValid())
		return result;

	const QJniObject arrObj = QJniObject::callStaticObjectMethod(
		presentationHostClass, "listExternalDisplays",
		"(Landroid/content/Context;)[Ljava/lang/String;", act.object<jobject>());
	if (!arrObj.isValid())
		return result;

	QJniEnvironment env;
	auto *arr = arrObj.object<jobjectArray>();
	if (!arr)
		return result;

	const jsize len = env->GetArrayLength(arr);
	for (jsize i = 0; i < len; ++i) {
		jobject elem = env->GetObjectArrayElement(arr, i);
		if (!elem)
			continue;
		const QString entry = QJniObject(elem).toString();
		env->DeleteLocalRef(elem);

		const QStringList parts = entry.split(QLatin1Char('|'));
		if (parts.size() < 4)
			continue;
		bool okId = false, okW = false, okH = false;
		const int displayId = parts[0].toInt(&okId);
		const int w = parts[2].toInt(&okW);
		const int h = parts[3].toInt(&okH);
		if (!okId || !okW || !okH || w <= 0 || h <= 0)
			continue;
		result.push_back(ObsAndroidExternalDisplay{displayId, parts[1], w, h});
	}
	return result;
}

OBSAndroidDisplay::OBSAndroidDisplay(QObject *context, std::function<void()> changed)
	: changed(std::move(changed))
{
	std::lock_guard lock(targetsMutex);
	id = ++nextId;
	targets.emplace(id, DisplayTarget{context, this});
}

OBSAndroidDisplay::~OBSAndroidDisplay()
{
	{
		std::lock_guard lock(targetsMutex);
		targets.erase(id);
	}
	if (host.isValid())
		host.callMethod<void>("close");
}

bool OBSAndroidDisplay::attach(QWindow *window)
{
	if (host.isValid())
		return true;

	if (!window || !registerSurfaceCallback())
		return false;

	// Qt 6.11's Android QPA exposes its QtWindow ViewGroup as the WId.
	const auto view = reinterpret_cast<jobject>(window->winId());
	if (!view)
		return false;

	externalMode = false;
	parent = QJniObject(view);
	host = QJniObject(displayHostClass, "(Landroid/view/ViewGroup;J)V", parent.object(), jlong(id));
	return host.isValid();
}

bool OBSAndroidDisplay::attachExternalDisplay(int displayId, std::function<void()> onDismissed)
{
	if (host.isValid())
		return true;

	const QJniObject act = obsAndroidActivity();
	if (!act.isValid() || displayId < 0 || !registerPresentationCallbacks())
		return false;

	externalMode = true;
	dismissedCallback = std::move(onDismissed);
	host = QJniObject(presentationHostClass, "(Landroid/content/Context;IJ)V", act.object<jobject>(),
			  jint(displayId), jlong(id));
	return host.isValid();
}

void *OBSAndroidDisplay::acquireWindow() const
{
	if (!surface.isValid())
		return nullptr;

	QJniEnvironment env;
	return ANativeWindow_fromSurface(env.jniEnv(), surface.object());
}

void OBSAndroidDisplay::surfaceChanged(const QJniObject &nextSurface, int generation, QSize size)
{
	surface = nextSurface;
	if (externalMode && !size.isEmpty())
		externalSize = size;
	// DisplayCreated can close the owning widget. Keep the callback and the
	// Java host alive independently of the native display during notification.
	const auto onChanged = changed;
	const auto javaHost = host;
	onChanged();
	// The old EGL swapchain has now been destroyed. Java can release the
	// SurfaceTexture and its producer without abandoning a live buffer queue.
	javaHost.callMethod<void>("releaseRetired", jint(generation));
}

void OBSAndroidDisplay::dismissed()
{
	const auto onDismissed = dismissedCallback;
	if (onDismissed)
		onDismissed();
}

void obsAndroidDisplayLog(const char *fmt, ...)
{
	static const bool enabled = qEnvironmentVariableIntValue("OBS_ANDROID_DISPLAY_DIAGNOSTICS") == 1;
	if (!enabled)
		return;

	char buffer[1024];
	va_list args;
	va_start(args, fmt);
	vsnprintf(buffer, sizeof(buffer), fmt, args);
	va_end(args);

	__android_log_print(ANDROID_LOG_INFO, "OBS-display", "%s", buffer);
	blog(LOG_INFO, "OBS-display: %s", buffer);
}

#endif
