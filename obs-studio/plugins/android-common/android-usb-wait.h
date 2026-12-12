/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#include <obs-android.h>
#include <util/platform.h>
#include <util/threading.h>

struct android_usb_wait {
	os_event_t *stop;
	os_event_t *changed;
};

static inline bool android_usb_wait_init(struct android_usb_wait *wait)
{
	if (os_event_init(&wait->stop, OS_EVENT_TYPE_MANUAL) != 0)
		return false;
	if (os_event_init(&wait->changed, OS_EVENT_TYPE_AUTO) != 0) {
		os_event_destroy(wait->stop);
		return false;
	}
	return true;
}

static inline void android_usb_wait_start(struct android_usb_wait *wait)
{
	os_event_reset(wait->stop);
	os_event_reset(wait->changed);
	obs_android_usb_add_change_event(wait->changed);
}

static inline void android_usb_wait_cancel(struct android_usb_wait *wait)
{
	os_event_signal(wait->stop);
	os_event_signal(wait->changed);
}

static inline void android_usb_wait_finish(struct android_usb_wait *wait)
{
	obs_android_usb_remove_change_event(wait->changed);
}

static inline void android_usb_wait_destroy(struct android_usb_wait *wait)
{
	os_event_destroy(wait->changed);
	os_event_destroy(wait->stop);
}

static inline bool android_usb_wait_for_change(const struct android_usb_wait *wait,
					       const struct obs_android_usb_revisions *before, unsigned mask,
					       unsigned long timeout_ms)
{
	const uint64_t deadline = os_gettime_ns() + (uint64_t)timeout_ms * 1000000ULL;
	while (os_event_try(wait->stop) != 0) {
		const struct obs_android_usb_revisions current = obs_android_usb_get_revisions();
		for (unsigned i = 0; i < OBS_ANDROID_USB_CHANGE_COUNT; i++) {
			if ((mask & (1U << i)) && current.value[i] != before->value[i])
				return true;
		}
		const uint64_t now = os_gettime_ns();
		if (now >= deadline)
			break;
		const unsigned long remaining_ms = (unsigned long)((deadline - now + 999999ULL) / 1000000ULL);
		if (os_event_timedwait(wait->changed, remaining_ms) != 0)
			break;
	}
	return false;
}
