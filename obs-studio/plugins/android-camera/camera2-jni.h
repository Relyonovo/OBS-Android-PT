/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define CAMERA2_ID_LEN 64
#define CAMERA2_MAX_MODES 512

/* Bitmask values kept in sync with ObsCameraHost.java (PATH_*). */
#define CAM_PATH_GPU_PRIVATE (1u << 0)
#define CAM_PATH_GPU_YUV     (1u << 1)
#define CAM_PATH_HIGH_SPEED  (1u << 2)
#define CAM_PATH_CPU_YUV     (1u << 3)

enum camera2_session_state {
	CAM_SESSION_STARTING = 0,
	CAM_SESSION_RETRY = 1,
	CAM_SESSION_OUTPUT_FAILED = 2,
	CAM_SESSION_CAPTURING = 3,
};

struct camera2_device_info {
	char id[CAMERA2_ID_LEN];
	int32_t facing;
	int32_t orientation;
	int32_t focal_35mm;
	bool logical_multi;
	float zoom_min;
	float zoom_max;
};

struct camera2_mode {
	int32_t w;
	int32_t h;
	int32_t fps_lo;
	int32_t fps_hi;
	uint32_t path_mask;
};

struct camera2_mode_table {
	struct camera2_mode modes[CAMERA2_MAX_MODES];
	int num_modes;
	bool fps_is_session_key;
};

bool camera2_jni_ready(void);
int camera2_jni_list_cameras(struct camera2_device_info *out, int max_cameras);
bool camera2_jni_get_modes(const char *camera_id, struct camera2_mode_table *out);
int64_t camera2_jni_start_session(const char *camera_id, void *native_window, int32_t fps_lo, int32_t fps_hi,
				  bool high_speed, bool fps_is_session_key, float zoom_ratio);
void camera2_jni_stop_session(int64_t session_id, const char *reason);
enum camera2_session_state camera2_jni_get_session_state(int64_t session_id, char *err_buf, size_t err_sz);
void camera2_jni_set_zoom(int64_t session_id, float zoom_ratio);

#ifdef __cplusplus
}
#endif
