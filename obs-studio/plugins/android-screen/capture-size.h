/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once
#include <stdint.h>
#include <stdbool.h>

enum screen_res_mode {
	SCREEN_RES_LIMIT_1080P = 0,
	SCREEN_RES_NATIVE = 1,
	SCREEN_RES_CUSTOM = 2,
};

enum screen_fill_mode {
	SCREEN_FILL_FIT_CONTENT = 0, /* Fixed VD = WxH; OBS crops active content rect (no black bars, no VD rebuild on rotate) */
	SCREEN_FILL_CONTAIN = 1,     /* Fixed VD = WxH; OBS outputs full WxH frame as-is (keeps SurfaceFlinger letterbox) */
	SCREEN_FILL_COVER = 2,       /* Fixed OBS output = WxH; VD covers WxH at content aspect; OBS center-crops to fill WxH */
};

struct screen_geometry {
	uint32_t cap_w;  /* VirtualDisplay / Surface width */
	uint32_t cap_h;  /* VirtualDisplay / Surface height */
	uint32_t crop_x; /* Active subregion X inside cap_w x cap_h */
	uint32_t crop_y; /* Active subregion Y inside cap_w x cap_h */
	uint32_t crop_w; /* Active subregion width */
	uint32_t crop_h; /* Active subregion height */
	uint32_t out_w;  /* OBS source reported width */
	uint32_t out_h;  /* OBS source reported height */
};

#define SCREEN_CUSTOM_MIN 160u
#define SCREEN_CUSTOM_MAX 4096u
#define SCREEN_DEFAULT_CUSTOM_W 1920u
#define SCREEN_DEFAULT_CUSTOM_H 1080u
#define SCREEN_FPS_MAX 240u

static inline uint32_t screen_clamp_even(uint32_t v, uint32_t lo, uint32_t hi)
{
	if (v < lo)
		v = lo;
	if (v > hi)
		v = hi;
	v &= ~1u;
	if (v < 2u)
		v = 2u;
	return v;
}

static inline uint32_t screen_ceil_even(uint64_t v, uint32_t hi)
{
	if (v > hi)
		v = hi;
	uint32_t r = (uint32_t)v;
	if (r & 1u)
		r = (r < hi) ? (r + 1u) : (r - 1u);
	if (r < 2u)
		r = 2u;
	return r;
}

/* Fit inside a landscape/portrait Full HD envelope, without upscaling. */
static inline void screen_limit_size(uint32_t *w, uint32_t *h, bool native)
{
	if (native || !*w || !*h)
		return;
	uint32_t max_w = *w >= *h ? 1920 : 1080;
	uint32_t max_h = *w >= *h ? 1080 : 1920;
	if (*w <= max_w && *h <= max_h)
		return;
	uint32_t num, den;
	if ((uint64_t)max_w * *h <= (uint64_t)max_h * *w) {
		num = max_w;
		den = *w;
	} else {
		num = max_h;
		den = *h;
	}
	*w = (uint32_t)((uint64_t)*w * num / den) & ~1u;
	*h = (uint32_t)((uint64_t)*h * num / den) & ~1u;
	if (!*w)
		*w = 2;
	if (!*h)
		*h = 2;
}

/* Fit (src_w, src_h) inside (box_w, box_h) preserving aspect ratio, floored to even pixels
 * so the rectangle never spills outside SurfaceFlinger's centered projection area. */
static inline void screen_fit_box_floor(uint32_t src_w, uint32_t src_h, uint32_t box_w, uint32_t box_h,
					uint32_t *out_w, uint32_t *out_h)
{
	uint32_t w, h;
	if ((uint64_t)box_w * src_h <= (uint64_t)box_h * src_w) {
		w = box_w;
		h = (uint32_t)((uint64_t)src_h * box_w / src_w);
	} else {
		h = box_h;
		w = (uint32_t)((uint64_t)src_w * box_h / src_h);
	}
	*out_w = screen_clamp_even(w, 2u, box_w);
	*out_h = screen_clamp_even(h, 2u, box_h);
}

/* Compute VirtualDisplay size, active crop rect inside the VirtualDisplay, and OBS output size. */
static inline void screen_compute_geometry(uint32_t src_w, uint32_t src_h, int res_mode, uint32_t custom_w,
					   uint32_t custom_h, int fill_mode, struct screen_geometry *g)
{
	g->cap_w = g->cap_h = g->crop_x = g->crop_y = g->crop_w = g->crop_h = g->out_w = g->out_h = 0;
	if (!src_w || !src_h)
		return;

	if (res_mode == SCREEN_RES_NATIVE) {
		g->cap_w = g->crop_w = g->out_w = src_w;
		g->cap_h = g->crop_h = g->out_h = src_h;
		return;
	}

	if (res_mode != SCREEN_RES_CUSTOM) {
		uint32_t w = src_w, h = src_h;
		screen_limit_size(&w, &h, false);
		g->cap_w = g->crop_w = g->out_w = w;
		g->cap_h = g->crop_h = g->out_h = h;
		return;
	}

	const uint32_t cw = screen_clamp_even(custom_w ? custom_w : SCREEN_DEFAULT_CUSTOM_W, SCREEN_CUSTOM_MIN,
					      SCREEN_CUSTOM_MAX);
	const uint32_t ch = screen_clamp_even(custom_h ? custom_h : SCREEN_DEFAULT_CUSTOM_H, SCREEN_CUSTOM_MIN,
					      SCREEN_CUSTOM_MAX);

	if (fill_mode == SCREEN_FILL_CONTAIN) {
		/* Output the fixed custom VirtualDisplay verbatim, including any SurfaceFlinger letterbox. */
		g->cap_w = g->crop_w = g->out_w = cw;
		g->cap_h = g->crop_h = g->out_h = ch;
		return;
	}

	if (fill_mode == SCREEN_FILL_COVER) {
		/* Size VirtualDisplay to cover WxH at content aspect (avoiding blurry upscaling),
		 * then center-crop W:H strictly inside the active content rect. */
		uint64_t vw, vh;
		if ((uint64_t)cw * src_h >= (uint64_t)ch * src_w) {
			vw = cw;
			vh = ((uint64_t)src_h * cw + src_w - 1u) / src_w;
		} else {
			vh = ch;
			vw = ((uint64_t)src_w * ch + src_h - 1u) / src_h;
		}
		if (vw > SCREEN_CUSTOM_MAX || vh > SCREEN_CUSTOM_MAX) {
			screen_fit_box_floor(src_w, src_h, SCREEN_CUSTOM_MAX, SCREEN_CUSTOM_MAX, &g->cap_w, &g->cap_h);
		} else {
			g->cap_w = screen_ceil_even(vw, SCREEN_CUSTOM_MAX);
			g->cap_h = screen_ceil_even(vh, SCREEN_CUSTOM_MAX);
		}

		uint32_t act_w = 0, act_h = 0;
		screen_fit_box_floor(src_w, src_h, g->cap_w, g->cap_h, &act_w, &act_h);
		const uint32_t act_x = (g->cap_w - act_w) / 2u;
		const uint32_t act_y = (g->cap_h - act_h) / 2u;

		uint32_t sub_w = act_w, sub_h = act_h;
		if ((uint64_t)act_w * ch > (uint64_t)cw * act_h) {
			sub_w = (uint32_t)(((uint64_t)act_h * cw + ch / 2u) / ch);
			if (sub_w < 2u)
				sub_w = 2u;
			if (sub_w > act_w)
				sub_w = act_w;
		} else if ((uint64_t)act_w * ch < (uint64_t)cw * act_h) {
			sub_h = (uint32_t)(((uint64_t)act_w * ch + cw / 2u) / cw);
			if (sub_h < 2u)
				sub_h = 2u;
			if (sub_h > act_h)
				sub_h = act_h;
		}
		g->crop_w = sub_w;
		g->crop_h = sub_h;
		g->crop_x = act_x + (act_w - sub_w) / 2u;
		g->crop_y = act_y + (act_h - sub_h) / 2u;
		g->out_w = cw;
		g->out_h = ch;
		return;
	}

	/* SCREEN_FILL_FIT_CONTENT: keep VirtualDisplay strictly fixed at WxH (never swap W/H,
	 * never rebuild VD on screen rotation or app resize), and crop out SurfaceFlinger's
	 * centered active content rect so OBS outputs only active content with zero black bars. */
	uint32_t act_w = 0, act_h = 0;
	screen_fit_box_floor(src_w, src_h, cw, ch, &act_w, &act_h);
	g->cap_w = cw;
	g->cap_h = ch;
	g->crop_w = act_w;
	g->crop_h = act_h;
	g->crop_x = (cw - act_w) / 2u;
	g->crop_y = (ch - act_h) / 2u;
	g->out_w = act_w;
	g->out_h = act_h;
}
