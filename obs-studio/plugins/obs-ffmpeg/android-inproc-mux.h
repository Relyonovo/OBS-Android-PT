/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <obs-module.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <libavutil/dict.h>

#include "ffmpeg-mux/ffmpeg-mux.h"

#define FFM_NO_SPACE (-3)

struct android_inproc_video_params {
	const char *codec;
	int bitrate;
	int width;
	int height;
	int color_primaries;
	int color_trc;
	int colorspace;
	int color_range;
	int chroma_sample_location;
	int max_luminance;
	int fps_num;
	int fps_den;
	int codec_tag;
};

struct android_inproc_audio_params {
	const char *codec;
	const char *name;
	int bitrate;
	int sample_rate;
	int frame_size;
	int initial_padding;
	int channels;
};

struct android_inproc_mux_params {
	const char *output_name;
	const char *path;
	const char *printable_path;
	const char *extension;
	const char *muxer_settings;
	const char *tls_ca_file;
	bool is_network;
	bool owns_document;
	bool has_video;
	struct android_inproc_video_params video;
	int num_audio_tracks;
	struct android_inproc_audio_params audio[MAX_AUDIO_MIXES];
};

struct android_inproc_mux;

struct android_mux_file_change {
	struct android_mux_file_change *next;
	char *completed_path;
	char *next_path;
};

struct android_inproc_mux *android_inproc_mux_start(const struct android_inproc_mux_params *params,
						    char *err_buf, size_t err_buf_size, int *err_code);

bool android_inproc_mux_send_header(struct android_inproc_mux *mux, enum ffm_packet_type type,
				    uint32_t track_idx, const uint8_t *data, size_t size);

bool android_inproc_mux_send_packet(struct android_inproc_mux *mux, const struct ffm_packet_info *info,
				    int32_t timebase_den, const uint8_t *data);

bool android_inproc_mux_change_file(struct android_inproc_mux *mux, const char *new_path,
				    bool owns_document);

void android_inproc_mux_request_stop(struct android_inproc_mux *mux, bool force);

bool android_inproc_mux_get_error(struct android_inproc_mux *mux, int *code_out,
				  char *err_buf, size_t err_buf_size);

/* Stops the writer thread, flushes and finalizes the current file, and frees all resources.
 * Returns FFM_SUCCESS on clean finish, or FFM_ERROR / FFM_UNSUPPORTED / FFM_NO_SPACE. */
struct android_mux_file_change *android_inproc_mux_take_file_changes(struct android_inproc_mux *mux);
void android_inproc_mux_free_file_changes(struct android_mux_file_change *changes);
int android_inproc_mux_destroy(struct android_inproc_mux *mux, char *err_buf, size_t err_buf_size,
			      struct android_mux_file_change **changes);

/* Builds (once per process) a concatenated PEM CA bundle from Android's system
 * Conscrypt/security CA store so FFmpeg's mbedTLS backend can verify HTTPS/TLS
 * certificates with tls_verify=1. Returns path or NULL on failure. */
const char *android_ffmpeg_get_ca_bundle_path(void);

/* The output logs its own sanitized diagnostics for network I/O. */
void obs_ffmpeg_set_private_network_io(bool enabled);

/* Injects Android CA bundle (or explicit_ca) into FFmpeg AVIO options for
 * https://, tls://, and rtmps:// URLs while keeping tls_verify=1 by default. */
void android_ffmpeg_apply_tls_opts(const char *url, AVDictionary **options, const char *explicit_ca,
				   const char *explicit_verify);
