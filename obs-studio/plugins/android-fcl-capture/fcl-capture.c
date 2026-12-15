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
};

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
	g_shared.fps = (int)clamp_fps((int)obs_data_get_int(settings, "fps"));
	g_shared.max_width = clamp_width((int)obs_data_get_int(settings, "max_width"));

	struct fcl_capture *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	c->source = source;
	start_listener();
	start_ahb_listener();
	return c;
}

static void fcl_capture_update(void *data, obs_data_t *settings)
{
	UNUSED_PARAMETER(data);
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
}

static void fcl_capture_destroy(void *data)
{
	struct fcl_capture *c = data;
	if (!c)
		return;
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

/* 轮询 Java 侧的 FclCaptureHost：FCL 通过 ContentProvider 送达的最新 AHardwareBuffer。 */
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

	/* native 线程上的 FindClass 用的是系统类加载器，找不到应用层的类；
	 * 必须经 App Context 的 ClassLoader 加载。 */
	jclass cls = find_app_class(env, "com.obsproject.studio.FclCaptureHost");
	if (!cls) {
		if ((*env)->ExceptionCheck(env))
			(*env)->ExceptionClear(env);
		static bool class_missing_logged;
		if (!class_missing_logged) {
			class_missing_logged = true;
			blog(LOG_WARNING, "[FCL 游戏源] 找不到 FclCaptureHost 类（ClassLoader 也失败）");
		}
		return;
	}

	jmethodID seq_m = (*env)->GetStaticMethodID(env, cls, "sequence", "()J");
	if (!seq_m) {
		(*env)->ExceptionClear(env);
		(*env)->DeleteLocalRef(env, cls);
		return;
	}

	const jlong seq = (*env)->CallStaticLongMethod(env, cls, seq_m);
	if (seq > 0 && seq != c->provider_seq) {
		jmethodID buf_m = (*env)->GetStaticMethodID(env, cls, "buffer",
							    "()Landroid/hardware/HardwareBuffer;");
		jmethodID w_m = (*env)->GetStaticMethodID(env, cls, "width", "()I");
		jmethodID h_m = (*env)->GetStaticMethodID(env, cls, "height", "()I");
		if (buf_m && w_m && h_m) {
			jobject handle = (*env)->CallStaticObjectMethod(env, cls, buf_m);
			const jint w = (*env)->CallStaticIntMethod(env, cls, w_m);
			const jint h = (*env)->CallStaticIntMethod(env, cls, h_m);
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
			if (w > 0 && h > 0) {
				static bool first_logged;
				if (!first_logged) {
					first_logged = true;
					blog(LOG_INFO, "[FCL 游戏源] 通过 Binder 收到零拷贝帧 %dx%d",
					     (int)w, (int)h);
				}
			}
		} else {
			(*env)->ExceptionClear(env);
		}
	}

	(*env)->DeleteLocalRef(env, cls);
}

static void fcl_capture_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);

	struct fcl_capture *c = data;
	if (!c)
		return;

	const enum gs_color_space space = gs_get_color_space();
	/* 与屏幕源一致：Android 合成结果按线性 sRGB 混合。 */
	const bool prev_linear = gs_set_linear_srgb(space != GS_CS_SRGB);
	gs_texture_t *out_tex = NULL;
	uint32_t out_w = 0;
	uint32_t out_h = 0;

	poll_provider(c);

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
				const bool set_ok = gs_android_external_texture_set_buffer(c->ext, buf);
				if (!set_ok) {
					static bool set_fail_logged;
					if (!set_fail_logged) {
						set_fail_logged = true;
						blog(LOG_WARNING, "[FCL 游戏源] 外部纹理 set_buffer 失败");
					}
				}
				c->ahb_tex = set_ok ? gs_android_external_texture_render(c->ext, transform)
						    : NULL;
				if (set_ok && !c->ahb_tex) {
					static bool render_fail_logged;
					if (!render_fail_logged) {
						render_fail_logged = true;
						blog(LOG_WARNING, "[FCL 游戏源] 外部纹理 render 返回 NULL");
					}
				}
				c->rendered_ahb_seq = aseq;
			} else {
				static bool ext_fail_logged;
				if (!ext_fail_logged) {
					ext_fail_logged = true;
					blog(LOG_WARNING,
					     "[FCL 游戏源] 外部纹理创建失败 %ux%u", aw, ah);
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
		while (gs_effect_loop(draw, technique))
			obs_source_draw(out_tex, 0, 0, out_w, out_h, false);
		gs_blend_state_pop();
	}

	gs_set_linear_srgb(prev_linear);
}

static obs_properties_t *fcl_capture_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_int_slider(props, "fps", "采集帧率（FPS）", 1, 60, 1);
	obs_properties_add_int_slider(props, "max_width", "采集分辨率上限（宽）", 320, 1920, 64);
	obs_properties_add_text(props, "status",
				"等待 FCL 连接（127.0.0.1:39187）。在 FCL-OBS 里启动游戏后自动开始接收；"
				"多个本类源共享同一路帧流，端口只监听一次。",
				OBS_TEXT_INFO);
	return props;
}

struct obs_source_info fcl_capture_info = {
	.id = "android_fcl_capture",
	.type = OBS_SOURCE_TYPE_INPUT,
	/* 自定义绘制：不声明 CUSTOM_DRAW 时 OBS 会先替本源起默认 effect，
	 * 内部再调 gs_effect_loop 会得到 “An effect is already active” 而画不出任何东西。 */
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB | OBS_SOURCE_CUSTOM_DRAW,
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
