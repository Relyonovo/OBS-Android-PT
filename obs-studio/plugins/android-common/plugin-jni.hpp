/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <jni.h>
#include <obs-android.h>
#include <string>

namespace android_jni {

class Env {
	struct ThreadAttachment {
		JavaVM *vm = nullptr;
		~ThreadAttachment()
		{
			if (vm)
				vm->DetachCurrentThread();
		}
	};

	JavaVM *vm = static_cast<JavaVM *>(obs_android_get_java_vm());
	JNIEnv *env = nullptr;
	bool attached = false;
	bool frame = false;

public:
	enum class Attachment { Scoped, Thread };

	explicit Env(Attachment lifetime = Attachment::Scoped)
	{
		if (!vm)
			return;
		const jint status = vm->GetEnv(reinterpret_cast<void **>(&env), JNI_VERSION_1_6);
		if (status == JNI_EDETACHED) {
			attached = vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
			if (!attached)
				return;
			if (lifetime == Attachment::Thread) {
				static thread_local ThreadAttachment owner;
				owner.vm = vm;
				attached = false;
			}
		} else if (status != JNI_OK) {
			return;
		}
		frame = env->PushLocalFrame(16) == JNI_OK;
		if (!frame)
			failed();
	}
	~Env()
	{
		if (frame)
			env->PopLocalFrame(nullptr);
		if (attached)
			vm->DetachCurrentThread();
	}
	Env(const Env &) = delete;
	Env &operator=(const Env &) = delete;
	explicit operator bool() const { return frame; }
	JNIEnv *operator->() const { return env; }
	JNIEnv *get() const { return env; }
	jobject context() const { return static_cast<jobject>(obs_android_get_app_context()); }

	bool failed() const
	{
		if (!env->ExceptionCheck())
			return false;
		env->ExceptionDescribe();
		env->ExceptionClear();
		return true;
	}

	jclass load(const char *name) const
	{
		jobject ctx = context();
		if (!ctx)
			return nullptr;
		jclass context_class = env->GetObjectClass(ctx);
		if (failed() || !context_class)
			return nullptr;
		jmethodID get_loader = env->GetMethodID(context_class, "getClassLoader", "()Ljava/lang/ClassLoader;");
		if (failed() || !get_loader)
			return nullptr;
		jobject loader = env->CallObjectMethod(ctx, get_loader);
		if (failed() || !loader)
			return nullptr;
		jclass loader_class = env->GetObjectClass(loader);
		if (failed() || !loader_class)
			return nullptr;
		jmethodID load_class =
			env->GetMethodID(loader_class, "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;");
		if (failed() || !load_class)
			return nullptr;
		jstring java_name = env->NewStringUTF(name);
		if (failed() || !java_name)
			return nullptr;
		auto result = static_cast<jclass>(env->CallObjectMethod(loader, load_class, java_name));
		return failed() ? nullptr : result;
	}

	std::string utf8(jstring text) const
	{
		if (!text)
			return {};
		jclass cls = env->GetObjectClass(text);
		if (failed() || !cls)
			return {};
		jmethodID bytes_method = env->GetMethodID(cls, "getBytes", "(Ljava/lang/String;)[B");
		if (failed() || !bytes_method)
			return {};
		jstring charset = env->NewStringUTF("UTF-8");
		if (failed() || !charset)
			return {};
		auto bytes = static_cast<jbyteArray>(env->CallObjectMethod(text, bytes_method, charset));
		if (failed() || !bytes)
			return {};
		std::string value(env->GetArrayLength(bytes), '\0');
		if (!value.empty())
			env->GetByteArrayRegion(bytes, 0, static_cast<jsize>(value.size()),
						reinterpret_cast<jbyte *>(value.data()));
		return failed() ? std::string{} : value;
	}
};

class GlobalClass {
public:
	explicit GlobalClass(const Env &env, const char *name)
	{
		jclass local = env.load(name);
		if (local) {
			value = static_cast<jclass>(env->NewGlobalRef(local));
			env.failed();
		}
	}
	~GlobalClass()
	{
		Env env;
		if (env && value)
			env->DeleteGlobalRef(value);
	}
	GlobalClass(const GlobalClass &) = delete;
	GlobalClass &operator=(const GlobalClass &) = delete;

	jclass value = nullptr;
};

} // namespace android_jni
