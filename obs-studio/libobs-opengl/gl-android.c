/******************************************************************************
    Android EGL + OpenGL ES 平台后端（libobs-opengl 的 gl-nix.c / gl-windows.c 对应物）

    设计要点：
    1. EGL 直接用 NDK 的 <EGL/egl.h> 并链 libEGL，不走 glad —— glad 的 egl.h 自带一份
       EGL 类型定义，和 sysroot 的冲突（C99 下重复 typedef 是错误）。只有 GLES 的函数
       指针需要 glad 加载，因为 libobs-opengl 其余文件都通过 glad 调用 GL。
    2. 窗口面是 ANativeWindow*（由 gs_init_data.window.surface 传进来）。
    3. 创建时无窗口：先建一个 1x1 pbuffer 让上下文能 current，这样 obs_reset_video()
       + 离屏渲染（里程碑 M2）不依赖任何 Java/Qt 窗口。
******************************************************************************/

#include <dlfcn.h>
#include <stdint.h>
#include <string.h>

#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <android/native_window.h>

#include "gl-subsystem.h"
#include "android-egl-retry.h"
#include <util/platform.h>

#include <glad/glad.h>

/* GL 函数指针解析：eglGetProcAddress 覆盖所有当前 client API 的函数（含核心 GLES），
 * 个别驱动对非扩展函数返回 NULL，再退回 dlsym(RTLD_DEFAULT) —— 我们确实链了
 * libGLESv2/GLESv3，符号在进程里是可见的。
 *
 * 返回类型是 GLADapiproc（void(*)(void)）而不是更顺手的 void*：glad 2.0.8 把
 * GLADloadfunc 定义成 "GLADapiproc (*)(const char *)"，签名不符会被
 * -Wincompatible-function-pointer-types + -Werror 直接拒掉。 */
static GLADapiproc get_proc_address(const char *name)
{
	void *addr = (void *)(intptr_t)eglGetProcAddress(name);
	if (!addr)
		addr = dlsym(RTLD_DEFAULT, name);
	return (GLADapiproc)(intptr_t)addr;
}

struct gl_windowinfo {
	EGLSurface surface;
	ANativeWindow *window;
	struct android_egl_retry retry;
};

struct gl_platform {
	EGLDisplay display;
	EGLConfig config;
	EGLContext context;
	EGLSurface pbuffer;
	bool has_gl_colorspace;
};

static const char *egl_error_str(void)
{
	switch (eglGetError()) {
	case EGL_SUCCESS:
		return "EGL_SUCCESS";
	case EGL_NOT_INITIALIZED:
		return "EGL_NOT_INITIALIZED";
	case EGL_BAD_ACCESS:
		return "EGL_BAD_ACCESS";
	case EGL_BAD_ALLOC:
		return "EGL_BAD_ALLOC";
	case EGL_BAD_ATTRIBUTE:
		return "EGL_BAD_ATTRIBUTE";
	case EGL_BAD_CONFIG:
		return "EGL_BAD_CONFIG";
	case EGL_BAD_CONTEXT:
		return "EGL_BAD_CONTEXT";
	case EGL_BAD_CURRENT_SURFACE:
		return "EGL_BAD_CURRENT_SURFACE";
	case EGL_BAD_DISPLAY:
		return "EGL_BAD_DISPLAY";
	case EGL_BAD_MATCH:
		return "EGL_BAD_MATCH";
	case EGL_BAD_NATIVE_WINDOW:
		return "EGL_BAD_NATIVE_WINDOW";
	case EGL_BAD_PARAMETER:
		return "EGL_BAD_PARAMETER";
	case EGL_BAD_SURFACE:
		return "EGL_BAD_SURFACE";
	case EGL_CONTEXT_LOST:
		return "EGL_CONTEXT_LOST";
	default:
		return "EGL_UNKNOWN_ERROR";
	}
}

/* RGBA8 + depth24 + stencil8，和 OBS 桌面端 gs_init_data 的默认请求一致
 * （GS_ZSDEPTH_24_STENCIL8）。EGL_BUFFER_SIZE 不设 32 而靠 RGBA 各 8 隐式确定，
 * 避免部分驱动因为 alpha 位数推断不同而筛不出 config。 */
static const EGLint config_attribs[] = {
	EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
	EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
	EGL_RED_SIZE, 8,
	EGL_GREEN_SIZE, 8,
	EGL_BLUE_SIZE, 8,
	EGL_ALPHA_SIZE, 8,
	EGL_DEPTH_SIZE, 24,
	EGL_STENCIL_SIZE, 8,
	EGL_NONE,
};

static const EGLint pbuffer_attribs[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};

/* sRGB 编码要在**建窗口面时**要（EGL_KHR_gl_colorspace 把 EGL_GL_COLORSPACE 定义为
 * eglCreateWindowSurface 的 surface attrib），不是 config 选择属性 —— 把它塞进
 * eglChooseConfig 会被驱动以 EGL_BAD_ATTRIBUTE 整体拒绝（真机实测：88 档 config 的
 * EGL_GL_COLORSPACE 查询全部"属性不支持"，sRGB 请求筛到 0 个，100% 落空）。
 * 所以这里只在 init 时探一次扩展存在性，真正的请求在 gl_platform_init_swapchain。 */

/* 请求 OpenGL ES 3.1 上下文（着色器生成 #version 310 es，且 gl_init_extensions 要求
 * GLAD_GL_ES_VERSION_3_1）。少数驱动不支持 EGL_KHR_create_context 的 minor 属性时会报
 * EGL_BAD_ATTRIBUTE，此时仅用 EGL_CONTEXT_CLIENT_VERSION=3 重试以获取驱动支持的最高 3.x
 * 上下文，随后由 gl_init_extensions 统一校验 3.1 能力。 */
static bool create_context(struct gl_platform *plat)
{
	static const EGLint attribs_31[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_CONTEXT_MINOR_VERSION_KHR, 1, EGL_NONE,
	};
	static const EGLint attribs_3x[] = {
		EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE,
	};

	plat->context = eglCreateContext(plat->display, plat->config, EGL_NO_CONTEXT, attribs_31);
	if (plat->context != EGL_NO_CONTEXT)
		return true;

	blog(LOG_WARNING, "eglCreateContext(3.1) failed (%s), retrying with default ES 3.x attributes", egl_error_str());
	plat->context = eglCreateContext(plat->display, plat->config, EGL_NO_CONTEXT, attribs_3x);
	if (plat->context != EGL_NO_CONTEXT)
		return true;

	blog(LOG_ERROR, "eglCreateContext failed: %s", egl_error_str());
	return false;
}

static bool gl_init_platform_egl(struct gl_platform *plat)
{
	int major = 0, minor = 0, num_config = 0;

	if (!eglBindAPI(EGL_OPENGL_ES_API)) {
		blog(LOG_ERROR, "eglBindAPI(EGL_OPENGL_ES_API) failed: %s", egl_error_str());
		return false;
	}

	plat->display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (plat->display == EGL_NO_DISPLAY) {
		blog(LOG_ERROR, "eglGetDisplay(EGL_DEFAULT_DISPLAY) failed: %s", egl_error_str());
		return false;
	}

	if (!eglInitialize(plat->display, &major, &minor)) {
		blog(LOG_ERROR, "eglInitialize failed: %s", egl_error_str());
		plat->display = EGL_NO_DISPLAY;
		return false;
	}

	blog(LOG_INFO, "EGL %d.%d initialized", major, minor);

	/* EGL_KHR_gl_colorspace 存在与否决定建窗口面时能不能要 sRGB 编码（请求动作在
	 * gl_platform_init_swapchain）。不支持不是失败：预览会偏暗（实测 #d1d1d1 画成 R162），
	 * 但离屏链路（录制/推流走 internal format 为 sRGB 的附件）不受影响。 */
	const char *exts = eglQueryString(plat->display, EGL_EXTENSIONS);
	plat->has_gl_colorspace = gl_android_has_egl_extension(exts, "EGL_KHR_gl_colorspace");
	blog(LOG_INFO, "EGL_KHR_gl_colorspace：%s",
	     plat->has_gl_colorspace ? "支持（窗口表面将请求 sRGB 编码）"
				     : "不支持（窗口表面将使用线性色彩空间，预览可能偏暗）");

	if (!eglChooseConfig(plat->display, config_attribs, &plat->config, 1, &num_config) || num_config < 1) {
		blog(LOG_ERROR, "eglChooseConfig found no matching config (%d): %s", num_config, egl_error_str());
		return false;
	}

	if (!create_context(plat))
		return false;

	plat->pbuffer = eglCreatePbufferSurface(plat->display, plat->config, pbuffer_attribs);
	if (plat->pbuffer == EGL_NO_SURFACE) {
		blog(LOG_ERROR, "eglCreatePbufferSurface failed: %s", egl_error_str());
		return false;
	}

	return true;
}

struct gl_platform *gl_platform_create(gs_device_t *device, uint32_t adapter)
{
	struct gl_platform *plat = bzalloc(sizeof(struct gl_platform));

	UNUSED_PARAMETER(adapter);

	/* device->plat 要在 gl_init_extensions 之前可读，后者会写 device->copy_type */
	device->plat = plat;

	if (!gl_init_platform_egl(plat))
		goto fail;

	if (!eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context)) {
		blog(LOG_ERROR, "eglMakeCurrent(pbuffer) failed: %s", egl_error_str());
		goto fail;
	}

	if (!gladLoadGLES2(get_proc_address)) {
		blog(LOG_ERROR, "gladLoadGLES2 failed");
		goto fail;
	}

	if (!GLAD_GL_ES_VERSION_3_1)
		blog(LOG_WARNING, "OpenGL ES 3.1 is not available on this device; "
				  "context is %s",
		     (const char *)glGetString(GL_VERSION));

	return plat;

fail:
	device->plat = NULL;
	gl_platform_destroy(plat);
	return NULL;
}

void gl_platform_destroy(struct gl_platform *plat)
{
	if (!plat)
		return;

	if (plat->display != EGL_NO_DISPLAY) {
		eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
		if (plat->context != EGL_NO_CONTEXT)
			eglDestroyContext(plat->display, plat->context);
		if (plat->pbuffer != EGL_NO_SURFACE)
			eglDestroySurface(plat->display, plat->pbuffer);
		eglTerminate(plat->display);
	}

	bfree(plat);
}

struct gl_windowinfo *gl_windowinfo_create(const struct gs_init_data *info)
{
	struct gl_windowinfo *wi = bzalloc(sizeof(struct gl_windowinfo));

	/* 所有权：swapchain 持有 ANativeWindow 的一个引用，由 shell 侧
	 * ANativeWindow_fromSurface 交出，这里在 destroy 时释放。 */
	wi->window = (ANativeWindow *)info->window.surface;
	if (wi->window)
		ANativeWindow_acquire(wi->window);

	return wi;
}

void gl_windowinfo_destroy(struct gl_windowinfo *wi)
{
	if (!wi)
		return;

	if (wi->surface != EGL_NO_SURFACE)
		blog(LOG_WARNING, "gl_windowinfo_destroy: EGL surface still alive, "
				  "gl_platform_cleanup_swapchain should have run");

	if (wi->window)
		ANativeWindow_release(wi->window);

	bfree(wi);
}

bool gl_platform_init_swapchain(struct gs_swap_chain *swap)
{
	struct gl_platform *plat = swap->device->plat;
	EGLint colorspace = 0;

	if (!swap->wi->window) {
		blog(LOG_ERROR, "gl_platform_init_swapchain: no ANativeWindow supplied "
				"(gs_init_data.window.surface is NULL)");
		return false;
	}

	/* 窗口面的编码属性（线性/sRGB）在建面这一刻定死：它决定 SurfaceFlinger 按什么解释
	 * 这块缓冲，也决定 GL_FRAMEBUFFER_SRGB 对默认帧缓冲是否生效。驱动拒绝 sRGB 面时
	 * 退回无 attrib 的建法（线性面，预览偏暗但功能不受影响）。 */
	if (plat->has_gl_colorspace) {
		static const EGLint srgb_attribs[] = {EGL_GL_COLORSPACE_KHR, EGL_GL_COLORSPACE_SRGB_KHR, EGL_NONE};
		swap->wi->surface = eglCreateWindowSurface(plat->display, plat->config, swap->wi->window, srgb_attribs);
		if (swap->wi->surface == EGL_NO_SURFACE)
			blog(LOG_WARNING, "驱动不支持 sRGB 窗口表面（%s），已回退到线性色彩空间", egl_error_str());
	}
	if (swap->wi->surface == EGL_NO_SURFACE)
		swap->wi->surface = eglCreateWindowSurface(plat->display, plat->config, swap->wi->window, NULL);
	if (swap->wi->surface == EGL_NO_SURFACE) {
		blog(LOG_ERROR, "eglCreateWindowSurface failed: %s", egl_error_str());
		return false;
	}

	/* 问的是**面**而不是 config：请求到了 sRGB config 也不保证驱动真把窗口面建成 sRGB，
	 * 这一行才是"预览该不该变亮"的判据。措辞里**不再重复出现 0x3089 这个字面量**：
	 * 上一版把 "(0x3089=sRGB)" 写在同一行，线性面也能被 grep 命中 ⇒ 判据假绿。 */
	if (eglQuerySurface(plat->display, swap->wi->surface, EGL_GL_COLORSPACE, &colorspace)) {
		const bool srgb = (colorspace == EGL_GL_COLORSPACE_SRGB);
		blog(LOG_INFO, "Android 窗口表面色彩空间=0x%04x（%s）", (unsigned)colorspace,
		     srgb ? "sRGB，默认帧缓冲将执行硬件编码"
			  : "线性，GL_FRAMEBUFFER_SRGB 不生效，预览可能偏暗");
	} else {
		blog(LOG_INFO, "无法查询 Android 窗口表面色彩空间: %s", egl_error_str());
	}

	return true;
}

void gl_platform_cleanup_swapchain(struct gs_swap_chain *swap)
{
	struct gl_platform *plat = swap->device->plat;

	if (swap->wi->surface != EGL_NO_SURFACE) {
		eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context);
		eglDestroySurface(plat->display, swap->wi->surface);
		swap->wi->surface = EGL_NO_SURFACE;
	}
}

void gl_getclientsize(const struct gs_swap_chain *swap, uint32_t *width, uint32_t *height)
{
	struct gl_platform *plat = swap->device->plat;
	ANativeWindow *window = swap->wi->window;
	EGLint w = 0, h = 0;

	/* 优先问 EGL：窗口旋转/resize 后 EGL 侧的尺寸才是渲染真正用的那个。
	 * 没有窗口面时回落到 ANativeWindow 的固有尺寸。 */
	if (swap->wi->surface != EGL_NO_SURFACE && eglQuerySurface(plat->display, swap->wi->surface, EGL_WIDTH, &w) &&
	    eglQuerySurface(plat->display, swap->wi->surface, EGL_HEIGHT, &h)) {
		*width = (uint32_t)w;
		*height = (uint32_t)h;
		return;
	}

	if (window) {
		*width = (uint32_t)ANativeWindow_getWidth(window);
		*height = (uint32_t)ANativeWindow_getHeight(window);
		return;
	}

	*width = swap->info.cx;
	*height = swap->info.cy;
}

/* ANativeWindow 尺寸变化时 EGL 自动跟上，不需要像 X11 那样 configure window。 */
void gl_update(gs_device_t *device)
{
	UNUSED_PARAMETER(device);
}

void gl_clear_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;

	if (!eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
		blog(LOG_ERROR, "gl_clear_context failed: %s", egl_error_str());
}

static void invalidate_swap_surface(gs_device_t *device, const char *caller)
{
	struct gl_platform *plat = device->plat;
	struct gs_swap_chain *swap = device->cur_swap;

	blog(LOG_ERROR, "%s failed: %s —— 作废该窗口面并回退 pbuffer 限频重试", caller, egl_error_str());
	if (swap && swap->wi->surface != EGL_NO_SURFACE) {
		android_egl_retry_invalidate(&swap->wi->retry, os_gettime_ns());
		if (!eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context))
			blog(LOG_ERROR, "fallback eglMakeCurrent(pbuffer) failed: %s", egl_error_str());
		eglDestroySurface(plat->display, swap->wi->surface);
		swap->wi->surface = EGL_NO_SURFACE;
	}
}

void device_enter_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;
	const bool using_swap = device->cur_swap && device->cur_swap->wi->surface != EGL_NO_SURFACE;
	EGLSurface surface = using_swap ? device->cur_swap->wi->surface : plat->pbuffer;

	if (!eglMakeCurrent(plat->display, surface, surface, plat->context)) {
		if (using_swap) {
			invalidate_swap_surface(device, "device_enter_context");
		} else {
			blog(LOG_ERROR, "device_enter_context failed: %s", egl_error_str());
		}
	}
}

void device_leave_context(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;

	if (!eglMakeCurrent(plat->display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT))
		blog(LOG_ERROR, "device_leave_context failed: %s", egl_error_str());
}

void *device_get_device_obj(gs_device_t *device)
{
	return (void *)device->plat->context;
}

void device_load_swapchain(gs_device_t *device, gs_swapchain_t *swap)
{
	if (device->cur_swap == swap)
		return;

	device->cur_swap = swap;
	device_enter_context(device);
}

static bool retry_window_surface(void *opaque)
{
	struct gs_swap_chain *swap = opaque;
	struct gl_platform *plat = swap->device->plat;
	if (!gl_platform_init_swapchain(swap))
		return false;
	if (!eglMakeCurrent(plat->display, swap->wi->surface, swap->wi->surface, plat->context)) {
		blog(LOG_WARNING, "重建窗口面后 eglMakeCurrent 失败: %s", egl_error_str());
		eglMakeCurrent(plat->display, plat->pbuffer, plat->pbuffer, plat->context);
		eglDestroySurface(plat->display, swap->wi->surface);
		swap->wi->surface = EGL_NO_SURFACE;
		return false;
	}
	blog(LOG_INFO, "Android EGL 窗口面已恢复");
	return true;
}

bool device_is_present_ready(gs_device_t *device)
{
	struct gs_swap_chain *swap = device->cur_swap;
	if (!swap)
		return false;
	if (swap->wi->surface == EGL_NO_SURFACE)
		android_egl_retry_run(&swap->wi->retry, os_gettime_ns(), retry_window_surface, swap);
	return swap->wi->surface != EGL_NO_SURFACE;
}

void device_present(gs_device_t *device)
{
	struct gl_platform *plat = device->plat;

	if (!device_is_present_ready(device)) {
		blog(LOG_ERROR, "device_present: no usable swapchain surface");
		return;
	}

	if (eglSwapBuffers(plat->display, device->cur_swap->wi->surface)) {
		android_egl_retry_succeeded(&device->cur_swap->wi->retry);
		return;
	}

	/* 交换失败 = 这块面已经不能用了（Android 上最典型的是 SurfaceView 的 buffer queue
	 * 被 abandon ⇒ EGL_BAD_SURFACE）。**关键是要把面就地作废**：
	 * 只打一行日志就 return 的话，wi->surface 仍是个非 EGL_NO_SURFACE 的死句柄，
	 * device_is_present_ready() 继续返回 true，obs_display 的渲染循环就会
	 * **全速对着死面 present**（不再等 vsync）——实测（小米平板 25053RP5CC /
	 * Android 16，2026-11-08）日志里 34 秒刷了 299 次 "eglSwapBuffers failed"，
	 * qtMainLoopThrea 占 85% CPU，整机被拖慢。
	 *
	 * 作废方式与 gl_platform_cleanup_swapchain 保持一致：先切回 pbuffer，再 destroy，
	 * 否则可能把后续绘制打到一个已销毁的面上。置成 EGL_NO_SURFACE 之后：
	 *   * device_is_present_ready() 变 false ⇒ render_display_begin 直接不渲染，
	 *     循环不再空转（CPU 立刻回落）；
	 *   * gl_platform_cleanup_swapchain 看到 EGL_NO_SURFACE 会跳过，不会二次销毁。
	 * 就绪检查按间隔尝试使用仍持有引用的窗口重建；真正销毁窗口时，原有生命周期
	 * 回调会销毁整个 swapchain，终止重试。 */
	invalidate_swap_surface(device, "eglSwapBuffers");
}

bool device_enum_adapters(gs_device_t *device, bool (*callback)(void *param, const char *name, uint32_t id),
			  void *param)
{
	UNUSED_PARAMETER(device);

	/* EGL 在 Android 上只暴露一个 GPU（平台实现决定），没有枚举多显卡的接口。 */
	return callback(param, "EGL Default Display", 0);
}

bool device_is_monitor_hdr(gs_device_t *device, void *monitor)
{
	UNUSED_PARAMETER(device);
	UNUSED_PARAMETER(monitor);
	return false;
}

bool device_shared_texture_available(void)
{
	return false;
}
