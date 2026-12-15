/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * fcl-capture.c —— 「FCL 游戏源」：接收 FCL 客户端主动送来的帧
 *
 * 配套改动在 FCL 侧（fork 构建，包名 com.tungsten.fcl.debug）：它在每次
 * eglSwapBuffers 之前把后台缓冲读出来，按下面的帧头经 TCP 127.0.0.1:39187 发过来。
 * 这是「客户端送帧」路线：帧不进系统合成器，OBS 直接拿到游戏画面。
 *
 * 帧头（小端，32 字节）：
 *   u32 magic('OBSF') u32 version u32 width u32 height u32 stride u32 payload u64 timestamp_ns
 *
 * 监听器是进程级单例：多个「FCL 游戏源」实例共享同一路帧流，
 * 否则第二个实例 bind 同一端口会失败、界面上永远“等待连接”。
 */
#include <android/hardware_buffer.h>
#include <android/hardware_buffer_jni.h>
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <obs-module.h>
#include <obs-android.h>
#include <jni.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <util/platform.h>

#define FCL_CAP_PORT 39187
#define FCL_CAP_MAGIC 0x4F425346u /* 'OBSF' */
#define FCL_CAP_VERSION 1u
#define FCL_CAP_MAX_W 2560
#define FCL_CAP_MAX_H 1440
#define FCL_CTL_MAGIC 0x4F425343u /* 'OBSC'：OBS→FCL 的控制包 */
#define FCL_AHB_MAGIC 0x4F425341u /* 'OBSA'：零拷贝帧头 */
#define FCL_AHB_SOCKET "fcl_ahb"
#define FCL_DEFAULT_FPS 30
#define FCL_DEFAULT_MAX_WIDTH 1280

struct fcl_frame_header {
	uint32_t magic;
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t payload;
	uint64_t timestamp_ns;
};

struct fcl_ctl {
	uint32_t magic;
	uint32_t fps;
	uint32_t max_width;
	uint32_t reserved;
};

struct fcl_shared {
	pthread_t thread;
	volatile bool stopping;
	volatile bool started;
	int listen_fd;
	pthread_mutex_t lock;
	uint8_t *frame;
	size_t frame_cap;
	uint32_t width;
	uint32_t height;
	uint64_t seq;
	volatile int client_fd;
	int fps;
	int max_width;
	/* 零拷贝通道 */
	int ahb_listen_fd;
	pthread_t ahb_thread;
	AHardwareBuffer *ahb;
	uint32_t ahb_w;
	uint32_t ahb_h;
	uint64_t ahb_seq;
};

static struct fcl_shared g_shared = {
	.listen_fd = -1,
	.ahb_listen_fd = -1,
	.client_fd = -1,
	.fps = FCL_DEFAULT_FPS,
	.max_width = FCL_DEFAULT_MAX_WIDTH,
	.lock = PTHREAD_MUTEX_INITIALIZER,
};

/* 把当前帧率下发给已连接的 FCL；未连接时静默忽略。 */
static void send_ctl_locked(void)
{
	if (g_shared.client_fd < 0)
		return;
	struct fcl_ctl ctl = {.magic = FCL_CTL_MAGIC,
			      .fps = (uint32_t)g_shared.fps,
			      .max_width = (uint32_t)g_shared.max_width,
			      .reserved = 0};
	send(g_shared.client_fd, &ctl, sizeof(ctl), MSG_NOSIGNAL);
}

struct fcl_capture {
	obs_source_t *source;
	uint64_t rendered_seq;
	gs_texture_t *tex;
	/* 零拷贝路径 */
	gs_android_external_texture_t *ext;
	uint32_t ext_w;
	uint32_t ext_h;
	uint64_t rendered_ahb_seq;
	gs_texture_t *ahb_tex;
	/* Binder 通道（ContentProvider）已消费到的序号 */
	long provider_seq;
	/* 零拷贝帧的 acquire fence（-1 表示无） */
	int pending_fence;
	/* 统计/状态 */
	uint64_t provider_frames;
	uint64_t dropped_frames;
	uint64_t zero_copy_frames;
	uint64_t cpu_frames;
	uint64_t stat_window_ns;
	uint32_t stat_window_frames;
	uint32_t window_fps;
	char status_text[512];
	uint64_t status_pushed_ns;
	uint64_t status_log_ns;
	/* 音频 */
	bool audio_enabled;
	bool audio_started;
	uint64_t audio_next_try_ns;
	/* 直采（实验）：把 AHB 直接当 GL_TEXTURE_2D 给基础 effect 采样，省一次全屏拷贝 */
	bool direct;
	bool direct_flip;
};

/* 定义在后面（find_app_class 之后），这里先给 create/update/destroy 用 */
static JNIEnv *fcl_jni_env(void);
static bool ensure_jni(JNIEnv *env);
static void fcl_audio_stop(bool call_java);
static bool fcl_audio_owned_by(struct fcl_capture *c);
static void fcl_audio_release_sink(void);

static bool read_fully(int fd, void *buf, size_t size)
{
	uint8_t *p = buf;
	size_t got = 0;
	while (got < size) {
		ssize_t n = recv(fd, p + got, size - got, 0);
		if (n == 0)
			return false;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		got += (size_t)n;
	}
	return true;
}

static void store_frame(const uint8_t *data, uint32_t w, uint32_t h)
{
	const size_t bytes = (size_t)w * (size_t)h * 4u;

	pthread_mutex_lock(&g_shared.lock);
	if (g_shared.frame_cap < bytes) {
		uint8_t *next = realloc(g_shared.frame, bytes);
		if (!next) {
			pthread_mutex_unlock(&g_shared.lock);
			return;
		}
		g_shared.frame = next;
		g_shared.frame_cap = bytes;
	}
	memcpy(g_shared.frame, data, bytes);
	g_shared.width = w;
	g_shared.height = h;
	g_shared.seq++;

	const uint64_t seq = g_shared.seq;
	pthread_mutex_unlock(&g_shared.lock);

	if (seq == 1)
		blog(LOG_INFO, "[FCL 游戏源] 收到首帧 %ux%u（%u 字节）", w, h, (unsigned)bytes);
	else if (seq % 300 == 0)
		blog(LOG_INFO, "[FCL 游戏源] 已接收 %llu 帧，最近 %ux%u", (unsigned long long)seq, w, h);
}

static void serve_client(int fd)
{
	uint8_t *payload = NULL;
	size_t payload_cap = 0;

	while (!g_shared.stopping) {
		struct fcl_frame_header hdr;
		if (!read_fully(fd, &hdr, sizeof(hdr)))
			break;
		if (hdr.magic != FCL_CAP_MAGIC || hdr.version != FCL_CAP_VERSION || hdr.width == 0 ||
		    hdr.height == 0 || hdr.width > FCL_CAP_MAX_W || hdr.height > FCL_CAP_MAX_H)
			break;

		const size_t need = (size_t)hdr.width * (size_t)hdr.height * 4u;
		if (hdr.payload != need)
			break;

		if (payload_cap < need) {
			uint8_t *next = realloc(payload, need);
			if (!next)
				break;
			payload = next;
			payload_cap = need;
		}
		if (!read_fully(fd, payload, need))
			break;

		store_frame(payload, hdr.width, hdr.height);
	}

	free(payload);
}

/* ---- 零拷贝通道：接收 AHardwareBuffer 句柄 ---- */

static bool read_fully2(int fd, void *buf, size_t size)
{
	uint8_t *p = buf;
	size_t got = 0;
	while (got < size) {
		ssize_t n = recv(fd, p + got, size - got, 0);
		if (n == 0)
			return false;
		if (n < 0) {
			if (errno == EINTR)
				continue;
			return false;
		}
		got += (size_t)n;
	}
	return true;
}

static void *ahb_thread(void *unused)
{
	UNUSED_PARAMETER(unused);

	while (!g_shared.stopping) {
		struct sockaddr_un addr;
		socklen_t addr_len = sizeof(addr);
		int fd = accept(g_shared.ahb_listen_fd, (struct sockaddr *)&addr, &addr_len);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EBADF || errno == EINVAL)
				break;
			usleep(200 * 1000);
			continue;
		}

		blog(LOG_INFO, "[FCL 游戏源] 零拷贝通道已连接");
		while (!g_shared.stopping) {
			struct fcl_frame_header hdr;
			if (!read_fully2(fd, &hdr, sizeof(hdr)))
				break;
			if (hdr.magic != FCL_AHB_MAGIC || hdr.width == 0 || hdr.height == 0 ||
			    hdr.width > FCL_CAP_MAX_W || hdr.height > FCL_CAP_MAX_H)
				break;

			AHardwareBuffer *incoming = NULL;
			if (AHardwareBuffer_recvHandleFromUnixSocket(fd, &incoming) != 0 || !incoming) {
				blog(LOG_WARNING, "[FCL 游戏源] 接收共享缓冲失败");
				break;
			}

			pthread_mutex_lock(&g_shared.lock);
			AHardwareBuffer *old = g_shared.ahb;
			g_shared.ahb = incoming;
			g_shared.ahb_w = hdr.width;
			g_shared.ahb_h = hdr.height;
			g_shared.ahb_seq++;
			pthread_mutex_unlock(&g_shared.lock);

			if (old)
				AHardwareBuffer_release(old);
		}
		close(fd);
		if (!g_shared.stopping)
			blog(LOG_INFO, "[FCL 游戏源] 零拷贝通道断开");
	}
	return NULL;
}

static void start_ahb_listener(void)
{
	if (g_shared.ahb_listen_fd >= 0)
		return;

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return;

	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	addr.sun_path[0] = '\0'; /* abstract namespace */
	strncpy(addr.sun_path + 1, FCL_AHB_SOCKET, sizeof(addr.sun_path) - 2);
	const socklen_t len =
		(socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(FCL_AHB_SOCKET));

	if (bind(fd, (struct sockaddr *)&addr, len) != 0 || listen(fd, 1) != 0) {
		blog(LOG_WARNING, "[FCL 游戏源] 零拷贝监听失败：%s", strerror(errno));
		close(fd);
		return;
	}

	g_shared.ahb_listen_fd = fd;
	if (pthread_create(&g_shared.ahb_thread, NULL, ahb_thread, NULL) != 0) {
		close(fd);
		g_shared.ahb_listen_fd = -1;
		return;
	}
	blog(LOG_INFO, "[FCL 游戏源] 零拷贝监听已启动（@%s）", FCL_AHB_SOCKET);
}

static void *capture_thread(void *unused)
{
	UNUSED_PARAMETER(unused);

	while (!g_shared.stopping) {
		struct sockaddr_in addr;
		socklen_t addr_len = sizeof(addr);
		int fd = accept(g_shared.listen_fd, (struct sockaddr *)&addr, &addr_len);
		if (fd < 0) {
			if (errno == EINTR)
				continue;
			if (errno == EBADF || errno == EINVAL)
				break;
			usleep(200 * 1000);
			continue;
		}

		int one = 1;
		setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		pthread_mutex_lock(&g_shared.lock);
		g_shared.client_fd = fd;
		send_ctl_locked();
		pthread_mutex_unlock(&g_shared.lock);
		blog(LOG_INFO, "[FCL 游戏源] FCL 已连接，开始接收帧（要求 %d fps）", g_shared.fps);
		serve_client(fd);
		pthread_mutex_lock(&g_shared.lock);
		g_shared.client_fd = -1;
		pthread_mutex_unlock(&g_shared.lock);
		close(fd);
		if (!g_shared.stopping)
			blog(LOG_INFO, "[FCL 游戏源] FCL 连接结束，等待重连");
	}
	return NULL;
}

static void start_listener(void)
{
	if (g_shared.started)
		return;
	g_shared.started = true;

	g_shared.listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (g_shared.listen_fd < 0) {
		blog(LOG_WARNING, "[FCL 游戏源] socket() 失败：%s", strerror(errno));
		return;
	}

	int one = 1;
	setsockopt(g_shared.listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(FCL_CAP_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(g_shared.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
	    listen(g_shared.listen_fd, 1) != 0) {
		blog(LOG_WARNING, "[FCL 游戏源] 监听 %d 端口失败：%s", FCL_CAP_PORT, strerror(errno));
		close(g_shared.listen_fd);
		g_shared.listen_fd = -1;
		return;
	}

	if (pthread_create(&g_shared.thread, NULL, capture_thread, NULL) != 0) {
		close(g_shared.listen_fd);
		g_shared.listen_fd = -1;
		return;
	}

	blog(LOG_INFO, "[FCL 游戏源] 已开始监听 127.0.0.1:%d", FCL_CAP_PORT);
}

static const char *fcl_capture_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "FCL 游戏源";
}

static int clamp_width(int width)
{
	if (width < 320)
		return 320;
	if (width > 1920)
		return 1920;
	return width;
}

static uint32_t clamp_fps(int fps)
{
	if (fps < 1)
		return 1;
	if (fps > 60)
		return 60;
	return (uint32_t)fps;
}

static void *fcl_capture_create(obs_data_t *settings, obs_source_t *source)
{
	obs_data_set_default_int(settings, "fps", FCL_DEFAULT_FPS);
	obs_data_set_default_int(settings, "max_width", FCL_DEFAULT_MAX_WIDTH);
	obs_data_set_default_bool(settings, "audio", true);
	obs_data_set_default_bool(settings, "direct", false);
	obs_data_set_default_bool(settings, "direct_flip", true);
	g_shared.fps = (int)clamp_fps((int)obs_data_get_int(settings, "fps"));
	g_shared.max_width = clamp_width((int)obs_data_get_int(settings, "max_width"));

	struct fcl_capture *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	c->source = source;
	c->pending_fence = -1;
	c->audio_enabled = obs_data_get_bool(settings, "audio");
	c->direct = obs_data_get_bool(settings, "direct");
	c->direct_flip = obs_data_get_bool(settings, "direct_flip");
	c->stat_window_ns = os_gettime_ns();
	start_listener();
	start_ahb_listener();
	return c;
}

static void fcl_capture_update(void *data, obs_data_t *settings)
{
	struct fcl_capture *c = data;
	const int fps = (int)clamp_fps((int)obs_data_get_int(settings, "fps"));
	const int width = clamp_width((int)obs_data_get_int(settings, "max_width"));
	pthread_mutex_lock(&g_shared.lock);
	const bool changed = fps != g_shared.fps || width != g_shared.max_width;
	g_shared.fps = fps;
	g_shared.max_width = width;
	if (changed)
		send_ctl_locked();
	pthread_mutex_unlock(&g_shared.lock);
	if (changed)
		blog(LOG_INFO, "[FCL 游戏源] 采集参数改为 %d fps / %d 宽", fps, width);
	if (c) {
		const bool new_direct = obs_data_get_bool(settings, "direct");
		if (new_direct != c->direct)
			blog(LOG_INFO, "[FCL 游戏源] 直采：%s", new_direct ? "开" : "关");
		c->direct = new_direct;
		c->direct_flip = obs_data_get_bool(settings, "direct_flip");
		const bool audio = obs_data_get_bool(settings, "audio");
		if (audio != c->audio_enabled) {
			c->audio_enabled = audio;
			if (!audio && c->audio_started) {
				if (fcl_audio_owned_by(c))
					fcl_audio_stop(true);
				c->audio_started = false;
				blog(LOG_INFO, "[FCL 游戏源] 系统内录已停止（关闭音频）");
			}
		}
	}
}

static void fcl_capture_destroy(void *data)
{
	struct fcl_capture *c = data;
	if (!c)
		return;
	if (c->pending_fence >= 0) {
		close(c->pending_fence);
		c->pending_fence = -1;
	}
	if (c->audio_started && fcl_audio_owned_by(c))
		fcl_audio_stop(true);
	if (c->tex)
		gs_texture_destroy(c->tex);
	if (c->ext)
		gs_android_external_texture_destroy(c->ext);
	free(c);
}

static uint32_t fcl_capture_width(void *data)
{
	UNUSED_PARAMETER(data);
	return g_shared.ahb ? g_shared.ahb_w : g_shared.width;
}

static uint32_t fcl_capture_height(void *data)
{
	UNUSED_PARAMETER(data);
	return g_shared.ahb ? g_shared.ahb_h : g_shared.height;
}

/* native 线程上 FindClass 只能找到系统类；应用类要走 App Context 的 ClassLoader。 */
static jclass find_app_class(JNIEnv *env, const char *name)
{
	jobject context = obs_android_get_app_context();
	if (!context)
		return NULL;

	jclass context_cls = (*env)->FindClass(env, "android/content/Context");
	if (!context_cls)
		return NULL;
	jmethodID get_class_loader =
		(*env)->GetMethodID(env, context_cls, "getClassLoader", "()Ljava/lang/ClassLoader;");
	if (!get_class_loader)
		return NULL;
	jobject loader = (*env)->CallObjectMethod(env, context, get_class_loader);
	if (!loader)
		return NULL;

	jclass loader_cls = (*env)->FindClass(env, "java/lang/ClassLoader");
	if (!loader_cls)
		return NULL;
	jmethodID load_class = (*env)->GetMethodID(env, loader_cls, "loadClass",
						   "(Ljava/lang/String;)Ljava/lang/Class;");
	if (!load_class)
		return NULL;
	jstring jname = (*env)->NewStringUTF(env, name);
	jclass result = (jclass)(*env)->CallObjectMethod(env, loader, load_class, jname);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		result = NULL;
	}
	return result;
}

/* ---- JNI 缓存：类和方法只查一次，避免每帧走 ClassLoader ---- */
static pthread_mutex_t g_jni_lock = PTHREAD_MUTEX_INITIALIZER;
static jclass g_host_cls;
static jmethodID g_m_seq;
static jmethodID g_m_buf;
static jmethodID g_m_w;
static jmethodID g_m_h;
static jmethodID g_m_fence;
static jclass g_audio_cls;
static jmethodID g_m_audio_start;
static jmethodID g_m_audio_stop;
static jmethodID g_m_audio_running;
static bool g_audio_native_registered;
static bool g_class_missing_logged;

/* ---- 系统内录（AudioPlaybackCapture：Java FclCaptureAudio → 这里的回调） ---- */
static pthread_mutex_t g_audio_lock = PTHREAD_MUTEX_INITIALIZER;
static obs_source_t *g_audio_sink;
static jlong g_audio_session;
static uint64_t g_audio_ts;
static uint32_t g_audio_ts_rate;
static uint64_t g_audio_pushes;
static uint64_t g_audio_frames_total;
static int g_audio_peak_win;
static int g_audio_peak_all;
static bool g_audio_nonzero_logged;

static void JNICALL fcl_audio_on_pcm(JNIEnv *env, jclass cls, jlong session, jshortArray pcm, jint frames,
				     jint rate, jint channels)
{
	UNUSED_PARAMETER(cls);
	if (!pcm || frames <= 0 || rate <= 0 || (channels != 1 && channels != 2))
		return;

	const jsize n = (*env)->GetArrayLength(env, pcm);
	if (n <= 0 || (int64_t)frames * channels > (int64_t)n)
		return;

	pthread_mutex_lock(&g_audio_lock);
	obs_source_t *sink = (session != 0 && session == g_audio_session) ? g_audio_sink : NULL;
	if (sink)
		obs_source_get_ref(sink);
	pthread_mutex_unlock(&g_audio_lock);
	if (!sink)
		return;

	jshort *data = (*env)->GetShortArrayElements(env, pcm, NULL);
	if (!data) {
		(*env)->ExceptionClear(env);
		obs_source_release(sink);
		return;
	}

	int peak = 0;
	const int32_t samples = (int32_t)frames * channels;
	for (int32_t i = 0; i < samples; i++) {
		const int v = data[i] < 0 ? -(int)data[i] : (int)data[i];
		if (v > peak)
			peak = v;
	}

	const uint64_t now = os_gettime_ns();
	const uint64_t dur_ns = (uint64_t)frames * 1000000000ULL / (uint64_t)rate;
	const uint64_t block_start = now > dur_ns ? now - dur_ns : now;

	pthread_mutex_lock(&g_audio_lock);
	if (g_audio_ts == 0 || g_audio_ts_rate != (uint32_t)rate ||
	    block_start > g_audio_ts + 100000000ULL || g_audio_ts > block_start + 100000000ULL) {
		g_audio_ts = block_start;
		g_audio_ts_rate = (uint32_t)rate;
	}
	const uint64_t ts = g_audio_ts;
	g_audio_ts += dur_ns;
	g_audio_pushes++;
	g_audio_frames_total += (uint64_t)frames;
	if (peak > g_audio_peak_win)
		g_audio_peak_win = peak;
	if (peak > g_audio_peak_all)
		g_audio_peak_all = peak;
	const bool first_nonzero = peak > 0 && !g_audio_nonzero_logged;
	if (first_nonzero)
		g_audio_nonzero_logged = true;
	const bool log_now = (g_audio_pushes == 1 || (g_audio_pushes % 300) == 0);
	const int win = g_audio_peak_win;
	const int all = g_audio_peak_all;
	if (log_now)
		g_audio_peak_win = 0;
	pthread_mutex_unlock(&g_audio_lock);

	struct obs_source_audio out = {0};
	out.data[0] = (const uint8_t *)data;
	out.frames = (uint32_t)frames;
	out.format = AUDIO_FORMAT_16BIT;
	out.speakers = (channels == 1) ? SPEAKERS_MONO : SPEAKERS_STEREO;
	out.samples_per_sec = (uint32_t)rate;
	out.timestamp = ts;
	obs_source_output_audio(sink, &out);

	(*env)->ReleaseShortArrayElements(env, pcm, data, JNI_ABORT);
	obs_source_release(sink);

	if (first_nonzero)
		blog(LOG_INFO, "[FCL 游戏源] 内录第一次量到非零样本（峰值 %d/32767，第 %llu 发）", peak,
		     (unsigned long long)g_audio_pushes);
	if (log_now)
		blog(LOG_INFO, "[FCL 游戏源] 内录第 %llu 发（本批 %d 帧，累计 %.1f 秒；峰值 %d，本场峰值 %d）",
		     (unsigned long long)g_audio_pushes, (int)frames,
		     (double)g_audio_frames_total / (double)rate, win, all);
}

static JNIEnv *fcl_jni_env(void)
{
	JavaVM *vm = (JavaVM *)obs_android_get_java_vm();
	if (!vm)
		return NULL;
	JNIEnv *env = NULL;
	if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK)
			return NULL;
	}
	return env;
}

static bool ensure_jni(JNIEnv *env)
{
	if (!env)
		return false;
	pthread_mutex_lock(&g_jni_lock);
	if (!g_host_cls) {
		jclass local = find_app_class(env, "com.obsproject.studio.FclCaptureHost");
		if (local) {
			g_host_cls = (jclass)(*env)->NewGlobalRef(env, local);
			(*env)->DeleteLocalRef(env, local);
			g_m_seq = (*env)->GetStaticMethodID(env, g_host_cls, "sequence", "()J");
			g_m_buf = (*env)->GetStaticMethodID(env, g_host_cls, "buffer",
							   "()Landroid/hardware/HardwareBuffer;");
			g_m_w = (*env)->GetStaticMethodID(env, g_host_cls, "width", "()I");
			g_m_h = (*env)->GetStaticMethodID(env, g_host_cls, "height", "()I");
			g_m_fence = (*env)->GetStaticMethodID(env, g_host_cls, "takeFenceFd", "()I");
			if ((*env)->ExceptionCheck(env)) {
				(*env)->ExceptionClear(env);
				g_m_fence = NULL;
			}
			if (!g_m_seq || !g_m_buf || !g_m_w || !g_m_h) {
				blog(LOG_WARNING, "[FCL 游戏源] FclCaptureHost JNI 方法不全");
				(*env)->DeleteGlobalRef(env, g_host_cls);
				g_host_cls = NULL;
			}
		} else {
			if ((*env)->ExceptionCheck(env))
				(*env)->ExceptionClear(env);
			if (!g_class_missing_logged) {
				g_class_missing_logged = true;
				blog(LOG_WARNING,
				     "[FCL 游戏源] 找不到 FclCaptureHost 类（ClassLoader 也失败）");
			}
		}
	}
	if (!g_audio_cls) {
		jclass local = find_app_class(env, "com.obsproject.studio.FclCaptureAudio");
		if (local) {
			g_audio_cls = (jclass)(*env)->NewGlobalRef(env, local);
			(*env)->DeleteLocalRef(env, local);
			g_m_audio_start = (*env)->GetStaticMethodID(env, g_audio_cls, "start", "(J)[I");
			g_m_audio_stop = (*env)->GetStaticMethodID(env, g_audio_cls, "stop", "()V");
			g_m_audio_running =
				(*env)->GetStaticMethodID(env, g_audio_cls, "isRunning", "()Z");
			if ((*env)->ExceptionCheck(env)) {
				(*env)->ExceptionClear(env);
				(*env)->DeleteGlobalRef(env, g_audio_cls);
				g_audio_cls = NULL;
			}
			if (g_audio_cls && !g_audio_native_registered) {
				const JNINativeMethod cb = {"nativeOnPcm", "(J[SIII)V",
							    (void *)fcl_audio_on_pcm};
				if ((*env)->RegisterNatives(env, g_audio_cls, &cb, 1) == JNI_OK) {
					g_audio_native_registered = true;
				} else if ((*env)->ExceptionCheck(env)) {
					(*env)->ExceptionClear(env);
				}
			}
		}
	}
	const bool ok = g_host_cls != NULL;
	pthread_mutex_unlock(&g_jni_lock);
	return ok;
}

static void fcl_audio_release_sink(void)
{
	pthread_mutex_lock(&g_audio_lock);
	obs_source_t *old = g_audio_sink;
	g_audio_sink = NULL;
	g_audio_session = 0;
	pthread_mutex_unlock(&g_audio_lock);
	if (old)
		obs_source_release(old);
}

static void fcl_audio_stop(bool call_java)
{
	fcl_audio_release_sink();
	if (!call_java)
		return;
	JNIEnv *env = fcl_jni_env();
	if (!env || !ensure_jni(env) || !g_audio_cls || !g_m_audio_stop)
		return;
	(*env)->CallStaticVoidMethod(env, g_audio_cls, g_m_audio_stop);
	if ((*env)->ExceptionCheck(env))
		(*env)->ExceptionClear(env);
}

static bool fcl_audio_owned_by(struct fcl_capture *c)
{
	bool owned;
	pthread_mutex_lock(&g_audio_lock);
	owned = g_audio_sink == c->source;
	pthread_mutex_unlock(&g_audio_lock);
	return owned;
}

/* 音频状态机：随视频渲染周期性驱动；授权是异步的，拿到令牌再起 AudioRecord。 */
static void fcl_update_audio(struct fcl_capture *c, uint64_t now_ns)
{
	if (!c->audio_enabled) {
		if (c->audio_started) {
			if (fcl_audio_owned_by(c))
				fcl_audio_stop(true);
			c->audio_started = false;
		}
		return;
	}
	if (c->audio_started) {
		JNIEnv *env = fcl_jni_env();
		if (env && ensure_jni(env) && g_audio_cls && g_m_audio_running) {
			const jboolean running = (*env)->CallStaticBooleanMethod(
				env, g_audio_cls, g_m_audio_running);
			if ((*env)->ExceptionCheck(env)) {
				(*env)->ExceptionClear(env);
			} else if (!running) {
				c->audio_started = false;
				if (fcl_audio_owned_by(c))
					fcl_audio_stop(true);
				c->audio_next_try_ns = now_ns + 1000000000ULL;
			}
		}
		return;
	}
	if (now_ns < c->audio_next_try_ns)
		return;
	c->audio_next_try_ns = now_ns + 1000000000ULL;

	pthread_mutex_lock(&g_audio_lock);
	const bool sink_busy = g_audio_sink != NULL;
	pthread_mutex_unlock(&g_audio_lock);
	if (sink_busy)
		return;

	if (!obs_android_screen_ready())
		return;
	/* 0 = 已有投影令牌；1 = 已弹系统授权框（异步）；<0 = 失败 */
	const int r = obs_android_screen_request_consent();
	if (r != 0) {
		static uint64_t last_log_ns;
		if (now_ns > last_log_ns + 5000000000ULL) {
			last_log_ns = now_ns;
			blog(LOG_INFO, "[FCL 游戏源] 音频等待屏幕录制授权（%s）",
			     r > 0 ? "系统授权框已弹出" : "发起授权失败");
		}
		return;
	}

	JNIEnv *env = fcl_jni_env();
	if (!env || !ensure_jni(env) || !g_audio_cls || !g_m_audio_start)
		return;

	pthread_mutex_lock(&g_audio_lock);
	const jlong session = ++g_audio_session;
	g_audio_sink = obs_source_get_ref(c->source);
	pthread_mutex_unlock(&g_audio_lock);

	jintArray res =
		(jintArray)(*env)->CallStaticObjectMethod(env, g_audio_cls, g_m_audio_start, session);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		res = NULL;
	}
	jint fmt[2] = {0, 0};
	bool ok = false;
	if (res && (*env)->GetArrayLength(env, res) >= 2) {
		(*env)->GetIntArrayRegion(env, res, 0, 2, fmt);
		ok = fmt[0] > 0 && (fmt[1] == 1 || fmt[1] == 2);
	}
	if (res)
		(*env)->DeleteLocalRef(env, res);
	if (!ok) {
		fcl_audio_release_sink();
		blog(LOG_WARNING, "[FCL 游戏源] 系统内录启动失败（详见 OBS-screen 诊断）");
		return;
	}
	c->audio_started = true;
	blog(LOG_INFO, "[FCL 游戏源] 系统内录已启动（%d Hz, %d ch）", (int)fmt[0], (int)fmt[1]);
}

static void fcl_build_status(struct fcl_capture *c, char *buf, size_t size)
{
	const char *mode = "无信号";
	if (c->ahb_tex)
		mode = "零拷贝（GPU 共享缓冲）";
	else if (c->tex)
		mode = "回读（CPU）";
	const char *audio = "未启用";
	if (c->audio_enabled)
		audio = c->audio_started ? "已启动（系统内录）" : "等待屏幕录制授权";
	snprintf(buf, size,
		 "模式：%s\n采集分辨率：%ux%u\n接收帧率：%u fps\n累计：零拷贝 %llu 帧 / 回读 %llu 帧 / 丢帧 %llu\n音频：%s",
		 mode, (unsigned)g_shared.ahb_w, (unsigned)g_shared.ahb_h, (unsigned)c->window_fps,
		 (unsigned long long)c->zero_copy_frames, (unsigned long long)c->cpu_frames,
		 (unsigned long long)c->dropped_frames, audio);
}

static void fcl_update_status_prop(struct fcl_capture *c, uint64_t now_ns)
{
	if (now_ns - c->stat_window_ns >= 1000000000ULL) {
		const uint64_t dt = now_ns - c->stat_window_ns;
		c->window_fps = dt > 0 ? (uint32_t)((uint64_t)c->stat_window_frames * 1000000000ULL / dt) : 0;
		c->stat_window_frames = 0;
		c->stat_window_ns = now_ns;
		/* 每秒写一行日志，方便不开属性页时也能看 */
		if (now_ns - c->status_log_ns >= 5000000000ULL) {
			c->status_log_ns = now_ns;
			blog(LOG_INFO,
			     "[FCL 游戏源] 零拷贝 %llu / 回读 %llu / 丢帧 %llu，接收 %u fps，%ux%u，音频：%s",
			     (unsigned long long)c->zero_copy_frames,
			     (unsigned long long)c->cpu_frames,
			     (unsigned long long)c->dropped_frames, (unsigned)c->window_fps,
			     (unsigned)g_shared.ahb_w, (unsigned)g_shared.ahb_h,
			     !c->audio_enabled ? "未启用" : (c->audio_started ? "运行中" : "待授权"));
		}
	}
	if (now_ns - c->status_pushed_ns < 1000000000ULL)
		return;
	c->status_pushed_ns = now_ns;
	char text[512];
	fcl_build_status(c, text, sizeof(text));
	if (strcmp(text, c->status_text) != 0) {
		snprintf(c->status_text, sizeof(c->status_text), "%s", text);
		obs_source_update_properties(c->source);
	}
}

/* 轮询 Java 侧的 FclCaptureHost：FCL 通过 ContentProvider 送达的最新 AHardwareBuffer 与 fence。 */
static void poll_provider(struct fcl_capture *c)
{
	JavaVM *vm = (JavaVM *)obs_android_get_java_vm();
	if (!vm || !c)
		return;

	JNIEnv *env = NULL;
	if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
		if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK)
			return;
	}
	if (!ensure_jni(env))
		return;

	const jlong seq = (*env)->CallStaticLongMethod(env, g_host_cls, g_m_seq);
	if (seq <= 0 || seq == c->provider_seq)
		return;

	if (c->provider_seq > 0 && seq > c->provider_seq) {
		c->dropped_frames += (uint64_t)(seq - c->provider_seq - 1);
		c->provider_frames += (uint64_t)(seq - c->provider_seq);
	} else {
		c->provider_frames++;
	}

	jobject handle = (*env)->CallStaticObjectMethod(env, g_host_cls, g_m_buf);
	const jint w = (*env)->CallStaticIntMethod(env, g_host_cls, g_m_w);
	const jint h = (*env)->CallStaticIntMethod(env, g_host_cls, g_m_h);
	int fence_fd = -1;
	if (g_m_fence)
		fence_fd = (int)(*env)->CallStaticIntMethod(env, g_host_cls, g_m_fence);
	if ((*env)->ExceptionCheck(env)) {
		(*env)->ExceptionClear(env);
		if (fence_fd >= 0)
			close(fence_fd);
		fence_fd = -1;
	}

	if (handle) {
		AHardwareBuffer *ahb = AHardwareBuffer_fromHardwareBuffer(env, handle);
		if (ahb) {
			AHardwareBuffer_acquire(ahb);
			pthread_mutex_lock(&g_shared.lock);
			AHardwareBuffer *old = g_shared.ahb;
			g_shared.ahb = ahb;
			g_shared.ahb_w = (uint32_t)w;
			g_shared.ahb_h = (uint32_t)h;
			g_shared.ahb_seq++;
			pthread_mutex_unlock(&g_shared.lock);
			if (old)
				AHardwareBuffer_release(old);
		}
		(*env)->DeleteLocalRef(env, handle);
	}

	c->provider_seq = (long)seq;
	if (c->pending_fence >= 0)
		close(c->pending_fence);
	c->pending_fence = fence_fd;
	if (w > 0 && h > 0) {
		static bool first_logged;
		if (!first_logged) {
			first_logged = true;
			blog(LOG_INFO, "[FCL 游戏源] 通过 Binder 收到零拷贝帧 %dx%d（%s）", (int)w,
			     (int)h, fence_fd >= 0 ? "带 GPU fence" : "无 fence");
		}
	}
}

static void fcl_capture_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);

	struct fcl_capture *c = data;
	if (!c)
		return;

	const uint64_t now_ns = os_gettime_ns();
	const enum gs_color_space space = gs_get_color_space();
	/* 与屏幕源一致：Android 合成结果按线性 sRGB 混合。 */
	const bool prev_linear = gs_set_linear_srgb(space != GS_CS_SRGB);
	gs_texture_t *out_tex = NULL;
	uint32_t out_w = 0;
	uint32_t out_h = 0;

	poll_provider(c);
	fcl_update_audio(c, now_ns);

	/* 零拷贝路径优先：直接把共享缓冲挂成外部纹理，像素不过 CPU。 */
	pthread_mutex_lock(&g_shared.lock);
	AHardwareBuffer *buf = g_shared.ahb;
	const uint32_t aw = g_shared.ahb_w;
	const uint32_t ah = g_shared.ahb_h;
	const uint64_t aseq = g_shared.ahb_seq;
	if (buf)
		AHardwareBuffer_acquire(buf);
	pthread_mutex_unlock(&g_shared.lock);

	if (buf) {
		if (aseq != c->rendered_ahb_seq) {
			if (!c->ext || c->ext_w != aw || c->ext_h != ah) {
				if (c->ext)
					gs_android_external_texture_destroy(c->ext);
				c->ext = gs_android_external_texture_create(aw, ah);
				c->ext_w = aw;
				c->ext_h = ah;
				c->ahb_tex = NULL;
				if (c->ext)
					blog(LOG_INFO, "[FCL 游戏源] 外部纹理已创建 %ux%u", aw, ah);
			}
			if (c->ext) {
				const float transform[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
				gs_android_external_texture_set_direct(c->ext, c->direct);
				const bool set_ok = gs_android_external_texture_set_buffer(c->ext, buf);
				if (!set_ok) {
					static bool set_fail_logged;
					if (!set_fail_logged) {
						set_fail_logged = true;
						blog(LOG_WARNING, "[FCL 游戏源] 外部纹理 set_buffer 失败");
					}
				}
				const int fence_fd = c->pending_fence;
				c->pending_fence = -1;
				if (set_ok) {
					if (c->direct) {
						c->ahb_tex = gs_android_external_texture_render_direct(
							c->ext, fence_fd);
						if (!c->ahb_tex) {
							/* 直采失败（见 Android interop 的 GL 错误日志）：
							 * 本次会话退回 OES 路径，下一帧起照常出画面。 */
							static bool direct_fail_logged;
							if (!direct_fail_logged) {
								direct_fail_logged = true;
								blog(LOG_WARNING,
								     "[FCL 游戏源] 直采失败，已退回 OES 路径");
							}
							c->direct = false;
							gs_android_external_texture_set_direct(c->ext, false);
							if (gs_android_external_texture_set_buffer(c->ext, buf))
								c->ahb_tex = gs_android_external_texture_render_fenced(
									c->ext, transform, -1, NULL);
						}
					} else {
						c->ahb_tex = gs_android_external_texture_render_fenced(
							c->ext, transform, fence_fd, NULL);
					}
				} else {
					c->ahb_tex = NULL;
					if (fence_fd >= 0)
						close(fence_fd);
				}
				if (set_ok && !c->ahb_tex) {
					static bool render_fail_logged;
					if (!render_fail_logged) {
						render_fail_logged = true;
						blog(LOG_WARNING, "[FCL 游戏源] 外部纹理 render 返回 NULL");
					}
				}
				if (c->ahb_tex) {
					static bool direct_ok_logged;
					if (c->direct && !direct_ok_logged) {
						direct_ok_logged = true;
						blog(LOG_INFO, "[FCL 游戏源] 直采已生效（%ux%u）", aw, ah);
					}
					c->zero_copy_frames++;
				}
				c->rendered_ahb_seq = aseq;
			} else {
				static bool ext_fail_logged;
				if (!ext_fail_logged) {
					ext_fail_logged = true;
					blog(LOG_WARNING,
					     "[FCL 游戏源] 外部纹理创建失败 %ux%u", aw, ah);
				}
				if (c->pending_fence >= 0) {
					close(c->pending_fence);
					c->pending_fence = -1;
				}
			}
		}
		AHardwareBuffer_release(buf);
		if (c->ahb_tex) {
			out_tex = c->ahb_tex;
			out_w = aw;
			out_h = ah;
		}
	}

	if (!out_tex) {
		pthread_mutex_lock(&g_shared.lock);
		const uint32_t w = g_shared.width;
		const uint32_t h = g_shared.height;
		const bool fresh = g_shared.frame && g_shared.seq != c->rendered_seq && w && h;

		if (fresh) {
			if (!c->tex || gs_texture_get_width(c->tex) != w ||
			    gs_texture_get_height(c->tex) != h) {
				if (c->tex)
					gs_texture_destroy(c->tex);
				/* 必须带 GS_DYNAMIC：后续帧走 gs_texture_set_image，
				 * 静态纹理上该调用会失败（日志 "Texture is not dynamic"），
				 * 表现就是画面冻结在创建时的第一帧。 */
				const uint8_t *planes[1] = {g_shared.frame};
				c->tex = gs_texture_create(w, h, GS_RGBA, 1, planes, GS_DYNAMIC);
			} else {
				gs_texture_set_image(c->tex, g_shared.frame, w * 4u, false);
			}
			c->rendered_seq = g_shared.seq;
			c->cpu_frames++;
		}
		pthread_mutex_unlock(&g_shared.lock);

		if (c->tex) {
			out_tex = c->tex;
			out_w = 0; /* 0 = 使用纹理自身尺寸 */
			out_h = 0;
		}
	}

	if (out_tex) {
		/* 本源声明了 OBS_SOURCE_CUSTOM_DRAW，OBS 不会再替我们起 effect，
		 * 必须自己走基础 effect 的 Draw 技术（预乘 alpha 混合）。 */
		gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
		const bool scrgb = space == GS_CS_709_SCRGB;
		const char *technique = scrgb ? "DrawMultiply" : "Draw";
		if (scrgb)
			gs_effect_set_float(gs_effect_get_param_by_name(draw, "multiplier"),
					    obs_get_video_sdr_white_level() / 80.0f);
		gs_blend_state_push();
		gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE,
					   GS_BLEND_INVSRCALPHA);
		const bool out_flip = out_tex == c->ahb_tex && c->direct && c->direct_flip;
		while (gs_effect_loop(draw, technique))
			obs_source_draw(out_tex, 0, 0, out_w, out_h, out_flip);
		gs_blend_state_pop();
	}

	c->stat_window_frames++;
	fcl_update_status_prop(c, now_ns);
	gs_set_linear_srgb(prev_linear);
}

static obs_properties_t *fcl_capture_properties(void *data)
{
	struct fcl_capture *c = data;
	char text[512];
	if (c)
		fcl_build_status(c, text, sizeof(text));
	else
		snprintf(text, sizeof(text), "等待 FCL 连接（127.0.0.1:39187）");
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_int_slider(props, "fps", "采集帧率（FPS）", 1, 60, 1);
	obs_properties_add_int_slider(props, "max_width", "采集分辨率上限（宽）", 320, 1920, 64);
	obs_properties_add_bool(props, "audio", "采集系统音频（首次使用会弹屏幕录制授权）");
	obs_properties_add_bool(props, "direct", "直采（实验）：省一次全屏拷贝，若颜色/方向异常请关掉");
	obs_properties_add_bool(props, "direct_flip", "直采时垂直翻转（方向不对时切换）");
	obs_properties_add_text(props, "status", text, OBS_TEXT_INFO);
	return props;
}

struct obs_source_info fcl_capture_info = {
	.id = "android_fcl_capture",
	.type = OBS_SOURCE_TYPE_INPUT,
	/* 自定义绘制：不声明 CUSTOM_DRAW 时 OBS 会先替本源起默认 effect，
	 * 内部再调 gs_effect_loop 会得到 “An effect is already active” 而画不出任何东西。 */
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_AUDIO,
	.get_name = fcl_capture_name,
	.create = fcl_capture_create,
	.update = fcl_capture_update,
	.destroy = fcl_capture_destroy,
	.get_width = fcl_capture_width,
	.get_height = fcl_capture_height,
	.video_render = fcl_capture_render,
	.get_properties = fcl_capture_properties,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-fcl-capture", "en-US")

bool obs_module_load(void)
{
	obs_register_source(&fcl_capture_info);
	blog(LOG_INFO, "[FCL 游戏源] 已注册（监听 %d）", FCL_CAP_PORT);
	return true;
}
