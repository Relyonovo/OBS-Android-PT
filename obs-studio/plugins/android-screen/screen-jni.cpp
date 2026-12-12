/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "screen-jni.h"
#include "../android-common/plugin-jni.hpp"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <cstdio>
#include <mutex>

using android_jni::Env;
using android_jni::GlobalClass;

namespace {
jmethodID method(const Env &env, jclass cls, const char *name, const char *sig, bool instance = false)
{
	if (!cls)
		return nullptr;
	const jmethodID id = instance ? env->GetMethodID(cls, name, sig) : env->GetStaticMethodID(cls, name, sig);
	return env.failed() ? nullptr : id;
}

struct Projection {
	GlobalClass cls;
	jmethodID has_consent, release_consent, size, start, stop, error, fps;
	jmethodID set_touches, can_control_touches, get_touches, refresh_rate;
	jmethodID release_surface = nullptr;

	explicit Projection(const Env &env)
		: cls(env, "com.obsproject.studio.ObsProjectionHost"),
		  has_consent(method(env, cls.value, "hasProjection", "()Z")),
		  release_consent(method(env, cls.value, "stopProjection", "(Ljava/lang/String;)Z")),
		  size(method(env, cls.value, "captureSize", "(Landroid/content/Context;)[I")),
		  start(method(env, cls.value, "startCapture", "(Landroid/content/Context;Landroid/view/Surface;IIII)I")),
		  stop(method(env, cls.value, "stopCapture", "(Ljava/lang/String;I)V")),
		  error(method(env, cls.value, "captureError", "()Ljava/lang/String;")),
		  fps(method(env, cls.value, "setCaptureFrameRate", "(I)V")),
		  set_touches(method(env, cls.value, "setTouchCursorEnabled", "(Landroid/content/Context;Z)Z")),
		  can_control_touches(method(env, cls.value, "canControlTouchCursor", "(Landroid/content/Context;)Z")),
		  get_touches(method(env, cls.value, "getTouchCursorState", "(Landroid/content/Context;)I")),
		  refresh_rate(method(env, cls.value, "getDisplayRefreshRate", "(Landroid/content/Context;)F"))
	{
		jclass surface = env->FindClass("android/view/Surface");
		if (!env.failed())
			release_surface = method(env, surface, "release", "()V", true);
	}
};

const Projection *projection(const Env &env)
{
	if (!env || !env.context())
		return nullptr;
	static const Projection host(env);
	return &host;
}

bool get_size(const Env &env, const Projection &host, jint (&size)[3])
{
	if (!host.size)
		return false;
	auto result = static_cast<jintArray>(env->CallStaticObjectMethod(host.cls.value, host.size, env.context()));
	if (env.failed() || !result || env->GetArrayLength(result) < 3)
		return false;
	env->GetIntArrayRegion(result, 0, 3, size);
	return !env.failed() && size[0] > 0 && size[1] > 0;
}

struct AudioHost {
	GlobalClass cls;
	jmethodID start, stop, running;

	explicit AudioHost(const Env &env)
		: cls(env, "com.obsproject.studio.ObsProjectionAudio"),
		  start(method(env, cls.value, "start", "(J)[I")),
		  stop(method(env, cls.value, "stop", "()V")),
		  running(method(env, cls.value, "isRunning", "()Z"))
	{
	}
};

const AudioHost *audio_host(const Env &env)
{
	if (!env || !env.context())
		return nullptr;
	static const AudioHost host(env);
	return host.start && host.stop ? &host : nullptr;
}

// Lifecycle operations serialize with each other. The PCM producer takes only audio_callback_mutex.
std::mutex audio_lifecycle_mutex;
std::mutex audio_callback_mutex;
jlong audio_sequence = 0;
jlong audio_session = 0;
screen_jni_audio_cb audio_callback = nullptr;
void *audio_param = nullptr;
bool audio_registered = false;

void JNICALL on_audio_pcm(JNIEnv *env, jclass, jlong session, jshortArray pcm, jint frames, jint rate, jint channels)
{
	if (!pcm || session <= 0 || frames <= 0 || rate <= 0 || (channels != 1 && channels != 2) ||
	    static_cast<int64_t>(frames) * channels > env->GetArrayLength(pcm))
		return;
	jshort *data = env->GetShortArrayElements(pcm, nullptr);
	if (!data) {
		env->ExceptionClear();
		return;
	}
	{
		std::lock_guard lock(audio_callback_mutex);
		if (audio_callback && session == audio_session)
			audio_callback(data, frames, rate, channels, audio_param);
	}
	env->ReleaseShortArrayElements(pcm, data, JNI_ABORT);
}

void stop_audio(const Env &env, const AudioHost *host)
{
	{
		std::lock_guard lock(audio_callback_mutex);
		audio_session = 0;
		audio_callback = nullptr;
		audio_param = nullptr;
	}
	if (host && audio_registered) {
		env->CallStaticVoidMethod(host->cls.value, host->stop);
		env.failed();
	}
}
} // namespace

bool screen_jni_has_consent(void)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->has_consent)
		return false;
	const auto granted = env->CallStaticBooleanMethod(host->cls.value, host->has_consent);
	return !env.failed() && granted;
}

void screen_jni_release_consent(void)
{
	Env env;
	if (const auto *host = projection(env); host && host->release_consent) {
		const jstring reason = env->NewStringUTF("Last screen capture source removed");
		if (env.failed())
			return;
		env->CallStaticBooleanMethod(host->cls.value, host->release_consent, reason);
		env.failed();
	}
}

bool screen_jni_display_size(uint32_t *width, uint32_t *height, uint32_t *dpi)
{
	if (width)
		*width = 0;
	if (height)
		*height = 0;
	if (dpi)
		*dpi = 0;
	Env env;
	const auto *host = projection(env);
	jint size[3];
	if (!host || !get_size(env, *host, size))
		return false;
	if (width)
		*width = size[0];
	if (height)
		*height = size[1];
	if (dpi && size[2] > 0)
		*dpi = size[2];
	return true;
}

int32_t screen_jni_start_display(void *native_window, uint32_t width, uint32_t height, uint32_t dpi,
				 int32_t expected_generation)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->start || !host->release_surface || !native_window)
		return 0;
	auto *window = static_cast<ANativeWindow *>(native_window);
	jobject surface = ANativeWindow_toSurface(env.get(), window);
	jint generation = 0;
	if (!env.failed() && surface) {
		const jint result =
			env->CallStaticIntMethod(host->cls.value, host->start, env.context(), surface,
						 static_cast<jint>(width), static_cast<jint>(height),
						 static_cast<jint>(dpi), static_cast<jint>(expected_generation));
		if (!env.failed())
			generation = result;
	}
	if (!surface)
		return 0;
	// Ownership transfers only when the host attaches the surface successfully.
	if (!generation) {
		env->CallVoidMethod(surface, host->release_surface);
		env.failed();
	}
	const auto ref = env->GetObjectRefType(surface);
	if (ref == JNIGlobalRefType)
		env->DeleteGlobalRef(surface);
	else if (ref == JNIWeakGlobalRefType)
		env->DeleteWeakGlobalRef(surface);
	return generation;
}

void screen_jni_stop_display(int32_t expected_generation)
{
	Env env;
	if (const auto *host = projection(env); host && host->stop) {
		const jstring reason = env->NewStringUTF("Screen capture source inactive");
		if (env.failed())
			return;
		env->CallStaticVoidMethod(host->cls.value, host->stop, reason, static_cast<jint>(expected_generation));
		env.failed();
	}
}

void screen_jni_capture_error(char *out, size_t size)
{
	if (!out || !size)
		return;
	out[0] = '\0';
	Env env;
	if (const auto *host = projection(env); host && host->error) {
		auto result = static_cast<jstring>(env->CallStaticObjectMethod(host->cls.value, host->error));
		if (!env.failed())
			std::snprintf(out, size, "%s", env.utf8(result).c_str());
	}
}

void screen_jni_set_frame_rate(uint32_t fps)
{
	Env env;
	if (const auto *host = projection(env); host && host->fps) {
		env->CallStaticVoidMethod(host->cls.value, host->fps, static_cast<jint>(fps));
		env.failed();
	}
}

bool screen_jni_set_show_touches(bool enable)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->set_touches)
		return false;
	const auto ok = env->CallStaticBooleanMethod(host->cls.value, host->set_touches, env.context(),
						      static_cast<jboolean>(enable));
	return !env.failed() && ok;
}

bool screen_jni_can_control_touches(void)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->can_control_touches)
		return false;
	const auto ok = env->CallStaticBooleanMethod(host->cls.value, host->can_control_touches, env.context());
	return !env.failed() && ok;
}

int screen_jni_get_show_touches(void)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->get_touches)
		return -1;
	const auto state = env->CallStaticIntMethod(host->cls.value, host->get_touches, env.context());
	return env.failed() ? -1 : state;
}

float screen_jni_get_refresh_rate(void)
{
	Env env;
	const auto *host = projection(env);
	if (!host || !host->refresh_rate)
		return 0.0f;
	const auto rate = env->CallStaticFloatMethod(host->cls.value, host->refresh_rate, env.context());
	return env.failed() ? 0.0f : rate;
}

bool screen_jni_start_audio(screen_jni_audio_cb cb, void *param, uint32_t *sample_rate, uint32_t *channels)
{
	if (sample_rate)
		*sample_rate = 0;
	if (channels)
		*channels = 0;
	Env env;
	const auto *host = audio_host(env);
	if (!host || !cb)
		return false;
	std::lock_guard lifecycle(audio_lifecycle_mutex);
	if (!audio_registered) {
		const JNINativeMethod callback = {"nativeOnPcm", "(J[SIII)V", reinterpret_cast<void *>(on_audio_pcm)};
		const jint result = env->RegisterNatives(host->cls.value, &callback, 1);
		if (env.failed() || result != JNI_OK)
			return false;
		audio_registered = true;
	}
	jlong session;
	{
		std::lock_guard lock(audio_callback_mutex);
		session = ++audio_sequence;
		audio_session = session;
		audio_callback = cb;
		audio_param = param;
	}
	auto result = static_cast<jintArray>(env->CallStaticObjectMethod(host->cls.value, host->start, session));
	if (!env.failed() && result && env->GetArrayLength(result) >= 2) {
		jint format[2];
		env->GetIntArrayRegion(result, 0, 2, format);
		if (!env.failed() && format[0] > 0 && (format[1] == 1 || format[1] == 2)) {
			if (sample_rate)
				*sample_rate = format[0];
			if (channels)
				*channels = format[1];
			return true;
		}
	}
	stop_audio(env, host);
	return false;
}

bool screen_jni_audio_is_running(void)
{
	Env env;
	const auto *host = audio_host(env);
	if (!host || !host->running)
		return false;
	const auto running = env->CallStaticBooleanMethod(host->cls.value, host->running);
	return !env.failed() && running;
}

void screen_jni_stop_audio(void)
{
	std::lock_guard lifecycle(audio_lifecycle_mutex);
	Env env;
	stop_audio(env, audio_registered ? audio_host(env) : nullptr);
}

void screen_jni_shutdown(void)
{
	std::lock_guard lifecycle(audio_lifecycle_mutex);
	if (!audio_registered)
		return;
	Env env;
	const auto *host = audio_host(env);
	// Java closes and drains the session's PCM calls before stopping the reader.
	stop_audio(env, host);
	if (host) {
		env->UnregisterNatives(host->cls.value);
		env.failed();
	}
	audio_registered = false;
}
