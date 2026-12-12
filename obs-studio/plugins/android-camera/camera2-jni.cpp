/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "camera2-jni.h"
#include "../android-common/plugin-jni.hpp"

#include <android/native_window.h>
#include <android/native_window_jni.h>
#include <util/base.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

namespace {
using android_jni::Env;
using android_jni::GlobalClass;

constexpr int max_tracked_sessions = 64;

struct SessionStateSlot {
	int64_t id;
	camera2_session_state state;
};

std::mutex state_mutex;
SessionStateSlot state_slots[max_tracked_sessions]{};

void JNICALL native_on_session_state(JNIEnv *, jclass, jlong session_id, jint state)
{
	if (session_id <= 0)
		return;

	std::lock_guard lock(state_mutex);
	int free_idx = -1;
	int oldest_idx = 0;
	for (int i = 0; i < max_tracked_sessions; i++) {
		if (state_slots[i].id == session_id) {
			state_slots[i].state = static_cast<camera2_session_state>(state);
			return;
		}
		if (state_slots[i].id <= 0 && free_idx < 0)
			free_idx = i;
		if (state_slots[i].id < state_slots[oldest_idx].id)
			oldest_idx = i;
	}
	const int slot = free_idx >= 0 ? free_idx : oldest_idx;
	state_slots[slot] = {session_id, static_cast<camera2_session_state>(state)};
}

std::optional<camera2_session_state> cached_state(int64_t session_id)
{
	std::lock_guard lock(state_mutex);
	for (const auto &slot : state_slots) {
		if (slot.id == session_id)
			return slot.state;
	}
	return std::nullopt;
}

struct CameraHost {
	GlobalClass cls;
	jmethodID list_cameras = nullptr;
	jmethodID get_modes = nullptr;
	jmethodID start = nullptr;
	jmethodID stop = nullptr;
	jmethodID get_state = nullptr;
	jmethodID last_error = nullptr;
	jmethodID set_zoom = nullptr;
	jmethodID surface_release = nullptr;

	explicit CameraHost(const Env &env) : cls(env, "com.obsproject.studio.ObsCameraHost")
	{
		if (!cls.value)
			return;

		const auto method = [&](const char *name, const char *signature) {
			const auto id = env->GetStaticMethodID(cls.value, name, signature);
			return env.failed() ? nullptr : id;
		};
		list_cameras = method("listCameras", "(Landroid/content/Context;)[Ljava/lang/String;");
		get_modes = method("getCameraModes", "(Landroid/content/Context;Ljava/lang/String;)[I");
		start = method("start", "(Landroid/content/Context;Ljava/lang/String;Landroid/view/Surface;IIZZF)J");
		stop = method("stop", "(JLjava/lang/String;)V");
		get_state = method("getState", "(J)I");
		last_error = method("lastError", "(J)Ljava/lang/String;");
		set_zoom = method("setZoomRatio", "(JF)V");

		const jclass surface = env->FindClass("android/view/Surface");
		if (env.failed() || !surface)
			return;
		const jmethodID release = env->GetMethodID(surface, "release", "()V");
		if (env.failed() || !release)
			return;
		surface_release = release;
		if (!ready())
			return;

		const JNINativeMethod callback = {"nativeOnSessionState", "(JI)V",
						  reinterpret_cast<void *>(native_on_session_state)};
		const jint status = env->RegisterNatives(cls.value, &callback, 1);
		const bool registered = !env.failed() && status == JNI_OK;
		blog(LOG_INFO, "android-camera: 直接 JNI 桥接 ObsCameraHost 就绪（nativeOnSessionState=%s）",
		     registered ? "已注册" : "轮询回退");
	}

	bool ready() const
	{
		return list_cameras && get_modes && start && stop && get_state && last_error && set_zoom && surface_release;
	}
};

const CameraHost *get_host(const Env &env)
{
	if (!env || !env.context())
		return nullptr;
	static const CameraHost host(env);
	static const bool ready = [&] {
		if (!host.ready())
			blog(LOG_ERROR, "android-camera: 直接 JNI 解析 ObsCameraHost 失败");
		return host.ready();
	}();
	return ready ? &host : nullptr;
}

static float parse_ascii_float(const char *s, float fallback)
{
	if (!s || !*s)
		return fallback;
	bool neg = false;
	if (*s == '-') {
		neg = true;
		s++;
	} else if (*s == '+') {
		s++;
	}
	if (!isdigit((unsigned char)*s))
		return fallback;
	double val = 0.0;
	while (isdigit((unsigned char)*s)) {
		val = val * 10.0 + (*s - '0');
		s++;
	}
	if (*s == '.') {
		s++;
		double scale = 0.1;
		while (isdigit((unsigned char)*s)) {
			val += (*s - '0') * scale;
			scale *= 0.1;
			s++;
		}
	}
	return (float)(neg ? -val : val);
}

static bool parse_camera_line(const char *line, struct camera2_device_info *info)
{
	const char *fields[7];
	const char *p = line;
	for (int f = 0; f < 6; f++) {
		const char *tab = strchr(p, '\t');
		if (!tab)
			return false;
		fields[f] = p;
		p = tab + 1;
	}
	fields[6] = p;

	const size_t id_len = (size_t)(strchr(fields[0], '\t') - fields[0]);
	if (id_len == 0)
		return false;
	const size_t copy_len = id_len < CAMERA2_ID_LEN - 1 ? id_len : CAMERA2_ID_LEN - 1;
	memcpy(info->id, fields[0], copy_len);
	info->id[copy_len] = '\0';

	info->facing = (int32_t)strtol(fields[1], NULL, 10);
	info->orientation = (int32_t)strtol(fields[2], NULL, 10);
	info->focal_35mm = (int32_t)strtol(fields[3], NULL, 10);
	info->logical_multi = strtol(fields[4], NULL, 10) != 0;
	info->zoom_min = parse_ascii_float(fields[5], 1.0f);
	info->zoom_max = parse_ascii_float(fields[6], 1.0f);
	return true;
}

} // namespace

bool camera2_jni_ready(void)
{
	const Env env;
	return get_host(env) != nullptr;
}

int camera2_jni_list_cameras(camera2_device_info *out, int max_cameras)
{
	if (!out || max_cameras <= 0)
		return -1;

	const Env env;
	const auto *host = get_host(env);
	if (!host)
		return -1;

	memset(out, 0, sizeof(*out) * static_cast<size_t>(max_cameras));
	auto arr = static_cast<jobjectArray>(env->CallStaticObjectMethod(host->cls.value, host->list_cameras,
								       env.context()));
	if (env.failed() || !arr)
		return -1;

	const jsize total = env->GetArrayLength(arr);
	int count = 0;
	for (jsize i = 0; i < total && count < max_cameras; i++) {
		auto entry = static_cast<jstring>(env->GetObjectArrayElement(arr, i));
		if (env.failed() || !entry)
			continue;

		// Keep camera IDs in the same JNI encoding used by NewStringUTF.
		const char *utf = env->GetStringUTFChars(entry, nullptr);
		if (!env.failed() && utf) {
			if (parse_camera_line(utf, &out[count]))
				count++;
			env->ReleaseStringUTFChars(entry, utf);
		}
		// Bound local references independently of the number of cameras returned.
		env->DeleteLocalRef(entry);
	}
	return count;
}

bool camera2_jni_get_modes(const char *camera_id, camera2_mode_table *out)
{
	if (!camera_id || !*camera_id || !out)
		return false;
	memset(out, 0, sizeof(*out));

	const Env env;
	const auto *host = get_host(env);
	if (!host)
		return false;

	const jstring id = env->NewStringUTF(camera_id);
	if (env.failed() || !id)
		return false;
	auto arr = static_cast<jintArray>(env->CallStaticObjectMethod(host->cls.value, host->get_modes, env.context(), id));
	if (env.failed() || !arr)
		return false;

	const jsize len = env->GetArrayLength(arr);
	if (len < 2)
		return false;
	jint *elements = env->GetIntArrayElements(arr, nullptr);
	if (env.failed() || !elements)
		return false;

	const int raw_modes = elements[0];
	out->fps_is_session_key = elements[1] != 0;
	const bool ok = raw_modes >= 0 && 2 + static_cast<int64_t>(raw_modes) * 5 <= len;
	if (ok) {
		out->num_modes = raw_modes < CAMERA2_MAX_MODES ? raw_modes : CAMERA2_MAX_MODES;
		for (int i = 0; i < out->num_modes; i++) {
			const int base = 2 + i * 5;
			out->modes[i] = {elements[base], elements[base + 1], elements[base + 2], elements[base + 3],
					 static_cast<uint32_t>(elements[base + 4])};
		}
	}
	env->ReleaseIntArrayElements(arr, elements, JNI_ABORT);
	return ok;
}

int64_t camera2_jni_start_session(const char *camera_id, void *native_window, int32_t fps_lo, int32_t fps_hi,
				  bool high_speed, bool fps_is_session_key, float zoom_ratio)
{
	if (!camera_id || !*camera_id || !native_window)
		return 0;

	const Env env;
	const auto *host = get_host(env);
	if (!host)
		return 0;

	const jstring id = env->NewStringUTF(camera_id);
	if (env.failed() || !id)
		return 0;
	const jobject surface = ANativeWindow_toSurface(env.get(), static_cast<ANativeWindow *>(native_window));
	if (env.failed() || !surface) {
		blog(LOG_WARNING, "android-camera: ANativeWindow_toSurface 返回空（window=%p）", native_window);
		return 0;
	}

	jlong session = env->CallStaticLongMethod(host->cls.value, host->start, env.context(), id, surface,
						 static_cast<jint>(fps_lo), static_cast<jint>(fps_hi),
						 static_cast<jboolean>(high_speed), static_cast<jboolean>(fps_is_session_key),
						 static_cast<jfloat>(zoom_ratio));
	if (env.failed())
		session = 0;
	if (session <= 0) {
		blog(LOG_WARNING, "android-camera: 相机启动被拒（id='%s' fps=%d-%d hs=%d）", camera_id,
		     static_cast<int>(fps_lo), static_cast<int>(fps_hi), static_cast<int>(high_speed));
		env->CallVoidMethod(surface, host->surface_release);
		env.failed();
	}

	// A successful Java session owns the Surface. Drop only our JNI reference here.
	const auto ref_type = env->GetObjectRefType(surface);
	if (ref_type == JNIGlobalRefType)
		env->DeleteGlobalRef(surface);
	else if (ref_type == JNIWeakGlobalRefType)
		env->DeleteWeakGlobalRef(surface);
	return session;
}

void camera2_jni_stop_session(int64_t session_id, const char *reason)
{
	if (session_id <= 0)
		return;

	{
		const Env env;
		if (const auto *host = get_host(env)) {
			const jstring why = env->NewStringUTF(reason ? reason : "");
			if (!env.failed() && why) {
				env->CallStaticVoidMethod(host->cls.value, host->stop, static_cast<jlong>(session_id), why);
				env.failed();
			}
		}
	}

	std::lock_guard lock(state_mutex);
	for (auto &slot : state_slots) {
		if (slot.id == session_id) {
			slot = {};
			break;
		}
	}
}

camera2_session_state camera2_jni_get_session_state(int64_t session_id, char *err_buf, size_t err_sz)
{
	if (err_buf && err_sz > 0)
		err_buf[0] = '\0';
	if (session_id <= 0)
		return CAM_SESSION_RETRY;

	const auto cached = cached_state(session_id);
	if (cached && *cached != CAM_SESSION_RETRY && *cached != CAM_SESSION_OUTPUT_FAILED)
		return *cached;

	auto state = cached.value_or(CAM_SESSION_STARTING);
	const Env env;
	const auto *host = get_host(env);
	if (!host)
		return state;

	// Also covers devices on which registering the native callback failed.
	if (!cached) {
		const jint result = env->CallStaticIntMethod(host->cls.value, host->get_state, static_cast<jlong>(session_id));
		if (!env.failed())
			state = static_cast<camera2_session_state>(result);
	}
	if (state == CAM_SESSION_RETRY || state == CAM_SESSION_OUTPUT_FAILED) {
		auto error = static_cast<jstring>(
			env->CallStaticObjectMethod(host->cls.value, host->last_error, static_cast<jlong>(session_id)));
		if (!env.failed() && error) {
			const std::string message = env.utf8(error);
			if (err_buf && err_sz > 0)
				snprintf(err_buf, err_sz, "%s", message.c_str());
			blog(LOG_WARNING, "android-camera: session#%lld 异步失败：%s", static_cast<long long>(session_id),
			     message.c_str());
		}
	}
	return state;
}

void camera2_jni_set_zoom(int64_t session_id, float zoom_ratio)
{
	if (session_id <= 0 || zoom_ratio <= 0.0f)
		return;
	const Env env;
	if (const auto *host = get_host(env)) {
		env->CallStaticVoidMethod(host->cls.value, host->set_zoom, static_cast<jlong>(session_id),
					  static_cast<jfloat>(zoom_ratio));
		env.failed();
	}
}
