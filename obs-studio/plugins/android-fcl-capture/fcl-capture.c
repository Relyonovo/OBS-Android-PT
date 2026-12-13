/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * fcl-capture.c —— 「FCL 游戏源」：接收 FCL 客户端主动送来的帧
 *
 * 配套改动在 FCL 侧（com.tungsten.fcl.debug 的 forked 构建）：它在每次
 * eglSwapBuffers 之前把后台缓冲读出来，按下面的帧头经 TCP 127.0.0.1:39187 发过来。
 * 这是「客户端送帧」路线：帧不进系统合成器，OBS 直接拿到游戏画面。
 *
 * 帧头（小端，32 字节）：
 *   u32 magic('OBSF') u32 version u32 width u32 height u32 stride u32 payload u64 timestamp_ns
 *
 * Phase 1 实现：CPU 帧 + 同步源渲染。连接断开时源保持上一帧，不报错。
 */
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <obs-module.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define FCL_CAP_PORT 39187
#define FCL_CAP_MAGIC 0x4F425346u /* 'OBSF' */
#define FCL_CAP_VERSION 1u
#define FCL_CAP_MAX_W 2560
#define FCL_CAP_MAX_H 1440

struct fcl_frame_header {
	uint32_t magic;
	uint32_t version;
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t payload;
	uint64_t timestamp_ns;
};

struct fcl_capture {
	obs_source_t *source;
	pthread_t thread;
	volatile bool stopping;
	int listen_fd;
	pthread_mutex_t lock;
	uint8_t *frame;
	size_t frame_cap;
	uint32_t width;
	uint32_t height;
	uint64_t seq;
	uint64_t rendered_seq;
	gs_texture_t *tex;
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

static void store_frame(struct fcl_capture *c, const uint8_t *data, uint32_t w, uint32_t h)
{
	const size_t bytes = (size_t)w * (size_t)h * 4u;

	pthread_mutex_lock(&c->lock);
	if (c->frame_cap < bytes) {
		uint8_t *next = realloc(c->frame, bytes);
		if (!next) {
			pthread_mutex_unlock(&c->lock);
			return;
		}
		c->frame = next;
		c->frame_cap = bytes;
	}
	memcpy(c->frame, data, bytes);
	c->width = w;
	c->height = h;
	c->seq++;
	pthread_mutex_unlock(&c->lock);
}

static void *serve_client(struct fcl_capture *c, int fd)
{
	uint8_t *payload = NULL;
	size_t payload_cap = 0;

	while (!c->stopping) {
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

		store_frame(c, payload, hdr.width, hdr.height);
	}

	free(payload);
	return NULL;
}

static void *capture_thread(void *data)
{
	struct fcl_capture *c = data;

	while (!c->stopping) {
		struct sockaddr_in addr;
		socklen_t addr_len = sizeof(addr);
		int fd = accept(c->listen_fd, (struct sockaddr *)&addr, &addr_len);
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
		blog(LOG_INFO, "[FCL 游戏源] FCL 已连接，开始接收帧");
		serve_client(c, fd);
		close(fd);
		if (!c->stopping)
			blog(LOG_INFO, "[FCL 游戏源] FCL 连接结束，等待重连");
	}
	return NULL;
}

static bool start_listener(struct fcl_capture *c)
{
	c->listen_fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (c->listen_fd < 0)
		return false;

	int one = 1;
	setsockopt(c->listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

	struct sockaddr_in addr;
	memset(&addr, 0, sizeof(addr));
	addr.sin_family = AF_INET;
	addr.sin_port = htons(FCL_CAP_PORT);
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

	if (bind(c->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(c->listen_fd, 1) != 0) {
		blog(LOG_WARNING, "[FCL 游戏源] 监听 %d 端口失败：%s", FCL_CAP_PORT, strerror(errno));
		close(c->listen_fd);
		c->listen_fd = -1;
		return false;
	}

	if (pthread_create(&c->thread, NULL, capture_thread, c) != 0) {
		close(c->listen_fd);
		c->listen_fd = -1;
		return false;
	}
	return true;
}

static const char *fcl_capture_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return "FCL 游戏源";
}

static void *fcl_capture_create(obs_data_t *settings, obs_source_t *source)
{
	UNUSED_PARAMETER(settings);

	struct fcl_capture *c = calloc(1, sizeof(*c));
	if (!c)
		return NULL;

	c->source = source;
	c->listen_fd = -1;
	pthread_mutex_init(&c->lock, NULL);

	if (!start_listener(c))
		blog(LOG_WARNING, "[FCL 游戏源] 未能启动监听，源将保持空白");

	return c;
}

static void fcl_capture_destroy(void *data)
{
	struct fcl_capture *c = data;
	if (!c)
		return;

	c->stopping = true;
	if (c->listen_fd >= 0) {
		shutdown(c->listen_fd, SHUT_RDWR);
		close(c->listen_fd);
		c->listen_fd = -1;
	}
	if (c->thread) {
		pthread_join(c->thread, NULL);
		c->thread = 0;
	}

	if (c->tex)
		gs_texture_destroy(c->tex);
	free(c->frame);
	pthread_mutex_destroy(&c->lock);
	free(c);
}

static uint32_t fcl_capture_width(void *data)
{
	struct fcl_capture *c = data;
	return c ? c->width : 0;
}

static uint32_t fcl_capture_height(void *data)
{
	struct fcl_capture *c = data;
	return c ? c->height : 0;
}

static void fcl_capture_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);

	struct fcl_capture *c = data;
	if (!c)
		return;

	pthread_mutex_lock(&c->lock);
	const uint32_t w = c->width;
	const uint32_t h = c->height;
	const bool fresh = c->frame && c->seq != c->rendered_seq && w && h;

	if (fresh) {
		if (!c->tex || gs_texture_get_width(c->tex) != w || gs_texture_get_height(c->tex) != h) {
			if (c->tex)
				gs_texture_destroy(c->tex);
			const uint8_t *planes[1] = {c->frame};
			c->tex = gs_texture_create(w, h, GS_RGBA, 1, planes, 0);
		} else {
			gs_texture_set_image(c->tex, c->frame, w * 4u, false);
		}
		c->rendered_seq = c->seq;
	}
	pthread_mutex_unlock(&c->lock);

	if (c->tex)
		obs_source_draw(c->tex, 0, 0, 0, 0, false);
}

static obs_properties_t *fcl_capture_properties(void *data)
{
	UNUSED_PARAMETER(data);
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_text(props, "status",
				"等待 FCL 连接（127.0.0.1:39187）。在 FCL-OBS 里启动游戏后自动开始接收。",
				OBS_TEXT_INFO);
	return props;
}

struct obs_source_info fcl_capture_info = {
	.id = "android_fcl_capture",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_SRGB,
	.get_name = fcl_capture_name,
	.create = fcl_capture_create,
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
