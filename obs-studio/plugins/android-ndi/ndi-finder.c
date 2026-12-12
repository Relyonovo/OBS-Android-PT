/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "ndi-jni.h"
#include "ndi-finder.h"
#include "ndi-runtime.h"

#include <util/darray.h>

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(__ANDROID__)
#include <obs-android.h>
#endif

static pthread_mutex_t g_finder_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_finder_cond = PTHREAD_COND_INITIALIZER;
static pthread_t g_finder_thread;
static bool g_finder_running = false;
static bool g_finder_joining = false;
static bool g_finder_shutting_down = false;
static bool g_finder_stop = false;
static bool g_finder_recreate = false;
static bool g_finder_has_snapshot = false;
static int g_finder_refs = 0;
typedef DARRAY(obs_weak_source_t *) refresh_requests_t;
static refresh_requests_t g_refresh_requests;

#define NDI_FINDER_MAX_OWNERS 32

struct ndi_extra_ip_entry {
	bool in_use;
	const void *owner;
	char ips[256];
};

static struct ndi_extra_ip_entry g_owner_ips[NDI_FINDER_MAX_OWNERS];
static char g_user_extra_ips[1024] = {0};
static struct ndi_discovered_source g_sources[NDI_FINDER_MAX_SOURCES];
static int g_source_count = 0;

static void append_ip_token(char *dst, size_t dst_size, const char *token)
{
	if (!dst || !dst_size || !token || !token[0])
		return;
	const size_t tok_len = strlen(token);
	/* Exact comma-delimited deduplication (avoid substring false positives like 10.0.0.1 vs 10.0.0.10). */
	const char *p = dst;
	while (*p) {
		const char *comma = strchr(p, ',');
		const size_t seg_len = comma ? (size_t)(comma - p) : strlen(p);
		if (seg_len == tok_len && memcmp(p, token, tok_len) == 0)
			return;
		if (!comma)
			break;
		p = comma + 1;
	}
	const size_t cur = strlen(dst);
	if (cur + tok_len + 2 >= dst_size)
		return;
	if (cur > 0)
		dst[cur] = ',';
	snprintf(dst + (cur > 0 ? cur + 1 : 0), dst_size - (cur > 0 ? cur + 1 : 0), "%s", token);
}

static void rebuild_merged_user_ips_locked(void)
{
	char merged[sizeof(g_user_extra_ips)];
	merged[0] = '\0';
	for (int i = 0; i < NDI_FINDER_MAX_OWNERS; i++) {
		if (!g_owner_ips[i].in_use || !g_owner_ips[i].ips[0])
			continue;
		char tmp[256];
		snprintf(tmp, sizeof(tmp), "%s", g_owner_ips[i].ips);
		char *save = NULL;
		for (char *tok = strtok_r(tmp, ",; \t\r\n", &save); tok; tok = strtok_r(NULL, ",; \t\r\n", &save))
			append_ip_token(merged, sizeof(merged), tok);
	}
	if (strcmp(g_user_extra_ips, merged) != 0) {
		snprintf(g_user_extra_ips, sizeof(g_user_extra_ips), "%s", merged);
		g_finder_recreate = true;
		pthread_cond_broadcast(&g_finder_cond);
	}
}

static void normalize_user_extra_ips(char *out, size_t out_size, const char *user_ips)
{
	out[0] = '\0';
	if (user_ips && user_ips[0]) {
		char tmp[1024];
		snprintf(tmp, sizeof(tmp), "%s", user_ips);
		char *save = NULL;
		for (char *tok = strtok_r(tmp, ",; \t\r\n", &save); tok; tok = strtok_r(NULL, ",; \t\r\n", &save))
			append_ip_token(out, out_size, tok);
	}
}

static void collect_nsd_peers(struct ndi_discovered_source *nsd_out, int *nsd_count, int nsd_max)
{
	if (nsd_count)
		*nsd_count = 0;

#if defined(__ANDROID__)
	/*
	 * Keep Android NsdManager peers directly in the merged source list rather
	 * than forwarding their stream ip:port values into NDIlib_find_create_v2's
	 * p_extra_ips:
	 *   1. p_extra_ips expects remote-source discovery hosts (default TCP 5960),
	 *      not per-stream ports (5961+).
	 *   2. Official libndi.so v6's extra-IP TCP client has an async_connect vs.
	 *      connect-timeout NULL-socket dereference race (especially across
	 *      Android Doze/sleep wakeups) when p_extra_ips is non-empty.
	 */
	struct ndi_jni_peer peers[32];
	const int n = ndi_jni_enum_peers(peers, 32);
	for (int i = 0; i < n; i++) {
		if (nsd_out && nsd_count && *nsd_count < nsd_max) {
			struct ndi_discovered_source *dst = &nsd_out[*nsd_count];
			snprintf(dst->name, sizeof(dst->name), "%s", peers[i].name);
			snprintf(dst->url, sizeof(dst->url), "%s", peers[i].address);
			dst->from_sdk = false;
			(*nsd_count)++;
		}
	}
#else
	(void)nsd_out;
	(void)nsd_count;
	(void)nsd_max;
#endif
}

static void upsert_discovered_source(struct ndi_discovered_source *list, int *count, int max, const char *name,
				     const char *url, bool from_sdk)
{
	if (!list || !count || !name || !name[0])
		return;
	const char *clean_url = url ? url : "";
	for (int i = 0; i < *count; i++) {
		if (strcmp(list[i].name, name) == 0) {
			if (from_sdk && !list[i].from_sdk) {
				if (clean_url[0])
					snprintf(list[i].url, sizeof(list[i].url), "%s", clean_url);
				list[i].from_sdk = true;
			} else if (!list[i].url[0] && clean_url[0]) {
				snprintf(list[i].url, sizeof(list[i].url), "%s", clean_url);
			}
			return;
		}
		if (!from_sdk && clean_url[0] && list[i].url[0] && strcmp(list[i].url, clean_url) == 0) {
			/* Already represented by an SDK-resolved canonical entry at the same ip:port. */
			return;
		}
	}
	if (*count >= max)
		return;
	struct ndi_discovered_source *dst = &list[(*count)++];
	snprintf(dst->name, sizeof(dst->name), "%s", name);
	snprintf(dst->url, sizeof(dst->url), "%s", clean_url);
	dst->from_sdk = from_sdk;
}

static void finish_refresh_requests(refresh_requests_t *requests, bool published)
{
	for (size_t i = 0; i < requests->num; i++) {
		obs_weak_source_t *weak = requests->array[i];
		if (published) {
			obs_source_t *source = obs_weak_source_get_source(weak);
			if (source) {
				obs_source_update_properties(source);
				obs_source_release(source);
			}
		}
		obs_weak_source_release(weak);
	}
	da_free(*requests);
}

static void *finder_thread_main(void *arg)
{
	(void)arg;
#if defined(__ANDROID__)
	pthread_setname_np(pthread_self(), "ndi-finder");
#endif
	const struct ndi_api *api = ndi_runtime_acquire();
	NDIlib_find_instance_t finder = NULL;
	char active_ips[1024] = {0};

	for (;;) {
		pthread_mutex_lock(&g_finder_mtx);
		if (g_finder_stop) {
			pthread_mutex_unlock(&g_finder_mtx);
			break;
		}
		char user_ips[1024];
		snprintf(user_ips, sizeof(user_ips), "%s", g_user_extra_ips);
		bool need_recreate = g_finder_recreate;
		g_finder_recreate = false;
		refresh_requests_t requests = g_refresh_requests;
		da_init(g_refresh_requests);
		pthread_mutex_unlock(&g_finder_mtx);

		if (!api)
			api = ndi_runtime_acquire();

		struct ndi_discovered_source nsd_only[NDI_FINDER_MAX_SOURCES];
		int nsd_count = 0;
		struct ndi_discovered_source merged[NDI_FINDER_MAX_SOURCES];
		int merged_count = 0;
		char extra_ips[1024] = {0};
		normalize_user_extra_ips(extra_ips, sizeof(extra_ips), user_ips);
		collect_nsd_peers(nsd_only, &nsd_count, NDI_FINDER_MAX_SOURCES);

		if (api) {
			if (!finder || need_recreate || strcmp(extra_ips, active_ips) != 0) {
				if (finder) {
					api->find_destroy(finder);
					finder = NULL;
				}
				NDIlib_find_create_t cfg;
				memset(&cfg, 0, sizeof(cfg));
				cfg.show_local_sources = true;
				cfg.p_groups = NULL;
				cfg.p_extra_ips = extra_ips[0] ? extra_ips : NULL;
				finder = api->find_create_v2(&cfg);
				snprintf(active_ips, sizeof(active_ips), "%s", extra_ips);
			}

			if (finder) {
				api->find_wait_for_sources(finder, 400);
				uint32_t sdk_count = 0;
				const NDIlib_source_t *sdk_srcs = api->find_get_current_sources(finder, &sdk_count);
				if (sdk_srcs && sdk_count > 0) {
					/* Prefer SDK-resolved canonical NDI names, deduplicated by name. */
					for (uint32_t i = 0; i < sdk_count; i++) {
						upsert_discovered_source(merged, &merged_count, NDI_FINDER_MAX_SOURCES,
									 sdk_srcs[i].p_ndi_name,
									 sdk_srcs[i].p_url_address, true);
					}
				}
			}
		}

		/* Append any NsdManager peers not yet represented by SDK entries (deduplicated by name/url). */
		for (int i = 0; i < nsd_count; i++) {
			upsert_discovered_source(merged, &merged_count, NDI_FINDER_MAX_SOURCES, nsd_only[i].name,
						 nsd_only[i].url, false);
		}

		pthread_mutex_lock(&g_finder_mtx);
		g_source_count = merged_count;
		if (merged_count > 0)
			memcpy(g_sources, merged, (size_t)merged_count * sizeof(g_sources[0]));
		g_finder_has_snapshot = true;
		const bool published = !g_finder_stop;
		pthread_mutex_unlock(&g_finder_mtx);
		finish_refresh_requests(&requests, published);

		pthread_mutex_lock(&g_finder_mtx);
		if (!g_finder_stop && !g_finder_recreate && !g_refresh_requests.num) {
			struct timespec ts;
			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 500000000L; /* 500 ms */
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec += 1;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&g_finder_cond, &g_finder_mtx, &ts);
		}
		pthread_mutex_unlock(&g_finder_mtx);
	}

	if (api && finder)
		api->find_destroy(finder);
	if (api)
		ndi_runtime_release();
	return NULL;
}

#if defined(__ANDROID__)
static bool g_finder_discovery_held;
#endif

static void start_finder_locked(void)
{
	g_finder_stop = false;
	g_finder_recreate = true;
#if defined(__ANDROID__)
	g_finder_discovery_held = ndi_jni_acquire_discovery();
#endif
	if (pthread_create(&g_finder_thread, NULL, finder_thread_main, NULL) == 0) {
		g_finder_running = true;
	} else {
#if defined(__ANDROID__)
		if (g_finder_discovery_held) {
			ndi_jni_release_discovery();
			g_finder_discovery_held = false;
		}
#endif
	}
}

void ndi_finder_init(void)
{
	pthread_mutex_lock(&g_finder_mtx);
	g_finder_shutting_down = false;
	pthread_mutex_unlock(&g_finder_mtx);
}

void ndi_finder_acquire(void)
{
	pthread_mutex_lock(&g_finder_mtx);
	if (!g_finder_shutting_down) {
		g_finder_refs++;
		if (!g_finder_running && !g_finder_joining)
			start_finder_locked();
	}
	pthread_mutex_unlock(&g_finder_mtx);
}

static void release_finder(bool shutdown)
{
	pthread_mutex_lock(&g_finder_mtx);
	if (shutdown) {
		g_finder_shutting_down = true;
		g_finder_refs = 0;
		/* An asynchronous release may already be joining the worker. */
		while (g_finder_joining)
			pthread_cond_wait(&g_finder_cond, &g_finder_mtx);
	} else if (g_finder_refs > 0) {
		g_finder_refs--;
	}
	const bool should_stop = g_finder_refs == 0 && g_finder_running && !g_finder_joining;
	pthread_t thread_to_join;
	if (should_stop) {
		g_finder_stop = true;
		g_finder_joining = true;
		thread_to_join = g_finder_thread;
		pthread_cond_broadcast(&g_finder_cond);
	}
	refresh_requests_t abandoned = {0};
	if (g_finder_refs == 0) {
		abandoned = g_refresh_requests;
		da_init(g_refresh_requests);
	}
	pthread_mutex_unlock(&g_finder_mtx);
	finish_refresh_requests(&abandoned, false);

	if (should_stop) {
		pthread_join(thread_to_join, NULL);
#if defined(__ANDROID__)
		if (g_finder_discovery_held) {
			ndi_jni_release_discovery();
			g_finder_discovery_held = false;
		}
#endif
		pthread_mutex_lock(&g_finder_mtx);
		g_finder_running = false;
		g_finder_joining = false;
		g_source_count = 0;
		g_finder_has_snapshot = false;
		if (g_finder_refs > 0)
			start_finder_locked();
		pthread_cond_broadcast(&g_finder_cond);
		pthread_mutex_unlock(&g_finder_mtx);
	}
}

void ndi_finder_release(void)
{
	release_finder(false);
}

void ndi_finder_shutdown(void)
{
	release_finder(true);
}

void ndi_finder_set_source_extra_ips(const void *owner_key, const char *extra_ips)
{
	pthread_mutex_lock(&g_finder_mtx);
	const char *val = extra_ips ? extra_ips : "";
	int slot = -1;
	int free_slot = -1;
	for (int i = 0; i < NDI_FINDER_MAX_OWNERS; i++) {
		if (g_owner_ips[i].in_use && g_owner_ips[i].owner == owner_key) {
			slot = i;
			break;
		}
		if (!g_owner_ips[i].in_use && free_slot < 0)
			free_slot = i;
	}
	if (!val[0]) {
		if (slot >= 0) {
			g_owner_ips[slot].in_use = false;
			g_owner_ips[slot].owner = NULL;
			g_owner_ips[slot].ips[0] = '\0';
		}
	} else {
		if (slot < 0)
			slot = free_slot;
		if (slot >= 0) {
			g_owner_ips[slot].in_use = true;
			g_owner_ips[slot].owner = owner_key;
			snprintf(g_owner_ips[slot].ips, sizeof(g_owner_ips[slot].ips), "%s", val);
		}
	}
	rebuild_merged_user_ips_locked();
	pthread_mutex_unlock(&g_finder_mtx);
}

void ndi_finder_remove_source_extra_ips(const void *owner_key)
{
	ndi_finder_set_source_extra_ips(owner_key, "");
}

void ndi_finder_set_extra_ips(const char *extra_ips)
{
	ndi_finder_set_source_extra_ips(NULL, extra_ips);
}

void ndi_finder_request_snapshot(obs_source_t *source, bool force)
{
	pthread_mutex_lock(&g_finder_mtx);
	if (source && g_finder_refs > 0 && (force || !g_finder_has_snapshot || g_finder_joining)) {
		obs_weak_source_t *weak = obs_source_get_weak_source(source);
		if (da_find(g_refresh_requests, &weak, 0) == DARRAY_INVALID)
			da_push_back(g_refresh_requests, &weak);
		else
			obs_weak_source_release(weak);
		if (force)
			g_finder_recreate = true;
		pthread_cond_signal(&g_finder_cond);
	}
	pthread_mutex_unlock(&g_finder_mtx);
}

int ndi_finder_get_sources(struct ndi_discovered_source *out, int max)
{
	if (!out || max <= 0)
		return 0;
	pthread_mutex_lock(&g_finder_mtx);
	const int n = g_source_count < max ? g_source_count : max;
	if (n > 0)
		memcpy(out, g_sources, (size_t)n * sizeof(out[0]));
	pthread_mutex_unlock(&g_finder_mtx);
	return n;
}
