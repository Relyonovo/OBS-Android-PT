/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

static inline bool uvc_cond_init(pthread_cond_t *cond, bool *monotonic)
{
	*monotonic = false;
	pthread_condattr_t attr;
	if (pthread_condattr_init(&attr) == 0) {
		*monotonic = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0 &&
			     pthread_cond_init(cond, &attr) == 0;
		pthread_condattr_destroy(&attr);
	}
	return *monotonic || pthread_cond_init(cond, NULL) == 0;
}

static inline bool uvc_wait_deadline(bool monotonic, struct timespec *ts, uint32_t timeout_ms)
{
	if (clock_gettime(monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts) != 0)
		return false;
	ts->tv_sec += timeout_ms / 1000U;
	ts->tv_nsec += (long)(timeout_ms % 1000U) * 1000000L;
	if (ts->tv_nsec >= 1000000000L) {
		ts->tv_sec += 1;
		ts->tv_nsec -= 1000000000L;
	}
	return true;
}
