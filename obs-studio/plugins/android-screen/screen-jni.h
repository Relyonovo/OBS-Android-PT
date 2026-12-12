/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool screen_jni_has_consent(void);
void screen_jni_release_consent(void);
bool screen_jni_display_size(uint32_t *width, uint32_t *height, uint32_t *dpi);
int32_t screen_jni_start_display(void *native_window, uint32_t width, uint32_t height, uint32_t dpi,
				 int32_t expected_generation);
void screen_jni_stop_display(int32_t expected_generation);
void screen_jni_capture_error(char *out, size_t size);
void screen_jni_set_frame_rate(uint32_t fps);
bool screen_jni_set_show_touches(bool enable);
bool screen_jni_can_control_touches(void);
int screen_jni_get_show_touches(void);
float screen_jni_get_refresh_rate(void);

typedef void (*screen_jni_audio_cb)(const int16_t *pcm, uint32_t frames, uint32_t sample_rate,
				    uint32_t channels, void *param);
bool screen_jni_start_audio(screen_jni_audio_cb cb, void *param, uint32_t *sample_rate, uint32_t *channels);
bool screen_jni_audio_is_running(void);
void screen_jni_stop_audio(void);
void screen_jni_shutdown(void);

#ifdef __cplusplus
}
#endif
