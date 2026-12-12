/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * android-mjpeg-decode.h —— TurboJPEG 直出 YUV 平面解码与按需 BGRA 回退
 *
 * 避免把所有 MJPEG / JPEG 帧都经由 CPU 色度上采样 + YCbCr->BGRA 转换：
 *   - TJCS_YCbCr + TJSAMP_420  -> VIDEO_FORMAT_I420 (1.5 B/px)
 *   - TJCS_YCbCr + TJSAMP_422  -> VIDEO_FORMAT_I422 (2.0 B/px)
 *   - TJCS_YCbCr + TJSAMP_444  -> VIDEO_FORMAT_I444 (3.0 B/px)
 *   - TJCS_GRAY  + TJSAMP_GRAY -> VIDEO_FORMAT_Y800 (1.0 B/px)
 *   - 其他色彩空间（RGB/CMYK/YCCK）或 OBS 无原生平面格式的子采样（4:4:0/4:1:1/4:4:1）
 *     或 tjDecompressToYUVPlanes 失败时，自动回退到 VIDEO_FORMAT_BGRA。
 *
 * 尺寸与步长契约：
 *   - 每个平面行距使用 tjPlaneWidth(i, w, subsamp)：偶数分辨率下与 libobs 的
 *     dst->linesize[i] 完全一致，obs_source_output_video 命中单次整块 memcpy；
 *     奇数分辨率下 tjPlaneSizeYUV 自动包含子采样对齐所需字节，libobs 按行拷贝
 *     min(dst->linesize[i], src->linesize[i])，不越界。
 *   - 色彩矩阵：JPEG YCbCr 按 JFIF 标准固定为 Rec. 601 完整范围（VIDEO_CS_601 +
 *     VIDEO_RANGE_FULL），与 tjDecompress2(TJPF_BGRA) 的转换矩阵保持一致。
 */

#pragma once

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <turbojpeg.h>
#include <media-io/video-io.h>

#ifndef ANDROID_MJPEG_ALLOC
#include <util/bmem.h>
#define ANDROID_MJPEG_ALLOC(sz) bmalloc(sz)
#define ANDROID_MJPEG_FREE(p) bfree(p)
#endif

enum android_mjpeg_status {
	ANDROID_MJPEG_OK = 0,
	ANDROID_MJPEG_ERR_HEADER = -1,
	ANDROID_MJPEG_ERR_DIMS = -2,
	ANDROID_MJPEG_ERR_OOM = -3,
	ANDROID_MJPEG_ERR_DECODE = -4,
};

struct android_mjpeg_buffer {
	uint8_t *buf;
	size_t cap;
};

struct android_mjpeg_frame {
	enum video_format format;
	int width;
	int height;
	int subsamp;
	int colorspace;
	int planes;
	uint8_t *data[3];
	uint32_t linesize[3];
	size_t plane_bytes[3];
	size_t total_bytes;
	bool used_yuv;
	bool yuv_fallback_to_bgra;
};

static inline void android_mjpeg_buffer_free(struct android_mjpeg_buffer *b)
{
	if (!b)
		return;
	if (b->buf) {
		ANDROID_MJPEG_FREE(b->buf);
		b->buf = NULL;
	}
	b->cap = 0;
}

static inline bool android_mjpeg_buffer_reserve(struct android_mjpeg_buffer *b, size_t need)
{
	if (!b || need == 0)
		return false;
	if (need <= b->cap && b->buf)
		return true;
	uint8_t *next = (uint8_t *)ANDROID_MJPEG_ALLOC(need);
	if (!next)
		return false;
	if (b->buf)
		ANDROID_MJPEG_FREE(b->buf);
	b->buf = next;
	b->cap = need;
	return true;
}

static inline enum video_format android_mjpeg_select_yuv_format(int jpeg_colorspace, int jpeg_subsamp)
{
	if (jpeg_colorspace == TJCS_YCbCr) {
		switch (jpeg_subsamp) {
		case TJSAMP_420:
			return VIDEO_FORMAT_I420;
		case TJSAMP_422:
			return VIDEO_FORMAT_I422;
		case TJSAMP_444:
			return VIDEO_FORMAT_I444;
		default:
			return VIDEO_FORMAT_NONE;
		}
	}
	if (jpeg_colorspace == TJCS_GRAY && jpeg_subsamp == TJSAMP_GRAY)
		return VIDEO_FORMAT_Y800;
	return VIDEO_FORMAT_NONE;
}

static inline const char *android_mjpeg_format_name(enum video_format fmt)
{
	switch (fmt) {
	case VIDEO_FORMAT_I420:
		return "I420";
	case VIDEO_FORMAT_I422:
		return "I422";
	case VIDEO_FORMAT_I444:
		return "I444";
	case VIDEO_FORMAT_Y800:
		return "Y800";
	case VIDEO_FORMAT_BGRA:
		return "BGRA";
	default:
		return "UNKNOWN";
	}
}

static inline size_t android_mjpeg_align16(size_t n)
{
	return (n + 15u) & ~(size_t)15u;
}

/* 解析头并按需直接解码为 YUV 平面或回退为 BGRA。
 * max_dim / max_bytes 为 0 时使用安全默认上限（8192 / 128 MiB）。 */
static inline enum android_mjpeg_status android_mjpeg_decode(tjhandle tj, const uint8_t *jpeg, unsigned long jpeg_len,
							     struct android_mjpeg_buffer *buf, int max_dim,
							     size_t max_bytes, struct android_mjpeg_frame *out)
{
	if (!tj || !jpeg || jpeg_len == 0 || !buf || !out)
		return ANDROID_MJPEG_ERR_HEADER;

	memset(out, 0, sizeof(*out));
	if (max_dim <= 0)
		max_dim = 8192;
	if (max_bytes == 0)
		max_bytes = (size_t)8192 * 8192 * 4;

	int jw = 0, jh = 0, jsub = 0, jcs = 0;
	if (tjDecompressHeader3(tj, jpeg, jpeg_len, &jw, &jh, &jsub, &jcs) != 0 || jw <= 0 || jh <= 0)
		return ANDROID_MJPEG_ERR_HEADER;

	out->width = jw;
	out->height = jh;
	out->subsamp = jsub;
	out->colorspace = jcs;

	if (jw > max_dim || jh > max_dim)
		return ANDROID_MJPEG_ERR_DIMS;

	const size_t bgra_need = (size_t)jw * (size_t)jh * 4u;
	if (bgra_need == 0 || bgra_need > max_bytes)
		return ANDROID_MJPEG_ERR_DIMS;

	const enum video_format yuv_fmt = android_mjpeg_select_yuv_format(jcs, jsub);
	bool tried_yuv = false;

	if (yuv_fmt != VIDEO_FORMAT_NONE) {
		const int nplanes = (yuv_fmt == VIDEO_FORMAT_Y800) ? 1 : 3;
		int strides[3] = {0, 0, 0};
		size_t pbytes[3] = {0, 0, 0};
		size_t offsets[3] = {0, 0, 0};
		size_t total = 0;
		bool layout_ok = true;

		for (int i = 0; i < nplanes; i++) {
			const int pw = tjPlaneWidth(i, jw, jsub);
			const unsigned long ps = pw > 0 ? tjPlaneSizeYUV(i, jw, pw, jh, jsub) : (unsigned long)-1;
			if (pw <= 0 || ps == (unsigned long)-1 || ps == 0 || ps > max_bytes) {
				layout_ok = false;
				break;
			}
			const size_t off = (i == 0) ? 0u : android_mjpeg_align16(total);
			if (off > max_bytes || (size_t)ps > max_bytes - off) {
				layout_ok = false;
				break;
			}
			strides[i] = pw;
			pbytes[i] = (size_t)ps;
			offsets[i] = off;
			total = off + (size_t)ps;
		}

		if (layout_ok && total > 0 && total <= max_bytes) {
			if (!android_mjpeg_buffer_reserve(buf, total))
				return ANDROID_MJPEG_ERR_OOM;

			unsigned char *dst_planes[3] = {NULL, NULL, NULL};
			for (int i = 0; i < nplanes; i++)
				dst_planes[i] = buf->buf + offsets[i];

			tried_yuv = true;
			if (tjDecompressToYUVPlanes(tj, jpeg, jpeg_len, dst_planes, jw, strides, jh, 0) == 0) {
				out->format = yuv_fmt;
				out->planes = nplanes;
				for (int i = 0; i < nplanes; i++) {
					out->data[i] = dst_planes[i];
					out->linesize[i] = (uint32_t)strides[i];
					out->plane_bytes[i] = pbytes[i];
				}
				out->total_bytes = total;
				out->used_yuv = true;
				return ANDROID_MJPEG_OK;
			}
		}
	}

	/* 非 YCbCr/Gray、不支持的色度子采样（如 4:4:0/4:1:1/4:4:1），或 YUV 平面解码失败时回退 BGRA。 */
	if (!android_mjpeg_buffer_reserve(buf, bgra_need))
		return ANDROID_MJPEG_ERR_OOM;

	if (tjDecompress2(tj, jpeg, jpeg_len, buf->buf, jw, jw * 4, jh, TJPF_BGRA, 0) != 0)
		return ANDROID_MJPEG_ERR_DECODE;

	out->format = VIDEO_FORMAT_BGRA;
	out->planes = 1;
	out->data[0] = buf->buf;
	out->linesize[0] = (uint32_t)jw * 4u;
	out->plane_bytes[0] = bgra_need;
	out->total_bytes = bgra_need;
	out->used_yuv = false;
	out->yuv_fallback_to_bgra = tried_yuv;
	return ANDROID_MJPEG_OK;
}
