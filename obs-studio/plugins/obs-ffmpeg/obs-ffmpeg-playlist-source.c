/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <obs-module.h>
#include <util/darray.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <media-playback/media-playback.h>

#ifdef __ANDROID__
#include <obs-android.h>
#endif

#include "obs-ffmpeg-playlist-logic.h"

#include <stdlib.h>
#include <string.h>

#define PL_LOG(level, fmt, ...) blog(level, "[Media Playlist '%s']: " fmt, obs_source_get_name(s->source), ##__VA_ARGS__)

#define S_PLAYLIST "playlist"
#define S_LOOP "loop"
#define S_SHUFFLE "shuffle"
#define S_BEHAVIOR "playback_behavior"
#define S_HW_DECODE "hw_decode"
#define S_CLEAR_ON_END "clear_on_media_end"

#define S_BEHAVIOR_STOP_RESTART "stop_restart"
#define S_BEHAVIOR_PAUSE_UNPAUSE "pause_unpause"
#define S_BEHAVIOR_ALWAYS_PLAY "always_play"

#define T_(text) obs_module_text(text)

enum pl_behavior {
	PL_BEHAVIOR_STOP_RESTART = 0,
	PL_BEHAVIOR_PAUSE_UNPAUSE = 1,
	PL_BEHAVIOR_ALWAYS_PLAY = 2,
};

struct ffmpeg_playlist_source {
	obs_source_t *source;
	pthread_mutex_t mutex;

	media_playback_t *media;
	DARRAY(char *) items;
	struct ff_playlist_order order;

	enum pl_behavior behavior;
	bool loop;
	bool shuffle;
	bool hw_decode;
	bool clear_on_end;

	enum obs_media_state state;
	volatile bool advance_pending;
	volatile bool item_decoded_any;
	size_t consecutive_failures;
};

static const char *const media_extensions[] = {
	".mp4", ".m4v", ".mkv", ".mov", ".ts",  ".m2ts", ".flv", ".webm", ".avi",  ".wmv", ".mpg", ".mpeg",
	".mp3", ".aac", ".m4a", ".wav", ".flac", ".ogg", ".opus", ".wma", ".aiff", ".mka",
};

static bool has_media_extension(const char *name)
{
	if (!name)
		return false;
	const char *dot = strrchr(name, '.');
	if (!dot)
		return false;
	for (size_t i = 0; i < sizeof(media_extensions) / sizeof(media_extensions[0]); ++i) {
		if (astrcmpi(dot, media_extensions[i]) == 0)
			return true;
	}
	return false;
}

static int cmp_cstr(const void *a, const void *b)
{
	const char *sa = *(const char *const *)a;
	const char *sb = *(const char *const *)b;
	return strcmp(sa ? sa : "", sb ? sb : "");
}

static void clear_items(struct ffmpeg_playlist_source *s)
{
	for (size_t i = 0; i < s->items.num; ++i)
		bfree(s->items.array[i]);
	da_free(s->items);
}

#ifdef __ANDROID__
struct saf_dir_entry {
	char *name;
	char *uri;
};

struct saf_dir_collect {
	DARRAY(struct saf_dir_entry) entries;
};

static int cmp_saf_entry(const void *a, const void *b)
{
	const struct saf_dir_entry *ea = a;
	const struct saf_dir_entry *eb = b;
	return strcmp(ea->name ? ea->name : "", eb->name ? eb->name : "");
}

static void on_saf_dir_entry(const char *display_name, const char *uri, void *opaque)
{
	struct saf_dir_collect *col = opaque;
	if (!col || !display_name || !uri || !*uri)
		return;
	if (!has_media_extension(display_name))
		return;
	struct saf_dir_entry ent = {
		.name = bstrdup(display_name),
		.uri = bstrdup(uri),
	};
	da_push_back(col->entries, &ent);
}
#endif

static void add_path_or_dir(struct ffmpeg_playlist_source *s, const char *path)
{
	if (!path || !*path)
		return;

#ifdef __ANDROID__
	if (strncmp(path, "content://", 10) == 0) {
		struct saf_dir_collect col;
		da_init(col.entries);
		if (obs_android_storage_list(path, on_saf_dir_entry, &col)) {
			if (col.entries.num > 1)
				qsort(col.entries.array, col.entries.num, sizeof(struct saf_dir_entry), cmp_saf_entry);
			for (size_t i = 0; i < col.entries.num; ++i) {
				bfree(col.entries.array[i].name);
				da_push_back(s->items, &col.entries.array[i].uri);
			}
			da_free(col.entries);
			return;
		}
		da_free(col.entries);
	}
#endif

	os_dir_t *dir = os_opendir(path);
	if (!dir) {
		char *copy = bstrdup(path);
		da_push_back(s->items, &copy);
		return;
	}

	DARRAY(char *) dir_files;
	da_init(dir_files);
	struct os_dirent *ent;
	while ((ent = os_readdir(dir)) != NULL) {
		if (ent->directory || ent->d_name[0] == '.')
			continue;
		if (!has_media_extension(ent->d_name))
			continue;
		struct dstr full = {0};
		dstr_copy(&full, path);
		if (full.len > 0 && full.array[full.len - 1] != '/' && full.array[full.len - 1] != '\\')
			dstr_cat_ch(&full, '/');
		dstr_cat(&full, ent->d_name);
		da_push_back(dir_files, &full.array);
	}
	os_closedir(dir);

	if (dir_files.num > 1)
		qsort(dir_files.array, dir_files.num, sizeof(char *), cmp_cstr);
	for (size_t i = 0; i < dir_files.num; ++i)
		da_push_back(s->items, &dir_files.array[i]);
	da_free(dir_files);
}

static void set_state_locked(struct ffmpeg_playlist_source *s, enum obs_media_state state)
{
	s->state = state;
}

static void destroy_media_unlocked(media_playback_t *mp)
{
	if (mp)
		media_playback_destroy(mp);
}

static void stop_current_media(struct ffmpeg_playlist_source *s, bool clear_frame, enum obs_media_state new_state)
{
	os_atomic_set_bool(&s->advance_pending, false);
	pthread_mutex_lock(&s->mutex);
	media_playback_t *old = s->media;
	s->media = NULL;
	set_state_locked(s, new_state);
	pthread_mutex_unlock(&s->mutex);

	destroy_media_unlocked(old);
	/* Clear again after old decoder thread has fully joined so a late stop_cb cannot re-trigger tick. */
	os_atomic_set_bool(&s->advance_pending, false);
	if (clear_frame)
		obs_source_output_video(s->source, NULL);
}

static void on_video_frame(void *opaque, struct obs_source_frame *frame)
{
	struct ffmpeg_playlist_source *s = opaque;
	os_atomic_set_bool(&s->item_decoded_any, true);
	obs_source_output_video(s->source, frame);
}

static void on_audio_frame(void *opaque, struct obs_source_audio *audio)
{
	struct ffmpeg_playlist_source *s = opaque;
	os_atomic_set_bool(&s->item_decoded_any, true);
	obs_source_output_audio(s->source, audio);
}

static void on_media_stopped(void *opaque)
{
	struct ffmpeg_playlist_source *s = opaque;
	/* Never call media_playback_destroy() from inside the decoder thread callback. */
	os_atomic_set_bool(&s->advance_pending, true);
}

static bool is_local_media_path(const char *path)
{
	if (!path)
		return true;
	if (!strstr(path, "://"))
		return true;
	if (strncmp(path, "file://", 7) == 0 || strncmp(path, "content://", 10) == 0)
		return true;
	return false;
}

static bool start_current_item(struct ffmpeg_playlist_source *s, bool start_paused)
{
	os_atomic_set_bool(&s->advance_pending, false);

	pthread_mutex_lock(&s->mutex);
	media_playback_t *old = s->media;
	s->media = NULL;
	const size_t idx = ff_playlist_order_current(&s->order);
	char *path = (idx != SIZE_MAX && idx < s->items.num) ? bstrdup(s->items.array[idx]) : NULL;
	const bool hw = s->hw_decode;
	pthread_mutex_unlock(&s->mutex);

	destroy_media_unlocked(old);
	os_atomic_set_bool(&s->advance_pending, false);

	if (!path) {
		pthread_mutex_lock(&s->mutex);
		set_state_locked(s, OBS_MEDIA_STATE_STOPPED);
		pthread_mutex_unlock(&s->mutex);
		if (s->clear_on_end)
			obs_source_output_video(s->source, NULL);
		return false;
	}

	struct mp_media_info info = {0};
	info.opaque = s;
	info.v_cb = on_video_frame;
	info.v_preload_cb = on_video_frame;
	info.v_seek_cb = on_video_frame;
	info.a_cb = on_audio_frame;
	info.stop_cb = on_media_stopped;
	info.path = path;
	info.buffering = 2 * 1024 * 1024;
	info.speed = 100;
	info.force_range = VIDEO_RANGE_DEFAULT;
	info.hardware_decoding = hw;
	info.is_local_file = is_local_media_path(path);

	os_atomic_set_bool(&s->item_decoded_any, false);
	media_playback_t *mp = media_playback_create(&info);
	if (!mp) {
		PL_LOG(LOG_WARNING, "Failed to open playlist item '%s'", path);
		bfree(path);
		/* Defer failure counting & advancement solely to playlist_tick so each failed item is counted once. */
		os_atomic_set_bool(&s->advance_pending, true);
		return false;
	}

	/* Individual items never loop internally; playlist handles looping across items. */
	media_playback_play(mp, false, false);
	if (start_paused)
		media_playback_play_pause(mp, true);

	pthread_mutex_lock(&s->mutex);
	s->media = mp;
	set_state_locked(s, start_paused ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);
	pthread_mutex_unlock(&s->mutex);

	bfree(path);
	obs_source_media_started(s->source);
	return true;
}

static void playlist_advance(struct ffmpeg_playlist_source *s, bool manual)
{
	pthread_mutex_lock(&s->mutex);
	const bool has_next = ff_playlist_order_next(&s->order, manual);
	pthread_mutex_unlock(&s->mutex);

	if (has_next) {
		start_current_item(s, false);
	} else {
		stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_ENDED);
		obs_source_media_ended(s->source);
	}
}

static const char *playlist_get_name(void *unused)
{
	UNUSED_PARAMETER(unused);
	return T_("FFmpegPlaylistSource");
}

static void playlist_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_bool(settings, S_LOOP, true);
	obs_data_set_default_bool(settings, S_SHUFFLE, false);
	obs_data_set_default_string(settings, S_BEHAVIOR, S_BEHAVIOR_STOP_RESTART);
#ifdef __ANDROID__
	obs_data_set_default_bool(settings, S_HW_DECODE, true);
#else
	obs_data_set_default_bool(settings, S_HW_DECODE, false);
#endif
	obs_data_set_default_bool(settings, S_CLEAR_ON_END, true);
}

static obs_properties_t *playlist_get_properties(void *unused)
{
	UNUSED_PARAMETER(unused);
	obs_properties_t *props = obs_properties_create();

	struct dstr filter = {0};
	dstr_copy(&filter, T_("MediaFileFilter.AllMediaFiles"));
	dstr_cat(&filter, " (*.mp4 *.m4v *.mkv *.mov *.ts *.flv *.webm *.avi *.mp3 *.aac *.m4a *.wav *.flac *.ogg *.opus);;");
	dstr_cat(&filter, T_("MediaFileFilter.AllFiles"));
	dstr_cat(&filter, " (*.*)");

	obs_properties_add_bool(props, S_LOOP, T_("Looping"));
	obs_properties_add_bool(props, S_SHUFFLE, T_("Shuffle"));

	obs_property_t *p = obs_properties_add_list(props, S_BEHAVIOR, T_("PlaybackBehavior"), OBS_COMBO_TYPE_LIST,
						    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, T_("PlaybackBehavior.StopRestart"), S_BEHAVIOR_STOP_RESTART);
	obs_property_list_add_string(p, T_("PlaybackBehavior.PauseUnpause"), S_BEHAVIOR_PAUSE_UNPAUSE);
	obs_property_list_add_string(p, T_("PlaybackBehavior.AlwaysPlay"), S_BEHAVIOR_ALWAYS_PLAY);

	obs_properties_add_editable_list(props, S_PLAYLIST, T_("Playlist"), OBS_EDITABLE_LIST_TYPE_FILES_AND_URLS,
					 filter.array, NULL);
	obs_properties_add_bool(props, S_HW_DECODE, T_("HardwareDecode"));
	obs_properties_add_bool(props, S_CLEAR_ON_END, T_("ClearOnMediaEnd"));

	dstr_free(&filter);
	return props;
}

static void playlist_update(void *data, obs_data_t *settings)
{
	struct ffmpeg_playlist_source *s = data;

	const bool loop = obs_data_get_bool(settings, S_LOOP);
	const bool shuffle = obs_data_get_bool(settings, S_SHUFFLE);
	const bool hw_decode = obs_data_get_bool(settings, S_HW_DECODE);
	const bool clear_on_end = obs_data_get_bool(settings, S_CLEAR_ON_END);
	const char *beh_str = obs_data_get_string(settings, S_BEHAVIOR);

	enum pl_behavior beh = PL_BEHAVIOR_STOP_RESTART;
	if (beh_str && strcmp(beh_str, S_BEHAVIOR_PAUSE_UNPAUSE) == 0)
		beh = PL_BEHAVIOR_PAUSE_UNPAUSE;
	else if (beh_str && strcmp(beh_str, S_BEHAVIOR_ALWAYS_PLAY) == 0)
		beh = PL_BEHAVIOR_ALWAYS_PLAY;

	stop_current_media(s, false, OBS_MEDIA_STATE_STOPPED);

	pthread_mutex_lock(&s->mutex);
	s->loop = loop;
	s->shuffle = shuffle;
	s->hw_decode = hw_decode;
	s->clear_on_end = clear_on_end;
	s->behavior = beh;
	s->consecutive_failures = 0;

	clear_items(s);
	obs_data_array_t *arr = obs_data_get_array(settings, S_PLAYLIST);
	if (arr) {
		const size_t count = obs_data_array_count(arr);
		for (size_t i = 0; i < count; ++i) {
			obs_data_t *item = obs_data_array_item(arr, i);
			if (!item)
				continue;
			const bool hidden = obs_data_get_bool(item, "hidden");
			const char *val = obs_data_get_string(item, "value");
			if (!hidden && val && *val)
				add_path_or_dir(s, val);
			obs_data_release(item);
		}
		obs_data_array_release(arr);
	}

	ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
	const bool has_items = s->items.num > 0;
	pthread_mutex_unlock(&s->mutex);

	if (has_items && (s->behavior == PL_BEHAVIOR_ALWAYS_PLAY || obs_source_showing(s->source))) {
		start_current_item(s, false);
	} else if (s->clear_on_end) {
		obs_source_output_video(s->source, NULL);
	}
}

static void *playlist_create(obs_data_t *settings, obs_source_t *source)
{
	struct ffmpeg_playlist_source *s = bzalloc(sizeof(*s));
	s->source = source;
	s->state = OBS_MEDIA_STATE_NONE;
	pthread_mutex_init(&s->mutex, NULL);
	playlist_update(s, settings);
	return s;
}

static void playlist_destroy(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	stop_current_media(s, false, OBS_MEDIA_STATE_STOPPED);

	pthread_mutex_lock(&s->mutex);
	clear_items(s);
	ff_playlist_order_free(&s->order);
	pthread_mutex_unlock(&s->mutex);

	pthread_mutex_destroy(&s->mutex);
	bfree(s);
}

static void playlist_tick(void *data, float seconds)
{
	UNUSED_PARAMETER(seconds);
	struct ffmpeg_playlist_source *s = data;
	if (os_atomic_load_bool(&s->advance_pending)) {
		os_atomic_set_bool(&s->advance_pending, false);
		const bool decoded = os_atomic_load_bool(&s->item_decoded_any);
		pthread_mutex_lock(&s->mutex);
		if (decoded) {
			s->consecutive_failures = 0;
		} else {
			s->consecutive_failures++;
		}
		const bool exhausted = (s->items.num > 0 && s->consecutive_failures >= s->items.num);
		pthread_mutex_unlock(&s->mutex);

		if (exhausted) {
			PL_LOG(LOG_WARNING, "All %zu playlist items failed to open; stopping playback", s->items.num);
			stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_ERROR);
			return;
		}
		playlist_advance(s, false);
	}
}

static void playlist_show(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	if (s->behavior == PL_BEHAVIOR_STOP_RESTART) {
		pthread_mutex_lock(&s->mutex);
		ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
		s->consecutive_failures = 0;
		const bool has_items = s->items.num > 0;
		pthread_mutex_unlock(&s->mutex);
		if (has_items)
			start_current_item(s, false);
	} else if (s->behavior == PL_BEHAVIOR_PAUSE_UNPAUSE) {
		pthread_mutex_lock(&s->mutex);
		media_playback_t *mp = s->media;
		const bool has_items = s->items.num > 0;
		if (mp) {
			media_playback_play_pause(mp, false);
			set_state_locked(s, OBS_MEDIA_STATE_PLAYING);
		}
		pthread_mutex_unlock(&s->mutex);
		if (!mp && has_items)
			start_current_item(s, false);
	}
}

static void playlist_hide(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	if (s->behavior == PL_BEHAVIOR_STOP_RESTART) {
		stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_STOPPED);
	} else if (s->behavior == PL_BEHAVIOR_PAUSE_UNPAUSE) {
		pthread_mutex_lock(&s->mutex);
		if (s->media) {
			media_playback_play_pause(s->media, true);
			set_state_locked(s, OBS_MEDIA_STATE_PAUSED);
		}
		pthread_mutex_unlock(&s->mutex);
	}
}

static void playlist_play_pause(void *data, bool pause)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	media_playback_t *mp = s->media;
	const bool has_items = s->items.num > 0;
	if (mp) {
		media_playback_play_pause(mp, pause);
		set_state_locked(s, pause ? OBS_MEDIA_STATE_PAUSED : OBS_MEDIA_STATE_PLAYING);
	}
	pthread_mutex_unlock(&s->mutex);

	if (!mp && !pause && has_items)
		start_current_item(s, false);
}

static void playlist_restart(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	ff_playlist_order_reset(&s->order, s->items.num, s->loop, s->shuffle, os_gettime_ns());
	const bool has_items = s->items.num > 0;
	pthread_mutex_unlock(&s->mutex);

	if (has_items)
		start_current_item(s, false);
}

static void playlist_stop(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	stop_current_media(s, s->clear_on_end, OBS_MEDIA_STATE_STOPPED);
	obs_source_media_ended(s->source);
}

static void playlist_next(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	pthread_mutex_unlock(&s->mutex);
	playlist_advance(s, true);
}

static void playlist_previous(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	s->consecutive_failures = 0;
	const bool ok = ff_playlist_order_prev(&s->order);
	pthread_mutex_unlock(&s->mutex);

	if (ok) {
		start_current_item(s, false);
	}
}

static int64_t playlist_get_duration(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	int64_t dur = 0;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		dur = media_playback_get_duration(s->media) / 1000LL;
	pthread_mutex_unlock(&s->mutex);
	return dur;
}

static int64_t playlist_get_time(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	int64_t pos = 0;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		pos = media_playback_get_current_time(s->media);
	pthread_mutex_unlock(&s->mutex);
	return pos;
}

static void playlist_set_time(void *data, int64_t ms)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	if (s->media)
		media_playback_seek(s->media, ms);
	pthread_mutex_unlock(&s->mutex);
}

static enum obs_media_state playlist_get_state(void *data)
{
	struct ffmpeg_playlist_source *s = data;
	pthread_mutex_lock(&s->mutex);
	enum obs_media_state st = s->state;
	pthread_mutex_unlock(&s->mutex);
	return st;
}

struct obs_source_info ffmpeg_playlist_source = {
	.id = "ffmpeg_playlist_source",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_ASYNC_VIDEO | OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE |
			OBS_SOURCE_CONTROLLABLE_MEDIA,
	.get_name = playlist_get_name,
	.create = playlist_create,
	.destroy = playlist_destroy,
	.get_defaults = playlist_get_defaults,
	.get_properties = playlist_get_properties,
	.update = playlist_update,
	.video_tick = playlist_tick,
	.show = playlist_show,
	.hide = playlist_hide,
	.icon_type = OBS_ICON_TYPE_MEDIA,
	.media_play_pause = playlist_play_pause,
	.media_restart = playlist_restart,
	.media_stop = playlist_stop,
	.media_next = playlist_next,
	.media_previous = playlist_previous,
	.media_get_duration = playlist_get_duration,
	.media_get_time = playlist_get_time,
	.media_set_time = playlist_set_time,
	.media_get_state = playlist_get_state,
};
