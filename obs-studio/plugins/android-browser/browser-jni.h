/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeWindow;
struct browser_host;
typedef void (*browser_audio_cb)(void *param, const int16_t *pcm, uint32_t frames, uint32_t rate);

struct browser_host *browser_host_create(struct ANativeWindow *window, int width, int height, const char *url,
					 const char *css, bool desktop_mode, bool fit_width, int page_permissions,
					 browser_audio_cb audio, void *param);
void browser_jni_shutdown(void);
void browser_host_revoke_page_permissions(struct browser_host *host);
void browser_host_destroy(struct browser_host *host);
bool browser_host_failed(struct browser_host *host);
void browser_host_reload(struct browser_host *host);
void browser_host_go_back(struct browser_host *host);
void browser_host_set_visible(struct browser_host *host, bool visible);
void browser_host_touch(struct browser_host *host, int x, int y, int action);
void browser_host_touch_multi(struct browser_host *host, int action, int x0, int y0, int x1, int y1);
void browser_host_right_click(struct browser_host *host, int x, int y);
void browser_host_wheel(struct browser_host *host, int x, int y, int dx, int dy);

#ifdef __cplusplus
}
#endif
