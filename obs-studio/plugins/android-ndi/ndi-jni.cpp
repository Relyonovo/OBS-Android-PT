/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "ndi-jni.h"
#include "../android-common/plugin-jni.hpp"

#include <algorithm>
#include <cstdio>
#include <string_view>

using android_jni::Env;
using android_jni::GlobalClass;

namespace {
struct Host {
	GlobalClass cls;
	jmethodID acquire = nullptr;
	jmethodID release = nullptr;
	jmethodID peers = nullptr;
	jmethodID lib_dir = nullptr;
	bool ready = false;

	explicit Host(const Env &env) : cls(env, "com.obsproject.studio.ObsNdiHost")
	{
		if (!cls.value)
			return;
		const auto method = [&](const char *name, const char *signature) {
			const auto id = env->GetStaticMethodID(cls.value, name, signature);
			return env.failed() ? nullptr : id;
		};
		const auto install = method("install", "(Landroid/content/Context;)Z");
		acquire = method("acquireDiscovery", "()Z");
		release = method("releaseDiscovery", "()V");
		peers = method("snapshotPeers", "()Ljava/lang/String;");
		lib_dir = method("nativeLibDir", "()Ljava/lang/String;");
		if (install && acquire && release && peers && lib_dir) {
			const jboolean ok = env->CallStaticBooleanMethod(cls.value, install, env.context());
			ready = !env.failed() && ok;
		}
	}
};

const Host *get_host(const Env &env)
{
	if (!env || !env.context())
		return nullptr;
	static const Host host(env);
	return host.ready ? &host : nullptr;
}

void copy_field(char *out, size_t capacity, std::string_view value)
{
	size_t n = std::min(value.size(), capacity - 1);
	while (n < value.size() && n > 0 && (static_cast<unsigned char>(value[n]) & 0xc0) == 0x80)
		--n;
	value.copy(out, n);
	out[n] = '\0';
}
} // namespace

bool ndi_jni_acquire_discovery(void)
{
	Env env;
	const Host *host = get_host(env);
	if (!host)
		return false;
	const jboolean ok = env->CallStaticBooleanMethod(host->cls.value, host->acquire);
	return !env.failed() && ok;
}

void ndi_jni_release_discovery(void)
{
	Env env;
	if (const Host *host = get_host(env)) {
		env->CallStaticVoidMethod(host->cls.value, host->release);
		env.failed();
	}
}

int ndi_jni_enum_peers(struct ndi_jni_peer *out, int max)
{
	Env env;
	const Host *host = get_host(env);
	if (!host || !out || max <= 0)
		return 0;
	auto result = static_cast<jstring>(env->CallStaticObjectMethod(host->cls.value, host->peers));
	if (env.failed() || !result)
		return -1;
	const std::string snapshot = env.utf8(result);
	std::string_view rest(snapshot);
	int count = 0;
	while (!rest.empty() && count < max) {
		const size_t separator = rest.find(';');
		const auto entry = rest.substr(0, separator);
		const size_t field = entry.find('|');
		if (field != std::string_view::npos) {
			copy_field(out[count].name, sizeof(out[count].name), entry.substr(0, field));
			copy_field(out[count].address, sizeof(out[count].address), entry.substr(field + 1));
			++count;
		}
		if (separator == std::string_view::npos)
			break;
		rest.remove_prefix(separator + 1);
	}
	return count;
}

bool ndi_jni_native_lib_dir(char *out, size_t size)
{
	if (!out || !size)
		return false;
	out[0] = '\0';
	Env env;
	const Host *host = get_host(env);
	if (!host)
		return false;
	auto result = static_cast<jstring>(env->CallStaticObjectMethod(host->cls.value, host->lib_dir));
	if (env.failed())
		return false;
	const std::string dir = env.utf8(result);
	if (dir.empty() || dir.size() >= size)
		return false;
	copy_field(out, size, dir);
	return true;
}
