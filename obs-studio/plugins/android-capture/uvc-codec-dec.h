/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum uvc_codec_kind {
	UVC_CODEC_H264 = 0,
	UVC_CODEC_HEVC = 1,
};

enum uvc_codec_pixfmt {
	UVC_CODEC_PIXFMT_NV12 = 0,
	UVC_CODEC_PIXFMT_I420 = 1,
};

enum uvc_h26x_nal_flag {
	UVC_H26X_NAL_VPS = 1u << 0,
	UVC_H26X_NAL_SPS = 1u << 1,
	UVC_H26X_NAL_PPS = 1u << 2,
	UVC_H26X_NAL_IDR = 1u << 3,
};

struct uvc_codec_dec_frame {
	enum uvc_codec_pixfmt pixfmt;
	uint32_t width;
	uint32_t height;
	const uint8_t *data[3];
	uint32_t linesize[3];
	uint64_t pts_us;
};

struct uvc_codec_output_layout {
	uint32_t width;
	uint32_t height;
	uint32_t stride;
	uint32_t slice_height;
	uint32_t crop_left;
	uint32_t crop_top;
	uint32_t crop_width;
	uint32_t crop_height;
	int32_t color_format;
};

struct uvc_h26x_gate {
	enum uvc_codec_kind kind;
	uint32_t queued_ps_mask;
	bool keyframe_queued;
};

typedef void (*uvc_codec_dec_cb)(const struct uvc_codec_dec_frame *frame, void *opaque);

struct uvc_codec_dec;

/* Inspect an Annex-B H.264 or HEVC access unit and return a bitmask of enum uvc_h26x_nal_flag. */
uint32_t uvc_h26x_scan_nal_flags(const uint8_t *data, size_t len, enum uvc_codec_kind codec);

/* Inspect an Annex-B H.264 or HEVC access unit for parameter sets and IDR/CRA keyframe NALs. */
void uvc_h26x_scan_nals(const uint8_t *data, size_t len, enum uvc_codec_kind codec, bool *has_config, bool *has_idr);

/* Startup keyframe + parameter-set gate helpers. */
void uvc_h26x_gate_init(struct uvc_h26x_gate *gate, enum uvc_codec_kind kind);
bool uvc_h26x_gate_should_submit(const struct uvc_h26x_gate *gate, uint32_t nal_flags, bool *is_config_only);
void uvc_h26x_gate_on_queued(struct uvc_h26x_gate *gate, uint32_t nal_flags);

/* Validate MediaCodec output buffer bounds (respecting Android API <= 35 vs API 36+ metadata rules),
 * verify a supported explicit pixel layout (NV12/I420), and check per-plane crop read extents. */
bool uvc_codec_resolve_output_frame(const struct uvc_codec_output_layout *layout, const uint8_t *buf, size_t buf_cap,
				    int32_t info_offset, int32_t info_size, int64_t pts_us, int api_level,
				    struct uvc_codec_dec_frame *out);

struct uvc_codec_dec *uvc_codec_dec_create(enum uvc_codec_kind codec, uint32_t width, uint32_t height);
void uvc_codec_dec_destroy(struct uvc_codec_dec *dec);

/* Feed one UVC Frame-Based Annex-B access unit and synchronously invoke cb for each decoded frame.
 * Returns number of decoded frames delivered (>= 0), or -1 on fatal decoder error. */
int uvc_codec_dec_decode(struct uvc_codec_dec *dec, const uint8_t *data, size_t len, uint64_t pts_us,
			 uvc_codec_dec_cb cb, void *opaque);

#define UVC_H26X_TS_RING_CAP 32

struct uvc_h26x_ts_entry {
	uint64_t codec_pts_us;
	uint64_t received_ns;
	uint32_t uvc_pts;
	bool has_pts;
	bool same_batch_hint;
	bool valid;
};

struct uvc_h26x_ts_ring {
	struct uvc_h26x_ts_entry entries[UVC_H26X_TS_RING_CAP];
	uint32_t next_slot;
	uint64_t last_pts_us;
};

static inline uint64_t uvc_h26x_ts_ring_push(struct uvc_h26x_ts_ring *ring, uint64_t received_ns, bool has_pts,
					     uint32_t uvc_pts, bool same_batch_hint)
{
	uint64_t key = received_ns / 1000ULL;
	if (key <= ring->last_pts_us)
		key = ring->last_pts_us + 1ULL;
	ring->last_pts_us = key;

	struct uvc_h26x_ts_entry *e = &ring->entries[ring->next_slot % UVC_H26X_TS_RING_CAP];
	ring->next_slot++;
	e->codec_pts_us = key;
	e->received_ns = received_ns;
	e->uvc_pts = uvc_pts;
	e->has_pts = has_pts;
	e->same_batch_hint = same_batch_hint;
	e->valid = true;
	return key;
}

static inline bool uvc_h26x_ts_ring_take(struct uvc_h26x_ts_ring *ring, uint64_t codec_pts_us,
					 struct uvc_h26x_ts_entry *out)
{
	if (!ring || !out)
		return false;
	for (uint32_t i = 0; i < UVC_H26X_TS_RING_CAP; ++i) {
		struct uvc_h26x_ts_entry *e = &ring->entries[i];
		if (e->valid && e->codec_pts_us == codec_pts_us) {
			*out = *e;
			e->valid = false;
			return true;
		}
	}
	return false;
}
