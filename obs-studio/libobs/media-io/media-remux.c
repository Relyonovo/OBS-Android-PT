/******************************************************************************
    Copyright (C) 2023 by Ruwen Hahn <palana@stunned.de>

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

#include "media-remux.h"

#include "../util/base.h"
#include "../util/bmem.h"
#include "../util/platform.h"

#include <libavformat/avformat.h>
#include <libavcodec/version.h>
#include <sys/types.h>
#include <sys/stat.h>
#ifdef __ANDROID__
#include "../obs-android.h"
#include "../util/dstr.h"
#include <ctype.h>
#include <unistd.h>
#endif

struct media_remux_job {
	int64_t in_size;
	AVFormatContext *ifmt_ctx, *ofmt_ctx;
#ifdef __ANDROID__
	char *pending_uri;
#endif
};

static inline void init_size(media_remux_job_t job, const char *in_filename)
{
#ifdef _MSC_VER
	struct _stat64 st = {0};
	_stat64(in_filename, &st);
#else
	struct stat st = {0};
	stat(in_filename, &st);
#endif
	job->in_size = st.st_size;
}

#ifdef __ANDROID__
static bool document_uri(const char *path)
{
	return strncmp(path, "content://", 10) == 0;
}
#endif

static inline bool init_input(media_remux_job_t job, const char *in_filename)
{
	int ret;
#ifdef __ANDROID__
	if (document_uri(in_filename)) {
		int fd = obs_android_storage_open(in_filename, "rb");
		if (fd < 0)
			return false;
		AVDictionary *options = NULL;
		av_dict_set_int(&options, "fd", fd, 0);
		av_dict_set(&options, "protocol_whitelist", "fd", 0);
		ret = avformat_open_input(&job->ifmt_ctx, "fd:", NULL, &options);
		av_dict_free(&options);
		close(fd); /* FFmpeg's fd protocol duplicates the descriptor. */
		if (ret >= 0)
			job->in_size = avio_size(job->ifmt_ctx->pb);
	} else
#endif
	{
		ret = avformat_open_input(&job->ifmt_ctx, in_filename, NULL, NULL);
	}
	if (ret < 0) {
		blog(LOG_ERROR, "media_remux: Could not open input file '%s'", in_filename);
		return false;
	}

	ret = avformat_find_stream_info(job->ifmt_ctx, NULL);
	if (ret < 0) {
		blog(LOG_ERROR, "media_remux: Failed to retrieve input stream"
				" information");
		return false;
	}

#ifndef NDEBUG
	av_dump_format(job->ifmt_ctx, 0, in_filename, false);
#endif
	return true;
}

static inline bool init_output(media_remux_job_t job, const char *out_filename, const char *format_hint)
{
	int ret;

	avformat_alloc_output_context2(&job->ofmt_ctx, NULL, NULL, format_hint ? format_hint : out_filename);
	if (!job->ofmt_ctx) {
		blog(LOG_ERROR, "media_remux: Could not create output context");
		return false;
	}

	for (unsigned i = 0; i < job->ifmt_ctx->nb_streams; i++) {
		AVStream *in_stream = job->ifmt_ctx->streams[i];
		AVStream *out_stream = avformat_new_stream(job->ofmt_ctx, NULL);
		if (!out_stream) {
			blog(LOG_ERROR, "media_remux: Failed to allocate output"
					" stream");
			return false;
		}

		ret = avcodec_parameters_copy(out_stream->codecpar, in_stream->codecpar);

		if (ret < 0) {
			blog(LOG_ERROR, "media_remux: Failed to copy parameters");
			return false;
		}

		av_dict_copy(&out_stream->metadata, in_stream->metadata, 0);

		if (in_stream->codecpar->codec_id == AV_CODEC_ID_HEVC && job->ofmt_ctx->oformat->codec_tag &&
		    av_codec_get_id(job->ofmt_ctx->oformat->codec_tag, MKTAG('h', 'v', 'c', '1')) ==
			    out_stream->codecpar->codec_id) {
			// Tag HEVC files with industry standard HVC1 tag for wider device compatibility
			// when HVC1 tag is supported by out stream codec
			out_stream->codecpar->codec_tag = MKTAG('h', 'v', 'c', '1');
		} else {
			// Otherwise tag 0 to let FFmpeg automatically select the appropriate tag
			out_stream->codecpar->codec_tag = 0;
		}

		if (in_stream->codecpar->codec_type == AVMEDIA_TYPE_AUDIO) {

			av_channel_layout_default(&out_stream->codecpar->ch_layout,
						  in_stream->codecpar->ch_layout.nb_channels);
			/* The avutil default channel layout for 5 channels is
			 * 5.0, which OBS does not support. Manually set 5
			 * channels to 4.1. */
			if (in_stream->codecpar->ch_layout.nb_channels == 5)
				out_stream->codecpar->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_4POINT1;
		}
	}

#ifndef NDEBUG
	av_dump_format(job->ofmt_ctx, 0, out_filename, true);
#endif

	if (!(job->ofmt_ctx->oformat->flags & AVFMT_NOFILE)) {
#ifdef __ANDROID__
		if (document_uri(out_filename)) {
			int fd = obs_android_storage_open(out_filename, "wb");
			if (fd < 0)
				return false;
			AVDictionary *options = NULL;
			av_dict_set_int(&options, "fd", fd, 0);
			ret = avio_open2(&job->ofmt_ctx->pb, "fd:", AVIO_FLAG_WRITE, NULL, &options);
			av_dict_free(&options);
			close(fd);
		} else
#endif
		{
			ret = avio_open(&job->ofmt_ctx->pb, out_filename, AVIO_FLAG_WRITE);
		}
		if (ret < 0) {
			blog(LOG_ERROR,
			     "media_remux: Failed to open output"
			     " file '%s'",
			     out_filename);
			return false;
		}
	}

	return true;
}

static bool create_job(media_remux_job_t *job, const char *in_filename, const char *out_filename,
		       const char *format_hint)
{
	if (!job)
		return false;

	*job = NULL;
	if (
#ifdef __ANDROID__
	    !document_uri(in_filename) &&
#endif
	    !os_file_exists(in_filename))
		return false;

	if (strcmp(in_filename, out_filename) == 0)
		return false;

	*job = (media_remux_job_t)bzalloc(sizeof(struct media_remux_job));
	if (!*job)
		return false;

	init_size(*job, in_filename);

	if (!init_input(*job, in_filename))
		goto fail;

	if (!init_output(*job, out_filename, format_hint))
		goto fail;

	return true;

fail:
	media_remux_job_destroy(*job);
	*job = NULL;
	return false;
}

#ifdef __ANDROID__
static const char *infer_android_remux_format_hint(const char *uri, char *buf, size_t buf_size)
{
	if (!uri || !*uri || buf_size < 16)
		return "output.mp4";

	/* Trim query/fragment so we inspect only the URI path/document segment. */
	size_t end = strlen(uri);
	for (size_t i = 0; i < end; i++) {
		if (uri[i] == '?' || uri[i] == '#') {
			end = i;
			break;
		}
	}

	/* Locate the last path separator ('/', '%2F', ':', '%3A') before end. */
	size_t seg_start = 0;
	for (size_t i = 0; i < end; i++) {
		if (uri[i] == '/' || uri[i] == ':') {
			seg_start = i + 1;
		} else if (uri[i] == '%' && i + 2 < end &&
			   ((uri[i + 1] == '2' && (uri[i + 2] == 'F' || uri[i + 2] == 'f')) ||
			    (uri[i + 1] == '3' && (uri[i + 2] == 'A' || uri[i + 2] == 'a')))) {
			seg_start = i + 3;
			i += 2;
		}
	}

	const char *dot = NULL;
	for (size_t i = end; i > seg_start; i--) {
		if (uri[i - 1] == '.') {
			dot = uri + (i - 1);
			break;
		}
	}

	if (dot && dot + 1 < uri + end) {
		const size_t ext_len = (size_t)((uri + end) - (dot + 1));
		if (ext_len >= 2 && ext_len <= 8 && 7 + ext_len < buf_size) {
			bool valid = true;
			for (size_t i = 0; i < ext_len; i++) {
				if (!isalnum((unsigned char)dot[1 + i])) {
					valid = false;
					break;
				}
			}
			if (valid) {
				memcpy(buf, "output.", 7);
				for (size_t i = 0; i < ext_len; i++)
					buf[7 + i] = (char)tolower((unsigned char)dot[1 + i]);
				buf[7 + ext_len] = '\0';
				return buf;
			}
		}
	}

	return "output.mp4";
}
#endif

bool media_remux_job_create(media_remux_job_t *job, const char *in_filename, const char *out_filename)
{
#ifdef __ANDROID__
	if (document_uri(out_filename)) {
		char hint[24];
		return create_job(job, in_filename, out_filename,
				  infer_android_remux_format_hint(out_filename, hint, sizeof(hint)));
	}
#endif
	return create_job(job, in_filename, out_filename, NULL);
}

#ifdef __ANDROID__
bool media_remux_job_create_document(media_remux_job_t *job, const char *in_filename, const char *directory,
				     const char *name)
{
	char *uri = NULL;
	if (!job)
		return false;
	*job = NULL;
	if (!obs_android_create_replay_document(directory, name, &uri))
		return false;
	if (!uri) {
		/* Ordinary filesystem directory: obs_android_create_replay_document returns true with uri == NULL. */
		struct dstr out_path = {0};
		dstr_copy(&out_path, directory ? directory : "");
		if (out_path.len > 0 && out_path.array[out_path.len - 1] != '/')
			dstr_cat_ch(&out_path, '/');
		dstr_cat(&out_path, name ? name : "");
		const bool ok = create_job(job, in_filename, out_path.array, name);
		dstr_free(&out_path);
		return ok;
	}
	if (!create_job(job, in_filename, uri, name)) {
		obs_android_finish_replay_document(uri, false);
		bfree(uri);
		return false;
	}
	(*job)->pending_uri = uri;
	return true;
}
#endif

static inline void process_packet(AVPacket *pkt, AVStream *in_stream, AVStream *out_stream)
{
	pkt->pts = av_rescale_q_rnd(pkt->pts, in_stream->time_base, out_stream->time_base,
				    AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
	pkt->dts = av_rescale_q_rnd(pkt->dts, in_stream->time_base, out_stream->time_base,
				    AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
	pkt->duration = (int)av_rescale_q(pkt->duration, in_stream->time_base, out_stream->time_base);
	pkt->pos = -1;
}

static inline int process_packets(media_remux_job_t job, media_remux_progress_callback callback, void *data)
{
	AVPacket pkt;

	int ret, throttle = 0;
	for (;;) {
		ret = av_read_frame(job->ifmt_ctx, &pkt);
		if (ret < 0) {
			if (ret != AVERROR_EOF)
				blog(LOG_ERROR,
				     "media_remux: Error reading"
				     " packet: %s",
				     av_err2str(ret));
			break;
		}

		if (callback != NULL && throttle++ > 10) {
			float progress = (pkt.pos >= 0 && job->in_size > 0) ? pkt.pos / (float)job->in_size * 100.f : 0.f;
			if (!callback(data, progress)) {
				av_packet_unref(&pkt);
				return AVERROR_EXIT;
			}
			throttle = 0;
		}

		process_packet(&pkt, job->ifmt_ctx->streams[pkt.stream_index],
			       job->ofmt_ctx->streams[pkt.stream_index]);

		ret = av_interleaved_write_frame(job->ofmt_ctx, &pkt);
		av_packet_unref(&pkt);

		if (ret < 0) {
			blog(LOG_ERROR, "media_remux: Error muxing packet: %s", av_err2str(ret));

			/* Treat "Invalid data found when processing input" and
			 * "Invalid argument" as non-fatal */
			if (ret == AVERROR_INVALIDDATA || ret == -EINVAL)
				continue;

			break;
		}
	}

	return ret;
}

bool media_remux_job_process(media_remux_job_t job, media_remux_progress_callback callback, void *data)
{
	int ret;
	bool success = false;

	if (!job || (callback != NULL && !callback(data, 0.f)))
		return false;

	ret = avformat_write_header(job->ofmt_ctx, NULL);
	if (ret < 0) {
		blog(LOG_ERROR, "media_remux: Error opening output file: %s", av_err2str(ret));
		return success;
	}

	ret = process_packets(job, callback, data);
	success = ret >= 0 || ret == AVERROR_EOF;

	ret = av_write_trailer(job->ofmt_ctx);
	if (ret < 0) {
		blog(LOG_ERROR, "media_remux: av_write_trailer: %s", av_err2str(ret));
		success = false;
	}

	if (!(job->ofmt_ctx->oformat->flags & AVFMT_NOFILE) && avio_closep(&job->ofmt_ctx->pb) < 0)
		success = false;

#ifdef __ANDROID__
	if (job->pending_uri) {
		if (!obs_android_finish_replay_document(job->pending_uri, success))
			success = false;
		bfree(job->pending_uri);
		job->pending_uri = NULL;
	}
#endif

	if (callback != NULL)
		callback(data, 100.f);

	return success;
}

void media_remux_job_destroy(media_remux_job_t job)
{
	if (!job)
		return;

	avformat_close_input(&job->ifmt_ctx);

	if (job->ofmt_ctx && !(job->ofmt_ctx->oformat->flags & AVFMT_NOFILE))
		avio_close(job->ofmt_ctx->pb);

	avformat_free_context(job->ofmt_ctx);
#ifdef __ANDROID__
	if (job->pending_uri) {
		obs_android_finish_replay_document(job->pending_uri, false);
		bfree(job->pending_uri);
	}
#endif

	bfree(job);
}
