/* SPDX-License-Identifier: GPL-2.0-or-later */
#include <obs-module.h>
#include "browser-jni.h"
#include <media/NdkImageReader.h>
#include <graphics/graphics.h>
#include <util/deque.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>
#include <pthread.h>
#include <string.h>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-browser", "en-US")

MODULE_EXPORT const char *obs_module_description(void)
{
	return "Android WebView browser source";
}

struct browser_source {
	obs_source_t *source;
	pthread_mutex_t mutex;
	uint32_t width, height, fps;
	char *url, *css;
	bool reroute_audio, desktop_mode, fit_width;
	bool shutdown, restart_when_active, showing;
	bool dirty, reload;
	int page_permissions;
	int status; /* 0 starting, 1 receiving frames, 2 retrying */
	uint64_t next_frame, last_video_frame, retry_at, started_at, host_check_at;
	gs_android_external_texture_t *external;
	gs_texture_t *image;
	AImageReader *reader;
	struct browser_host *host;
	/* Neither the JNI producer nor the audio worker takes the graphics mutex. */
	pthread_mutex_t audio_mutex;
	struct deque audio_queue;
	uint32_t audio_rate;
	uint64_t audio_next_ts;
	pthread_t audio_thread;
	bool audio_thread_started;
	bool audio_accepting, audio_quit;
	pthread_cond_t audio_ready;
};

enum { BROWSER_AUDIO_PACKET_FRAMES = 1024, BROWSER_AUDIO_FRAME_BYTES = 2 * sizeof(int16_t) };
static const uint64_t browser_audio_mixer_lead_ns = 25000000ULL;

static uint64_t audio_duration_ns(uint32_t frames, uint32_t rate)
{
	return (uint64_t)frames * 1000000000ULL / rate;
}

static void set_audio_accepting(struct browser_source *s, bool accepting)
{
	pthread_mutex_lock(&s->audio_mutex);
	s->audio_accepting = accepting;
	deque_pop_front(&s->audio_queue, NULL, s->audio_queue.size);
	s->audio_next_ts = 0;
	pthread_mutex_unlock(&s->audio_mutex);
}

static void queue_browser_audio(void *param, const int16_t *pcm, uint32_t frames, uint32_t rate)
{
	struct browser_source *s = param;
	if (!pcm || frames == 0 || frames > BROWSER_AUDIO_PACKET_FRAMES || rate < 8000 || rate > 192000)
		return;

	const uint64_t now = os_gettime_ns();
	pthread_mutex_lock(&s->audio_mutex);
	if (s->audio_accepting && !s->audio_quit) {
		/* Anchor at arrival and allow the OBS mixer to absorb packet scheduling jitter. */
		if (s->audio_rate != rate || now > s->audio_next_ts + 100000000ULL ||
		    s->audio_next_ts > now + 100000000ULL || !s->audio_next_ts) {
			deque_pop_front(&s->audio_queue, NULL, s->audio_queue.size);
			s->audio_rate = rate;
			s->audio_next_ts = now + browser_audio_mixer_lead_ns;
		}
		const size_t bytes = frames * BROWSER_AUDIO_FRAME_BYTES;
		const size_t limit = (rate / 2) * BROWSER_AUDIO_FRAME_BYTES;
		const size_t queued = s->audio_queue.size;
		if (queued + bytes > limit)
			deque_pop_front(&s->audio_queue, NULL, queued + bytes - limit);
		deque_push_back(&s->audio_queue, pcm, bytes);
		s->audio_next_ts += audio_duration_ns(frames, rate);
		pthread_cond_signal(&s->audio_ready);
	}
	pthread_mutex_unlock(&s->audio_mutex);
}

static void *audio_pump_thread(void *param)
{
	struct browser_source *s = param;
	int16_t pcm[BROWSER_AUDIO_PACKET_FRAMES * 2];
	bool first_nonzero_logged = false;

	for (;;) {
		pthread_mutex_lock(&s->audio_mutex);
		while (!s->audio_queue.size && !s->audio_quit)
			pthread_cond_wait(&s->audio_ready, &s->audio_mutex);
		if (s->audio_quit) {
			pthread_mutex_unlock(&s->audio_mutex);
			break;
		}
		const uint32_t rate = s->audio_rate;
		const uint32_t queued = (uint32_t)(s->audio_queue.size / BROWSER_AUDIO_FRAME_BYTES);
		const uint32_t got = queued < BROWSER_AUDIO_PACKET_FRAMES ? queued : BROWSER_AUDIO_PACKET_FRAMES;
		const uint64_t ts = s->audio_next_ts - audio_duration_ns(queued, rate);
		deque_pop_front(&s->audio_queue, pcm, got * BROWSER_AUDIO_FRAME_BYTES);
		pthread_mutex_unlock(&s->audio_mutex);

		int peak = 0;
		for (uint32_t i = 0; i < got * 2; i++) {
			int v = pcm[i] < 0 ? -(int)pcm[i] : (int)pcm[i];
			if (v > peak)
				peak = v;
		}
		if (peak > 0 && !first_nonzero_logged) {
			first_nonzero_logged = true;
			blog(LOG_INFO, "android-browser: first non-zero audio packet (%uHz x 2ch, peak=%d/32767)",
			     (unsigned)rate, peak);
		}

		struct obs_source_audio out = {0};
		out.data[0] = (const uint8_t *)pcm;
		out.frames = got;
		out.speakers = SPEAKERS_STEREO;
		out.format = AUDIO_FORMAT_16BIT;
		out.samples_per_sec = rate;
		out.timestamp = ts;
		obs_source_output_audio(s->source, &out);
	}
	return NULL;
}
static void close_graphics(struct browser_source *s)
{
	set_audio_accepting(s, false);
	if (s->host) {
		browser_host_destroy(s->host);
	}
	s->host = NULL;
	s->next_frame = 0;
	s->last_video_frame = 0;
	s->host_check_at = 0;
	s->image = NULL;
	if (s->external) {
		gs_android_external_texture_destroy(s->external);
	}
	s->external = NULL;
	if (s->reader) {
		AImageReader_delete(s->reader);
	}
	s->reader = NULL;
}
static const char *name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("BrowserSource");
}
static void append_file_uri(struct dstr *out, const char *path)
{
	dstr_copy(out, path[0] == '/' ? "file://" : "file:///");
	for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
		const unsigned char c = *p;
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		    c == '-' || c == '_' || c == '.' || c == '~' || c == '/') {
			dstr_ncat(out, (const char *)&c, 1);
		} else {
			dstr_catf(out, "%%%02X", (unsigned int)c);
		}
	}
}
static const char *skip_ascii_whitespace(const char *s)
{
	while (s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n'))
		s++;
	return s;
}
static void resolve_target_url(bool is_local_file, const char *url, const char *local_file, struct dstr *out)
{
	if (is_local_file) {
		const char *trimmed = skip_ascii_whitespace(local_file);
		if (!trimmed || !*trimmed) {
			dstr_copy(out, "about:blank");
			return;
		}
		if (astrcmpi_n(trimmed, "content://", 10) == 0 || astrcmpi_n(trimmed, "file://", 7) == 0) {
			dstr_copy(out, trimmed);
			return;
		}
		append_file_uri(out, trimmed);
		return;
	}
	const char *trimmed = skip_ascii_whitespace(url);
	if (!trimmed || !*trimmed) {
		dstr_copy(out, "");
		return;
	}
	/* Keep file:// and content:// inaccessible unless Local file mode is enabled. */
	if (astrcmpi_n(trimmed, "file://", 7) == 0 || astrcmpi_n(trimmed, "content://", 10) == 0) {
		dstr_copy(out, "about:blank");
		return;
	}
	dstr_copy(out, trimmed);
}
static void update(void *data, obs_data_t *settings)
{
	struct browser_source *s = data;
	int64_t w = obs_data_get_int(settings, "width"), h = obs_data_get_int(settings, "height");
	int64_t fps = obs_data_get_int(settings, "fps");
	if (w < 1) {
		w = 1;
	}
	if (w > 4096) {
		w = 4096;
	}
	if (h < 1) {
		h = 1;
	}
	if (h > 4096) {
		h = 4096;
	}
	if (fps < 1) {
		fps = 1;
	}
	if (fps > 60) {
		fps = 60;
	}
	const bool is_local_file = obs_data_get_bool(settings, "is_local_file");
	const char *url = obs_data_get_string(settings, "url");
	const char *local_file = obs_data_get_string(settings, "local_file");
	struct dstr effective_url = {0};
	resolve_target_url(is_local_file, url, local_file, &effective_url);
	const char *target_url = effective_url.array ? effective_url.array : "";
	const char *css = obs_data_get_string(settings, "css");
	const bool reroute = obs_data_get_bool(settings, "reroute_audio");
	const bool desktop_mode = obs_data_get_bool(settings, "desktop_mode");
	const bool fit_width = obs_data_get_bool(settings, "fit_width");
	const int64_t requested_permissions = obs_data_get_int(settings, "webpage_control_level");
	const int permissions = requested_permissions >= 0 && requested_permissions <= 5 ? (int)requested_permissions : 0;
	pthread_mutex_lock(&s->mutex);
	if (s->host && (s->page_permissions != permissions || strcmp(s->url, target_url) != 0 ||
			s->desktop_mode != desktop_mode || s->fit_width != fit_width))
		browser_host_revoke_page_permissions(s->host);
	if (!s->url || s->width != w || s->height != h || strcmp(s->url, target_url) || strcmp(s->css, css) ||
	    s->desktop_mode != desktop_mode || s->fit_width != fit_width || s->page_permissions != permissions) {
		bfree(s->url);
		bfree(s->css);
		s->url = bstrdup(target_url);
		s->css = bstrdup(css);
		s->width = (uint32_t)w;
		s->height = (uint32_t)h;
		s->desktop_mode = desktop_mode;
		s->fit_width = fit_width;
		s->page_permissions = permissions;
		s->dirty = true;
		s->retry_at = 0;
		s->status = 0;
	}
	dstr_free(&effective_url);
	if (s->reroute_audio != reroute) {
		s->reroute_audio = reroute;
		// Recreate the page when switching the browser's audio graph.
		s->dirty = true;
		s->retry_at = 0;
		set_audio_accepting(s, false);
	}
	if (reroute && !s->audio_thread_started) {
		if (pthread_create(&s->audio_thread, NULL, audio_pump_thread, s) == 0) {
			s->audio_thread_started = true;
			s->dirty = true;
			s->retry_at = 0;
		} else {
			blog(LOG_WARNING, "android-browser: failed to create audio pump thread");
		}
	}
	const uint32_t custom_fps = obs_data_get_bool(settings, "fps_custom") ? (uint32_t)fps : 0;
	if (s->fps != custom_fps) {
		s->next_frame = 0;
	}
	s->fps = custom_fps;
	s->shutdown = obs_data_get_bool(settings, "shutdown");
	s->restart_when_active = obs_data_get_bool(settings, "restart_when_active");
	const bool audioActive = reroute && s->audio_thread_started;
	pthread_mutex_unlock(&s->mutex);
	obs_source_set_audio_active(s->source, audioActive);
}
static void proc_reload(void *data, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	struct browser_source *s = data;
	if (!s) {
		return;
	}
	pthread_mutex_lock(&s->mutex);
	if (s->host && !s->dirty) {
		browser_host_reload(s->host);
	} else {
		s->reload = true;
	}
	pthread_mutex_unlock(&s->mutex);
}
static void proc_go_back(void *data, calldata_t *cd)
{
	UNUSED_PARAMETER(cd);
	struct browser_source *s = data;
	if (!s) {
		return;
	}
	pthread_mutex_lock(&s->mutex);
	if (s->host && !s->dirty) {
		browser_host_go_back(s->host);
	}
	pthread_mutex_unlock(&s->mutex);
}
static void proc_touch_multi(void *data, calldata_t *cd)
{
	struct browser_source *s = data;
	if (!s || !cd) {
		return;
	}
	const int action = (int)calldata_int(cd, "action");
	const int x0 = (int)calldata_int(cd, "x0");
	const int y0 = (int)calldata_int(cd, "y0");
	const int x1 = (int)calldata_int(cd, "x1");
	const int y1 = (int)calldata_int(cd, "y1");
	pthread_mutex_lock(&s->mutex);
	if (s->host && !s->dirty) {
		browser_host_touch_multi(s->host, action, x0, y0, x1, y1);
	}
	pthread_mutex_unlock(&s->mutex);
}
static void *create(obs_data_t *settings, obs_source_t *source)
{
	struct browser_source *s = bzalloc(sizeof(*s));
	s->source = source;
	if (pthread_mutex_init(&s->mutex, NULL)) {
		bfree(s);
		return NULL;
	}
	if (pthread_mutex_init(&s->audio_mutex, NULL)) {
		pthread_mutex_destroy(&s->mutex);
		bfree(s);
		return NULL;
	}
	if (pthread_cond_init(&s->audio_ready, NULL)) {
		pthread_mutex_destroy(&s->audio_mutex);
		pthread_mutex_destroy(&s->mutex);
		bfree(s);
		return NULL;
	}
	proc_handler_t *ph = obs_source_get_proc_handler(source);
	if (ph) {
		proc_handler_add(ph, "void browser_reload()", proc_reload, s);
		proc_handler_add(ph, "void browser_go_back()", proc_go_back, s);
		proc_handler_add(ph, "void browser_touch_multi(int action, int x0, int y0, int x1, int y1)",
				 proc_touch_multi, s);
	}
	update(s, settings);
	return s;
}
static void destroy(void *data)
{
	struct browser_source *s = data;
	if (s->audio_thread_started) {
		pthread_mutex_lock(&s->audio_mutex);
		s->audio_quit = true;
		pthread_cond_signal(&s->audio_ready);
		pthread_mutex_unlock(&s->audio_mutex);
		pthread_join(s->audio_thread, NULL);
	}
	obs_enter_graphics();
	pthread_mutex_lock(&s->mutex);
	close_graphics(s);
	pthread_mutex_unlock(&s->mutex);
	obs_leave_graphics();
	pthread_cond_destroy(&s->audio_ready);
	pthread_mutex_destroy(&s->audio_mutex);
	deque_free(&s->audio_queue);
	pthread_mutex_destroy(&s->mutex);
	bfree(s->url);
	bfree(s->css);
	bfree(s);
}
static void retry_capture(struct browser_source *s, uint64_t now)
{
	close_graphics(s);
	s->retry_at = now + 2000000000ULL;
	s->status = 2;
}

enum { BROWSER_CAPTURE_QUEUE_SIZE = 4 };

static void open_capture(struct browser_source *s, uint64_t now)
{
	// Match the existing alpha-preserving VirtualDisplay target. The CPU
	// usage affects allocation; OBS samples the pixels through an EGLImage.
	const uint64_t usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
	ANativeWindow *window = NULL;
	if (AImageReader_newWithUsage(s->width, s->height, AIMAGE_FORMAT_RGBA_8888, usage, BROWSER_CAPTURE_QUEUE_SIZE,
				      &s->reader) !=
		    AMEDIA_OK ||
	    AImageReader_getWindow(s->reader, &window) != AMEDIA_OK || !window) {
		blog(LOG_WARNING, "android-browser: could not allocate the RGBA capture surface");
		retry_capture(s, now);
		return;
	}
	s->external = gs_android_external_texture_create(s->width, s->height);
	if (s->external) {
		const bool audio = s->reroute_audio && s->audio_thread_started;
		set_audio_accepting(s, audio);
		s->host = browser_host_create(window, s->width, s->height, s->url, s->css, s->desktop_mode,
					      s->fit_width, s->page_permissions, audio ? queue_browser_audio : NULL, s);
	}
	if (!s->host) {
		blog(LOG_WARNING, "android-browser: could not start the WebView capture session");
		retry_capture(s, now);
		return;
	}
	s->started_at = now;
	s->status = 0;
	s->reload = false;
	if (!s->showing) {
		browser_host_set_visible(s->host, false);
	}
}

static bool update_frame(struct browser_source *s)
{
	AImage *frame = NULL;
	int acquire_fence = -1;
	// acquireLatestImageAsync can reuse the newer image's fence when closing
	// an older image. Drain a bounded batch and keep each image with its own fence.
	for (int i = 0; i < BROWSER_CAPTURE_QUEUE_SIZE; i++) {
		AImage *next = NULL;
		int next_fence = -1;
		const media_status_t status = AImageReader_acquireNextImageAsync(s->reader, &next, &next_fence);
		if (status == AMEDIA_IMGREADER_NO_BUFFER_AVAILABLE)
			break;
		if (status != AMEDIA_OK) {
			if (frame)
				AImage_deleteAsync(frame, acquire_fence);
			return false;
		}
		if (frame)
			AImage_deleteAsync(frame, acquire_fence);
		frame = next;
		acquire_fence = next_fence;
	}
	if (!frame)
		return true;

	AHardwareBuffer *buffer = NULL;
	if (AImage_getHardwareBuffer(frame, &buffer) != AMEDIA_OK ||
	    !gs_android_external_texture_set_buffer(s->external, buffer)) {
		AImage_deleteAsync(frame, acquire_fence);
		return false;
	}
	// Compensate for the interop shader's vertical flip.
	static const float transform[16] = {1, 0, 0, 0, 0, -1, 0, 0, 0, 0, 1, 0, 0, 1, 0, 1};
	int release_fence = -1;
	s->image = gs_android_external_texture_render_fenced(s->external, transform, acquire_fence, &release_fence);
	AImage_deleteAsync(frame, release_fence);
	if (!s->image) {
		return false;
	}
	s->status = 1;
	return true;
}

static void draw_frame(struct browser_source *s)
{
	const bool prev_linear = gs_get_linear_srgb();
	const bool scrgb = gs_get_color_space() == GS_CS_709_SCRGB;
	// Android's compositor writes premultiplied RGBA.
	gs_set_linear_srgb(gs_get_color_space() != GS_CS_SRGB);
	gs_effect_t *draw = obs_get_base_effect(OBS_EFFECT_DEFAULT);
	if (scrgb) {
		gs_effect_set_float(gs_effect_get_param_by_name(draw, "multiplier"),
				    obs_get_video_sdr_white_level() / 80.0f);
	}
	gs_blend_state_push();
	gs_blend_function_separate(GS_BLEND_ONE, GS_BLEND_INVSRCALPHA, GS_BLEND_ONE, GS_BLEND_INVSRCALPHA);
	while (gs_effect_loop(draw, scrgb ? "DrawMultiply" : "Draw")) {
		obs_source_draw(s->image, 0, 0, s->width, s->height, false);
	}
	gs_blend_state_pop();
	gs_set_linear_srgb(prev_linear);
}

static void render(void *data, gs_effect_t *effect)
{
	UNUSED_PARAMETER(effect);
	struct browser_source *s = data;
	pthread_mutex_lock(&s->mutex);
	if (s->dirty) {
		close_graphics(s);
		s->dirty = false;
	}
	const uint64_t now = os_gettime_ns();
	if (!s->host && (!s->shutdown || s->showing) && now >= s->retry_at) {
		open_capture(s, now);
	}

	if (s->host && s->reload) {
		browser_host_reload(s->host);
		s->reload = false;
	}
	const uint64_t video_frame = obs_get_video_frame_time();
	if (s->host && video_frame != s->last_video_frame && (!s->fps || now + 1000000ULL >= s->next_frame)) {
		s->last_video_frame = video_frame;
		if (!update_frame(s) || (!s->image && now - s->started_at > 10000000000ULL)) {
			blog(LOG_WARNING, "android-browser: capture failed or no first frame; retrying");
			retry_capture(s, now);
		} else if (s->fps) {
			const uint64_t interval = 1000000000ULL / s->fps;
			if (!s->next_frame || now > s->next_frame + interval) {
				s->next_frame = now;
			}
			s->next_frame += interval;
		}
	}
	if (s->image) {
		draw_frame(s);
	}
	pthread_mutex_unlock(&s->mutex);
}
static uint32_t width(void *data)
{
	struct browser_source *s = data;
	pthread_mutex_lock(&s->mutex);
	uint32_t v = s->width;
	pthread_mutex_unlock(&s->mutex);
	return v;
}
static uint32_t height(void *data)
{
	struct browser_source *s = data;
	pthread_mutex_lock(&s->mutex);
	uint32_t v = s->height;
	pthread_mutex_unlock(&s->mutex);
	return v;
}
static void set_visible(struct browser_source *s, bool visible)
{
	pthread_mutex_lock(&s->mutex);
	s->showing = visible;
	if (s->host && (!s->shutdown || visible)) {
		browser_host_set_visible(s->host, visible);
	}
	pthread_mutex_unlock(&s->mutex);
}

static void show(void *data)
{
	set_visible(data, true);
}

static void hide(void *data)
{
	set_visible(data, false);
}

static void activate(void *data)
{
	struct browser_source *s = data;
	pthread_mutex_lock(&s->mutex);
	if (s->restart_when_active && s->host && !s->dirty) {
		s->reload = true;
	}
	pthread_mutex_unlock(&s->mutex);
}

static void tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct browser_source *s = data;
	const uint64_t now = os_gettime_ns();
	pthread_mutex_lock(&s->mutex);
	const bool should_close = s->host && s->shutdown && !s->showing;
	const bool check_host = s->host && !s->dirty && now >= s->host_check_at;
	pthread_mutex_unlock(&s->mutex);
	if (!should_close && !check_host) {
		return;
	}

	obs_enter_graphics();
	pthread_mutex_lock(&s->mutex);
	if (s->host && s->shutdown && !s->showing) {
		close_graphics(s);
		s->retry_at = 0;
		s->status = 0;
	} else if (s->host && !s->dirty && now >= s->host_check_at) {
		s->host_check_at = now + 1000000000ULL;
		if (browser_host_failed(s->host)) {
			blog(LOG_WARNING, "android-browser: WebView host failed; retrying");
			retry_capture(s, now);
		}
	}
	pthread_mutex_unlock(&s->mutex);
	obs_leave_graphics();
}
static void touch(void *data, const struct obs_mouse_event *event, int action)
{
	struct browser_source *s = data;
	if (!event) {
		return;
	}
	pthread_mutex_lock(&s->mutex);
	if (s->host && !s->dirty) {
		browser_host_touch(s->host, event->x, event->y, action);
	}
	pthread_mutex_unlock(&s->mutex);
}
static void mouse_click(void *data, const struct obs_mouse_event *event, int32_t type, bool up, uint32_t count)
{
	UNUSED_PARAMETER(count);
	if (type == MOUSE_LEFT) {
		touch(data, event, up ? 1 : 0);
	} else if (type == MOUSE_RIGHT && !up && event) {
		struct browser_source *s = data;
		pthread_mutex_lock(&s->mutex);
		if (s->host && !s->dirty) {
			browser_host_right_click(s->host, event->x, event->y);
		}
		pthread_mutex_unlock(&s->mutex);
	}
}
static void mouse_move(void *data, const struct obs_mouse_event *event, bool leave)
{
	touch(data, event, leave ? 3 : 2);
}
static void mouse_wheel(void *data, const struct obs_mouse_event *event, int x_delta, int y_delta)
{
	struct browser_source *s = data;
	if (!event || (x_delta == 0 && y_delta == 0)) {
		return;
	}
	pthread_mutex_lock(&s->mutex);
	if (s->host && !s->dirty) {
		browser_host_wheel(s->host, event->x, event->y, x_delta, y_delta);
	}
	pthread_mutex_unlock(&s->mutex);
}
static void defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, "is_local_file", false);
	obs_data_set_default_string(settings, "local_file", "");
	obs_data_set_default_string(settings, "url", "https://obsproject.com/browser-source");
	obs_data_set_default_string(settings, "css",
				    "body { background-color: rgba(0, 0, 0, 0); margin: 0px auto; overflow: hidden; }");
	obs_data_set_default_int(settings, "width", 1280);
	obs_data_set_default_int(settings, "height", 720);
	obs_data_set_default_int(settings, "fps", 30);
	obs_data_set_default_bool(settings, "desktop_mode", false);
	obs_data_set_default_bool(settings, "fit_width", false);
	obs_data_set_default_bool(settings, "shutdown", false);
	obs_data_set_default_bool(settings, "restart_when_active", false);
	obs_data_set_default_bool(settings, "fps_custom", false);
	obs_data_set_default_bool(settings, "reroute_audio", false);
	obs_data_set_default_int(settings, "webpage_control_level", 0);
}
static bool refresh(obs_properties_t *props, obs_property_t *property, void *data)
{
	UNUSED_PARAMETER(props);
	UNUSED_PARAMETER(property);
	struct browser_source *s = data;
	if (s) {
		pthread_mutex_lock(&s->mutex);
		s->reload = true;
		pthread_mutex_unlock(&s->mutex);
	}
	return false;
}
static bool is_local_file_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	const bool enabled = obs_data_get_bool(settings, "is_local_file");
	obs_property_t *url = obs_properties_get(props, "url");
	obs_property_t *local_file = obs_properties_get(props, "local_file");
	obs_property_set_visible(url, !enabled);
	obs_property_set_visible(local_file, enabled);
	return true;
}
static bool fps_custom_modified(obs_properties_t *props, obs_property_t *property, obs_data_t *settings)
{
	UNUSED_PARAMETER(property);
	obs_property_set_visible(obs_properties_get(props, "fps"), obs_data_get_bool(settings, "fps_custom"));
	return true;
}

static obs_properties_t *properties(void *data)
{
	obs_properties_t *p = obs_properties_create();
	if (data) {
		struct browser_source *s = data;
		pthread_mutex_lock(&s->mutex);
		int status = s->status;
		pthread_mutex_unlock(&s->mutex);
		if (status != 1) {
			const char *key = status == 2 ? "StatusRetrying" : "StatusStarting";
			obs_properties_add_text(p, "browser_status", obs_module_text(key), OBS_TEXT_INFO);
		}
	}
	obs_property_t *local = obs_properties_add_bool(p, "is_local_file", obs_module_text("LocalFile"));
	obs_property_set_modified_callback(local, is_local_file_modified);

	struct dstr filter = {0};
	dstr_copy(&filter, obs_module_text("HTMLFileFilter"));
	dstr_cat(&filter, " (*.html *.htm);;");
	dstr_cat(&filter, obs_module_text("XHTMLFileFilter"));
	dstr_cat(&filter, " (*.xhtml *.xht);;");
	dstr_cat(&filter, obs_module_text("AllFilesFilter"));
	dstr_cat(&filter, " (*.*)");
	obs_properties_add_path(p, "local_file", obs_module_text("LocalFile"), OBS_PATH_FILE, filter.array, NULL);
	dstr_free(&filter);

	obs_properties_add_text(p, "url", obs_module_text("URL"), OBS_TEXT_DEFAULT);
	obs_properties_add_int(p, "width", obs_module_text("Width"), 1, 4096, 1);
	obs_properties_add_int(p, "height", obs_module_text("Height"), 1, 4096, 1);
	obs_property_t *fps = obs_properties_add_bool(p, "fps_custom", obs_module_text("CustomFrameRate"));
	obs_property_set_modified_callback(fps, fps_custom_modified);
	obs_properties_add_int(p, "fps", obs_module_text("FPS"), 1, 60, 1);
	obs_property_t *desktop = obs_properties_add_bool(p, "desktop_mode", obs_module_text("DesktopMode"));
	obs_property_set_long_description(desktop, obs_module_text("DesktopMode.Description"));
	obs_property_t *fit = obs_properties_add_bool(p, "fit_width", obs_module_text("FitWidth"));
	obs_property_set_long_description(fit, obs_module_text("FitWidth.Description"));
	obs_property_t *audio = obs_properties_add_bool(p, "reroute_audio", obs_module_text("RerouteAudio"));
	obs_property_set_long_description(audio, obs_module_text("RerouteAudio.Description"));
	obs_properties_add_text(p, "css", obs_module_text("CSS"), OBS_TEXT_MULTILINE);
	obs_properties_add_bool(p, "shutdown", obs_module_text("ShutdownSourceNotVisible"));
	obs_properties_add_bool(p, "restart_when_active", obs_module_text("RefreshBrowserActive"));
	obs_property_t *permissions = obs_properties_add_list(p, "webpage_control_level", obs_module_text("PagePermissions"),
							     OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_INT);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.None"), 0);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.ReadObs"), 1);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.ReadUser"), 2);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.Basic"), 3);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.Advanced"), 4);
	obs_property_list_add_int(permissions, obs_module_text("PagePermissions.All"), 5);
	obs_properties_add_button2(p, "refresh", obs_module_text("Refresh"), refresh, data);
	return p;
}
static struct obs_source_info info = {
	.id = "android_browser_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_CUSTOM_DRAW | OBS_SOURCE_INTERACTION,
	.get_name = name,
	.create = create,
	.destroy = destroy,
	.update = update,
	.get_width = width,
	.get_height = height,
	.video_render = render,
	.video_tick = tick,
	.get_defaults = defaults,
	.get_properties = properties,
	.show = show,
	.hide = hide,
	.activate = activate,
	.mouse_click = mouse_click,
	.mouse_move = mouse_move,
	.mouse_wheel = mouse_wheel,
	.icon_type = OBS_ICON_TYPE_BROWSER,
};
bool obs_module_load(void)
{
	obs_register_source(&info);
	return true;
}

void obs_module_unload(void)
{
	browser_jni_shutdown();
}
