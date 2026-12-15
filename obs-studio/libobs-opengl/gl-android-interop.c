/* Android GPU interop. Copyright (C) 2026 OBS Android contributors.
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include <util/platform.h>
#include "gl-subsystem.h"

#ifndef GL_TEXTURE_EXTERNAL_OES
#define GL_TEXTURE_EXTERNAL_OES 0x8D65
#define GL_TEXTURE_BINDING_EXTERNAL_OES 0x8D67
#endif
#ifndef EGL_RECORDABLE_ANDROID
#define EGL_RECORDABLE_ANDROID 0x3142
#endif
#ifndef EGL_NATIVE_BUFFER_ANDROID
#define EGL_NATIVE_BUFFER_ANDROID 0x3140
#endif
#ifndef EGL_IMAGE_PRESERVED_KHR
#define EGL_IMAGE_PRESERVED_KHR 0x30D2
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_ANDROID
#define EGL_SYNC_NATIVE_FENCE_ANDROID 0x3144
#endif
#ifndef EGL_SYNC_NATIVE_FENCE_FD_ANDROID
#define EGL_SYNC_NATIVE_FENCE_FD_ANDROID 0x3145
#endif
#ifndef EGL_NO_NATIVE_FENCE_FD_ANDROID
#define EGL_NO_NATIVE_FENCE_FD_ANDROID -1
#endif
#ifndef EGL_NO_SYNC_KHR
#define EGL_NO_SYNC_KHR ((EGLSyncKHR)0)
#endif
#ifndef EGL_SYNC_FLUSH_COMMANDS_BIT_KHR
#define EGL_SYNC_FLUSH_COMMANDS_BIT_KHR 0x0001
#endif
#ifndef EGL_TIMEOUT_EXPIRED_KHR
#define EGL_TIMEOUT_EXPIRED_KHR 0x30F5
#endif
#ifndef EGL_CONDITION_SATISFIED_KHR
#define EGL_CONDITION_SATISFIED_KHR 0x30F6
#endif

/* OBS FBOs use a top-down texture convention. Flip once when crossing the
 * Android window/SurfaceTexture boundary; then apply the producer's matrix. */
static const char *vertex_source = "#version 300 es\n"
				   "precision highp float;\n"
				   "uniform mat4 transform; out vec2 uv;\n"
				   "void main() { vec2 p=vec2((gl_VertexID<<1)&2,gl_VertexID&2);"
				   "gl_Position=vec4(p*2.0-1.0,0.0,1.0);"
				   "uv=(transform*vec4(p.x,1.0-p.y,0.0,1.0)).xy; }\n";

static const char *encoder_fragment = "#version 300 es\n"
				      "precision highp float; uniform sampler2D image; in vec2 uv; out vec4 color;\n"
				      "void main() { vec3 c=clamp(texture(image,uv).rgb,0.0,1.0);"
				      "c=mix(12.92*c,1.055*pow(c,vec3(1.0/2.4))-0.055,step(vec3(0.0031308),c));"
				      "color=vec4(c,1.0); }\n";

static const char *external_fragment =
	"#version 300 es\n"
	"#extension GL_OES_EGL_image_external_essl3 : require\n"
	"precision highp float; uniform samplerExternalOES image; in vec2 uv; out vec4 color;\n"
	"void main() { vec4 c=texture(image,uv);"
	/* Preserve the producer's premultiplied sRGB bytes. The browser source
	 * uses OBS's non-linear blending path; only undo the target's automatic
	 * sRGB encoding here, rather than changing its alpha convention. */
	"vec3 s=clamp(c.rgb,0.0,1.0);"
	"s=mix(s/12.92,pow((s+0.055)/1.055,vec3(2.4)),step(vec3(0.04045),s));"
	"color=vec4(s,c.a); }\n";

static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};

static GLuint compile_shader(GLenum type, const char *source)
{
	GLuint shader = glCreateShader(type);
	glShaderSource(shader, 1, &source, NULL);
	glCompileShader(shader);
	GLint ok = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024];
		glGetShaderInfoLog(shader, sizeof(log), NULL, log);
		blog(LOG_ERROR, "Android interop shader: %s", log);
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

static GLuint create_program(const char *fragment)
{
	GLuint vertex = compile_shader(GL_VERTEX_SHADER, vertex_source);
	GLuint pixel = compile_shader(GL_FRAGMENT_SHADER, fragment);
	GLuint program = 0;
	if (vertex && pixel) {
		program = glCreateProgram();
		glAttachShader(program, vertex);
		glAttachShader(program, pixel);
		glLinkProgram(program);
		GLint ok = GL_FALSE;
		glGetProgramiv(program, GL_LINK_STATUS, &ok);
		if (!ok) {
			char log[1024];
			glGetProgramInfoLog(program, sizeof(log), NULL, log);
			blog(LOG_ERROR, "Android interop program: %s", log);
			glDeleteProgram(program);
			program = 0;
		}
	}
	if (vertex)
		glDeleteShader(vertex);
	if (pixel)
		glDeleteShader(pixel);
	return program;
}

struct encoder_surface {
	graphics_t *graphics;
	gs_device_t *device;
	EGLDisplay display;
	EGLContext context;
	EGLSurface surface;
	ANativeWindow *window;
	PFNEGLPRESENTATIONTIMEANDROIDPROC presentation_time;
	GLuint program, vao;
	GLint transform, image;
	bool srgb_write_control;
};

static bool restore_egl(EGLDisplay display, EGLSurface draw, EGLSurface read, EGLContext context)
{
	if (eglMakeCurrent(display, draw, read, context))
		return true;
	blog(LOG_ERROR, "Android interop: could not restore EGL context (0x%x)", eglGetError());
	return false;
}

gs_android_encoder_surface_t *device_android_encoder_surface_create(gs_device_t *device, void *window)
{
	struct encoder_surface *s = bzalloc(sizeof(*s));
	s->device = device;
	s->graphics = gs_get_context();
	s->display = eglGetCurrentDisplay();
	s->window = window;
	ANativeWindow_acquire(s->window);
	EGLContext original = eglGetCurrentContext();
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	const char *extensions = eglQueryString(s->display, EGL_EXTENSIONS);
	if (!gl_android_has_egl_extension(extensions, "EGL_ANDROID_presentation_time"))
		goto fail;
	s->presentation_time = (PFNEGLPRESENTATIONTIMEANDROIDPROC)eglGetProcAddress("eglPresentationTimeANDROID");
	if (!s->presentation_time)
		goto fail;
	const EGLint config_attributes[] = {EGL_SURFACE_TYPE,
					    EGL_WINDOW_BIT,
					    EGL_RENDERABLE_TYPE,
					    EGL_OPENGL_ES3_BIT,
					    EGL_RED_SIZE,
					    8,
					    EGL_GREEN_SIZE,
					    8,
					    EGL_BLUE_SIZE,
					    8,
					    EGL_ALPHA_SIZE,
					    8,
					    EGL_RECORDABLE_ANDROID,
					    EGL_TRUE,
					    EGL_NONE};
	EGLint count = 0;
	EGLConfig config;
	if (!eglChooseConfig(s->display, config_attributes, &config, 1, &count) || !count)
		goto fail;
	const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
	s->context = eglCreateContext(s->display, config, original, context_attributes);
	if (s->context == EGL_NO_CONTEXT)
		goto fail;
	s->surface = eglCreateWindowSurface(s->display, config, s->window, NULL);
	if (s->surface == EGL_NO_SURFACE)
		goto fail;
	if (!eglMakeCurrent(s->display, s->surface, s->surface, s->context))
		goto fail;
	/* 这块面是 MediaCodec 的输入队列，不是屏幕：必须立即返回。
	 * EGL 默认 swap interval=1，eglSwapBuffers 会等下一个 vsync；只要有一帧
	 * 错过边界，视频线程就被锁到 30fps（60 的一半），随后 OBS 的追赶循环
	 * 又在一瞬间连发几十帧，把推流码率顶到 20Mbps 以上。X11/Wayland 后端
	 * 都是这么关的。 */
	if (eglSwapInterval(s->display, 0) == EGL_FALSE)
		blog(LOG_WARNING, "Android interop: eglSwapInterval(0) 失败（0x%x），编码帧率会被 vsync 量化",
		     eglGetError());
	s->srgb_write_control = gl_android_has_gl_extension("GL_EXT_sRGB_write_control");
	s->program = create_program(encoder_fragment);
	if (s->program) {
		glGenVertexArrays(1, &s->vao);
		s->transform = glGetUniformLocation(s->program, "transform");
		s->image = glGetUniformLocation(s->program, "image");
	}
	bool ok = s->program && s->vao;
	if (!restore_egl(s->display, draw, read, original))
		ok = false;
	if (ok)
		return s;
fail:
	blog(LOG_ERROR, "Android interop: could not create recordable EGL Surface (0x%x)", eglGetError());
	device_android_encoder_surface_destroy(s);
	return NULL;
}

bool device_android_encoder_surface_submit(gs_android_encoder_surface_t *surface, gs_texture_t *texture,
					   int64_t timestamp_ns)
{
	struct encoder_surface *s = surface;
	GLuint source;
	/* The ring slot remains owned by the GPU encoder until this returns.
	 * Publish producer commands while holding the graphics lock, then release
	 * it before the potentially blocking codec swap. */
	gs_enter_context(s->graphics);
	if (texture->device != s->device || texture->type != GS_TEXTURE_2D) {
		gs_leave_context();
		return false;
	}
	source = texture->texture;
	GLsync produced = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	glFlush();
	gs_leave_context();
	if (!produced)
		return false;
	if (!eglMakeCurrent(s->display, s->surface, s->surface, s->context)) {
		gs_enter_context(s->graphics);
		glDeleteSync(produced);
		gs_leave_context();
		return false;
	}
	glWaitSync(produced, 0, GL_TIMEOUT_IGNORED);
	glDeleteSync(produced);
	EGLint width = 0, height = 0;
	bool ok = eglQuerySurface(s->display, s->surface, EGL_WIDTH, &width) &&
		  eglQuerySurface(s->display, s->surface, EGL_HEIGHT, &height);
	glBindFramebuffer(GL_FRAMEBUFFER, 0);
	glViewport(0, 0, width, height);
	glDisable(GL_BLEND);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);
	if (s->srgb_write_control)
		glDisable(GL_FRAMEBUFFER_SRGB_EXT);
	glUseProgram(s->program);
	glBindVertexArray(s->vao);
	glActiveTexture(GL_TEXTURE0);
	glBindSampler(0, 0);
	glBindTexture(GL_TEXTURE_2D, source);
	glUniform1i(s->image, 0);
	glUniformMatrix4fv(s->transform, 1, GL_FALSE, identity);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	ok = glGetError() == GL_NO_ERROR && ok;
	GLsync consumed = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
	/* Fence allocation failure is fatal, but still protect the ring slot
	 * before returning it to the producer. This is never the steady path. */
	if (!consumed)
		glFinish();
	glFlush();
	if (ok)
		ok = s->presentation_time(s->display, s->surface, timestamp_ns) &&
		     eglSwapBuffers(s->display, s->surface);
	/* A server-side fence in the producer context protects the ring slot from
	 * reuse without a CPU wait or glFinish. Never enter OBS with our private
	 * context still current. */
	eglMakeCurrent(s->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	gs_enter_context(s->graphics);
	if (consumed) {
		glWaitSync(consumed, 0, GL_TIMEOUT_IGNORED);
		glDeleteSync(consumed);
	} else {
		ok = false;
	}
	gs_leave_context();
	return ok;
}

void device_android_encoder_surface_destroy(gs_android_encoder_surface_t *surface)
{
	struct encoder_surface *s = surface;
	if (!s)
		return;
	EGLContext original = eglGetCurrentContext();
	EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
	if (s->context != EGL_NO_CONTEXT && s->surface != EGL_NO_SURFACE &&
	    eglMakeCurrent(s->display, s->surface, s->surface, s->context)) {
		if (s->program)
			glDeleteProgram(s->program);
		if (s->vao)
			glDeleteVertexArrays(1, &s->vao);
		glFlush();
		restore_egl(s->display, draw, read, original);
	}
	if (s->surface != EGL_NO_SURFACE)
		eglDestroySurface(s->display, s->surface);
	if (s->context != EGL_NO_CONTEXT)
		eglDestroyContext(s->display, s->context);
	ANativeWindow_release(s->window);
	bfree(s);
}

/* Raw GLES operations must restore actual state, rather than invalidating
 * OBS's cached GL state behind its back. Unit zero is the only texture unit
 * touched by the converter. */
struct gl_state {
	GLint program, vao, draw, read, viewport[4], active, texture, external, sampler, unpack;
	GLboolean blend, depth, stencil, scissor, cull, discard, color[4], srgb;
};

static void save_state(struct gl_state *s)
{
	glGetIntegerv(GL_CURRENT_PROGRAM, &s->program);
	glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s->vao);
	glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s->draw);
	glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s->read);
	glGetIntegerv(GL_VIEWPORT, s->viewport);
	glGetIntegerv(GL_ACTIVE_TEXTURE, &s->active);
	glActiveTexture(GL_TEXTURE0);
	glGetIntegerv(GL_TEXTURE_BINDING_2D, &s->texture);
	glGetIntegerv(GL_TEXTURE_BINDING_EXTERNAL_OES, &s->external);
	glGetIntegerv(GL_SAMPLER_BINDING, &s->sampler);
	glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &s->unpack);
	s->blend = glIsEnabled(GL_BLEND);
	s->depth = glIsEnabled(GL_DEPTH_TEST);
	s->stencil = glIsEnabled(GL_STENCIL_TEST);
	s->scissor = glIsEnabled(GL_SCISSOR_TEST);
	s->cull = glIsEnabled(GL_CULL_FACE);
	s->discard = glIsEnabled(GL_RASTERIZER_DISCARD);
	glGetBooleanv(GL_COLOR_WRITEMASK, s->color);
	s->srgb = GLAD_GL_EXT_sRGB_write_control ? glIsEnabled(GL_FRAMEBUFFER_SRGB_EXT) : GL_TRUE;
}

static void set_enabled(GLenum capability, GLboolean value)
{
	if (value)
		glEnable(capability);
	else
		glDisable(capability);
}

static void restore_state(const struct gl_state *s)
{
	glUseProgram((GLuint)s->program);
	glBindVertexArray((GLuint)s->vao);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, (GLuint)s->draw);
	glBindFramebuffer(GL_READ_FRAMEBUFFER, (GLuint)s->read);
	glViewport(s->viewport[0], s->viewport[1], s->viewport[2], s->viewport[3]);
	glActiveTexture(GL_TEXTURE0);
	glBindTexture(GL_TEXTURE_2D, (GLuint)s->texture);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, (GLuint)s->external);
	glBindSampler(0, (GLuint)s->sampler);
	glActiveTexture((GLenum)s->active);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)s->unpack);
	set_enabled(GL_BLEND, s->blend);
	set_enabled(GL_DEPTH_TEST, s->depth);
	set_enabled(GL_STENCIL_TEST, s->stencil);
	set_enabled(GL_SCISSOR_TEST, s->scissor);
	set_enabled(GL_CULL_FACE, s->cull);
	set_enabled(GL_RASTERIZER_DISCARD, s->discard);
	glColorMask(s->color[0], s->color[1], s->color[2], s->color[3]);
	if (GLAD_GL_EXT_sRGB_write_control)
		set_enabled(GL_FRAMEBUFFER_SRGB_EXT, s->srgb);
}

#define EGL_IMAGE_CACHE_CAP 24

typedef int (*pfn_ahardwarebuffer_get_id_t)(const AHardwareBuffer *, uint64_t *);

struct external_image_slot {
	AHardwareBuffer *buffer;
	uint64_t id;
	bool has_id;
	EGLImageKHR image;
	uint32_t last_use;
};

enum egl_image_import_path {
	IMPORT_UNKNOWN = -1,
	IMPORT_WRAPPED_NO_CTX = 0,
	IMPORT_DIRECT_NO_CTX,
	IMPORT_WRAPPED_CTX,
	IMPORT_DIRECT_CTX,
};

struct interop_log_throttle {
	uint64_t last_ns;
	uint32_t count;
};

struct external_texture {
	GLuint external, program, vao, fbo;
	GLint transform, image;
	gs_texture_t *output;
	/* 直采：把同一张 EGLImage 挂到 GL_TEXTURE_2D 上，直接给基础 effect 采样，
	 * 省掉 OES→RGBA 的整帧拷贝。默认不用，由调用方按需选择。 */
	GLuint direct_tex;
	gs_texture_t *direct_view;
	EGLImageKHR current_image;
	gs_device_t *device;
	bool direct_mode;
	GLuint direct_probe_tex;
	GLuint direct_probe_fbo;
	uint32_t direct_frames;
	uint32_t width, height;
	/* Set only when frames arrive as AHardwareBuffers (reader mode). */
	EGLDisplay egl_display;
	PFNEGLCREATEIMAGEKHRPROC create_image;
	PFNEGLDESTROYIMAGEKHRPROC destroy_image;
	PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC get_native_client_buffer;
	pfn_ahardwarebuffer_get_id_t get_buffer_id;
	bool buffer_entry_points_resolved;
	enum egl_image_import_path import_path;
	PFNEGLCREATESYNCKHRPROC create_sync;
	PFNEGLDESTROYSYNCKHRPROC destroy_sync;
	PFNEGLCLIENTWAITSYNCKHRPROC client_wait_sync;
	PFNEGLWAITSYNCKHRPROC wait_sync;
	PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence_fd;
	bool native_fence_sync;
	struct external_image_slot image_cache[EGL_IMAGE_CACHE_CAP];
	uint32_t cache_tick;
	struct interop_log_throttle fence_poll_log;
	struct interop_log_throttle fence_wait_log;
	struct interop_log_throttle fence_client_wait_log;
	struct interop_log_throttle fence_create_log;
	struct interop_log_throttle fence_dup_log;
	struct interop_log_throttle render_skip_log;
	struct interop_log_throttle render_gl_log;
	struct interop_log_throttle image_probe_log;
	struct interop_log_throttle image_import_log;
	struct interop_log_throttle image_bind_log;
};

static void drain_gl_errors(void)
{
	while (glGetError() != GL_NO_ERROR) {
	}
}

static bool should_log_throttled(struct interop_log_throttle *log)
{
	const uint64_t now = os_gettime_ns();
	log->count++;
	if (log->count <= 5 || log->last_ns == 0 || now < log->last_ns ||
	    (now - log->last_ns) >= UINT64_C(5000000000)) {
		log->last_ns = now;
		return true;
	}
	return false;
}

static bool wait_and_close_fence_fd(struct external_texture *t, int fence_fd)
{
	if (fence_fd < 0)
		return true;
	struct pollfd pfd = {
		.fd = fence_fd,
		.events = POLLIN,
	};
	int ret;
	do {
		ret = poll(&pfd, 1, 1000);
	} while (ret < 0 && errno == EINTR);
	const int err = (ret < 0) ? errno : 0;
	close(fence_fd);
	if (ret > 0 && (pfd.revents & POLLIN) && !(pfd.revents & (POLLERR | POLLNVAL)))
		return true;
	if (should_log_throttled(&t->fence_poll_log)) {
		if (ret == 0) {
			blog(LOG_WARNING,
			     "Android interop: timed out waiting on acquire fence fd (count=%u)", t->fence_poll_log.count);
		} else if (ret < 0) {
			blog(LOG_WARNING,
			     "Android interop: poll on acquire fence fd failed (errno=%d count=%u)", err, t->fence_poll_log.count);
		} else {
			blog(LOG_WARNING,
			     "Android interop: acquire fence fd abnormal revents=0x%x (count=%u)",
			     (unsigned int)pfd.revents, t->fence_poll_log.count);
		}
	}
	return false;
}

static bool wait_acquire_fence(struct external_texture *t, int acquire_fence_fd)
{
	if (acquire_fence_fd < 0)
		return true;
	if (t->native_fence_sync && (t->wait_sync || t->client_wait_sync)) {
		/* Duplicate acquire_fence_fd for eglCreateSyncKHR. Per Khronos
		 * EGL_ANDROID_native_fence_sync (Issue 2), ownership of the passed fd
		 * transfers to EGL upon calling eglCreateSyncKHR regardless of whether
		 * it succeeds or fails. Do NOT close egl_fd on failure (closing a fd
		 * already closed by the driver risks closing a reused fd in another
		 * thread); we still hold our untouched acquire_fence_fd for poll(). */
		const int egl_fd = dup(acquire_fence_fd);
		if (egl_fd >= 0) {
			const EGLint attribs[] = {
				EGL_SYNC_NATIVE_FENCE_FD_ANDROID,
				egl_fd,
				EGL_NONE,
			};
			EGLSyncKHR sync = t->create_sync(t->egl_display, EGL_SYNC_NATIVE_FENCE_ANDROID, attribs);
			if (sync != EGL_NO_SYNC_KHR) {
				/* eglCreateSyncKHR took ownership of egl_fd; close our copy now. */
				close(acquire_fence_fd);
				bool ready = false;
				if (t->wait_sync) {
					if (t->wait_sync(t->egl_display, sync, 0) == EGL_TRUE) {
						ready = true;
					} else {
						const EGLint err = eglGetError();
						if (should_log_throttled(&t->fence_wait_log)) {
							blog(LOG_WARNING,
							     "Android interop: eglWaitSyncKHR failed (0x%x count=%u)%s",
							     err, t->fence_wait_log.count,
							     t->client_wait_sync
								     ? "; falling back to eglClientWaitSyncKHR"
								     : "");
						}
					}
				}
				if (!ready && t->client_wait_sync) {
					const EGLint status =
						t->client_wait_sync(t->egl_display, sync, 0, 1000000000ULL);
					if (status == EGL_CONDITION_SATISFIED_KHR) {
						ready = true;
					} else {
						const EGLint err = (status == EGL_FALSE) ? eglGetError() : EGL_SUCCESS;
						if (should_log_throttled(&t->fence_client_wait_log)) {
							blog(LOG_WARNING,
							     "Android interop: eglClientWaitSyncKHR failed (status=0x%x err=0x%x count=%u)",
							     status, err, t->fence_client_wait_log.count);
						}
					}
				}
				t->destroy_sync(t->egl_display, sync);
				return ready;
			}
			const EGLint create_err = eglGetError();
			if (should_log_throttled(&t->fence_create_log)) {
				blog(LOG_WARNING,
				     "Android interop: eglCreateSyncKHR(acquire fence) failed (0x%x count=%u); falling back to poll",
				     create_err, t->fence_create_log.count);
			}
		} else {
			const int dup_err = errno;
			if (should_log_throttled(&t->fence_dup_log)) {
				blog(LOG_WARNING,
				     "Android interop: dup(acquire fence fd) failed (errno=%d count=%u); falling back to poll",
				     dup_err, t->fence_dup_log.count);
			}
		}
	}
	return wait_and_close_fence_fd(t, acquire_fence_fd);
}

static int create_release_fence(struct external_texture *t)
{
	if (t->native_fence_sync) {
		EGLSyncKHR sync = t->create_sync(t->egl_display, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
		if (sync != EGL_NO_SYNC_KHR) {
			/* Mandatory flush before eglDupNativeFenceFDANDROID per EGL_ANDROID_native_fence_sync. */
			glFlush();
			const EGLint fd = t->dup_native_fence_fd(t->egl_display, sync);
			t->destroy_sync(t->egl_display, sync);
			if (fd != EGL_NO_NATIVE_FENCE_FD_ANDROID && fd >= 0)
				return (int)fd;
			(void)eglGetError();
		} else {
			(void)eglGetError();
		}
	}
	glFinish();
	return -1;
}

static gs_texture_t *create_direct_view(struct external_texture *t)
{
	struct gs_texture_2d *tex = bzalloc(sizeof(*tex));
	tex->base.device = t->device;
	tex->base.type = GS_TEXTURE_2D;
	tex->base.format = GS_RGBA;
	tex->base.gl_format = GL_RGBA;
	tex->base.gl_internal_format = GL_RGBA;
	tex->base.gl_type = GL_UNSIGNED_BYTE;
	tex->base.gl_target = GL_TEXTURE_2D;
	tex->base.texture = t->direct_tex;
	tex->base.levels = 1;
	tex->base.borrowed = true;
	tex->width = t->width;
	tex->height = t->height;
	return &tex->base;
}

gs_android_external_texture_t *device_android_external_texture_create(gs_device_t *device, uint32_t width,
								      uint32_t height)
{
	if (!gl_android_has_gl_extension("GL_OES_EGL_image_external_essl3")) {
		blog(LOG_ERROR, "Android interop: external OES ESSL3 textures unavailable");
		return NULL;
	}
	EGLDisplay egl_display = eglGetCurrentDisplay();
	if (egl_display == EGL_NO_DISPLAY)
		egl_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	PFNEGLCREATEIMAGEKHRPROC create_image =
		(PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
	PFNEGLDESTROYIMAGEKHRPROC destroy_image =
		(PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
	if (egl_display == EGL_NO_DISPLAY || !create_image || !destroy_image || !glEGLImageTargetTexture2DOES) {
		blog(LOG_ERROR,
		     "Android interop: EGL image entry points unavailable (display=%p create=%p destroy=%p)",
		     (void *)egl_display, (void *)create_image, (void *)destroy_image);
		return NULL;
	}
	struct external_texture *t = bzalloc(sizeof(*t));
	t->device = device;
	t->width = width;
	t->height = height;
	t->current_image = EGL_NO_IMAGE_KHR;
	t->egl_display = egl_display;
	t->create_image = create_image;
	t->destroy_image = destroy_image;
	t->import_path = IMPORT_UNKNOWN;

	const char *egl_exts = eglQueryString(egl_display, EGL_EXTENSIONS);
	const bool has_native_fence = gl_android_has_egl_extension(egl_exts, "EGL_ANDROID_native_fence_sync") &&
				      gl_android_has_egl_extension(egl_exts, "EGL_KHR_fence_sync");
	const bool has_wait_sync = gl_android_has_egl_extension(egl_exts, "EGL_KHR_wait_sync");
	t->create_sync = has_native_fence ? (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR") : NULL;
	t->destroy_sync = has_native_fence ? (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR") : NULL;
	t->client_wait_sync =
		has_native_fence ? (PFNEGLCLIENTWAITSYNCKHRPROC)eglGetProcAddress("eglClientWaitSyncKHR") : NULL;
	t->wait_sync = (has_native_fence && has_wait_sync)
			       ? (PFNEGLWAITSYNCKHRPROC)eglGetProcAddress("eglWaitSyncKHR")
			       : NULL;
	t->dup_native_fence_fd =
		has_native_fence ? (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID")
				 : NULL;
	t->native_fence_sync = has_native_fence && t->create_sync && t->destroy_sync && t->dup_native_fence_fd;

	struct gl_state state;
	save_state(&state);
	glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
	t->output = device_texture_create(device, width, height, GS_RGBA, 1, NULL, GS_RENDER_TARGET);
	t->program = create_program(external_fragment);
	if (!t->output || !t->program)
		goto fail;
	glGenTextures(1, &t->direct_tex);
	glBindTexture(GL_TEXTURE_2D, t->direct_tex);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	t->direct_view = create_direct_view(t);
	if (!t->direct_tex || !t->direct_view)
		goto fail;
	t->transform = glGetUniformLocation(t->program, "transform");
	t->image = glGetUniformLocation(t->program, "image");
	glGenTextures(1, &t->external);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glGenVertexArrays(1, &t->vao);
	glGenFramebuffers(1, &t->fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->output->texture, 0);
	if (!t->external || !t->vao || glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE ||
	    glGetError() != GL_NO_ERROR)
		goto fail;
	restore_state(&state);
	if (t->native_fence_sync) {
		blog(LOG_INFO,
		     "Android interop: external texture %ux%u sync using EGL_ANDROID_native_fence_sync (gpu_wait=%s)",
		     t->width, t->height, t->wait_sync ? "yes" : "no");
	} else {
		blog(LOG_WARNING,
		     "Android interop: EGL_ANDROID_native_fence_sync unavailable; falling back to glFinish() sync");
	}
	return t;
fail:
	device_android_external_texture_destroy(t);
	restore_state(&state);
	return NULL;
}

uint32_t device_android_external_texture_get_id(gs_android_external_texture_t *texture)
{
	return ((struct external_texture *)texture)->external;
}

static gs_texture_t *render_external_texture(struct external_texture *t, const float *transform, int acquire_fence_fd,
					     int *release_fence_fd)
{
	if (release_fence_fd)
		*release_fence_fd = -1;
	if (!wait_acquire_fence(t, acquire_fence_fd)) {
		if (should_log_throttled(&t->render_skip_log)) {
			blog(LOG_WARNING,
			     "Android interop: skipping OES->2D render (%ux%u) because acquire fence wait failed (count=%u)",
			     t->width, t->height, t->render_skip_log.count);
		}
		return NULL;
	}

	struct gl_state state;
	save_state(&state);
	drain_gl_errors();
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glViewport(0, 0, (GLsizei)t->width, (GLsizei)t->height);
	glDisable(GL_BLEND);
	glDisable(GL_DEPTH_TEST);
	glDisable(GL_STENCIL_TEST);
	glDisable(GL_SCISSOR_TEST);
	glDisable(GL_CULL_FACE);
	glDisable(GL_RASTERIZER_DISCARD);
	glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
	if (GLAD_GL_EXT_sRGB_write_control)
		glEnable(GL_FRAMEBUFFER_SRGB_EXT);
	glUseProgram(t->program);
	glBindVertexArray(t->vao);
	glActiveTexture(GL_TEXTURE0);
	glBindSampler(0, 0);
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
	glUniform1i(t->image, 0);
	glUniformMatrix4fv(t->transform, 1, GL_FALSE, transform);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	const GLenum gl_err = glGetError();
	const bool ok = gl_err == GL_NO_ERROR;
	if (!ok) {
		if (should_log_throttled(&t->render_gl_log)) {
			blog(LOG_WARNING, "Android interop: OES->2D render GL error 0x%x (size=%ux%u count=%u)",
			     (unsigned int)gl_err, t->width, t->height, t->render_gl_log.count);
		}
	}
	if (release_fence_fd) {
		if (ok) {
			*release_fence_fd = create_release_fence(t);
		} else {
			glFinish();
			*release_fence_fd = -1;
		}
	}
	restore_state(&state);
	return ok ? t->output : NULL;
}

gs_texture_t *device_android_external_texture_render(gs_android_external_texture_t *texture, const float *transform)
{
	return render_external_texture((struct external_texture *)texture, transform, -1, NULL);
}

gs_texture_t *device_android_external_texture_render_fenced(gs_android_external_texture_t *texture,
							    const float *transform, int acquire_fence_fd,
							    int *release_fence_fd)
{
	if (release_fence_fd)
		*release_fence_fd = -1;
	if (!texture || !transform) {
		if (acquire_fence_fd >= 0)
			close(acquire_fence_fd);
		return NULL;
	}
	return render_external_texture((struct external_texture *)texture, transform, acquire_fence_fd,
				       release_fence_fd);
}

bool device_android_external_texture_set_buffer(gs_android_external_texture_t *texture, void *hardware_buffer)
{
	struct external_texture *t = texture;
	if (!t || !t->external || !hardware_buffer)
		return false;

	if (!t->buffer_entry_points_resolved) {
		t->buffer_entry_points_resolved = true;
		t->get_native_client_buffer =
			(PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
		t->get_buffer_id = (pfn_ahardwarebuffer_get_id_t)dlsym(RTLD_DEFAULT, "AHardwareBuffer_getId");
	}

	AHardwareBuffer *hb = (AHardwareBuffer *)hardware_buffer;
	uint64_t hb_id = 0;
	const bool has_id = (t->get_buffer_id && t->get_buffer_id(hb, &hb_id) == 0);
	EGLImageKHR image = EGL_NO_IMAGE_KHR;
	for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
		if (t->image_cache[i].image == EGL_NO_IMAGE_KHR || !t->image_cache[i].buffer)
			continue;
		const bool match = has_id ? (t->image_cache[i].has_id && t->image_cache[i].id == hb_id)
					  : (t->image_cache[i].buffer == hb);
		if (match) {
			image = t->image_cache[i].image;
			t->image_cache[i].last_use = ++t->cache_tick;
			break;
		}
	}

	if (image == EGL_NO_IMAGE_KHR) {
		/* EGL_IMAGE_PRESERVED_KHR is not part of EGL_ANDROID_image_native_buffer
		 * and the driver rejects it for AHardwareBuffers (EGL_BAD_PARAMETER), so
		 * no attributes are passed.
		 * Per EGL_ANDROID_image_native_buffer, ctx must be EGL_NO_CONTEXT and
		 * AHardwareBuffer is wrapped via eglGetNativeClientBufferANDROID. Probe
		 * spec-compliant paths first and only cache once a path succeeds so a
		 * transient first-buffer failure never locks out subsequent imports. */
		static const char *const import_names[4] = {
			"wrapped",
			"direct",
			"wrapped+context",
			"direct+context",
		};
		if (t->import_path == IMPORT_UNKNOWN) {
			EGLClientBuffer wrapped =
				t->get_native_client_buffer ? t->get_native_client_buffer(hb) : NULL;
			EGLContext ctx = eglGetCurrentContext();
			const struct {
				EGLClientBuffer buffer;
				EGLContext context;
			} variants[4] = {
				{wrapped, EGL_NO_CONTEXT},
				{(EGLClientBuffer)hb, EGL_NO_CONTEXT},
				{wrapped, ctx},
				{(EGLClientBuffer)hb, ctx},
			};
			EGLint errors[4] = {EGL_SUCCESS, EGL_SUCCESS, EGL_SUCCESS, EGL_SUCCESS};
			for (int i = 0; i < 4; i++) {
				if (!variants[i].buffer)
					continue;
				EGLImageKHR candidate = t->create_image(t->egl_display, variants[i].context,
									EGL_NATIVE_BUFFER_ANDROID,
									variants[i].buffer, NULL);
				if (candidate != EGL_NO_IMAGE_KHR) {
					t->import_path = (enum egl_image_import_path)i;
					blog(LOG_INFO, "Android interop: EGL image via %s for texture %ux%u",
					     import_names[i], t->width, t->height);
					image = candidate;
					break;
				}
				errors[i] = eglGetError();
			}
			if (t->import_path == IMPORT_UNKNOWN) {
				if (should_log_throttled(&t->image_probe_log)) {
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					blog(LOG_ERROR,
					     "Android interop: no EGL image path for %ux%u stride=%u format=%u usage=0x%llx "
					     "(errs: wrapped=0x%x direct=0x%x wrapped+ctx=0x%x direct+ctx=0x%x count=%u)",
					     desc.width, desc.height, desc.stride, desc.format,
					     (unsigned long long)desc.usage, errors[0], errors[1], errors[2],
					     errors[3], t->image_probe_log.count);
				}
				return false;
			}
		} else {
			const bool use_wrapped = (t->import_path == IMPORT_WRAPPED_NO_CTX || t->import_path == IMPORT_WRAPPED_CTX);
			const bool use_ctx = (t->import_path == IMPORT_WRAPPED_CTX || t->import_path == IMPORT_DIRECT_CTX);
			EGLClientBuffer client =
				(use_wrapped && t->get_native_client_buffer) ? t->get_native_client_buffer(hb)
									     : (EGLClientBuffer)hb;
			const EGLContext ctx = use_ctx ? eglGetCurrentContext() : EGL_NO_CONTEXT;
			if (client)
				image = t->create_image(t->egl_display, ctx, EGL_NATIVE_BUFFER_ANDROID, client, NULL);
			if (image == EGL_NO_IMAGE_KHR) {
				const EGLint err = client ? eglGetError() : EGL_BAD_PARAMETER;
				if (should_log_throttled(&t->image_import_log)) {
					AHardwareBuffer_Desc desc = {0};
					AHardwareBuffer_describe(hb, &desc);
					blog(LOG_WARNING,
					     "Android interop: EGL image via %s failed (0x%x client=%p) for %ux%u "
					     "stride=%u format=%u usage=0x%llx (count=%u)",
					     import_names[t->import_path], err, (void *)client, desc.width, desc.height,
					     desc.stride, desc.format, (unsigned long long)desc.usage,
					     t->image_import_log.count);
				}
				return false;
			}
		}

		size_t slot = 0;
		for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
			if (!t->image_cache[i].buffer) {
				slot = i;
				break;
			}
			if (t->image_cache[i].last_use < t->image_cache[slot].last_use)
				slot = i;
		}
		if (t->image_cache[slot].image != EGL_NO_IMAGE_KHR)
			t->destroy_image(t->egl_display, t->image_cache[slot].image);
		if (t->image_cache[slot].buffer)
			AHardwareBuffer_release(t->image_cache[slot].buffer);
		AHardwareBuffer_acquire(hb);
		t->image_cache[slot].buffer = hb;
		t->image_cache[slot].id = hb_id;
		t->image_cache[slot].has_id = has_id;
		t->image_cache[slot].image = image;
		t->image_cache[slot].last_use = ++t->cache_tick;
	}

	t->current_image = image;

	/* Direct mode: render_direct() binds the image to GL_TEXTURE_2D itself; do not
	 * also attach it to the OES texture (some drivers reject the same image in two
	 * texture objects / targets). */
	if (t->direct_mode)
		return true;

	struct gl_state state;
	save_state(&state);
	drain_gl_errors();
	glBindTexture(GL_TEXTURE_EXTERNAL_OES, t->external);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)image);
	const GLenum gl_err = glGetError();
	const bool ok = gl_err == GL_NO_ERROR;
	restore_state(&state);
	if (!ok) {
		if (should_log_throttled(&t->image_bind_log)) {
			blog(LOG_ERROR, "Android interop: glEGLImageTargetTexture2DOES failed (0x%x count=%u)",
			     (unsigned int)gl_err, t->image_bind_log.count);
		}
	}
	return ok;
}

void device_android_external_texture_set_direct(gs_android_external_texture_t *texture, bool direct)
{
	struct external_texture *t = texture;
	if (t)
		t->direct_mode = direct;
}

/* 一次性诊断：把 direct_tex 当 read 源拷 1 个像素到普通 1x1 纹理再读回，
 * 区分「2D 纹理里就是黑的」还是「内容有、只是基础 effect 采样黑」。 */
static void probe_direct_2d(struct external_texture *t, uint32_t frame)
{
	if (!t->direct_probe_tex) {
		glGenTextures(1, &t->direct_probe_tex);
		glBindTexture(GL_TEXTURE_2D, t->direct_probe_tex);
		glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
		glGenFramebuffers(1, &t->direct_probe_fbo);
		glBindFramebuffer(GL_FRAMEBUFFER, t->direct_probe_fbo);
		glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
				       t->direct_probe_tex, 0);
	}
	glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->direct_tex, 0);
	glBindTexture(GL_TEXTURE_2D, t->direct_probe_tex);
	glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, t->width / 2, t->height / 2, 1, 1);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->output->texture, 0);
	glBindFramebuffer(GL_FRAMEBUFFER, t->direct_probe_fbo);
	unsigned char px[4] = {0, 0, 0, 0};
	glReadPixels(0, 0, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
	const GLenum perr = glGetError();
	blog(LOG_INFO, "Android interop: direct 2D probe frame=%u RGBA=%u,%u,%u,%u err=0x%x", frame, px[0],
	     px[1], px[2], px[3], (unsigned int)perr);
}

/* 直采：把刚绑定的 EGLImage 挂到普通 2D 纹理上，返回可被基础 effect 直接采样的句柄。
 * 跳过 OES→RGBA 的中转拷贝。调用方负责垂直翻转（base effect 的 sprite UV 约定不同）。 */
gs_texture_t *device_android_external_texture_render_direct(gs_android_external_texture_t *texture,
							    int acquire_fence_fd)
{
	struct external_texture *t = texture;
	if (!t || !t->direct_tex || !t->direct_view || t->current_image == EGL_NO_IMAGE_KHR) {
		if (acquire_fence_fd >= 0)
			close(acquire_fence_fd);
		return NULL;
	}
	if (!wait_acquire_fence(t, acquire_fence_fd))
		return NULL;

	struct gl_state state;
	save_state(&state);
	drain_gl_errors();
	glBindTexture(GL_TEXTURE_2D, t->direct_tex);
	glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, (GLeglImageOES)t->current_image);
	const GLenum gl_err = glGetError();
	/* 绑 EGLImage 可能把纹理参数重置为默认值（默认 min filter 是 mipmap 滤波器），
	 * 而这张纹理只有 level 0、没有 mipmap → 纹理不完整 → 采样全黑。
	 * 所以每次绑完都把采样参数设回 LINEAR/CLAMP，并限制 MAX_LEVEL=0。 */
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
	t->direct_frames++;
	if (t->direct_frames == 1 || t->direct_frames == 60 || t->direct_frames == 180 ||
	    t->direct_frames == 600 || t->direct_frames == 1500)
		probe_direct_2d(t, t->direct_frames);
	restore_state(&state);
	if (gl_err != GL_NO_ERROR) {
		if (should_log_throttled(&t->render_gl_log)) {
			blog(LOG_WARNING,
			     "Android interop: direct 2D EGLImage bind GL error 0x%x (size=%ux%u count=%u)",
			     (unsigned int)gl_err, t->width, t->height, t->render_gl_log.count);
		}
		return NULL;
	}
	return t->direct_view;
}

void device_android_external_texture_destroy(gs_android_external_texture_t *texture)
{
	struct external_texture *t = texture;
	if (!t)
		return;
	if (t->direct_view)
		gs_texture_destroy(t->direct_view);
	if (t->direct_tex)
		glDeleteTextures(1, &t->direct_tex);
	if (t->direct_probe_fbo)
		glDeleteFramebuffers(1, &t->direct_probe_fbo);
	if (t->direct_probe_tex)
		glDeleteTextures(1, &t->direct_probe_tex);
	for (size_t i = 0; i < EGL_IMAGE_CACHE_CAP; i++) {
		if (t->image_cache[i].buffer) {
			if (t->image_cache[i].image != EGL_NO_IMAGE_KHR && t->destroy_image &&
			    t->egl_display != EGL_NO_DISPLAY)
				t->destroy_image(t->egl_display, t->image_cache[i].image);
			AHardwareBuffer_release(t->image_cache[i].buffer);
		}
		t->image_cache[i].image = EGL_NO_IMAGE_KHR;
		t->image_cache[i].buffer = NULL;
	}
	if (t->fbo)
		glDeleteFramebuffers(1, &t->fbo);
	if (t->vao)
		glDeleteVertexArrays(1, &t->vao);
	if (t->external)
		glDeleteTextures(1, &t->external);
	if (t->program)
		glDeleteProgram(t->program);
	gs_texture_destroy(t->output);
	bfree(t);
}
