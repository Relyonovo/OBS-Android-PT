/* SPDX-License-Identifier: GPL-2.0-or-later */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

struct ff_playlist_order {
	size_t *order;
	size_t count;
	size_t pos;
	bool loop;
	bool shuffle;
	uint64_t rng_state;
};

static inline uint64_t ff_playlist_next_rand(struct ff_playlist_order *p)
{
	uint64_t x = p->rng_state ? p->rng_state : 0x9E3779B97F4A7C15ULL;
	x ^= x >> 12;
	x ^= x << 25;
	x ^= x >> 27;
	p->rng_state = x;
	return x * 0x2545F4914F6CDD1DULL;
}

static inline void ff_playlist_shuffle_array(struct ff_playlist_order *p, size_t avoid_first)
{
	if (!p || p->count <= 1)
		return;
	for (size_t i = p->count - 1; i > 0; --i) {
		size_t j = (size_t)(ff_playlist_next_rand(p) % (uint64_t)(i + 1));
		size_t tmp = p->order[i];
		p->order[i] = p->order[j];
		p->order[j] = tmp;
	}
	/* Avoid repeating the exact same item back-to-back across a loop wrap. */
	if (avoid_first != SIZE_MAX && p->order[0] == avoid_first && p->count > 1) {
		size_t tmp = p->order[0];
		p->order[0] = p->order[1];
		p->order[1] = tmp;
	}
}

static inline void ff_playlist_order_free(struct ff_playlist_order *p)
{
	if (!p)
		return;
	free(p->order);
	p->order = NULL;
	p->count = 0;
	p->pos = 0;
}

static inline bool ff_playlist_order_reset(struct ff_playlist_order *p, size_t count, bool loop, bool shuffle,
					   uint64_t seed)
{
	if (!p)
		return false;
	ff_playlist_order_free(p);
	p->loop = loop;
	p->shuffle = shuffle;
	p->rng_state = seed ? seed : 0x243F6A8885A308D3ULL;
	if (count == 0)
		return true;

	p->order = (size_t *)malloc(count * sizeof(size_t));
	if (!p->order)
		return false;
	p->count = count;
	p->pos = 0;
	for (size_t i = 0; i < count; ++i)
		p->order[i] = i;
	if (shuffle && count > 1)
		ff_playlist_shuffle_array(p, SIZE_MAX);
	return true;
}

static inline size_t ff_playlist_order_current(const struct ff_playlist_order *p)
{
	if (!p || !p->order || p->count == 0 || p->pos >= p->count)
		return SIZE_MAX;
	return p->order[p->pos];
}

/* Advance to next item. When manual==true (Next button), wraps around even if loop==false. */
static inline bool ff_playlist_order_next(struct ff_playlist_order *p, bool manual)
{
	if (!p || !p->order || p->count == 0)
		return false;
	if (p->pos + 1 < p->count) {
		p->pos++;
		return true;
	}
	if (!p->loop && !manual)
		return false;

	const size_t prev_item = p->order[p->pos];
	p->pos = 0;
	if (p->shuffle && p->count > 1)
		ff_playlist_shuffle_array(p, prev_item);
	return true;
}

static inline bool ff_playlist_order_prev(struct ff_playlist_order *p)
{
	if (!p || !p->order || p->count == 0)
		return false;
	if (p->pos > 0) {
		p->pos--;
		return true;
	}
	p->pos = p->count - 1;
	return true;
}
