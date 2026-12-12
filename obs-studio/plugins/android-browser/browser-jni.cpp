/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "browser-jni.h"
#include "../android-common/plugin-jni.hpp"

#include <android/native_window_jni.h>
#include <obs-module.h>
#include <obs-frontend-api.h>
#include <jansson.h>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

using android_jni::Env;
using android_jni::GlobalClass;

struct browser_host {
	jobject object = nullptr;
	jlong session = 0;
	~browser_host();
};

namespace {
struct BrowserSession {
	browser_audio_cb audio;
	void *param;
	int permissions;
	jobject object = nullptr;
};

// Tokens let native teardown disconnect the OBS source even if JNI is unavailable.
std::mutex sessions_mutex;
std::unordered_map<jlong, BrowserSession> sessions;
jlong next_session = 0;
std::mutex registration_mutex;
bool natives_registered = false;

jlong add_session(browser_audio_cb audio, void *param, int permissions)
{
	std::lock_guard lock(sessions_mutex);
	const auto token = ++next_session;
	sessions.emplace(token, BrowserSession{audio, param, permissions});
	return token;
}

void JNICALL on_pcm(JNIEnv *env, jclass, jlong sink, jshortArray samples, jint frames, jint rate)
{
	constexpr jsize max_frames = 1024;
	if (!sink || !samples || frames <= 0 || frames > max_frames || rate < 8000 || rate > 192000 ||
	    env->GetArrayLength(samples) < frames * 2) {
		return;
	}

	jshort pcm[max_frames * 2];
	env->GetShortArrayRegion(samples, 0, frames * 2, pcm);
	if (env->ExceptionCheck()) {
		env->ExceptionClear();
		return;
	}
	std::lock_guard lock(sessions_mutex);
	if (const auto it = sessions.find(sink); it != sessions.end() && it->second.audio) {
		it->second.audio(it->second.param, pcm, frames, rate);
	}
}

jmethodID method(const Env &env, jclass cls, const char *name, const char *sig, bool instance = true)
{
	if (!cls) {
		return nullptr;
	}
	const auto id = instance ? env->GetMethodID(cls, name, sig) : env->GetStaticMethodID(cls, name, sig);
	return env.failed() ? nullptr : id;
}

struct Methods {
	GlobalClass cls;
	jmethodID create, close, failed, reload, back, visible, touch, multi, right, wheel;
	jmethodID enable_natives, query_result, revoke_permissions, release_surface = nullptr;

	explicit Methods(const Env &env)
		: cls(env, "com.obsproject.studio.ObsBrowserHost"),
		  create(method(env, cls.value, "create",
				"(Landroid/content/Context;Landroid/view/Surface;IILjava/lang/String;Ljava/lang/String;"
				"ZZJZ)Lcom/obsproject/studio/ObsBrowserHost;",
				false)),
		  close(method(env, cls.value, "close", "()V")),
		  failed(method(env, cls.value, "hasFailed", "()Z")),
		  reload(method(env, cls.value, "reload", "()V")),
		  back(method(env, cls.value, "goBack", "()V")),
		  visible(method(env, cls.value, "setVisible", "(Z)V")),
		  touch(method(env, cls.value, "touch", "(III)V")),
		  multi(method(env, cls.value, "touchMulti", "(IIIII)V")),
		  right(method(env, cls.value, "rightClick", "(II)V")),
		  wheel(method(env, cls.value, "wheel", "(IIII)V")),
		  enable_natives(method(env, cls.value, "setNativeCallbacksEnabled", "(Z)V", false)),
		  query_result(method(env, cls.value, "pageQueryResult", "(ILjava/lang/String;)V")),
		  revoke_permissions(method(env, cls.value, "revokePagePermissions", "()V"))
	{
		const auto surface_class = env->FindClass("android/view/Surface");
		if (!env.failed()) {
			release_surface = method(env, surface_class, "release", "()V");
		}
	}
};

const Methods &methods(const Env &env)
{
	static const Methods host(env);
	return host;
}

jstring java_string(const Env &env, const char *utf8)
{
	// NewStringUTF expects modified UTF-8. User URLs and CSS use ordinary UTF-8.
	const auto len = static_cast<jsize>(std::strlen(utf8));
	const auto bytes = env->NewByteArray(len);
	const auto cls = env->FindClass("java/lang/String");
	if (env.failed() || !bytes || !cls) {
		return nullptr;
	}
	const auto ctor = method(env, cls, "<init>", "([BLjava/lang/String;)V");
	if (!ctor) {
		return nullptr;
	}
	if (len) {
		env->SetByteArrayRegion(bytes, 0, len, reinterpret_cast<const jbyte *>(utf8));
	}
	const auto charset = env->NewStringUTF("UTF-8");
	if (env.failed() || !charset) {
		return nullptr;
	}
	const auto result = static_cast<jstring>(env->NewObject(cls, ctor, bytes, charset));
	return env.failed() ? nullptr : result;
}

enum PageQuery {
	ControlLevel,
	OutputStatus,
	CurrentScene,
	Scenes,
	CurrentTransition,
	Transitions,
	CurrentSceneCollection,
	SaveReplayBuffer,
	StartReplayBuffer,
	StopReplayBuffer,
	SetCurrentScene,
	SetCurrentTransition,
	StartStreaming,
	StopStreaming,
	StartRecording,
	StopRecording,
	PauseRecording,
	UnpauseRecording,
	StartVirtualcam,
	StopVirtualcam,
};

struct PageRequest {
	jlong session;
	jint id;
	PageQuery query;
	std::string argument;
};

json_t *read_page_data(PageQuery query, int permissions)
{
	if (query == ControlLevel) {
		return json_integer(permissions);
	}
	if (query == OutputStatus) {
		return json_pack("{s:b,s:b,s:b,s:b,s:b}", "recording", obs_frontend_recording_active(),
				 "recordingPaused", obs_frontend_recording_paused(), "streaming",
				 obs_frontend_streaming_active(), "replaybuffer", obs_frontend_replay_buffer_active(),
				 "virtualcam", obs_frontend_virtualcam_active());
	}
	if (query == CurrentSceneCollection) {
		char *name = obs_frontend_get_current_scene_collection();
		json_t *result = name ? json_string(name) : json_null();
		bfree(name);
		return result;
	}
	if (query == CurrentScene || query == CurrentTransition) {
		obs_source_t *source = query == CurrentScene ? obs_frontend_get_current_scene()
							     : obs_frontend_get_current_transition();
		if (!source) {
			return json_null();
		}
		json_t *result = query == CurrentScene
					 ? json_pack("{s:s,s:I,s:I}", "name", obs_source_get_name(source), "width",
						     static_cast<json_int_t>(obs_source_get_width(source)), "height",
						     static_cast<json_int_t>(obs_source_get_height(source)))
					 : json_string(obs_source_get_name(source));
		obs_source_release(source);
		return result;
	}
	obs_frontend_source_list list = {};
	if (query == Scenes) {
		obs_frontend_get_scenes(&list);
	} else {
		obs_frontend_get_transitions(&list);
	}
	json_t *result = json_array();
	for (size_t i = 0; i < list.sources.num; i++) {
		json_array_append_new(result, json_string(obs_source_get_name(list.sources.array[i])));
	}
	obs_frontend_source_list_free(&list);
	return result;
}

void set_named_frontend_source(PageQuery query, const std::string &name)
{
	obs_frontend_source_list list = {};
	if (query == SetCurrentScene) {
		obs_frontend_get_scenes(&list);
	} else {
		obs_frontend_get_transitions(&list);
	}

	for (size_t i = 0; i < list.sources.num; ++i) {
		obs_source_t *source = list.sources.array[i];
		const char *source_name = obs_source_get_name(source);
		if (source_name && name == source_name) {
			if (query == SetCurrentScene) {
				obs_frontend_set_current_scene(source);
			} else {
				obs_frontend_set_current_transition(source);
			}
			break;
		}
	}
	obs_frontend_source_list_free(&list);
}

void run_page_action(const PageRequest &request)
{
	switch (request.query) {
	case SaveReplayBuffer:
		obs_frontend_replay_buffer_save();
		break;
	case StartReplayBuffer:
		obs_frontend_replay_buffer_start();
		break;
	case StopReplayBuffer:
		obs_frontend_replay_buffer_stop();
		break;
	case SetCurrentScene:
	case SetCurrentTransition:
		set_named_frontend_source(request.query, request.argument);
		break;
	case StartStreaming:
		obs_frontend_streaming_start();
		break;
	case StopStreaming:
		obs_frontend_streaming_stop();
		break;
	case StartRecording:
		obs_frontend_recording_start();
		break;
	case StopRecording:
		obs_frontend_recording_stop();
		break;
	case PauseRecording:
		obs_frontend_recording_pause(true);
		break;
	case UnpauseRecording:
		obs_frontend_recording_pause(false);
		break;
	case StartVirtualcam:
		obs_frontend_start_virtualcam();
		break;
	case StopVirtualcam:
		obs_frontend_stop_virtualcam();
		break;
	default:
		break;
	}
}

int required_permission(PageQuery query)
{
	if (query >= StartStreaming) {
		return 5;
	}
	if (query >= StartReplayBuffer) {
		return 4;
	}
	if (query == SaveReplayBuffer) {
		return 3;
	}
	if (query >= CurrentScene) {
		return 2;
	}
	return query == OutputStatus ? 1 : 0;
}

void complete_page_query(void *data)
{
	const std::unique_ptr<PageRequest> request(static_cast<PageRequest *>(data));
	int permission;
	{
		std::lock_guard lock(sessions_mutex);
		const auto it = sessions.find(request->session);
		if (it == sessions.end() || it->second.permissions < required_permission(request->query)) {
			return;
		}
		permission = it->second.permissions;
	}

	json_t *result = json_null();
	if (request->query >= SaveReplayBuffer) {
		run_page_action(*request);
	} else {
		result = read_page_data(request->query, permission);
	}
	char *json = json_dumps(result, JSON_COMPACT | JSON_ENCODE_ANY);
	json_decref(result);
	Env env;
	if (!env) {
		std::free(json);
		return;
	}
	const auto payload = java_string(env, json ? json : "null");
	std::free(json);

	std::lock_guard lock(sessions_mutex);
	const auto it = sessions.find(request->session);
	if (it != sessions.end() && it->second.permissions == permission && it->second.object) {
		env->CallVoidMethod(it->second.object, methods(env).query_result, request->id, payload);
		env.failed();
	}
}

jboolean JNICALL request_page_query(JNIEnv *, jclass, jlong session, jint id, jint method, jstring name)
{
	if (method < ControlLevel || method > StopVirtualcam) {
		return JNI_FALSE;
	}

	const auto query = static_cast<PageQuery>(method);
	{
		std::lock_guard lock(sessions_mutex);
		const auto it = sessions.find(session);
		if (it == sessions.end() || !it->second.object || it->second.permissions < required_permission(query)) {
			return JNI_FALSE;
		}
	}
	std::string argument;
	if (query == SetCurrentScene || query == SetCurrentTransition) {
		Env env;
		if (!env || !name || (argument = env.utf8(name)).empty()) {
			return JNI_FALSE;
		}
	}
	// Frontend queries and actions run on the Qt UI thread, after checking the session again.
	obs_queue_task(OBS_TASK_UI, complete_page_query, new PageRequest{session, id, query, std::move(argument)},
		       false);
	return JNI_TRUE;
}

bool register_natives(const Env &env, const Methods &jni)
{
	std::lock_guard lock(registration_mutex);
	if (natives_registered) {
		return true;
	}
	if (!jni.enable_natives || !jni.query_result || !jni.revoke_permissions) {
		return false;
	}
	const JNINativeMethod callbacks[] = {
		{"nativeOnPcm", "(J[SII)V", reinterpret_cast<void *>(on_pcm)},
		{"nativePageQuery", "(JIILjava/lang/String;)Z", reinterpret_cast<void *>(request_page_query)},
	};
	const jint result = env->RegisterNatives(jni.cls.value, callbacks, 2);
	if (env.failed() || result != JNI_OK) {
		return false;
	}
	env->CallStaticVoidMethod(jni.cls.value, jni.enable_natives, jboolean(true));
	if (env.failed()) {
		env->UnregisterNatives(jni.cls.value);
		env.failed();
		return false;
	}
	natives_registered = true;
	return true;
}

template<typename... Args> void call(browser_host *host, jmethodID Methods::*method_id, Args... args)
{
	Env env;
	if (!env) {
		return;
	}
	if (const auto id = methods(env).*method_id) {
		env->CallVoidMethod(host->object, id, args...);
	}
	env.failed();
}
} // namespace

browser_host::~browser_host()
{
	if (session) {
		std::lock_guard lock(sessions_mutex);
		sessions.erase(session);
	}
}

void browser_jni_shutdown(void)
{
	std::lock_guard registration_lock(registration_mutex);
	if (!natives_registered) {
		return;
	}
	natives_registered = false;
	{
		std::lock_guard lock(sessions_mutex);
		sessions.clear();
	}

	Env env;
	if (env.get()) {
		const auto &jni = methods(env);
		// Stop Java from entering the native function and wait for in-flight callbacks.
		env->CallStaticVoidMethod(jni.cls.value, jni.enable_natives, jboolean(false));
		if (!env.failed()) {
			const jint result = env->UnregisterNatives(jni.cls.value);
			if (!env.failed() && result == JNI_OK) {
				return;
			}
		}
	}
	blog(LOG_WARNING, "android-browser: could not unregister callbacks from Java");
}

browser_host *browser_host_create(ANativeWindow *window, int width, int height, const char *url, const char *css,
				  bool desktop_mode, bool fit_width, int page_permissions, browser_audio_cb audio,
				  void *param)
{
	Env env(Env::Attachment::Thread);
	if (!env || !env.context()) {
		return nullptr;
	}
	const auto &jni = methods(env);
	if (!jni.create || !jni.close || !jni.failed || !jni.release_surface) {
		return nullptr;
	}
	const auto jurl = java_string(env, url);
	const auto jcss = java_string(env, css);
	if (!jurl || !jcss) {
		return nullptr;
	}
	auto host = std::make_unique<browser_host>();
	if (register_natives(env, jni)) {
		host->session = add_session(audio, param, page_permissions);
	} else if (audio || page_permissions) {
		blog(LOG_WARNING, "android-browser: Java callbacks are unavailable");
	}

	const auto surface = ANativeWindow_toSurface(env.get(), window);
	if (env.failed() || !surface) {
		return nullptr;
	}
	const auto object = env->CallStaticObjectMethod(jni.cls.value, jni.create, env.context(), surface, jint(width),
							jint(height), jurl, jcss, jboolean(desktop_mode),
							jboolean(fit_width), host->session,
							jboolean(audio && host->session));
	if (env.failed() || !object) {
		env->CallVoidMethod(surface, jni.release_surface);
		env.failed();
		return nullptr;
	}
	// Java owns the Surface once its host has been created.
	host->object = env->NewGlobalRef(object);
	if (env.failed() || !host->object) {
		env->CallVoidMethod(object, jni.close);
		env.failed();
		return nullptr;
	}
	if (host->session) {
		std::lock_guard lock(sessions_mutex);
		if (const auto it = sessions.find(host->session); it != sessions.end()) {
			it->second.object = host->object;
		}
	}
	return host.release();
}

void browser_host_revoke_page_permissions(browser_host *host)
{
	{
		std::lock_guard lock(sessions_mutex);
		if (const auto it = sessions.find(host->session); it != sessions.end()) {
			it->second.permissions = -1;
		}
	}
	call(host, &Methods::revoke_permissions);
}

void browser_host_destroy(browser_host *host)
{
	const auto object = host->object;
	delete host;

	Env env;
	// Closing and deleting the global reference do not require a local frame.
	if (!env.get()) {
		blog(LOG_WARNING, "android-browser: no JNI environment for WebView cleanup");
		return;
	}
	env->CallVoidMethod(object, methods(env).close);
	env.failed();
	env->DeleteGlobalRef(object);
}

bool browser_host_failed(browser_host *host)
{
	Env env(Env::Attachment::Thread);
	if (!env) {
		return true;
	}
	const auto failed = env->CallBooleanMethod(host->object, methods(env).failed);
	return env.failed() || failed;
}

void browser_host_reload(browser_host *host)
{
	call(host, &Methods::reload);
}

void browser_host_go_back(browser_host *host)
{
	call(host, &Methods::back);
}

void browser_host_set_visible(browser_host *host, bool visible)
{
	call(host, &Methods::visible, jboolean(visible));
}

void browser_host_touch(browser_host *host, int x, int y, int action)
{
	call(host, &Methods::touch, jint(x), jint(y), jint(action));
}

void browser_host_touch_multi(browser_host *host, int action, int x0, int y0, int x1, int y1)
{
	call(host, &Methods::multi, jint(action), jint(x0), jint(y0), jint(x1), jint(y1));
}

void browser_host_right_click(browser_host *host, int x, int y)
{
	call(host, &Methods::right, jint(x), jint(y));
}

void browser_host_wheel(browser_host *host, int x, int y, int dx, int dy)
{
	call(host, &Methods::wheel, jint(x), jint(y), jint(dx), jint(dy));
}
