/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QJniEnvironment>
#include <QJniObject>
#include <obs-android.h>

inline QJniObject obsAndroidActivity()
{
	return QJniObject::callStaticObjectMethod("org/qtproject/qt/android/QtNative", "activity",
						  "()Landroid/app/Activity;");
}

inline QJniObject obsAndroidContext()
{
	return QJniObject::callStaticObjectMethod("org/qtproject/qt/android/QtNative", "getContext",
						  "()Landroid/content/Context;");
}

inline QJniObject obsAndroidAppContext()
{
	if (QJniObject ctx = obsAndroidContext(); ctx.isValid())
		return ctx;
	return obsAndroidActivity();
}

inline void obsAndroidRegisterLibobsJniContext()
{
	if (obs_android_get_java_vm() && obs_android_get_app_context())
		return;
	QJniEnvironment env;
	if (!env.isValid())
		return;
	if (!obs_android_get_java_vm()) {
		JavaVM *vm = nullptr;
		if (env->GetJavaVM(&vm) == JNI_OK)
			obs_android_set_java_vm(vm);
	}
	if (!obs_android_get_app_context()) {
		const QJniObject ctx = obsAndroidAppContext();
		if (ctx.isValid()) {
			QJniObject app = ctx.callObjectMethod("getApplicationContext", "()Landroid/content/Context;");
			jobject target = app.isValid() ? app.object<jobject>() : ctx.object<jobject>();
			if (target)
				obs_android_set_app_context(env->NewGlobalRef(target));
		}
	}
}

#endif
