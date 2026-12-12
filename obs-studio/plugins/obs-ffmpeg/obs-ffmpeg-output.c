/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include <obs-module.h>
#include <util/deque.h>
#include <util/threading.h>
#include <util/dstr.h>
#include <util/darray.h>
#include <util/platform.h>

#include "obs-ffmpeg-output.h"
#include "obs-ffmpeg-formats.h"
#include "obs-ffmpeg-compat.h"
#ifdef __ANDROID__
#include <errno.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <obs-android.h>
#include "android-inproc-mux.h"
#define FFMPEG_OUTPUT_MAX_QUEUE_BYTES (48ULL * 1024ULL * 1024ULL)
#define FFMPEG_OUTPUT_JOIN_TIMEOUT_MS 5000
#endif
#include <libavutil/channel_layout.h>
#include <libavutil/mastering_display_metadata.h>

/* ------------------------------------------------------------------------- */

static void ffmpeg_output_set_last_error(struct ffmpeg_data *data, const char *error)
{
	if (data->last_error)
		bfree(data->last_error);

	data->last_error = bstrdup(error);
}

void ffmpeg_log_error(int log_level, struct ffmpeg_data *data, const char *format, ...)
{
	va_list args;
	char out[4096];

	va_start(args, format);
	vsnprintf(out, sizeof(out), format, args);
	va_end(args);

	ffmpeg_output_set_last_error(data, out);

	blog(log_level, "%s", out);
}

static bool new_stream(struct ffmpeg_data *data, AVStream **stream, const AVCodec **codec, enum AVCodecID id,
		       const char *name)
{
	*codec = (!!name && *name) ? avcodec_find_encoder_by_name(name) : avcodec_find_encoder(id);

	if (!*codec) {
		ffmpeg_log_error(LOG_WARNING, data, "Couldn't find encoder '%s'", avcodec_get_name(id));
		return false;
	}

	*stream = avformat_new_stream(data->output, *codec);
	if (!*stream) {
		ffmpeg_log_error(LOG_WARNING, data, "Couldn't create stream for encoder '%s'", avcodec_get_name(id));
		return false;
	}

	(*stream)->id = data->output->nb_streams - 1;
	return true;
}

static bool parse_params(AVCodecContext *context, char **opts)
{
	bool ret = true;

	if (!context || !context->priv_data)
		return true;

	while (*opts) {
		char *opt = *opts;
		char *assign = strchr(opt, '=');

		if (assign) {
			char *name = opt;
			char *value;

			*assign = 0;
			value = assign + 1;

			if (av_opt_set(context, name, value, AV_OPT_SEARCH_CHILDREN)) {
				blog(LOG_WARNING, "Failed to set %s=%s", name, value);
				ret = false;
			}
		}

		opts++;
	}

	return ret;
}

static bool open_video_codec(struct ffmpeg_data *data)
{
	AVCodecContext *const context = data->video_ctx;
	char **opts = strlist_split(data->config.video_settings, ' ', false);
	int ret;

	if (strcmp(data->vcodec->name, "libx264") == 0)
		av_opt_set(context->priv_data, "preset", "veryfast", 0);

	if (opts) {
		// libav requires x264 parameters in a special format which may be non-obvious
		if (!parse_params(context, opts) && strcmp(data->vcodec->name, "libx264") == 0)
			blog(LOG_WARNING,
			     "If you're trying to set x264 parameters, use x264-params=name=value:name=value");
		strlist_free(opts);
	}

	ret = avcodec_open2(context, data->vcodec, NULL);
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to open video codec: %s", av_err2str(ret));
		return false;
	}

	data->vframe = av_frame_alloc();
	if (!data->vframe) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to allocate video frame");
		return false;
	}

	data->vframe->format = context->pix_fmt;
	data->vframe->width = context->width;
	data->vframe->height = context->height;
	data->vframe->color_range = data->config.color_range;
	data->vframe->color_primaries = data->config.color_primaries;
	data->vframe->color_trc = data->config.color_trc;
	data->vframe->colorspace = data->config.colorspace;
	data->vframe->chroma_location = determine_chroma_location(context->pix_fmt, data->config.colorspace);

	ret = av_frame_get_buffer(data->vframe, base_get_alignment());
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to allocate vframe: %s", av_err2str(ret));
		return false;
	}

	avcodec_parameters_from_context(data->video->codecpar, context);

	return true;
}

static bool init_swscale(struct ffmpeg_data *data, AVCodecContext *context)
{
	data->swscale = sws_getContext(data->config.width, data->config.height, data->config.format,
				       data->config.scale_width, data->config.scale_height, context->pix_fmt,
				       SWS_BICUBIC, NULL, NULL, NULL);

	if (!data->swscale) {
		ffmpeg_log_error(LOG_WARNING, data, "Could not initialize swscale");
		return false;
	}

	return true;
}

static bool create_video_stream(struct ffmpeg_data *data)
{
	enum AVPixelFormat closest_format;
	AVCodecContext *context;
	struct obs_video_info ovi;
	const enum AVPixelFormat *pix_fmts = NULL;

	if (!obs_get_video_info(&ovi)) {
		ffmpeg_log_error(LOG_WARNING, data, "No active video");
		return false;
	}

	if (!new_stream(data, &data->video, &data->vcodec, data->output->oformat->video_codec,
			data->config.video_encoder))
		return false;

	context = avcodec_alloc_context3(data->vcodec);
	context->bit_rate = (int64_t)data->config.video_bitrate * 1000;
	context->width = data->config.scale_width;
	context->height = data->config.scale_height;
	context->time_base = (AVRational){ovi.fps_den, ovi.fps_num};
	context->framerate = (AVRational){ovi.fps_num, ovi.fps_den};
	context->gop_size = data->config.gop_size;
	context->color_range = data->config.color_range;
	context->color_primaries = data->config.color_primaries;
	context->color_trc = data->config.color_trc;
	context->colorspace = data->config.colorspace;
	context->thread_count = 0;

	avcodec_get_supported_config(context, data->vcodec, AV_CODEC_CONFIG_PIX_FORMAT, 0, (const void **)&pix_fmts,
				     NULL);

	closest_format = data->config.format;
	if (pix_fmts) {
		const int has_alpha = closest_format == AV_PIX_FMT_BGRA;
		closest_format = avcodec_find_best_pix_fmt_of_list(pix_fmts, closest_format, has_alpha, NULL);
	}

	context->pix_fmt = closest_format;
	context->chroma_sample_location = determine_chroma_location(closest_format, data->config.colorspace);

	data->video->time_base = context->time_base;
	data->video->avg_frame_rate = (AVRational){ovi.fps_num, ovi.fps_den};

	if (data->output->oformat->flags & AVFMT_GLOBALHEADER)
		context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

	data->video_ctx = context;

	if (!open_video_codec(data))
		return false;

	const enum AVColorTransferCharacteristic trc = data->config.color_trc;
	const bool pq = trc == AVCOL_TRC_SMPTE2084;
	const bool hlg = trc == AVCOL_TRC_ARIB_STD_B67;
	if (pq || hlg) {
		const int hdr_nominal_peak_level = pq ? (int)obs_get_video_hdr_nominal_peak_level() : (hlg ? 1000 : 0);

		size_t content_size;
		AVContentLightMetadata *const content = av_content_light_metadata_alloc(&content_size);
		content->MaxCLL = hdr_nominal_peak_level;
		content->MaxFALL = hdr_nominal_peak_level;
		av_packet_side_data_add(&data->video->codecpar->coded_side_data,
					&data->video->codecpar->nb_coded_side_data, AV_PKT_DATA_CONTENT_LIGHT_LEVEL,
					(uint8_t *)content, content_size, 0);

		AVMasteringDisplayMetadata *const mastering = av_mastering_display_metadata_alloc();
		mastering->display_primaries[0][0] = av_make_q(17, 25);
		mastering->display_primaries[0][1] = av_make_q(8, 25);
		mastering->display_primaries[1][0] = av_make_q(53, 200);
		mastering->display_primaries[1][1] = av_make_q(69, 100);
		mastering->display_primaries[2][0] = av_make_q(3, 20);
		mastering->display_primaries[2][1] = av_make_q(3, 50);
		mastering->white_point[0] = av_make_q(3127, 10000);
		mastering->white_point[1] = av_make_q(329, 1000);
		mastering->min_luminance = av_make_q(0, 1);
		mastering->max_luminance = av_make_q(hdr_nominal_peak_level, 1);
		mastering->has_primaries = 1;
		mastering->has_luminance = 1;
		av_packet_side_data_add(&data->video->codecpar->coded_side_data,
					&data->video->codecpar->nb_coded_side_data,
					AV_PKT_DATA_MASTERING_DISPLAY_METADATA, (uint8_t *)mastering,
					sizeof(*mastering), 0);
	}

	if (context->pix_fmt != data->config.format || data->config.width != data->config.scale_width ||
	    data->config.height != data->config.scale_height) {

		if (!init_swscale(data, context))
			return false;
	}

	return true;
}

static bool open_audio_codec(struct ffmpeg_data *data, int idx)
{
	AVCodecContext *const context = data->audio_infos[idx].ctx;
	char **opts = strlist_split(data->config.audio_settings, ' ', false);
	int ret;
	int channels;

	if (opts) {
		parse_params(context, opts);
		strlist_free(opts);
	}

	data->aframe[idx] = av_frame_alloc();
	if (!data->aframe[idx]) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to allocate audio frame");
		return false;
	}

	data->aframe[idx]->format = context->sample_fmt;
	data->aframe[idx]->ch_layout = context->ch_layout;
	channels = context->ch_layout.nb_channels;
	data->aframe[idx]->sample_rate = context->sample_rate;
	context->strict_std_compliance = -2;

	ret = avcodec_open2(context, data->acodec, NULL);
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to open audio codec: %s", av_err2str(ret));
		return false;
	}

	data->frame_size = context->frame_size ? context->frame_size : 1024;

	ret = av_samples_alloc(data->samples[idx], NULL, channels, data->frame_size, context->sample_fmt, 0);
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to create audio buffer: %s", av_err2str(ret));
		return false;
	}

	avcodec_parameters_from_context(data->audio_infos[idx].stream->codecpar, context);

	return true;
}

static bool create_audio_stream(struct ffmpeg_data *data, int idx)
{
	AVCodecContext *context;
	AVStream *stream;
	struct obs_audio_info aoi;
	int channels;
	const enum AVSampleFormat *sample_fmts = NULL;

	if (!obs_get_audio_info(&aoi)) {
		ffmpeg_log_error(LOG_WARNING, data, "No active audio");
		return false;
	}

	if (!new_stream(data, &stream, &data->acodec, data->output->oformat->audio_codec, data->config.audio_encoder))
		return false;

	context = avcodec_alloc_context3(data->acodec);
	context->bit_rate = (int64_t)data->config.audio_bitrate * 1000;
	context->time_base = (AVRational){1, aoi.samples_per_sec};
	channels = get_audio_channels(aoi.speakers);

	context->sample_rate = aoi.samples_per_sec;
	av_channel_layout_default(&context->ch_layout, channels);
	if (aoi.speakers == SPEAKERS_4POINT1)
		context->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_4POINT1;

	avcodec_get_supported_config(context, data->acodec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0,
				     (const void **)&sample_fmts, NULL);

	context->sample_fmt = sample_fmts ? sample_fmts[0] : AV_SAMPLE_FMT_FLTP;

	stream->time_base = context->time_base;

	data->audio_samplerate = aoi.samples_per_sec;
	data->audio_format = convert_ffmpeg_sample_format(context->sample_fmt);
	data->audio_planes = get_audio_planes(data->audio_format, aoi.speakers);
	data->audio_size = get_audio_size(data->audio_format, aoi.speakers, 1);

	if (data->output->oformat->flags & AVFMT_GLOBALHEADER)
		context->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;

	data->audio_infos[idx].stream = stream;
	data->audio_infos[idx].ctx = context;

	if (data->config.audio_stream_names[idx] && *data->config.audio_stream_names[idx] != '\0')
		av_dict_set(&stream->metadata, "title", data->config.audio_stream_names[idx], 0);

	return open_audio_codec(data, idx);
}

static inline bool init_streams(struct ffmpeg_data *data)
{
	const AVOutputFormat *format = data->output->oformat;

	if (format->video_codec != AV_CODEC_ID_NONE)
		if (!create_video_stream(data))
			return false;

	if (format->audio_codec != AV_CODEC_ID_NONE && data->num_audio_streams) {
		data->audio_infos = calloc(data->num_audio_streams, sizeof(*data->audio_infos));
		for (int i = 0; i < data->num_audio_streams; i++) {
			if (!create_audio_stream(data, i))
				return false;
		}
	}

	return true;
}

#ifdef __ANDROID__
static bool is_android_content_uri(const char *url)
{
	return url && (strncmp(url, "content://", 10) == 0 || strncmp(url, "file://", 7) == 0);
}

static const char *android_log_destination(const char *url)
{
	return url && strstr(url, "://") && !is_android_content_uri(url) ? "network output" : url;
}

static int android_ffout_interrupt_cb(void *opaque)
{
	struct ffmpeg_data *data = opaque;
	return os_atomic_load_bool(&data->android_abort) ? 1 : 0;
}

static bool is_android_multifile_muxer(const AVOutputFormat *fmt)
{
	if (!fmt)
		return false;
	if ((fmt->flags & AVFMT_NOFILE) != 0)
		return true;
	if (!fmt->name)
		return false;
	return strcmp(fmt->name, "hls") == 0 || strcmp(fmt->name, "dash") == 0 ||
	       strcmp(fmt->name, "segment") == 0 || strcmp(fmt->name, "stream_segment") == 0 ||
	       strcmp(fmt->name, "ssegment") == 0 || strcmp(fmt->name, "image2") == 0 ||
	       strcmp(fmt->name, "tee") == 0 || strcmp(fmt->name, "fifo") == 0 ||
	       strcmp(fmt->name, "smoothstreaming") == 0;
}

static int android_ffout_avio_write(void *opaque, const uint8_t *buf, int buf_size)
{
	struct ffmpeg_data *data = opaque;
	if (data->android_fd < 0 || buf_size < 0)
		return AVERROR(EIO);

	const uint8_t *p = buf;
	size_t remaining = (size_t)buf_size;
	while (remaining > 0) {
		ssize_t written = write(data->android_fd, p, remaining);
		if (written < 0) {
			if (errno == EINTR)
				continue;
			data->android_last_errno = errno;
			data->android_write_failed = true;
			return AVERROR(errno);
		}
		if (written == 0) {
			data->android_last_errno = EIO;
			data->android_write_failed = true;
			return AVERROR(EIO);
		}
		p += written;
		remaining -= (size_t)written;
	}
	return buf_size;
}

static int64_t android_ffout_avio_seek(void *opaque, int64_t offset, int whence)
{
	struct ffmpeg_data *data = opaque;
	if (data->android_fd < 0)
		return AVERROR(EIO);

	if (whence == AVSEEK_SIZE) {
		struct stat st;
		if (fstat(data->android_fd, &st) == 0)
			return (int64_t)st.st_size;
		return AVERROR(errno);
	}

	int sys_whence = whence & ~AVSEEK_FORCE;
	off_t res = lseek(data->android_fd, (off_t)offset, sys_whence);
	if (res < 0) {
		data->android_last_errno = errno;
		return AVERROR(errno);
	}
	return (int64_t)res;
}

static int android_ffout_io_open(AVFormatContext *s, AVIOContext **pb, const char *url, int flags,
				 AVDictionary **options)
{
	struct ffmpeg_data *data = s ? (struct ffmpeg_data *)s->opaque : NULL;
	AVDictionary *local_opts = NULL;
	AVDictionary **opts_ptr = options ? options : &local_opts;
	android_ffmpeg_apply_tls_opts(url, opts_ptr, NULL, NULL);
	int ret;
	if (data && data->android_orig_io_open)
		ret = data->android_orig_io_open(s, pb, url, flags, opts_ptr);
	else
		ret = avio_open2(pb, url, flags, s ? &s->interrupt_callback : NULL, opts_ptr);
	if (local_opts)
		av_dict_free(&local_opts);
	return ret;
}
#endif

static inline bool open_output_file(struct ffmpeg_data *data)
{
	const AVOutputFormat *format = data->output->oformat;
	int ret;

	AVDictionary *dict = NULL;
	if ((ret = av_dict_parse_string(&dict, data->config.muxer_settings, "=", " ", 0))) {
		ffmpeg_log_error(LOG_WARNING, data, "Failed to parse muxer settings: %s\n%s", av_err2str(ret),
				 data->config.muxer_settings);

		av_dict_free(&dict);
		return false;
	}

	if (av_dict_count(dict) > 0) {
		struct dstr str = {0};

		AVDictionaryEntry *entry = NULL;
		while ((entry = av_dict_get(dict, "", entry, AV_DICT_IGNORE_SUFFIX)))
			dstr_catf(&str, "\n\t%s=%s", entry->key, entry->value);

		blog(LOG_INFO, "Using muxer settings: %s", str.array);
		dstr_free(&str);
	}

	if ((format->flags & AVFMT_NOFILE) == 0) {
#ifdef __ANDROID__
		if (is_android_content_uri(data->config.url)) {
			int fd = obs_android_storage_open(data->config.url, "wb");
			if (fd < 0) {
				ffmpeg_log_error(LOG_WARNING, data, "Couldn't open Android document '%s'",
						 data->config.url);
				av_dict_free(&dict);
				return false;
			}
			bool seekable = (lseek(fd, 0, SEEK_CUR) >= 0);
			unsigned char *avio_buf = av_malloc(65536);
			if (!avio_buf) {
				close(fd);
				ffmpeg_log_error(LOG_WARNING, data, "Out of memory allocating AVIO buffer");
				av_dict_free(&dict);
				return false;
			}
			data->android_fd = fd;
			data->output->pb = avio_alloc_context(avio_buf, 65536, 1, data, NULL,
							      android_ffout_avio_write,
							      seekable ? android_ffout_avio_seek : NULL);
			if (!data->output->pb) {
				av_free(avio_buf);
				close(fd);
				data->android_fd = -1;
				ffmpeg_log_error(LOG_WARNING, data, "avio_alloc_context failed");
				av_dict_free(&dict);
				return false;
			}
			data->output->pb->seekable = seekable ? AVIO_SEEKABLE_NORMAL : 0;
			data->android_custom_avio = true;
		} else
#endif
		{
#ifdef __ANDROID__
			android_ffmpeg_apply_tls_opts(data->config.url, &dict, NULL, NULL);
			ret = avio_open2(&data->output->pb, data->config.url, AVIO_FLAG_WRITE,
					 &data->output->interrupt_callback, &dict);
#else
			ret = avio_open2(&data->output->pb, data->config.url, AVIO_FLAG_WRITE, NULL, &dict);
#endif
			if (ret < 0) {
				ffmpeg_log_error(LOG_WARNING, data, "Couldn't open '%s', %s",
#ifdef __ANDROID__
						 android_log_destination(data->config.url),
#else
						 data->config.url,
#endif
						 av_err2str(ret));
				av_dict_free(&dict);
				return false;
			}
		}
	}

	ret = avformat_write_header(data->output, &dict);
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, data, "Error opening '%s': %s", data->config.url, av_err2str(ret));
		return false;
	}

	if (av_dict_count(dict) > 0) {
		struct dstr str = {0};

		AVDictionaryEntry *entry = NULL;
		while ((entry = av_dict_get(dict, "", entry, AV_DICT_IGNORE_SUFFIX)))
			dstr_catf(&str, "\n\t%s=%s", entry->key, entry->value);

		blog(LOG_INFO, "Invalid muxer settings: %s", str.array);
		dstr_free(&str);
	}

	av_dict_free(&dict);

	return true;
}

static void close_video(struct ffmpeg_data *data)
{
	avcodec_free_context(&data->video_ctx);
	av_frame_unref(data->vframe);

	// This format for some reason derefs video frame
	// too many times
	if (data->vcodec->id == AV_CODEC_ID_A64_MULTI || data->vcodec->id == AV_CODEC_ID_A64_MULTI5)
		return;

	av_frame_free(&data->vframe);
}

static void close_audio(struct ffmpeg_data *data)
{
	for (int idx = 0; idx < data->num_audio_streams; idx++) {
		for (size_t i = 0; i < MAX_AV_PLANES; i++)
			deque_free(&data->excess_frames[idx][i]);

		if (data->samples[idx][0])
			av_freep(&data->samples[idx][0]);
		if (data->audio_infos[idx].ctx)
			avcodec_free_context(&data->audio_infos[idx].ctx);
		if (data->aframe[idx])
			av_frame_free(&data->aframe[idx]);
	}
}

#ifdef __ANDROID__
#define ANDROID_PUB_NONE 0
#define ANDROID_PUB_ABORTED 1
#define ANDROID_PUB_PUBLISHING 2
#endif

void ffmpeg_data_free(struct ffmpeg_data *data)
{
#ifdef __ANDROID__
	bool ok = data->initialized && !data->android_write_failed && !os_atomic_load_bool(&data->android_abort);
	if (data->initialized && (!data->android_custom_avio || ok)) {
		int tr = av_write_trailer(data->output);
		if (tr < 0 || os_atomic_load_bool(&data->android_abort))
			ok = false;
	}
#else
	if (data->initialized)
		av_write_trailer(data->output);
#endif

	if (data->video)
		close_video(data);
	if (data->audio_infos) {
		close_audio(data);
		free(data->audio_infos);
		data->audio_infos = NULL;
	}

	if (data->output) {
#ifdef __ANDROID__
		if (data->android_custom_avio) {
			if (data->output->pb) {
				if (ok && !os_atomic_load_bool(&data->android_abort)) {
					avio_flush(data->output->pb);
					if (data->output->pb->error < 0 || os_atomic_load_bool(&data->android_abort))
						ok = false;
				} else {
					ok = false;
				}
				av_freep(&data->output->pb->buffer);
				avio_context_free(&data->output->pb);
			}
		} else
#endif
		if ((data->output->oformat->flags & AVFMT_NOFILE) == 0)
			avio_close(data->output->pb);

		avformat_free_context(data->output);
	}

#ifdef __ANDROID__
	if (data->android_fd >= 0) {
		if (close(data->android_fd) < 0) {
			data->android_last_errno = errno;
			ok = false;
		}
		data->android_fd = -1;
	}
	if (os_atomic_load_bool(&data->android_abort))
		ok = false;
	if (data->android_owns_document && data->android_owned_uri) {
		if (ok) {
			if (!os_atomic_compare_swap_long(&data->android_publish_state, ANDROID_PUB_NONE,
							 ANDROID_PUB_PUBLISHING)) {
				/* Stop path timed out and claimed abort before publish began. */
				ok = false;
			}
		}
		bool finished = obs_android_finish_replay_document(data->android_owned_uri, ok);
		if (ok) {
			if (!finished) {
				ffmpeg_log_error(
					LOG_WARNING, data,
					"Recording finished but MediaStore publish failed (pending URI retained: %s)",
					data->android_owned_uri);
				ok = false;
			} else if (os_atomic_load_bool(&data->android_abort)) {
				blog(LOG_WARNING,
				     "[ffmpeg_output] In-flight MediaStore publish completed after stop timeout: '%s'",
				     data->android_owned_uri);
			}
		} else if (!finished) {
			blog(LOG_WARNING, "[ffmpeg_output] Could not discard Android recording document '%s'",
			     data->android_owned_uri);
		}
	}
	bfree(data->android_owned_uri);
	data->android_owned_uri = NULL;

	bool had_error = !ok && (data->initialized || data->android_write_failed);
	int saved_errno = data->android_last_errno;
	char *saved_err = had_error && data->last_error ? bstrdup(data->last_error) : NULL;
#endif

	if (data->last_error)
		bfree(data->last_error);

#ifdef __ANDROID__
	memset(data, 0, offsetof(struct ffmpeg_data, android_abort));
	data->android_fd = -1;
	data->android_finalize_failed = had_error;
	data->android_last_errno = saved_errno;
	data->last_error = saved_err;
#else
	memset(data, 0, sizeof(struct ffmpeg_data));
#endif
}

static inline const char *safe_str(const char *s)
{
	if (s == NULL)
		return "(NULL)";
	else
		return s;
}

bool ffmpeg_data_init(struct ffmpeg_data *data, struct ffmpeg_cfg *config)
{
	bool is_rtmp = false;

	memset(data, 0, sizeof(struct ffmpeg_data));
#ifdef __ANDROID__
	data->android_fd = -1;
	data->android_owns_document = config->android_owns_document;
	if (config->android_owns_document && config->url && *config->url)
		data->android_owned_uri = bstrdup(config->url);
#endif
	data->config = *config;
	data->num_audio_streams = config->audio_mix_count;
	data->audio_tracks = config->audio_tracks;
	if (!config->url || !*config->url)
		return false;

	avformat_network_init();

	is_rtmp = (astrcmpi_n(config->url, "rtmp://", 7) == 0);

	const AVOutputFormat *output_format = av_guess_format(is_rtmp ? "flv" : data->config.format_name,
							      data->config.url,
							      is_rtmp ? NULL : data->config.format_mime_type);
#ifdef __ANDROID__
	if (!output_format && data->config.extension && *data->config.extension) {
		char synthetic[64];
		snprintf(synthetic, sizeof(synthetic), "output.%s", data->config.extension);
		output_format = av_guess_format(NULL, synthetic, NULL);
		if (!output_format)
			output_format = av_guess_format(data->config.extension, NULL, NULL);
	}
#endif

	if (output_format == NULL) {
		ffmpeg_log_error(LOG_WARNING, data,
				 "Couldn't find matching output format with "
				 "parameters: name=%s, url=%s, mime=%s",
				 safe_str(is_rtmp ? "flv" : data->config.format_name),
#ifdef __ANDROID__
				 safe_str(android_log_destination(data->config.url)),
#else
				 safe_str(data->config.url),
#endif
				 safe_str(is_rtmp ? NULL : data->config.format_mime_type));

		goto fail;
	}

	avformat_alloc_output_context2(&data->output, output_format, NULL, data->config.url);

	if (!data->output) {
		ffmpeg_log_error(LOG_WARNING, data, "Couldn't create avformat context");
		goto fail;
	}
#ifdef __ANDROID__
	data->output->interrupt_callback.callback = android_ffout_interrupt_cb;
	data->output->interrupt_callback.opaque = data;
	data->android_orig_io_open = data->output->io_open;
	data->output->opaque = data;
	data->output->io_open = android_ffout_io_open;
#endif

	if (is_rtmp) {
		data->config.audio_encoder_id = AV_CODEC_ID_AAC;
		data->config.video_encoder_id = AV_CODEC_ID_H264;
	}

	if (!init_streams(data))
		goto fail;
	if (!open_output_file(data))
		goto fail;

	av_dump_format(data->output, 0, NULL, 1);

	data->initialized = true;
	return true;

fail:
	blog(LOG_WARNING, "ffmpeg_data_init failed");
	return false;
}

/* ------------------------------------------------------------------------- */

static inline bool stopping(struct ffmpeg_output *output)
{
	return os_atomic_load_bool(&output->stopping);
}

static const char *ffmpeg_output_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("FFmpegOutput");
}

#ifndef __ANDROID__
static void ffmpeg_log_callback(void *param, int level, const char *format, va_list args)
{
	if (level <= AV_LOG_INFO)
		blogva(LOG_DEBUG, format, args);

	UNUSED_PARAMETER(param);
}
#endif

#ifdef __ANDROID__
struct android_ffout_session {
	struct ffmpeg_data ff_data;
	pthread_mutex_t mutex;
	pthread_cond_t queue_cond;
	pthread_cond_t exit_cond;
	pthread_cond_t cb_cond;
	DARRAY(AVPacket *) packets;
	size_t queued_bytes;
	int active_callbacks;
	bool accepting_callbacks;
	bool stop_requested;
	bool abort_requested;
	bool thread_started;
	bool thread_exited;
	bool detached_cleanup;
	bool signaled_stop;
	bool final_failed;
	bool network_output;
	int final_errno;
	char final_error[512];
	uint64_t stop_ts;
	uint64_t pause_offset;
	bool has_stop_ts;
	uint64_t audio_start_ts;
	uint64_t video_start_ts;
	uint64_t total_bytes;
	obs_output_t *output;
	pthread_t write_thread;
};

static struct android_ffout_session *android_ffout_session_create(obs_output_t *output)
{
	struct android_ffout_session *s = bzalloc(sizeof(*s));
	s->ff_data.android_fd = -1;
	s->output = output;
	s->accepting_callbacks = true;
	pthread_mutex_init(&s->mutex, NULL);
	pthread_condattr_t cattr;
	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	pthread_cond_init(&s->queue_cond, &cattr);
	pthread_cond_init(&s->exit_cond, &cattr);
	pthread_cond_init(&s->cb_cond, &cattr);
	pthread_condattr_destroy(&cattr);
	return s;
}

static void android_ffout_session_free(struct android_ffout_session *s)
{
	if (!s)
		return;
	for (size_t i = 0; i < s->packets.num; i++)
		av_packet_free(s->packets.array + i);
	da_free(s->packets);
	bfree(s->ff_data.last_error);
	s->ff_data.last_error = NULL;
	pthread_cond_destroy(&s->cb_cond);
	pthread_cond_destroy(&s->exit_cond);
	pthread_cond_destroy(&s->queue_cond);
	pthread_mutex_destroy(&s->mutex);
	bfree(s);
}

static struct android_ffout_session *android_ffout_acquire_cb(struct ffmpeg_output *output)
{
	pthread_mutex_lock(&output->android_session_mutex);
	struct android_ffout_session *s = output->android_session;
	if (s) {
		pthread_mutex_lock(&s->mutex);
		if (!s->accepting_callbacks || s->abort_requested || s->ff_data.android_write_failed) {
			pthread_mutex_unlock(&s->mutex);
			s = NULL;
		} else {
			s->active_callbacks++;
			pthread_mutex_unlock(&s->mutex);
		}
	}
	pthread_mutex_unlock(&output->android_session_mutex);
	return s;
}

static void android_ffout_release_cb(struct android_ffout_session *s)
{
	pthread_mutex_lock(&s->mutex);
	s->active_callbacks--;
	if (s->active_callbacks == 0)
		pthread_cond_broadcast(&s->cb_cond);
	pthread_mutex_unlock(&s->mutex);
}

static void android_ffout_enqueue_packet(struct android_ffout_session *s, AVPacket **pkt_ptr)
{
	AVPacket *pkt = *pkt_ptr;
	if (!pkt)
		return;

	pthread_mutex_lock(&s->mutex);
	if (s->stop_requested || s->abort_requested || s->ff_data.android_write_failed) {
		pthread_mutex_unlock(&s->mutex);
		av_packet_free(pkt_ptr);
		return;
	}
	if (s->queued_bytes + (size_t)pkt->size > FFMPEG_OUTPUT_MAX_QUEUE_BYTES) {
		s->ff_data.android_write_failed = true;
		s->abort_requested = true;
		s->stop_requested = true;
		s->accepting_callbacks = false;
		os_atomic_set_bool(&s->ff_data.android_abort, true);
		ffmpeg_log_error(LOG_WARNING, &s->ff_data,
				 "Storage/network write stalled (queue exceeded %llu MB)",
				 (unsigned long long)(FFMPEG_OUTPUT_MAX_QUEUE_BYTES / (1024 * 1024)));
		pthread_cond_broadcast(&s->queue_cond);
		pthread_mutex_unlock(&s->mutex);
		av_packet_free(pkt_ptr);
		return;
	}
	s->queued_bytes += (size_t)pkt->size;
	da_push_back(s->packets, &pkt);
	*pkt_ptr = NULL;
	pthread_cond_signal(&s->queue_cond);
	pthread_mutex_unlock(&s->mutex);
}

static uint64_t android_ffout_packet_sys_dts(struct android_ffout_session *s, AVPacket *packet, uint64_t pause_offset)
{
	struct ffmpeg_data *data = &s->ff_data;
	uint64_t start_ts;
	AVRational time_base;

	if (data->video && data->video->index == packet->stream_index) {
		time_base = data->video->time_base;
		start_ts = s->video_start_ts;
	} else {
		time_base = data->audio_infos[0].stream->time_base;
		start_ts = s->audio_start_ts;
	}

	return start_ts + pause_offset +
	       (uint64_t)av_rescale_q(packet->dts, time_base, (AVRational){1, 1000000000});
}

static void *android_ffout_write_thread(void *arg)
{
	struct android_ffout_session *s = arg;
	os_set_thread_name("obs-android-ffmpeg-output");
	obs_ffmpeg_set_private_network_io(s->network_output);

	for (;;) {
		pthread_mutex_lock(&s->mutex);
		while (s->packets.num == 0 && !s->stop_requested)
			pthread_cond_wait(&s->queue_cond, &s->mutex);

		if (s->abort_requested || s->ff_data.android_write_failed) {
			pthread_mutex_unlock(&s->mutex);
			break;
		}
		if (s->packets.num == 0 && s->stop_requested) {
			pthread_mutex_unlock(&s->mutex);
			break;
		}

		AVPacket *pkt = s->packets.array[0];
		da_erase(s->packets, 0);
		if (pkt && s->queued_bytes >= (size_t)pkt->size)
			s->queued_bytes -= (size_t)pkt->size;
		else
			s->queued_bytes = 0;
		bool has_stop_ts = s->has_stop_ts;
		uint64_t stop_ts = s->stop_ts;
		uint64_t pause_offset = s->pause_offset;
		pthread_mutex_unlock(&s->mutex);

		if (!pkt)
			continue;

		if (has_stop_ts) {
			uint64_t sys_ts = android_ffout_packet_sys_dts(s, pkt, pause_offset);
			if (sys_ts >= stop_ts) {
				av_packet_free(&pkt);
				continue;
			}
		}

		s->total_bytes += (uint64_t)pkt->size;
		int ret = av_interleaved_write_frame(s->ff_data.output, pkt);
		av_packet_free(&pkt);
		if (ret < 0) {
			pthread_mutex_lock(&s->mutex);
			s->ff_data.android_write_failed = true;
			if (ret == -ENOSPC || ret == -EDQUOT)
				s->ff_data.android_last_errno = -ret;
			s->abort_requested = true;
			s->stop_requested = true;
			s->accepting_callbacks = false;
			ffmpeg_log_error(LOG_WARNING, &s->ff_data,
					 "process_packet: Error writing packet: %s", av_err2str(ret));
			pthread_mutex_unlock(&s->mutex);
			break;
		}
	}

	/* Stop accepting new frames, wait for all in-flight receive_video/audio
	 * callbacks to exit, then finalize (trailer + flush + close + MediaStore
	 * publish/rollback) exclusively on this I/O thread. */
	pthread_mutex_lock(&s->mutex);
	s->accepting_callbacks = false;
	while (s->active_callbacks > 0)
		pthread_cond_wait(&s->cb_cond, &s->mutex);
	for (size_t i = 0; i < s->packets.num; i++)
		av_packet_free(s->packets.array + i);
	da_free(s->packets);
	s->queued_bytes = 0;
	pthread_mutex_unlock(&s->mutex);

	ffmpeg_data_free(&s->ff_data);

	pthread_mutex_lock(&s->mutex);
	s->final_failed = s->ff_data.android_finalize_failed;
	s->final_errno = s->ff_data.android_last_errno;
	if (s->ff_data.last_error) {
		snprintf(s->final_error, sizeof(s->final_error), "%s", s->ff_data.last_error);
		bfree(s->ff_data.last_error);
		s->ff_data.last_error = NULL;
	}
	s->thread_exited = true;
	pthread_cond_broadcast(&s->exit_cond);

	bool self_free = s->detached_cleanup;
	obs_output_t *notify_out = NULL;
	int notify_code = OBS_OUTPUT_ERROR;
	char notify_err[512] = {0};
	if (!self_free && !s->signaled_stop && s->final_failed && s->output) {
		s->signaled_stop = true;
		notify_out = s->output;
		notify_code = (s->final_errno == ENOSPC || s->final_errno == EDQUOT)
				      ? OBS_OUTPUT_NO_SPACE
				      : OBS_OUTPUT_ERROR;
		snprintf(notify_err, sizeof(notify_err), "%s", s->final_error);
	}
	pthread_mutex_unlock(&s->mutex);

	if (notify_out) {
		if (notify_err[0])
			obs_output_set_last_error(notify_out, notify_err);
		obs_output_signal_stop(notify_out, notify_code);
	}

	if (self_free)
		android_ffout_session_free(s);
	return NULL;
}

static void android_ffout_stop_session(struct ffmpeg_output *output, uint64_t ts, bool force, bool from_destroy)
{
	pthread_mutex_lock(&output->android_session_mutex);
	struct android_ffout_session *s = output->android_session;
	output->android_session = NULL;
	output->active = false;
	pthread_mutex_unlock(&output->android_session_mutex);

	if (!s)
		return;

	pthread_mutex_lock(&s->mutex);
	if (ts > 0) {
		s->stop_ts = ts;
		s->pause_offset = output->output ? obs_output_get_pause_offset(output->output) : 0;
		s->has_stop_ts = true;
	}
	s->accepting_callbacks = false;
	s->stop_requested = true;
	if (force)
		s->abort_requested = true;
	pthread_cond_broadcast(&s->queue_cond);

	bool joined = true;
	if (s->thread_started) {
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += FFMPEG_OUTPUT_JOIN_TIMEOUT_MS / 1000;
		deadline.tv_nsec += (long)(FFMPEG_OUTPUT_JOIN_TIMEOUT_MS % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}
		while (!s->thread_exited) {
			if (pthread_cond_timedwait(&s->exit_cond, &s->mutex, &deadline) == ETIMEDOUT)
				break;
		}
		joined = s->thread_exited;
	}

	if (!joined) {
		bool should_signal = !s->signaled_stop && !from_destroy;
		s->signaled_stop = true;
		s->detached_cleanup = true;
		s->output = NULL;
		s->abort_requested = true;
		os_atomic_set_bool(&s->ff_data.android_abort, true);
		bool publish_already_started = !os_atomic_compare_swap_long(
			&s->ff_data.android_publish_state, ANDROID_PUB_NONE, ANDROID_PUB_ABORTED);
		pthread_detach(s->write_thread);
		s->thread_started = false;
		pthread_mutex_unlock(&s->mutex);

		if (should_signal) {
			obs_output_set_last_error(
				output->output,
				publish_already_started
					? "MediaStore publish timed out while stopping custom FFmpeg output; the recording may still finish publishing in the background"
					: "Storage/network write timed out while stopping custom FFmpeg output");
			obs_output_signal_stop(output->output, OBS_OUTPUT_ERROR);
		}
		return;
	}

	bool should_signal = !s->signaled_stop && !from_destroy;
	if (should_signal)
		s->signaled_stop = true;
	bool failed = s->final_failed;
	int err_no = s->final_errno;
	char err_msg[512];
	snprintf(err_msg, sizeof(err_msg), "%s", s->final_error);
	bool had_thread = s->thread_started;
	s->thread_started = false;
	pthread_mutex_unlock(&s->mutex);

	if (had_thread)
		pthread_join(s->write_thread, NULL);
	else
		ffmpeg_data_free(&s->ff_data);

	android_ffout_session_free(s);

	if (should_signal) {
		if (failed) {
			if (err_msg[0])
				obs_output_set_last_error(output->output, err_msg);
			int code = (err_no == ENOSPC || err_no == EDQUOT) ? OBS_OUTPUT_NO_SPACE : OBS_OUTPUT_ERROR;
			obs_output_signal_stop(output->output, code);
		} else {
			obs_output_end_data_capture(output->output);
		}
	}
}
#endif

static void *ffmpeg_output_create(obs_data_t *settings, obs_output_t *output)
{
	struct ffmpeg_output *data = bzalloc(sizeof(struct ffmpeg_output));
	pthread_mutex_init_value(&data->write_mutex);
	data->output = output;

	if (pthread_mutex_init(&data->write_mutex, NULL) != 0)
		goto fail;
	if (os_event_init(&data->stop_event, OS_EVENT_TYPE_AUTO) != 0)
		goto fail;
	if (os_sem_init(&data->write_sem, 0) != 0)
		goto fail;
#ifdef __ANDROID__
	pthread_mutex_init(&data->android_session_mutex, NULL);
#endif

#ifndef __ANDROID__
	av_log_set_callback(ffmpeg_log_callback);
#endif

	UNUSED_PARAMETER(settings);
	return data;

fail:
	pthread_mutex_destroy(&data->write_mutex);
	os_event_destroy(data->stop_event);
	bfree(data);
	return NULL;
}

static void ffmpeg_output_full_stop(void *data);
static void ffmpeg_deactivate(struct ffmpeg_output *output);

static void ffmpeg_output_destroy(void *data)
{
	struct ffmpeg_output *output = data;

	if (output) {
		if (output->connecting)
			pthread_join(output->start_thread, NULL);

#ifdef __ANDROID__
		android_ffout_stop_session(output, 0, true, true);
		pthread_mutex_destroy(&output->android_session_mutex);
#else
		ffmpeg_output_full_stop(output);
#endif

		pthread_mutex_destroy(&output->write_mutex);
		os_sem_destroy(output->write_sem);
		os_event_destroy(output->stop_event);
		bfree(data);
	}
}

static inline void copy_data(AVFrame *pic, const struct video_data *frame, int height, enum AVPixelFormat format)
{
	int h_chroma_shift, v_chroma_shift;
	av_pix_fmt_get_chroma_sub_sample(format, &h_chroma_shift, &v_chroma_shift);
	for (int plane = 0; plane < MAX_AV_PLANES; plane++) {
		if (!frame->data[plane])
			continue;

		int frame_rowsize = (int)frame->linesize[plane];
		int pic_rowsize = pic->linesize[plane];
		int bytes = frame_rowsize < pic_rowsize ? frame_rowsize : pic_rowsize;
		int plane_height = height >> (plane ? v_chroma_shift : 0);

		for (int y = 0; y < plane_height; y++) {
			int pos_frame = y * frame_rowsize;
			int pos_pic = y * pic_rowsize;

			memcpy(pic->data[plane] + pos_pic, frame->data[plane] + pos_frame, bytes);
		}
	}
}

static void receive_video(void *param, struct video_data *frame)
{
	struct ffmpeg_output *output = param;
#ifdef __ANDROID__
	struct android_ffout_session *session = android_ffout_acquire_cb(output);
	if (!session)
		return;
	struct ffmpeg_data *data = &session->ff_data;
#else
	struct ffmpeg_data *data = &output->ff_data;
#endif

	// codec doesn't support video or none configured
	if (!data->video)
		goto done;

	AVCodecContext *context = data->video_ctx;
	AVPacket *packet = NULL;
	int ret = 0, got_packet;

#ifdef __ANDROID__
	if (!session->video_start_ts)
		session->video_start_ts = frame->timestamp;
#else
	if (!output->video_start_ts)
		output->video_start_ts = frame->timestamp;
#endif
	if (!data->start_timestamp)
		data->start_timestamp = frame->timestamp;

	ret = av_frame_make_writable(data->vframe);
	if (ret < 0) {
		blog(LOG_WARNING,
		     "receive_video: Error obtaining writable "
		     "AVFrame: %s",
		     av_err2str(ret));
		//FIXME: stop the encode with an error
		goto done;
	}
	if (!!data->swscale)
		sws_scale(data->swscale, (const uint8_t *const *)frame->data, (const int *)frame->linesize, 0,
			  data->config.height, data->vframe->data, data->vframe->linesize);
	else
		copy_data(data->vframe, frame, context->height, context->pix_fmt);

	packet = av_packet_alloc();

	data->vframe->pts = data->total_frames;
	ret = avcodec_send_frame(context, data->vframe);
	if (ret == 0)
		ret = avcodec_receive_packet(context, packet);

	got_packet = (ret == 0);

	if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
		ret = 0;

	if (ret < 0) {
		blog(LOG_WARNING,
		     "receive_video: Error encoding "
		     "video: %s",
		     av_err2str(ret));
		//FIXME: stop the encode with an error
		goto fail;
	}

	if (!ret && got_packet && packet->size) {
		packet->pts = rescale_ts(packet->pts, context, data->video->time_base);
		packet->dts = rescale_ts(packet->dts, context, data->video->time_base);
		packet->duration = (int)av_rescale_q(packet->duration, context->time_base, data->video->time_base);

#ifdef __ANDROID__
		android_ffout_enqueue_packet(session, &packet);
#else
		pthread_mutex_lock(&output->write_mutex);
		da_push_back(output->packets, &packet);
		packet = NULL;
		pthread_mutex_unlock(&output->write_mutex);
		os_sem_post(output->write_sem);
#endif
	} else {
		ret = 0;
	}

	if (ret != 0) {
		blog(LOG_WARNING, "receive_video: Error writing video: %s", av_err2str(ret));
		//FIXME: stop the encode with an error
	}

	data->total_frames++;

fail:
	av_packet_free(&packet);
done:
#ifdef __ANDROID__
	android_ffout_release_cb(session);
#endif
	return;
}

#ifdef __ANDROID__
static void encode_audio_session(struct android_ffout_session *session, int idx, struct AVCodecContext *context,
				 size_t block_size)
{
	struct ffmpeg_data *data = &session->ff_data;
#else
static void encode_audio(struct ffmpeg_output *output, int idx, struct AVCodecContext *context, size_t block_size)
{
	struct ffmpeg_data *data = &output->ff_data;
#endif

	AVPacket *packet = NULL;
	int ret, got_packet;
	int channels = context->ch_layout.nb_channels;
	size_t total_size = data->frame_size * block_size * channels;

	data->aframe[idx]->nb_samples = data->frame_size;
	data->aframe[idx]->pts =
		av_rescale_q(data->total_samples[idx], (AVRational){1, context->sample_rate}, context->time_base);

	ret = avcodec_fill_audio_frame(data->aframe[idx], channels, context->sample_fmt, data->samples[idx][0],
				       (int)total_size, 1);
	if (ret < 0) {
		blog(LOG_WARNING,
		     "encode_audio: avcodec_fill_audio_frame "
		     "failed: %s",
		     av_err2str(ret));
		//FIXME: stop the encode with an error
		return;
	}

	data->total_samples[idx] += data->frame_size;

	packet = av_packet_alloc();

	ret = avcodec_send_frame(context, data->aframe[idx]);
	if (ret == 0)
		ret = avcodec_receive_packet(context, packet);

	got_packet = (ret == 0);

	if (ret == AVERROR_EOF || ret == AVERROR(EAGAIN))
		ret = 0;

	if (ret < 0) {
		blog(LOG_WARNING, "encode_audio: Error encoding audio: %s", av_err2str(ret));
		//FIXME: stop the encode with an error
		goto fail;
	}

	if (!got_packet)
		goto fail;

	packet->pts = rescale_ts(packet->pts, context, data->audio_infos[idx].stream->time_base);
	packet->dts = rescale_ts(packet->dts, context, data->audio_infos[idx].stream->time_base);
	packet->duration =
		(int)av_rescale_q(packet->duration, context->time_base, data->audio_infos[idx].stream->time_base);
	packet->stream_index = data->audio_infos[idx].stream->index;

#ifdef __ANDROID__
	android_ffout_enqueue_packet(session, &packet);
	return;
#else
	pthread_mutex_lock(&output->write_mutex);
	da_push_back(output->packets, &packet);
	pthread_mutex_unlock(&output->write_mutex);
	os_sem_post(output->write_sem);

	return;
#endif
fail:
	av_packet_free(&packet);
}

/* Given a bitmask for the selected tracks and the mix index,
 * this returns the stream index which will be passed to the muxer. */
static int get_track_order(int track_config, size_t mix_index)
{
	int position = 0;
	for (size_t i = 0; i < mix_index; i++) {
		if (track_config & 1 << i)
			position++;
	}
	return position;
}

static void receive_audio(void *param, size_t mix_idx, struct audio_data *frame)
{
	struct ffmpeg_output *output = param;
#ifdef __ANDROID__
	struct android_ffout_session *session = android_ffout_acquire_cb(output);
	if (!session)
		return;
	struct ffmpeg_data *data = &session->ff_data;
#else
	struct ffmpeg_data *data = &output->ff_data;
#endif
	size_t frame_size_bytes;
	struct audio_data in = *frame;
	int track_order;

	// codec doesn't support audio or none configured
	if (!data->audio_infos)
		goto done;

	/* check that the track was selected */
	if ((data->audio_tracks & (1 << mix_idx)) == 0)
		goto done;

	/* get track order (first selected, etc ...) */
	track_order = get_track_order(data->audio_tracks, mix_idx);

	AVCodecContext *context = data->audio_infos[track_order].ctx;

	if (!data->start_timestamp && data->video)
		goto done;

#ifdef __ANDROID__
	if (!session->audio_start_ts)
		session->audio_start_ts = in.timestamp;
#else
	if (!output->audio_start_ts)
		output->audio_start_ts = in.timestamp;
#endif

	frame_size_bytes = (size_t)data->frame_size * data->audio_size;

	for (size_t i = 0; i < data->audio_planes; i++)
		deque_push_back(&data->excess_frames[track_order][i], in.data[i], in.frames * data->audio_size);

	while (data->excess_frames[track_order][0].size >= frame_size_bytes) {
		for (size_t i = 0; i < data->audio_planes; i++)
			deque_pop_front(&data->excess_frames[track_order][i], data->samples[track_order][i],
					frame_size_bytes);

#ifdef __ANDROID__
		encode_audio_session(session, track_order, context, data->audio_size);
#else
		encode_audio(output, track_order, context, data->audio_size);
#endif
	}
done:
#ifdef __ANDROID__
	android_ffout_release_cb(session);
#endif
	return;
}

#ifndef __ANDROID__
static uint64_t get_packet_sys_dts(struct ffmpeg_output *output, AVPacket *packet)
{
	struct ffmpeg_data *data = &output->ff_data;
	uint64_t pause_offset = obs_output_get_pause_offset(output->output);
	uint64_t start_ts;

	AVRational time_base;

	if (data->video && data->video->index == packet->stream_index) {
		time_base = data->video->time_base;
		start_ts = output->video_start_ts;
	} else {
		time_base = data->audio_infos[0].stream->time_base;
		start_ts = output->audio_start_ts;
	}

	return start_ts + pause_offset + (uint64_t)av_rescale_q(packet->dts, time_base, (AVRational){1, 1000000000});
}

static int process_packet(struct ffmpeg_output *output)
{
	AVPacket *packet = NULL;
	int ret = 0;

	pthread_mutex_lock(&output->write_mutex);
	if (output->packets.num) {
		packet = output->packets.array[0];
		da_erase(output->packets, 0);
	}
	pthread_mutex_unlock(&output->write_mutex);

	if (!packet)
		return 0;

	/*blog(LOG_DEBUG, "size = %d, flags = %lX, stream = %d, "
			"packets queued: %lu",
			packet.size, packet.flags,
			packet.stream_index, output->packets.num);*/

	if (stopping(output)) {
		uint64_t sys_ts = get_packet_sys_dts(output, packet);
		if (sys_ts >= output->stop_ts) {
			ret = 0;
			goto end;
		}
	}

	output->total_bytes += packet->size;

	ret = av_interleaved_write_frame(output->ff_data.output, packet);
	if (ret < 0) {
		ffmpeg_log_error(LOG_WARNING, &output->ff_data, "process_packet: Error writing packet: %s",
				 av_err2str(ret));
	}

end:
	av_packet_free(&packet);
	return ret;
}

static void *write_thread(void *data)
{
	struct ffmpeg_output *output = data;

	while (os_sem_wait(output->write_sem) == 0) {
		/* check to see if shutting down */
		if (os_event_try(output->stop_event) == 0)
			break;

		int ret = process_packet(output);
		if (ret != 0) {
			int code = OBS_OUTPUT_ERROR;

			pthread_detach(output->write_thread);
			output->write_thread_active = false;

			if (ret == -ENOSPC)
				code = OBS_OUTPUT_NO_SPACE;

			obs_output_signal_stop(output->output, code);
			ffmpeg_deactivate(output);
			break;
		}
	}

	output->active = false;
	return NULL;
}
#endif

static inline const char *get_string_or_null(obs_data_t *settings, const char *name)
{
	const char *value = obs_data_get_string(settings, name);
	if (!value || !strlen(value))
		return NULL;
	return value;
}

static int get_audio_mix_count(int audio_mix_mask)
{
	int mix_count = 0;
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		if ((audio_mix_mask & (1 << i)) != 0) {
			mix_count++;
		}
	}

	return mix_count;
}

static bool try_connect(struct ffmpeg_output *output)
{
	video_t *video = obs_output_video(output->output);
	const struct video_output_info *voi = video_output_get_info(video);
	struct ffmpeg_cfg config = {0};
	obs_data_t *settings;
	bool success;
	int ret;

	if (!obs_output_can_begin_data_capture(output->output, 0))
		return false;

	settings = obs_output_get_settings(output->output);

	obs_data_set_default_int(settings, "gop_size", 120);

	config.format = obs_to_ffmpeg_video_format(video_output_get_format(video));
	if (config.format == AV_PIX_FMT_NONE) {
		blog(LOG_DEBUG, "invalid pixel format used for FFmpeg output");
		obs_data_release(settings);
		return false;
	}

	config.url = obs_data_get_string(settings, "url");
#ifdef __ANDROID__
	config.extension = get_string_or_null(settings, "extension");
	config.android_owns_document = false;
	if ((!config.url || !*config.url)) {
		const char *dir = obs_data_get_string(settings, "directory");
		const char *fmt = obs_data_get_string(settings, "format");
		const char *ext = obs_data_get_string(settings, "extension");
		bool space = obs_data_get_bool(settings, "allow_spaces");
		if (dir && *dir && fmt && *fmt) {
			const char *fmt_name = get_string_or_null(settings, "format_name");
			const char *fmt_mime = get_string_or_null(settings, "format_mime_type");
			const AVOutputFormat *probe_fmt = av_guess_format(fmt_name, NULL, fmt_mime);
			if (!probe_fmt && ext && *ext) {
				char syn[64];
				snprintf(syn, sizeof(syn), "output.%s", ext);
				probe_fmt = av_guess_format(NULL, syn, NULL);
			}
			if (is_android_multifile_muxer(probe_fmt)) {
				obs_output_set_last_error(
					output->output,
					"所选自定义 FFmpeg 封装格式需要生成多个文件，暂不支持直接写入 Android 共享目录，请改用应用私有目录或单文件容器。");
				obs_data_release(settings);
				return false;
			}

			char *filename = os_generate_formatted_filename(ext && *ext ? ext : "mkv", space, fmt);
			char *uri = NULL;
			bool ok = filename && *filename && obs_android_create_replay_document(dir, filename, &uri);
			bfree(filename);
			if (!ok || !uri) {
				bfree(uri);
				obs_output_set_last_error(output->output,
							  "无法在所选文件夹创建自定义 FFmpeg 录像文档。");
				obs_data_release(settings);
				return false;
			}
			obs_data_set_string(settings, "url", uri);
			config.url = obs_data_get_string(settings, "url");
			config.android_owns_document = true;
			bfree(uri);
		}
	}
#endif
	config.format_name = get_string_or_null(settings, "format_name");
	config.format_mime_type = get_string_or_null(settings, "format_mime_type");
	config.muxer_settings = obs_data_get_string(settings, "muxer_settings");
	config.video_bitrate = (int)obs_data_get_int(settings, "video_bitrate");
	config.audio_bitrate = (int)obs_data_get_int(settings, "audio_bitrate");
	config.gop_size = (int)obs_data_get_int(settings, "gop_size");
	config.video_encoder = get_string_or_null(settings, "video_encoder");
	config.video_encoder_id = (int)obs_data_get_int(settings, "video_encoder_id");
	config.audio_encoder = get_string_or_null(settings, "audio_encoder");
	config.audio_encoder_id = (int)obs_data_get_int(settings, "audio_encoder_id");
	config.video_settings = obs_data_get_string(settings, "video_settings");
	config.audio_settings = obs_data_get_string(settings, "audio_settings");
	config.scale_width = (int)obs_data_get_int(settings, "scale_width");
	config.scale_height = (int)obs_data_get_int(settings, "scale_height");
	config.width = (int)obs_output_get_width(output->output);
	config.height = (int)obs_output_get_height(output->output);
	config.format = obs_to_ffmpeg_video_format(video_output_get_format(video));
	config.audio_tracks = (int)obs_output_get_mixers(output->output);
	config.audio_mix_count = get_audio_mix_count(config.audio_tracks);

	config.color_range = voi->range == VIDEO_RANGE_FULL ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
	config.colorspace = format_is_yuv(voi->format) ? AVCOL_SPC_BT709 : AVCOL_SPC_RGB;
	switch (voi->colorspace) {
	case VIDEO_CS_601:
		config.color_primaries = AVCOL_PRI_SMPTE170M;
		config.color_trc = AVCOL_TRC_SMPTE170M;
		config.colorspace = AVCOL_SPC_SMPTE170M;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		config.color_primaries = AVCOL_PRI_BT709;
		config.color_trc = AVCOL_TRC_BT709;
		config.colorspace = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_SRGB:
		config.color_primaries = AVCOL_PRI_BT709;
		config.color_trc = AVCOL_TRC_IEC61966_2_1;
		config.colorspace = AVCOL_SPC_BT709;
		break;
	case VIDEO_CS_2100_PQ:
		config.color_primaries = AVCOL_PRI_BT2020;
		config.color_trc = AVCOL_TRC_SMPTE2084;
		config.colorspace = AVCOL_SPC_BT2020_NCL;
		break;
	case VIDEO_CS_2100_HLG:
		config.color_primaries = AVCOL_PRI_BT2020;
		config.color_trc = AVCOL_TRC_ARIB_STD_B67;
		config.colorspace = AVCOL_SPC_BT2020_NCL;
		break;
	}

	if (!config.scale_width)
		config.scale_width = config.width;
	if (!config.scale_height)
		config.scale_height = config.height;

	obs_data_array_t *audioNames = obs_data_get_array(settings, "audio_names");
	if (audioNames) {
		for (size_t i = 0, idx = 0; i < MAX_AUDIO_MIXES; i++) {
			if ((config.audio_tracks & (1 << i)) == 0)
				continue;

			obs_data_t *item_data = obs_data_array_item(audioNames, i);
			config.audio_stream_names[idx] = obs_data_get_string(item_data, "name");
			obs_data_release(item_data);

			idx++;
		}
		obs_data_array_release(audioNames);
	} else {
		for (int idx = 0; idx < config.audio_mix_count; idx++)
			config.audio_stream_names[idx] = NULL;
	}

#ifdef __ANDROID__
	/* Reap any previously-exited failed session before starting a new one. */
	android_ffout_stop_session(output, 0, true, true);

	struct android_ffout_session *session = android_ffout_session_create(output->output);
	session->network_output = config.url && strstr(config.url, "://") && !is_android_content_uri(config.url);
	obs_ffmpeg_set_private_network_io(session->network_output);
	success = ffmpeg_data_init(&session->ff_data, &config);
	obs_ffmpeg_set_private_network_io(false);
	obs_data_release(settings);

	if (!success) {
		if (session->ff_data.last_error)
			obs_output_set_last_error(output->output, session->ff_data.last_error);
		ffmpeg_data_free(&session->ff_data);
		android_ffout_session_free(session);
		return false;
	}

	struct audio_convert_info aci = {.format = session->ff_data.audio_format};

	if (!obs_output_can_begin_data_capture(output->output, 0)) {
		session->ff_data.android_write_failed = true;
		os_atomic_set_bool(&session->ff_data.android_abort, true);
		ffmpeg_data_free(&session->ff_data);
		android_ffout_session_free(session);
		return false;
	}

	ret = pthread_create(&session->write_thread, NULL, android_ffout_write_thread, session);
	if (ret != 0) {
		obs_output_set_last_error(output->output, "ffmpeg_output_start: failed to create write thread.");
		session->ff_data.android_write_failed = true;
		os_atomic_set_bool(&session->ff_data.android_abort, true);
		ffmpeg_data_free(&session->ff_data);
		android_ffout_session_free(session);
		return false;
	}
	session->thread_started = true;

	pthread_mutex_lock(&output->android_session_mutex);
	output->android_session = session;
	output->active = true;
	pthread_mutex_unlock(&output->android_session_mutex);

	obs_output_set_video_conversion(output->output, NULL);
	obs_output_set_audio_conversion(output->output, &aci);
	if (!obs_output_begin_data_capture(output->output, 0)) {
		pthread_mutex_lock(&session->mutex);
		session->ff_data.android_write_failed = true;
		os_atomic_set_bool(&session->ff_data.android_abort, true);
		pthread_mutex_unlock(&session->mutex);
		android_ffout_stop_session(output, 0, true, true);
		return false;
	}
	return true;
#else
	success = ffmpeg_data_init(&output->ff_data, &config);
	obs_data_release(settings);

	if (!success) {
		if (output->ff_data.last_error) {
			obs_output_set_last_error(output->output, output->ff_data.last_error);
		}
		ffmpeg_data_free(&output->ff_data);
		return false;
	}

	struct audio_convert_info aci = {.format = output->ff_data.audio_format};

	output->active = true;

	if (!obs_output_can_begin_data_capture(output->output, 0))
		return false;

	ret = pthread_create(&output->write_thread, NULL, write_thread, output);
	if (ret != 0) {
		ffmpeg_log_error(LOG_WARNING, &output->ff_data,
				 "ffmpeg_output_start: failed to create write "
				 "thread.");
		ffmpeg_output_full_stop(output);
		return false;
	}

	obs_output_set_video_conversion(output->output, NULL);
	obs_output_set_audio_conversion(output->output, &aci);
	obs_output_begin_data_capture(output->output, 0);
	output->write_thread_active = true;
	return true;
#endif
}

static void *start_thread(void *data)
{
	struct ffmpeg_output *output = data;

	if (!try_connect(output))
		obs_output_signal_stop(output->output, OBS_OUTPUT_CONNECT_FAILED);

	output->connecting = false;
	return NULL;
}

static bool ffmpeg_output_start(void *data)
{
	struct ffmpeg_output *output = data;
	int ret;

	if (output->connecting)
		return false;

	os_atomic_set_bool(&output->stopping, false);
	output->audio_start_ts = 0;
	output->video_start_ts = 0;
	output->total_bytes = 0;

	ret = pthread_create(&output->start_thread, NULL, start_thread, output);
	return (output->connecting = (ret == 0));
}

static void ffmpeg_output_full_stop(void *data)
{
	struct ffmpeg_output *output = data;

#ifdef __ANDROID__
	android_ffout_stop_session(output, 0, false, false);
#else
	if (output->active) {
		obs_output_end_data_capture(output->output);
		ffmpeg_deactivate(output);
	}
#endif
}

static void ffmpeg_output_stop(void *data, uint64_t ts)
{
	struct ffmpeg_output *output = data;

#ifdef __ANDROID__
	android_ffout_stop_session(output, ts, ts == 0, false);
#else
	if (output->active) {
		if (ts > 0) {
			output->stop_ts = ts;
			os_atomic_set_bool(&output->stopping, true);
		}

		ffmpeg_output_full_stop(output);
	}
#endif
}

static void ffmpeg_deactivate(struct ffmpeg_output *output)
{
#ifdef __ANDROID__
	android_ffout_stop_session(output, 0, true, false);
#else
	if (output->write_thread_active) {
		os_event_signal(output->stop_event);
		os_sem_post(output->write_sem);
		pthread_join(output->write_thread, NULL);
		output->write_thread_active = false;
	}

	pthread_mutex_lock(&output->write_mutex);

	for (size_t i = 0; i < output->packets.num; i++)
		av_packet_free(output->packets.array + i);
	da_free(output->packets);

	pthread_mutex_unlock(&output->write_mutex);

	ffmpeg_data_free(&output->ff_data);
#endif
}

static uint64_t ffmpeg_output_total_bytes(void *data)
{
	struct ffmpeg_output *output = data;
#ifdef __ANDROID__
	uint64_t bytes = 0;
	pthread_mutex_lock(&output->android_session_mutex);
	if (output->android_session)
		bytes = output->android_session->total_bytes;
	pthread_mutex_unlock(&output->android_session_mutex);
	return bytes;
#else
	return output->total_bytes;
#endif
}

struct obs_output_info ffmpeg_output = {
	.id = "ffmpeg_output",
	.flags = OBS_OUTPUT_AUDIO | OBS_OUTPUT_VIDEO | OBS_OUTPUT_MULTI_TRACK | OBS_OUTPUT_CAN_PAUSE,
	.get_name = ffmpeg_output_getname,
	.create = ffmpeg_output_create,
	.destroy = ffmpeg_output_destroy,
	.start = ffmpeg_output_start,
	.stop = ffmpeg_output_stop,
	.raw_video = receive_video,
	.raw_audio2 = receive_audio,
	.get_total_bytes = ffmpeg_output_total_bytes,
};
