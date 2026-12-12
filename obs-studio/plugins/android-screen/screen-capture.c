/* SPDX-License-Identifier: GPL-2.0-or-later */
// P-18 屏幕采集源（MediaProjection + AImageReader）。
//
// 与相机那一路最根本的不同：
//   1) 不套相机的 capture_allowed：OBS 退到后台继续录别的应用是屏幕采集的核心场景，
//      只盯两件事：令牌还在不在、屏幕尺寸有没有变化。
//   2) 没有"长时间没帧就算故障"看门狗：屏幕静止时 VirtualDisplay 可能低至 ~1fps，
//      只检查"面建好却迟迟见不到第一帧"（FIRST_FRAME_NS）。
//   3) 系统音频内录通过 screen-audio.c 由 Java AudioRecord 线程直推 PCM，不再起 C 轮询线程。

#include "screen-jni.h"

#include <android/hardware_buffer.h>
#include <media/NdkImage.h>
#include <media/NdkImageReader.h>

#include <pthread.h>
#include <stdatomic.h>

#include <stdio.h>
#include <string.h>

#include <obs-module.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <aimage-source.h>
#include <android-locale.h>
#include <graphics/graphics.h>
#include <obs-android.h>

#include "capture-size.h"
#include "screen-audio.h"

#define MAX_IMAGES 4
#define RETRY_INTERVAL_NS (1000ULL * 1000000ULL)
#define LIVE_CHECK_INTERVAL_NS (250ULL * 1000000ULL)
#define FIRST_FRAME_NS (3000ULL * 1000000ULL)
#define GPU_FIRST_FRAME_NS (10ULL * 1000000000ULL)
#define GPU_RETRY_SECONDS 2

/* 全设备一份投影令牌；最后一颗源销毁时交还给系统。 */
static volatile long live_sources = 0;

enum screen_capture_state {
	SCREEN_STATE_IDLE = 0,
	SCREEN_STATE_CPU,
	SCREEN_STATE_GPU,
};

struct screen_source {
	obs_source_t *source;
	pthread_mutex_t lifecycle_mx; /* never acquired by video_render */

	/* GPU 采集字段及 state 均由 OBS 图形上下文串行访问；非渲染线程碰之前需 obs_enter_graphics()。 */
	enum screen_capture_state state;
	volatile long gpu_runtime_failed;
	bool audio_started;

	struct android_image_source img;
	_Atomic uint32_t width;      /* OBS source output width */
	_Atomic uint32_t height;     /* OBS source output height */
	_Atomic uint32_t cap_width;  /* VirtualDisplay / Surface width */
	_Atomic uint32_t cap_height; /* VirtualDisplay / Surface height */
	_Atomic uint64_t crop_packed; /* (x << 48) | (y << 32) | (w << 16) | h */
	_Atomic uint32_t cpu_frame_w;
	_Atomic uint32_t cpu_frame_h;
	/* Used by the CPU reader callback, released after the callback drains. */
	uint8_t *cpu_rgba;
	size_t cpu_rgba_capacity;

	volatile long res_mode;
	volatile long custom_width;
	volatile long custom_height;
	volatile long fill_mode;
	volatile long target_fps;
	volatile long show_touches;
	int applied_fill_mode;
	uint32_t applied_fps;
	bool show_touches_applied;
	bool cpu_fallback;
	bool gpu_received;
	bool gpu_retried;
	uint64_t gpu_frames;
	uint64_t gpu_first_poll_ns;
	uint64_t gpu_next_frame_ns;
	_Atomic uint64_t cpu_next_frame_ns;
	gs_android_external_texture_t *gpu_external;
	gs_texture_t *gpu_image;
	AImageReader *gpu_reader;

	uint64_t next_try_ns;
	bool consent_asked;
	volatile long manual_consent_requested;
	int32_t display_generation;

	uint64_t opened_ns;
	uint64_t frames_at_open;
	bool no_frame_warned;

	_Atomic uint64_t frames_out;
	_Atomic uint64_t frames_dropped;
};

static inline uint64_t pack_crop(uint32_t x, uint32_t y, uint32_t w, uint32_t h)
{
	return ((uint64_t)(x & 0xFFFFu) << 48) | ((uint64_t)(y & 0xFFFFu) << 32) |
	       ((uint64_t)(w & 0xFFFFu) << 16) | (uint64_t)(h & 0xFFFFu);
}

static inline void unpack_crop(uint64_t p, uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h)
{
	*x = (uint32_t)((p >> 48) & 0xFFFFu);
	*y = (uint32_t)((p >> 32) & 0xFFFFu);
	*w = (uint32_t)((p >> 16) & 0xFFFFu);
	*h = (uint32_t)(p & 0xFFFFu);
}

static void log_error_key(const char *key, const char *const *args, size_t nargs)
{
	struct dstr msg;
	obs_android_format_locale(&msg, obs_module_text(key), args, nargs);
	blog(LOG_WARNING, "android-screen: %s", msg.array ? msg.array : "");
	dstr_free(&msg);
}

static void drop_frame(struct screen_source *c, const char *why, int32_t a, int32_t b)
{
	c->frames_dropped++;
	if (c->frames_dropped == 1 || (c->frames_dropped % 300) == 0)
		blog(LOG_WARNING, "android-screen: 丢帧（%s，参数=%d,%d，累计丢弃=%llu 帧）", why, (int)a, (int)b,
		     (unsigned long long)c->frames_dropped);
}

/* Libobs async RGBA takes straight sRGB, while MediaProjection supplies
 * RGB premultiplied in encoded sRGB. */
static void unpremultiply_row(uint8_t *dst, const uint8_t *src, size_t pixels)
{
	for (size_t i = 0; i < pixels; ++i, dst += 4, src += 4) {
		const unsigned alpha = src[3];
		if (alpha == 255) {
			memcpy(dst, src, 4);
			continue;
		}
		for (int channel = 0; channel < 3; ++channel) {
			const unsigned value = alpha ? (src[channel] * 255u + alpha / 2u) / alpha : 0;
			dst[channel] = (uint8_t)(value > 255u ? 255u : value);
		}
		dst[3] = (uint8_t)alpha;
	}
}

static void push_frame(struct screen_source *c, obs_source_t *src, AImage *image)
{
	struct obs_source_frame out = {0};
	int32_t fw = 0, fh = 0, planes = 0, row = 0, px = 0, len = 0;
	uint8_t *buf = NULL;
	AImageCropRect crop = {0};

	const bool meta_ok = (AImage_getWidth(image, &fw) == AMEDIA_OK) &&
			     (AImage_getHeight(image, &fh) == AMEDIA_OK) &&
			     (AImage_getNumberOfPlanes(image, &planes) == AMEDIA_OK) &&
			     (AImage_getCropRect(image, &crop) == AMEDIA_OK) &&
			     (AImage_getPlaneData(image, 0, &buf, &len) == AMEDIA_OK) &&
			     (AImage_getPlaneRowStride(image, 0, &row) == AMEDIA_OK) &&
			     (AImage_getPlanePixelStride(image, 0, &px) == AMEDIA_OK);
	if (!meta_ok || planes != 1 || fw <= 0 || fh <= 0 || row <= 0) {
		drop_frame(c, "读 AImage 元数据失败或平面数不是 1", fw, planes);
		return;
	}
	if (px != 4) {
		drop_frame(c, "RGBA 平面的 pixelStride 不是 4", px, row);
		return;
	}

	int32_t l = crop.left, t = crop.top;
	int32_t cw = crop.right - l, ch = crop.bottom - t;
	if (l < 0) {
		cw += l;
		l = 0;
	}
	if (t < 0) {
		ch += t;
		t = 0;
	}
	if (crop.right > fw)
		cw -= crop.right - fw;
	if (crop.bottom > fh)
		ch -= crop.bottom - fh;
	if (cw <= 0 || ch <= 0) {
		drop_frame(c, "裁剪矩形不成立", (int)crop.right, (int)crop.bottom);
		return;
	}

	const uint64_t now_ns = os_gettime_ns();
	const uint32_t fps = (uint32_t)os_atomic_load_long(&c->target_fps);
	if (fps > 0 && atomic_load(&c->frames_out) > c->frames_at_open) {
		const uint64_t interval_ns = 1000000000ULL / (uint64_t)fps;
		uint64_t next_ns = atomic_load(&c->cpu_next_frame_ns);
		if (next_ns > 0 && now_ns + 2000000ULL < next_ns)
			return;
		if (next_ns == 0 || now_ns > next_ns + interval_ns * 2ULL)
			atomic_store(&c->cpu_next_frame_ns, now_ns + interval_ns);
		else
			atomic_store(&c->cpu_next_frame_ns, next_ns + interval_ns);
	} else {
		atomic_store(&c->cpu_next_frame_ns, 0);
	}

	/* Apply active-content / Cover subregion crop computed for the VirtualDisplay. */
	uint32_t cx = 0, cy = 0, rx = 0, ry = 0;
	unpack_crop(atomic_load(&c->crop_packed), &cx, &cy, &rx, &ry);
	if (rx >= 2u && ry >= 2u && (cx + rx) <= (uint32_t)cw && (cy + ry) <= (uint32_t)ch) {
		l += (int32_t)cx;
		t += (int32_t)cy;
		cw = (int32_t)rx;
		ch = (int32_t)ry;
	}

	const int32_t need = t * row + l * 4 + (ch - 1) * row + cw * 4;
	if (need > len) {
		drop_frame(c, "按裁剪后平面不够读", need, len);
		return;
	}

	out.format = VIDEO_FORMAT_RGBA;
	out.width = (uint32_t)cw;
	out.height = (uint32_t)ch;
	out.data[0] = buf + t * row + l * 4;
	out.linesize[0] = (uint32_t)row;
	out.timestamp = now_ns;
	out.full_range = true;
	c->cpu_frame_w = (uint32_t)cw;
	c->cpu_frame_h = (uint32_t)ch;

	if (c->frames_out == c->frames_at_open || (c->frames_out % 300) == 0) {
		uint8_t amin = 255, amax = 0;
		for (int32_t y = 0; y < ch; y += 16) {
			const uint8_t *rp = out.data[0] + (size_t)y * row;
			for (int32_t x = 0; x < cw; x += 16) {
				const uint8_t a = rp[x * 4 + 3];
				if (a < amin)
					amin = a;
				if (a > amax)
					amax = a;
			}
		}
		blog(LOG_INFO,
		     "android-screen: 第 %llu 帧 出图 %dx%d 行距=%d 裁剪=(%d,%d,%d,%d) 源给 %dx%d alpha=[%u,%u]",
		     (unsigned long long)(c->frames_out + 1), (int)cw, (int)ch, row, (int)crop.left, (int)crop.top,
		     (int)crop.right, (int)crop.bottom, fw, fh, (unsigned)amin, (unsigned)amax);
	}

	const size_t stride = (size_t)cw * 4;
	if ((size_t)ch > SIZE_MAX / stride || stride > UINT32_MAX) {
		drop_frame(c, "透明帧尺寸过大", cw, ch);
		return;
	}
	const size_t size = stride * (size_t)ch;
	if (size > c->cpu_rgba_capacity) {
		c->cpu_rgba = brealloc(c->cpu_rgba, size);
		c->cpu_rgba_capacity = size;
	}
	for (int32_t y = 0; y < ch; ++y)
		unpremultiply_row(c->cpu_rgba + (size_t)y * stride, out.data[0] + (size_t)y * row, (size_t)cw);
	out.data[0] = c->cpu_rgba;
	out.linesize[0] = (uint32_t)stride;
	obs_source_output_video(src, &out);

	c->frames_out++;
}

static void screen_on_frame(void *owner, obs_source_t *src, AImage *image)
{
	push_frame((struct screen_source *)owner, src, image);
}

static void screen_on_acquire_error(void *owner, media_status_t st)
{
	drop_frame((struct screen_source *)owner, "acquireLatestImage 没拿到帧", (int32_t)st, 0);
}

static void close_video_capture(struct screen_source *c, const char *why)
{
	/* 图形锁仅覆盖 GPU 句柄与 state 重置，绝不涵盖音频停止或 AImageReader 回调等待。 */
	obs_enter_graphics();
	const enum screen_capture_state state = c->state;
	const uint64_t gpu_frames = c->gpu_frames;
	c->gpu_image = NULL;
	if (c->gpu_external) {
		gs_android_external_texture_destroy(c->gpu_external);
		c->gpu_external = NULL;
	}
	c->gpu_received = false;
	c->gpu_first_poll_ns = 0;
	c->gpu_next_frame_ns = 0;
	os_atomic_set_long(&c->gpu_runtime_failed, 0);
	c->state = SCREEN_STATE_IDLE;
	obs_leave_graphics();

	if (c->display_generation) {
		screen_jni_stop_display(c->display_generation);
		c->display_generation = 0;
	}

	if (c->gpu_reader) {
		AImageReader_delete(c->gpu_reader);
		c->gpu_reader = NULL;
	}

	android_image_source_close(&c->img, "android-screen", 2000);

	if (state == SCREEN_STATE_GPU) {
		blog(LOG_INFO, "android-screen: 停止 GPU 采集（原因=%s，已导入 %llu 帧）", why,
		     (unsigned long long)gpu_frames);
	} else if (state == SCREEN_STATE_CPU) {
		blog(LOG_INFO, "android-screen: 停止 CPU 采集（原因=%s，已送出 %llu 帧，累计丢弃 %llu 帧）", why,
		     (unsigned long long)(c->frames_out - c->frames_at_open), (unsigned long long)c->frames_dropped);
	}

	atomic_store(&c->cpu_next_frame_ns, 0);
	c->cpu_frame_w = 0;
	c->cpu_frame_h = 0;
	c->cap_width = 0;
	c->cap_height = 0;
	atomic_store(&c->crop_packed, 0);
	c->width = 0;
	c->height = 0;
}

static void close_capture(struct screen_source *c, const char *why)
{
	if (c->audio_started) {
		screen_audio_release(c->source);
		c->audio_started = false;
	}
	close_video_capture(c, why);
	if (c->show_touches_applied) {
		screen_jni_set_show_touches(false);
		c->show_touches_applied = false;
	}
}

static bool capture_geometry(struct screen_source *c, struct screen_geometry *g, uint32_t *dpi, int *fill_mode_out)
{
	uint32_t src_w = 0, src_h = 0;
	if (!screen_jni_display_size(&src_w, &src_h, dpi))
		return false;
	const int res_mode = (int)os_atomic_load_long(&c->res_mode);
	const uint32_t cw = (uint32_t)os_atomic_load_long(&c->custom_width);
	const uint32_t ch = (uint32_t)os_atomic_load_long(&c->custom_height);
	const int fill_mode = (int)os_atomic_load_long(&c->fill_mode);
	screen_compute_geometry(src_w, src_h, res_mode, cw, ch, fill_mode, g);
	if (fill_mode_out)
		*fill_mode_out = (res_mode == SCREEN_RES_CUSTOM) ? fill_mode : SCREEN_FILL_FIT_CONTENT;
	return (g->cap_w > 0 && g->cap_h > 0 && g->out_w > 0 && g->out_h > 0 && g->crop_w > 0 && g->crop_h > 0);
}

static ANativeWindow *open_gpu_reader(struct screen_source *c, uint32_t width, uint32_t height)
{
	ANativeWindow *window = NULL;
	media_status_t status = AImageReader_newWithUsage(width, height, AIMAGE_FORMAT_RGBA_8888,
							 AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE, MAX_IMAGES,
							 &c->gpu_reader);
	if (status == AMEDIA_OK && c->gpu_reader) {
		status = AImageReader_getWindow(c->gpu_reader, &window);
		if (status == AMEDIA_OK && window)
			return window;
	}
	if (c->gpu_reader) {
		AImageReader_delete(c->gpu_reader);
		c->gpu_reader = NULL;
	}
	blog(LOG_WARNING, "android-screen: GPU 采集面分配失败（%d），切换到 CPU 采集", (int)status);
	return NULL;
}

static ANativeWindow *open_cpu_reader(struct screen_source *c, uint32_t width, uint32_t height)
{
	const enum android_image_open_err err =
		android_image_source_open(&c->img, width, height, AIMAGE_FORMAT_RGBA_8888, MAX_IMAGES, "android-screen");
	switch (err) {
	case ANDROID_IMAGE_OK:
		return c->img.window;
	case ANDROID_IMAGE_ERR_BUSY:
		log_error_key("Err.CallbackBusy", NULL, 0);
		break;
	case ANDROID_IMAGE_ERR_READER: {
		char w[16], h[16], status[16];
		snprintf(w, sizeof(w), "%u", width);
		snprintf(h, sizeof(h), "%u", height);
		snprintf(status, sizeof(status), "%d", (int)c->img.last_status);
		const char *args[] = {w, h, status};
		log_error_key("Err.ImageReader", args, 3);
		break;
	}
	case ANDROID_IMAGE_ERR_CTX:
		log_error_key("Err.CallbackAlloc", NULL, 0);
		break;
	case ANDROID_IMAGE_ERR_LISTENER:
		log_error_key("Err.ImageListener", NULL, 0);
		break;
	case ANDROID_IMAGE_ERR_WINDOW:
		log_error_key("Err.NoWindow", NULL, 0);
		break;
	}
	return NULL;
}

static bool open_capture(struct screen_source *c, int32_t expected_generation)
{
	struct screen_geometry g = {0};
	uint32_t dpi = 0;
	int fill_mode = SCREEN_FILL_FIT_CONTENT;

	if (!android_image_source_is_idle(&c->img)) {
		log_error_key("Err.CallbackBusy", NULL, 0);
		return false;
	}

	c->frames_at_open = c->frames_out;
	c->no_frame_warned = false;
	atomic_store(&c->cpu_next_frame_ns, 0);

	if (!capture_geometry(c, &g, &dpi, &fill_mode)) {
		log_error_key("Err.ScreenSize", NULL, 0);
		return false;
	}

	ANativeWindow *window = NULL;
	if (!c->cpu_fallback) {
		window = open_gpu_reader(c, g.cap_w, g.cap_h);
		if (!window)
			c->cpu_fallback = true;
	}
	if (!window)
		window = open_cpu_reader(c, g.cap_w, g.cap_h);
	if (!window)
		return false;

	atomic_store(&c->crop_packed, pack_crop(g.crop_x, g.crop_y, g.crop_w, g.crop_h));
	c->cap_width = g.cap_w;
	c->cap_height = g.cap_h;
	c->width = g.out_w;
	c->height = g.out_h;

	c->display_generation = screen_jni_start_display(window, g.cap_w, g.cap_h, dpi, expected_generation);
	if (!c->display_generation) {
		char reason[768];
		screen_jni_capture_error(reason, sizeof(reason));
		char width[16], height[16];
		snprintf(width, sizeof(width), "%u", g.cap_w);
		snprintf(height, sizeof(height), "%u", g.cap_h);
		const char *args[] = {width, height, reason[0] ? reason : obs_module_text("Err.VirtualDisplayNoReason")};
		log_error_key("Err.VirtualDisplay", args, 3);
		close_video_capture(c, "投影面没建成");
		return false;
	}
	c->opened_ns = os_gettime_ns();
	const uint32_t fps = (uint32_t)os_atomic_load_long(&c->target_fps);
	screen_jni_set_frame_rate(fps);
	c->applied_fps = fps;
	const bool want_touches = os_atomic_load_long(&c->show_touches) != 0;
	if (want_touches != c->show_touches_applied) {
		screen_jni_set_show_touches(want_touches);
		c->show_touches_applied = want_touches;
	}

	const bool gpu = c->gpu_reader != NULL;
	if (gpu)
		obs_source_output_video(c->source, NULL);
	obs_enter_graphics();
	c->applied_fill_mode = fill_mode;
	c->gpu_frames = 0;
	c->state = gpu ? SCREEN_STATE_GPU : SCREEN_STATE_CPU;
	obs_leave_graphics();

	if (c->audio_started && !screen_jni_audio_is_running()) {
		screen_audio_release(c->source);
		c->audio_started = false;
	}
	if (!c->audio_started)
		c->audio_started = screen_audio_acquire(c->source);

	blog(LOG_INFO, "android-screen: %s 采集已启动（VD=%ux%u 裁剪=(%u,%u,%u,%u) 输出=%ux%u fps=%u），等待首帧",
	     gpu ? "GPU" : "CPU", g.cap_w, g.cap_h, g.crop_x, g.crop_y, g.crop_w, g.crop_h, g.out_w, g.out_h,
	     fps);
	return true;
}

static int request_screen_consent(struct screen_source *c)
{
	const int result = obs_android_screen_request_consent();
	if (c && result < 0) {
		char code[16];
		snprintf(code, sizeof(code), "%d", result);
		const char *args[] = {code};
		log_error_key("Err.ConsentFailed", args, 1);
	}
	return result;
}

static void try_start(struct screen_source *c)
{
	if (!obs_source_active(c->source))
		return;

	obs_enter_graphics();
	const enum screen_capture_state st = c->state;
	obs_leave_graphics();
	if (st != SCREEN_STATE_IDLE)
		return;

	if (os_atomic_load_long(&c->img.shutting_down)) {
		if (!android_image_source_is_idle(&c->img))
			return;
		os_atomic_set_long(&c->img.shutting_down, 0);
	}

	if (!screen_jni_has_consent()) {
		if (!obs_android_screen_ready()) {
			log_error_key("Err.BusNotReady", NULL, 0);
			return;
		}
		/* Each activation asks once. After a cancellation or revocation,
		 * the properties button can open the consent dialog again. */
		if (!c->consent_asked) {
			c->consent_asked = true;
			const int r = request_screen_consent(c);
			if (r > 0)
				blog(LOG_INFO, "android-screen: 尚未获取投影授权，已发起系统授权请求（返回值=%d）", r);
		}
		return;
	}

	if (!open_capture(c, 0)) {
		// A failed display may invalidate consent. Wait for another request.
		c->consent_asked = true;
		return;
	}

	c->consent_asked = false;
}

static void check_live(struct screen_source *c)
{
	if (!screen_jni_has_consent()) {
		close_capture(c, "令牌已不在（用户停止共享，或系统收回）");
		c->consent_asked = true;
		return;
	}

	const uint32_t fps = (uint32_t)os_atomic_load_long(&c->target_fps);
	if (fps != c->applied_fps) {
		c->applied_fps = fps;
		screen_jni_set_frame_rate(fps);
		obs_enter_graphics();
		c->gpu_next_frame_ns = 0;
		obs_leave_graphics();
		atomic_store(&c->cpu_next_frame_ns, 0);
		blog(LOG_INFO, "android-screen: 采集帧率上限已更新为 %u fps（0=自动）", fps);
	}

	const bool want_touches = os_atomic_load_long(&c->show_touches) != 0;
	if (want_touches != c->show_touches_applied) {
		c->show_touches_applied = want_touches;
		screen_jni_set_show_touches(want_touches);
	}

	struct screen_geometry g = {0};
	uint32_t dpi = 0;
	int fill_mode = SCREEN_FILL_FIT_CONTENT;
	if (!capture_geometry(c, &g, &dpi, &fill_mode))
		return;
	const uint64_t crop = pack_crop(g.crop_x, g.crop_y, g.crop_w, g.crop_h);
	if (g.cap_w == c->cap_width && g.cap_h == c->cap_height) {
		if (g.out_w != c->width || g.out_h != c->height || crop != atomic_load(&c->crop_packed) ||
		    fill_mode != c->applied_fill_mode) {
			obs_enter_graphics();
			atomic_store(&c->crop_packed, crop);
			c->width = g.out_w;
			c->height = g.out_h;
			c->applied_fill_mode = fill_mode;
			obs_leave_graphics();
			blog(LOG_INFO,
			     "android-screen: 采集区域动态更新 VD=%ux%u 裁剪=(%u,%u,%u,%u) 输出=%ux%u（免重建投影面）",
			     g.cap_w, g.cap_h, g.crop_x, g.crop_y, g.crop_w, g.crop_h, g.out_w, g.out_h);
		}
		return;
	}

	blog(LOG_INFO, "android-screen: 采集尺寸变化 VD %ux%u → %ux%u（输出 %ux%u），重建投影面", c->cap_width,
	     c->cap_height, g.cap_w, g.cap_h, g.out_w, g.out_h);
	const int32_t generation = c->display_generation;
	close_video_capture(c, "屏幕尺寸变化");
	if (!open_capture(c, generation)) {
		close_capture(c, "尺寸变化后无法重接投影面");
		c->consent_asked = true;
	}
}

static const char *screen_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("ScreenCapture");
}

static void apply_screen_settings(struct screen_source *c, obs_data_t *settings)
{
	int res_mode = SCREEN_RES_LIMIT_1080P;
	if (obs_data_has_user_value(settings, "resolution_mode")) {
		res_mode = (int)obs_data_get_int(settings, "resolution_mode");
	} else if (obs_data_get_bool(settings, "native_resolution")) {
		res_mode = SCREEN_RES_NATIVE;
	}
	if (res_mode < SCREEN_RES_LIMIT_1080P || res_mode > SCREEN_RES_CUSTOM)
		res_mode = SCREEN_RES_LIMIT_1080P;
	os_atomic_set_long(&c->res_mode, res_mode);

	const uint32_t cw = screen_clamp_even((uint32_t)obs_data_get_int(settings, "custom_width"), SCREEN_CUSTOM_MIN,
					      SCREEN_CUSTOM_MAX);
	const uint32_t ch = screen_clamp_even((uint32_t)obs_data_get_int(settings, "custom_height"), SCREEN_CUSTOM_MIN,
					      SCREEN_CUSTOM_MAX);
	os_atomic_set_long(&c->custom_width, (long)cw);
	os_atomic_set_long(&c->custom_height, (long)ch);

	int fill_mode = (int)obs_data_get_int(settings, "custom_fill_mode");
	if (fill_mode < SCREEN_FILL_FIT_CONTENT || fill_mode > SCREEN_FILL_COVER)
		fill_mode = SCREEN_FILL_FIT_CONTENT;
	os_atomic_set_long(&c->fill_mode, fill_mode);

	const long long fps_mode = obs_data_get_int(settings, "fps_mode");
	uint32_t fps = 0;
	if (fps_mode == -1) {
		long long custom_fps = obs_data_get_int(settings, "custom_fps");
		if (custom_fps < 1)
			custom_fps = 1;
		if (custom_fps > SCREEN_FPS_MAX)
			custom_fps = SCREEN_FPS_MAX;
		fps = (uint32_t)custom_fps;
	} else if (fps_mode > 0) {
		fps = (uint32_t)(fps_mode > SCREEN_FPS_MAX ? SCREEN_FPS_MAX : fps_mode);
	}
	os_atomic_set_long(&c->target_fps, (long)fps);
	os_atomic_set_long(&c->show_touches, obs_data_get_bool(settings, "show_touches"));
}

static void *screen_create(obs_data_t *settings, obs_source_t *source)
{
	struct screen_source *c = bzalloc(sizeof(*c));
	if (pthread_mutex_init(&c->lifecycle_mx, NULL) != 0) {
		bfree(c);
		return NULL;
	}

	c->source = source;
	android_image_source_init(&c->img, source, c, screen_on_frame, screen_on_acquire_error);
	os_atomic_inc_long(&live_sources);
	apply_screen_settings(c, settings);
	return c;
}

static void screen_update(void *data, obs_data_t *settings)
{
	struct screen_source *c = data;
	apply_screen_settings(c, settings);
}

static void screen_destroy(void *data)
{
	struct screen_source *c = data;

	pthread_mutex_lock(&c->lifecycle_mx);
	close_capture(c, "源销毁");
	pthread_mutex_unlock(&c->lifecycle_mx);

	if (os_atomic_dec_long(&live_sources) == 0) {
		blog(LOG_INFO, "android-screen: 最后一个屏幕采集源已销毁，正在释放投影授权");
		screen_jni_release_consent();
	}

	if (!android_image_source_destroy(&c->img)) {
		blog(LOG_ERROR, "android-screen: 源 '%s' 的回调线程仍在场 —— 这次不释放 data（故意泄漏）",
		     obs_source_get_name(c->source));
		return;
	}

	bfree(c->cpu_rgba);
	pthread_mutex_destroy(&c->lifecycle_mx);
	bfree(c);
}

static void screen_activate(void *data)
{
	struct screen_source *c = data;

	pthread_mutex_lock(&c->lifecycle_mx);
	c->consent_asked = false;
	try_start(c);
	pthread_mutex_unlock(&c->lifecycle_mx);
}

static void screen_deactivate(void *data)
{
	struct screen_source *c = data;

	pthread_mutex_lock(&c->lifecycle_mx);
	close_capture(c, "源停用");
	pthread_mutex_unlock(&c->lifecycle_mx);
}

static void screen_video_tick(void *data, float seconds)
{
	struct screen_source *c = data;
	const uint64_t now = os_gettime_ns();

	UNUSED_PARAMETER(seconds);
	// OBS ticks inactive sources too. Do not immediately reopen after deactivate.
	if (!obs_source_active(c->source))
		return;

	pthread_mutex_lock(&c->lifecycle_mx);
	if (os_atomic_exchange_long(&c->manual_consent_requested, 0)) {
		close_capture(c, "new screen capture consent requested");
		c->cpu_fallback = false;
		c->gpu_retried = false;
		c->consent_asked = true;
		c->next_try_ns = 0;
	}
	if (now < c->next_try_ns) {
		pthread_mutex_unlock(&c->lifecycle_mx);
		return;
	}
	c->next_try_ns = now + RETRY_INTERVAL_NS;

	obs_enter_graphics();
	const enum screen_capture_state st = c->state;
	const bool gpu_failed =
		st == SCREEN_STATE_GPU &&
		(os_atomic_load_long(&c->gpu_runtime_failed) ||
		 (!c->gpu_received && c->gpu_first_poll_ns && now > c->gpu_first_poll_ns &&
		  now - c->gpu_first_poll_ns > GPU_FIRST_FRAME_NS));
	obs_leave_graphics();

	if (gpu_failed) {
		close_capture(c, "GPU 采集失败或首帧超时");
		if (!screen_jni_has_consent()) {
			c->consent_asked = true;
			log_error_key("Err.GpuConsentLost", NULL, 0);
		} else if (c->gpu_retried) {
			c->cpu_fallback = true;
			blog(LOG_WARNING, "android-screen: GPU 重试失败，切换到 CPU 采集");
			try_start(c);
		} else {
			c->gpu_retried = true;
			char delay[16];
			snprintf(delay, sizeof(delay), "%u", (unsigned)GPU_RETRY_SECONDS);
			const char *args[] = {delay};
			log_error_key("Err.GpuRetry", args, 1);
			c->next_try_ns = now + GPU_RETRY_SECONDS * 1000000000ULL;
		}
		pthread_mutex_unlock(&c->lifecycle_mx);
		return;
	}

	if (st != SCREEN_STATE_IDLE) {
		c->next_try_ns = now + LIVE_CHECK_INTERVAL_NS;
		if (st == SCREEN_STATE_CPU && !c->no_frame_warned && c->frames_out == c->frames_at_open &&
		    (now - c->opened_ns) > FIRST_FRAME_NS) {
			c->no_frame_warned = true;
			blog(LOG_WARNING, "android-screen: 投影面建成 %llu ms 了一帧没收到（面 %ux%u，累计已出 %llu 帧）"
					  "—— 建面的每一步都报成功了，那只剩 SurfaceFlinger 没往这块面上画。"
					  "注意这条只管第一帧：屏幕静止时几秒不出帧是正常的（见文件头第 2 条）",
			     (unsigned long long)((now - c->opened_ns) / 1000000ULL), c->width, c->height,
			     (unsigned long long)c->frames_out);
		}
		check_live(c);
		pthread_mutex_unlock(&c->lifecycle_mx);
		return;
	}

	try_start(c);
	pthread_mutex_unlock(&c->lifecycle_mx);
}

static void draw_texture_subregion_scaled(gs_effect_t *draw, gs_texture_t *tex, uint32_t sub_x, uint32_t sub_y,
					  uint32_t sub_w, uint32_t sub_h, uint32_t out_w, uint32_t out_h)
{
	const bool linear_srgb = gs_get_linear_srgb();
	const bool prev_srgb = gs_framebuffer_srgb_enabled();
	gs_enable_framebuffer_srgb(linear_srgb);

	gs_eparam_t *image = gs_effect_get_param_by_name(draw, "image");
	if (linear_srgb)
		gs_effect_set_texture_srgb(image, tex);
	else
		gs_effect_set_texture(image, tex);

	if (out_w != sub_w || out_h != sub_h) {
		gs_matrix_push();
		gs_matrix_scale3f((float)out_w / (float)sub_w, (float)out_h / (float)sub_h, 1.0f);
		gs_draw_sprite_subregion(tex, 0, sub_x, sub_y, sub_w, sub_h);
		gs_matrix_pop();
	} else {
		gs_draw_sprite_subregion(tex, 0, sub_x, sub_y, sub_w, sub_h);
	}

	gs_enable_framebuffer_srgb(prev_srgb);
}

/* Called with the graphics context held. Keep each queued image paired with
 * its own fence, including images dropped in favor of a newer frame. */
static int update_gpu_frame(struct screen_source *c)
{
	AImage *frame = NULL;
	int acquire_fence = -1;
	for (int i = 0; i < MAX_IMAGES; ++i) {
		AImage *next = NULL;
		int next_fence = -1;
		const media_status_t status = AImageReader_acquireNextImageAsync(c->gpu_reader, &next, &next_fence);
		if (status == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
			break;
		if (frame)
			AImage_deleteAsync(frame, acquire_fence);
		if (status != AMEDIA_OK)
			return -1;
		frame = next;
		acquire_fence = next_fence;
	}
	if (!frame)
		return 0;

	if (!c->gpu_external)
		c->gpu_external = gs_android_external_texture_create(c->cap_width, c->cap_height);

	AHardwareBuffer *buffer = NULL;
	AImageCropRect crop;
	int32_t width, height;
	if (!c->gpu_external || AImage_getWidth(frame, &width) != AMEDIA_OK ||
	    AImage_getHeight(frame, &height) != AMEDIA_OK || width <= 0 || height <= 0 ||
	    AImage_getCropRect(frame, &crop) != AMEDIA_OK || crop.left < 0 || crop.top < 0 ||
	    crop.right > width || crop.bottom > height || crop.left >= crop.right || crop.top >= crop.bottom ||
	    AImage_getHardwareBuffer(frame, &buffer) != AMEDIA_OK ||
	    !gs_android_external_texture_set_buffer(c->gpu_external, buffer)) {
		AImage_deleteAsync(frame, acquire_fence);
		return -1;
	}

	// Map the reader's valid rectangle and compensate for the interop shader's vertical flip.
	const float transform[16] = {
		(float)(crop.right - crop.left) / width, 0, 0, 0,
		0, -(float)(crop.bottom - crop.top) / height, 0, 0,
		0, 0, 1, 0,
		(float)crop.left / width, (float)crop.bottom / height, 0, 1,
	};
	int release_fence = -1;
	c->gpu_image =
		gs_android_external_texture_render_fenced(c->gpu_external, transform, acquire_fence, &release_fence);
	AImage_deleteAsync(frame, release_fence);
	return c->gpu_image ? 1 : -1;
}

/* video_render already holds OBS's graphics context; all capture transitions
 * acquire that context before touching the GPU handles and state. */
static void screen_render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct screen_source *c = data;
	const enum gs_color_space space = gs_get_color_space();
	/* The projection frame is premultiplied in encoded sRGB. Match Android's
	 * SDR composition on both the imported texture and async video paths. */
	const bool prev_linear = gs_set_linear_srgb(space != GS_CS_SRGB);
	if (os_atomic_load_long(&c->gpu_runtime_failed))
		goto done;
	if (c->state == SCREEN_STATE_GPU) {
		const uint32_t fps = (uint32_t)os_atomic_load_long(&c->target_fps);
		const uint64_t now_ns = os_gettime_ns();
		if (!c->gpu_first_poll_ns)
			c->gpu_first_poll_ns = now_ns;
		bool allow_update = true;
		if (fps > 0 && c->gpu_received) {
			if (c->gpu_next_frame_ns > 0 && now_ns + 2000000ULL < c->gpu_next_frame_ns)
				allow_update = false;
		}

		int result = 0;
		if (allow_update) {
			result = update_gpu_frame(c);
			if (result > 0) {
				if (!c->gpu_received)
					blog(LOG_INFO, "android-screen: GPU 已导入首帧 AHardwareBuffer");
				c->gpu_received = true;
				c->gpu_frames++;
				if (fps > 0) {
					const uint64_t interval_ns = 1000000000ULL / (uint64_t)fps;
					if (c->gpu_next_frame_ns == 0 ||
					    now_ns > c->gpu_next_frame_ns + interval_ns * 2ULL)
						c->gpu_next_frame_ns = now_ns + interval_ns;
					else
						c->gpu_next_frame_ns += interval_ns;
				} else {
					c->gpu_next_frame_ns = 0;
				}
			}
		}
		if (result < 0) {
			os_atomic_set_long(&c->gpu_runtime_failed, 1);
			goto done;
		}
		if (c->gpu_image) {
			gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
			const bool scrgb = space == GS_CS_709_SCRGB;
			if (scrgb) {
				/* The projection delivers SDR. Scale its linear RGB to the
				 * configured SDR white level in the HDR composition. */
				gs_effect_set_float(gs_effect_get_param_by_name(draw, "multiplier"),
						    obs_get_video_sdr_white_level() / 80.0f);
			}
			const char *technique = scrgb ? "DrawMultiply" : "Draw";
			gs_blend_state_push();
			gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE,
						   GS_BLEND_INVSRCALPHA);

			const uint32_t tex_w = gs_texture_get_width(c->gpu_image);
			const uint32_t tex_h = gs_texture_get_height(c->gpu_image);
			const uint32_t out_w = c->width;
			const uint32_t out_h = c->height;
			uint32_t sub_x = 0, sub_y = 0, sub_w = 0, sub_h = 0;
			unpack_crop(atomic_load(&c->crop_packed), &sub_x, &sub_y, &sub_w, &sub_h);
			const bool has_crop = sub_w >= 2u && sub_h >= 2u && (sub_x + sub_w) <= tex_w &&
					      (sub_y + sub_h) <= tex_h &&
					      (sub_x != 0 || sub_y != 0 || sub_w != tex_w || sub_h != tex_h);
			if (has_crop && out_w > 0 && out_h > 0) {
				while (gs_effect_loop(draw, technique))
					draw_texture_subregion_scaled(draw, c->gpu_image, sub_x, sub_y, sub_w, sub_h,
								      out_w, out_h);
			} else {
				while (gs_effect_loop(draw, technique))
					obs_source_draw(c->gpu_image, 0, 0, out_w, out_h, false);
			}

			gs_blend_state_pop();
		}
	} else if (c->state == SCREEN_STATE_CPU) {
		const uint32_t out_w = c->width;
		const uint32_t out_h = c->height;
		const uint32_t fw = c->cpu_frame_w;
		const uint32_t fh = c->cpu_frame_h;
		if (fw > 0 && fh > 0 && out_w > 0 && out_h > 0 && (fw != out_w || fh != out_h)) {
			gs_matrix_push();
			gs_matrix_scale3f((float)out_w / (float)fw, (float)out_h / (float)fh, 1.0f);
			obs_source_draw_async_frame(c->source);
			gs_matrix_pop();
		} else {
			obs_source_draw_async_frame(c->source);
		}
	}
done:
	gs_set_linear_srgb(prev_linear);
}

static uint32_t screen_width(void *data) { return ((struct screen_source *)data)->width; }
static uint32_t screen_height(void *data) { return ((struct screen_source *)data)->height; }

static void screen_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "resolution_mode", SCREEN_RES_LIMIT_1080P);
	obs_data_set_default_int(settings, "custom_width", SCREEN_DEFAULT_CUSTOM_W);
	obs_data_set_default_int(settings, "custom_height", SCREEN_DEFAULT_CUSTOM_H);
	obs_data_set_default_int(settings, "custom_fill_mode", SCREEN_FILL_FIT_CONTENT);
	obs_data_set_default_int(settings, "fps_mode", 0);
	obs_data_set_default_int(settings, "custom_fps", 60);
	obs_data_set_default_bool(settings, "show_touches", false);
}

static bool on_resolution_mode_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	int res_mode = SCREEN_RES_LIMIT_1080P;
	if (obs_data_has_user_value(settings, "resolution_mode")) {
		res_mode = (int)obs_data_get_int(settings, "resolution_mode");
	} else if (obs_data_get_bool(settings, "native_resolution")) {
		res_mode = SCREEN_RES_NATIVE;
		obs_data_set_int(settings, "resolution_mode", SCREEN_RES_NATIVE);
	}
	const bool is_custom = (res_mode == SCREEN_RES_CUSTOM);
	obs_property_set_visible(obs_properties_get(props, "custom_width"), is_custom);
	obs_property_set_visible(obs_properties_get(props, "custom_height"), is_custom);
	obs_property_set_visible(obs_properties_get(props, "custom_fill_mode"), is_custom);
	return true;
}

static bool on_fps_mode_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const bool is_custom = (obs_data_get_int(settings, "fps_mode") == -1);
	obs_property_set_visible(obs_properties_get(props, "custom_fps"), is_custom);
	return true;
}

static bool on_show_touches_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const bool want = obs_data_get_bool(settings, "show_touches");
	const bool can_control = screen_jni_can_control_touches();
	obs_property_set_visible(obs_properties_get(props, "show_touches_info"), want);
	obs_property_set_visible(obs_properties_get(props, "open_dev_settings"), want && !can_control);
	return true;
}

static bool on_open_dev_settings(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	UNUSED_PARAMETER(data);
	obs_android_screen_open_dev_settings();
	return false;
}

static bool on_request_screen_consent(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct screen_source *c = data;
	const int result = request_screen_consent(c);
	if (c && result > 0)
		os_atomic_set_long(&c->manual_consent_requested, 1);
	return result < 0;
}

static void format_fps_value(char *buf, size_t size, double val)
{
	long long rounded = (long long)(val + 0.5);
	double diff = val - (double)rounded;
	if (diff < 0.0)
		diff = -diff;
	if (diff < 0.05)
		snprintf(buf, size, "%lld", rounded);
	else
		snprintf(buf, size, "%.2f", val);
}

static obs_properties_t *screen_properties(void *data)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_button2(props, "request_consent", obs_module_text("RequestConsent"),
				   on_request_screen_consent, data);
	struct screen_source *c = data;
	obs_property_t *resolution = obs_properties_add_list(props, "resolution_mode", obs_module_text("Resolution"),
							     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(resolution, obs_module_text("Resolution.Limit"), SCREEN_RES_LIMIT_1080P);
	obs_property_list_add_int(resolution, obs_module_text("Resolution.Native"), SCREEN_RES_NATIVE);
	obs_property_list_add_int(resolution, obs_module_text("Resolution.Custom"), SCREEN_RES_CUSTOM);
	obs_property_set_modified_callback(resolution, on_resolution_mode_modified);

	obs_property_t *cw = obs_properties_add_int(props, "custom_width", obs_module_text("Resolution.CustomWidth"),
						    SCREEN_CUSTOM_MIN, SCREEN_CUSTOM_MAX, 2);
	obs_property_t *ch = obs_properties_add_int(props, "custom_height", obs_module_text("Resolution.CustomHeight"),
						    SCREEN_CUSTOM_MIN, SCREEN_CUSTOM_MAX, 2);
	obs_property_t *fill = obs_properties_add_list(props, "custom_fill_mode", obs_module_text("FillMode"),
						       OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(fill, obs_module_text("FillMode.FitContent"), SCREEN_FILL_FIT_CONTENT);
	obs_property_list_add_int(fill, obs_module_text("FillMode.Cover"), SCREEN_FILL_COVER);
	obs_property_list_add_int(fill, obs_module_text("FillMode.Contain"), SCREEN_FILL_CONTAIN);
	obs_property_set_long_description(fill, obs_module_text("FillMode.Description"));

	const bool show_custom_res = c && (os_atomic_load_long(&c->res_mode) == SCREEN_RES_CUSTOM);
	obs_property_set_visible(cw, show_custom_res);
	obs_property_set_visible(ch, show_custom_res);
	obs_property_set_visible(fill, show_custom_res);

	obs_property_t *fps = obs_properties_add_list(props, "fps_mode", obs_module_text("FpsMode"),
						      OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	{
		const double display_hz = (double)screen_jni_get_refresh_rate();
		struct obs_video_info ovi;
		const double canvas_fps =
			(obs_get_video_info(&ovi) && ovi.fps_den > 0) ? ((double)ovi.fps_num / (double)ovi.fps_den) : 0.0;
		struct dstr auto_label = {0};
		char neg_s[24], disp_s[24], canv_s[24];
		if (display_hz >= 1.0 && canvas_fps >= 1.0) {
			const double negotiated = (display_hz < canvas_fps) ? display_hz : canvas_fps;
			format_fps_value(neg_s, sizeof(neg_s), negotiated);
			format_fps_value(disp_s, sizeof(disp_s), display_hz);
			format_fps_value(canv_s, sizeof(canv_s), canvas_fps);
			const char *args[] = {neg_s, disp_s, canv_s};
			obs_android_format_locale(&auto_label, obs_module_text("FpsMode.AutoNegotiated"), args, 3);
		} else if (canvas_fps >= 1.0 || display_hz >= 1.0) {
			format_fps_value(neg_s, sizeof(neg_s), canvas_fps >= 1.0 ? canvas_fps : display_hz);
			const char *args[] = {neg_s};
			obs_android_format_locale(&auto_label, obs_module_text("FpsMode.AutoSingle"), args, 1);
		}
		obs_property_list_add_int(fps,
					  (auto_label.array && *auto_label.array) ? auto_label.array
										  : obs_module_text("FpsMode.Auto"),
					  0);
		dstr_free(&auto_label);
	}
	obs_property_list_add_int(fps, "120 fps", 120);
	obs_property_list_add_int(fps, "90 fps", 90);
	obs_property_list_add_int(fps, "60 fps", 60);
	obs_property_list_add_int(fps, "30 fps", 30);
	obs_property_list_add_int(fps, "24 fps", 24);
	obs_property_list_add_int(fps, "15 fps", 15);
	obs_property_list_add_int(fps, obs_module_text("FpsMode.Custom"), -1);
	obs_property_set_modified_callback(fps, on_fps_mode_modified);

	obs_property_t *cfps =
		obs_properties_add_int(props, "custom_fps", obs_module_text("FpsMode.CustomValue"), 1, SCREEN_FPS_MAX, 1);
	obs_property_set_visible(cfps, false);

	obs_property_t *touches = obs_properties_add_bool(props, "show_touches", obs_module_text("ShowTouches"));
	obs_property_set_long_description(touches, obs_module_text("ShowTouches.Description"));
	obs_property_set_modified_callback(touches, on_show_touches_modified);

	const bool can_control_touches = screen_jni_can_control_touches();
	const int touch_state = screen_jni_get_show_touches();
	const char *touch_state_label = obs_module_text(
		touch_state > 0 ? "ShowTouches.StateOn" : (touch_state == 0 ? "ShowTouches.StateOff" : "ShowTouches.StateUnknown"));
	struct dstr touch_info = {0};
	const char *touch_args[] = {touch_state_label};
	obs_android_format_locale(&touch_info,
				  obs_module_text(can_control_touches ? "ShowTouches.InfoAuto" : "ShowTouches.InfoManual"),
				  touch_args, 1);
	obs_property_t *touch_info_prop =
		obs_properties_add_text(props, "show_touches_info", touch_info.array ? touch_info.array : "", OBS_TEXT_INFO);
	dstr_free(&touch_info);
	obs_property_t *open_dev = obs_properties_add_button2(props, "open_dev_settings",
							      obs_module_text("ShowTouches.OpenDevSettings"),
							      on_open_dev_settings, data);
	const bool show_touches_on = c && (os_atomic_load_long(&c->show_touches) != 0);
	obs_property_set_visible(touch_info_prop, show_touches_on);
	obs_property_set_visible(open_dev, show_touches_on && !can_control_touches);

	return props;
}

struct obs_source_info android_screen_capture_info = {
	.id = "android_screen_capture",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_SRGB,
	.get_name = screen_getname,
	.create = screen_create,
	.update = screen_update,
	.destroy = screen_destroy,
	.activate = screen_activate,
	.deactivate = screen_deactivate,
	.video_tick = screen_video_tick,
	.video_render = screen_render,
	.get_width = screen_width,
	.get_height = screen_height,
	.get_defaults = screen_defaults,
	.get_properties = screen_properties,
	.icon_type = OBS_ICON_TYPE_DESKTOP_CAPTURE,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-screen", "en-US")

bool obs_module_load(void)
{
	obs_register_source(&android_screen_capture_info);

	const uint32_t flags = obs_get_source_output_flags("android_screen_capture");
	if (!flags) {
		blog(LOG_ERROR, "android-screen: 注册源类型 'android_screen_capture' 失败，请查看 libobs 错误日志");
		return false;
	}

	blog(LOG_INFO, "android-screen: 已注册源类型 'android_screen_capture'（flags=0x%x，宿主接口就绪=%d）",
	     (unsigned)flags, (int)obs_android_screen_ready());
	return true;
}

void obs_module_unload(void)
{
	screen_jni_shutdown();
}
