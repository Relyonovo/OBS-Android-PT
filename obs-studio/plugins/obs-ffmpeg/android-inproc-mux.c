/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "android-inproc-mux.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <obs-android.h>
#include <util/bmem.h>
#include <util/dstr.h>
#include <util/platform.h>
#include <util/threading.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/dict.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/mathematics.h>
#include <libavutil/mem.h>

#define INPROC_AVIO_BUFFER_SIZE (64 * 1024)
#define INPROC_MAX_QUEUE_BYTES (48ULL * 1024ULL * 1024ULL)
#define INPROC_ENQUEUE_TIMEOUT_MS 200
#define INPROC_JOIN_TIMEOUT_FAILED_MS 150
#define INPROC_JOIN_TIMEOUT_NORMAL_MS 5000

#define mux_log(mux, level, fmt, ...) \
	blog(level, "[android-inproc-mux: '%s'] " fmt, (mux)->output_name.array ? (mux)->output_name.array : "", ##__VA_ARGS__)

enum mux_item_kind {
	ITEM_HEADER = 0,
	ITEM_PACKET = 1,
	ITEM_CHANGE_FILE = 2,
};

struct mux_queue_item {
	struct mux_queue_item *next;
	enum mux_item_kind kind;
	struct ffm_packet_info info;
	int32_t timebase_den;
	uint8_t *data;
	size_t data_size;
	char *new_path;
	bool owns_document;
};

struct stored_video_params {
	struct dstr codec;
	int bitrate;
	int width;
	int height;
	int color_primaries;
	int color_trc;
	int colorspace;
	int color_range;
	int chroma_sample_location;
	int max_luminance;
	int fps_num;
	int fps_den;
	int codec_tag;
};

struct stored_audio_params {
	struct dstr codec;
	struct dstr name;
	int bitrate;
	int sample_rate;
	int frame_size;
	int initial_padding;
	int channels;
};

struct header_buf {
	uint8_t *data;
	size_t size;
	bool received;
};

struct android_inproc_mux {
	struct dstr output_name;
	struct dstr extension;
	struct dstr muxer_settings;
	struct dstr tls_ca_file;
	struct dstr tls_verify_opt;
	int (*orig_io_open)(AVFormatContext *s, AVIOContext **pb, const char *url, int flags, AVDictionary **options);
	bool has_video;
	struct stored_video_params video;
	int num_audio_tracks;
	struct stored_audio_params audio[MAX_AUDIO_MIXES];

	/* Current open file state (owned by I/O thread once started) */
	struct dstr current_path;
	struct dstr printable_path;
	bool is_network;
	bool uses_avio_open;
	bool current_owns_document;
	int fd;
	bool seekable;
	int last_io_errno;

	AVFormatContext *oc;
	AVStream *video_stream;
	AVRational video_codec_tb;
	AVStream *audio_streams[MAX_AUDIO_MIXES];
	AVRational audio_codec_tb[MAX_AUDIO_MIXES];
	int num_audio_streams;
	AVPacket *avpkt;

	struct header_buf video_header;
	struct header_buf audio_headers[MAX_AUDIO_MIXES];
	bool header_written;

	/* Bounded packet queue */
	pthread_mutex_t queue_mutex;
	pthread_cond_t queue_cond;
	pthread_cond_t space_cond;
	pthread_cond_t exit_cond;
	struct mux_queue_item *queue_head;
	struct mux_queue_item *queue_tail;
	struct android_mux_file_change *change_head, *change_tail;
	size_t queued_bytes;
	bool stop_requested;
	volatile bool abort_requested;
	bool thread_started;
	bool io_thread_exited;
	bool detached_cleanup;
	pthread_t io_thread;

	/* Error state */
	pthread_mutex_t err_mutex;
	volatile bool failed;
	int err_code;
	char err_msg[512];
};

static bool is_content_uri(const char *path)
{
	return path && (strncmp(path, "content://", 10) == 0 || strncmp(path, "file://", 7) == 0);
}

static bool android_ffmpeg_is_tls_url(const char *url)
{
	if (!url)
		return false;
	return astrcmpi_n(url, "https://", 8) == 0 || astrcmpi_n(url, "tls://", 6) == 0 ||
	       astrcmpi_n(url, "rtmps://", 8) == 0;
}

static bool append_pem_certs_from_file(const char *filepath, FILE *out, int *cert_count)
{
	FILE *in = fopen(filepath, "rb");
	if (!in)
		return false;

	char line[512];
	bool in_cert = false;
	bool wrote_any = false;
	while (fgets(line, sizeof(line), in)) {
		if (!in_cert) {
			if (strstr(line, "-----BEGIN CERTIFICATE-----")) {
				in_cert = true;
				fputs(line, out);
				wrote_any = true;
			}
		} else {
			fputs(line, out);
			if (strstr(line, "-----END CERTIFICATE-----")) {
				size_t len = strlen(line);
				if (len == 0 || line[len - 1] != '\n')
					fputc('\n', out);
				in_cert = false;
				(*cert_count)++;
			}
		}
	}

	fclose(in);
	return wrote_any;
}

const char *android_ffmpeg_get_ca_bundle_path(void)
{
	static pthread_mutex_t ca_mutex = PTHREAD_MUTEX_INITIALIZER;
	static bool ca_built = false;
	static char ca_path[512] = {0};

	pthread_mutex_lock(&ca_mutex);
	if (ca_built) {
		const char *res = ca_path[0] ? ca_path : NULL;
		pthread_mutex_unlock(&ca_mutex);
		return res;
	}

	const char *ca_dirs[] = {
		"/apex/com.android.conscrypt/cacerts",
		"/system/etc/security/cacerts",
	};

	char base_dir[448] = {0};
	if (os_get_config_path(base_dir, sizeof(base_dir), "obs-studio") <= 0 || !base_dir[0]) {
		const char *tmp = getenv("TMPDIR");
		snprintf(base_dir, sizeof(base_dir), "%s", (tmp && *tmp) ? tmp : "/data/local/tmp");
	}
	os_mkdirs(base_dir);

	char final_path[512];
	char tmp_path[528];
	snprintf(final_path, sizeof(final_path), "%s/android-system-cacerts.pem", base_dir);
	snprintf(tmp_path, sizeof(tmp_path), "%s/android-system-cacerts.pem.tmp.%ld", base_dir, (long)getpid());

	int total_certs = 0;
	const char *used_dir = NULL;
	FILE *out = fopen(tmp_path, "wb");
	if (out) {
		chmod(tmp_path, 0600);
		for (size_t i = 0; i < sizeof(ca_dirs) / sizeof(ca_dirs[0]); i++) {
			DIR *dir = opendir(ca_dirs[i]);
			if (!dir)
				continue;

			struct dirent *ent;
			char file_path[512];
			while ((ent = readdir(dir)) != NULL) {
				if (ent->d_name[0] == '.')
					continue;
				snprintf(file_path, sizeof(file_path), "%s/%s", ca_dirs[i], ent->d_name);
				struct stat st;
				if (stat(file_path, &st) == 0 && S_ISREG(st.st_mode))
					append_pem_certs_from_file(file_path, out, &total_certs);
			}
			closedir(dir);

			if (total_certs > 0) {
				used_dir = ca_dirs[i];
				break;
			}
		}
		fclose(out);

		if (total_certs > 0 && rename(tmp_path, final_path) == 0) {
			snprintf(ca_path, sizeof(ca_path), "%s", final_path);
			blog(LOG_INFO, "[android-inproc-mux] Built Android system CA bundle (%d certs) from '%s'",
			     total_certs, used_dir ? used_dir : "");
		} else {
			unlink(tmp_path);
			blog(LOG_WARNING, "[android-inproc-mux] Failed to build Android system CA bundle (certs=%d)",
			     total_certs);
		}
	} else {
		blog(LOG_WARNING, "[android-inproc-mux] Could not create temp CA bundle '%s': %s", tmp_path,
		     strerror(errno));
	}

	ca_built = true;
	const char *res = ca_path[0] ? ca_path : NULL;
	pthread_mutex_unlock(&ca_mutex);
	return res;
}

void android_ffmpeg_apply_tls_opts(const char *url, AVDictionary **options, const char *explicit_ca,
				   const char *explicit_verify)
{
	if (!options || !android_ffmpeg_is_tls_url(url))
		return;

	if (!av_dict_get(*options, "ca_file", NULL, 0) && !av_dict_get(*options, "cafile", NULL, 0)) {
		const char *ca = (explicit_ca && *explicit_ca) ? explicit_ca : android_ffmpeg_get_ca_bundle_path();
		if (ca && *ca)
			av_dict_set(options, "ca_file", ca, 0);
	}
	if (explicit_verify && *explicit_verify && !av_dict_get(*options, "tls_verify", NULL, 0))
		av_dict_set(options, "tls_verify", explicit_verify, 0);
}

static const char *log_path(const struct android_inproc_mux *mux)
{
	if (!dstr_is_empty(&mux->printable_path))
		return mux->printable_path.array;
	if (!dstr_is_empty(&mux->current_path))
		return mux->current_path.array;
	return "";
}

static int android_inproc_io_open(AVFormatContext *s, AVIOContext **pb, const char *url, int flags,
				  AVDictionary **options)
{
	struct android_inproc_mux *mux = s ? (struct android_inproc_mux *)s->opaque : NULL;
	AVDictionary *local_opts = NULL;
	AVDictionary **opts_ptr = options ? options : &local_opts;

	/* The Android FFmpeg build checks the response once the PUT body is complete. */
	if (mux && mux->is_network && (astrcmpi_n(url, "http://", 7) == 0 ||
				      astrcmpi_n(url, "https://", 8) == 0))
		av_dict_set(opts_ptr, "verify_upload", "1", 0);
	android_ffmpeg_apply_tls_opts(url, opts_ptr, mux ? mux->tls_ca_file.array : NULL,
				      mux ? mux->tls_verify_opt.array : NULL);

	int ret;
	if (mux && mux->orig_io_open)
		ret = mux->orig_io_open(s, pb, url, flags, opts_ptr);
	else
		ret = avio_open2(pb, url, flags, s ? &s->interrupt_callback : NULL, opts_ptr);

	if (local_opts)
		av_dict_free(&local_opts);

	if (ret < 0 && mux) {
		mux_log(mux, LOG_WARNING, "io_open failed for '%s': %s", log_path(mux), av_err2str(ret));
	}
	return ret;
}

static int android_inproc_interrupt_cb(void *opaque)
{
	struct android_inproc_mux *mux = opaque;
	return os_atomic_load_bool(&mux->abort_requested) ? 1 : 0;
}

static void record_error(struct android_inproc_mux *mux, int code, const char *fmt, ...)
{
	va_list args;
	char buf[512];

	va_start(args, fmt);
	vsnprintf(buf, sizeof(buf), fmt, args);
	va_end(args);

	pthread_mutex_lock(&mux->err_mutex);
	if (!mux->failed) {
		mux->err_code = code;
		snprintf(mux->err_msg, sizeof(mux->err_msg), "%s", buf);
		os_atomic_set_bool(&mux->failed, true);
	}
	pthread_mutex_unlock(&mux->err_mutex);

	mux_log(mux, LOG_WARNING, "%s", buf);

	/* Wake any producer waiting for queue space */
	pthread_mutex_lock(&mux->queue_mutex);
	pthread_cond_broadcast(&mux->space_cond);
	pthread_mutex_unlock(&mux->queue_mutex);
}

static int errno_to_ffm_code(int err)
{
	if (err == ENOSPC || err == EDQUOT)
		return FFM_NO_SPACE;
	return FFM_ERROR;
}

static int averr_to_ffm_code(int averr, int last_io_errno)
{
	if (last_io_errno == ENOSPC || last_io_errno == EDQUOT)
		return FFM_NO_SPACE;
	if (averr == AVERROR(ENOSPC) || averr == AVERROR(EDQUOT))
		return FFM_NO_SPACE;
	if (averr == AVERROR(EINVAL))
		return FFM_UNSUPPORTED;
	return FFM_ERROR;
}

static int android_avio_write(void *opaque, const uint8_t *buf, int buf_size)
{
	struct android_inproc_mux *mux = opaque;
	if (mux->fd < 0 || buf_size < 0)
		return AVERROR(EIO);

	const uint8_t *p = buf;
	size_t remaining = (size_t)buf_size;

	while (remaining > 0) {
		ssize_t written = write(mux->fd, p, remaining);
		if (written < 0) {
			if (errno == EINTR)
				continue;
			mux->last_io_errno = errno;
			return AVERROR(errno);
		}
		if (written == 0) {
			mux->last_io_errno = EIO;
			return AVERROR(EIO);
		}
		p += written;
		remaining -= (size_t)written;
	}

	return buf_size;
}

static int64_t android_avio_seek(void *opaque, int64_t offset, int whence)
{
	struct android_inproc_mux *mux = opaque;
	if (mux->fd < 0)
		return AVERROR(EIO);

	if (whence == AVSEEK_SIZE) {
		struct stat st;
		if (fstat(mux->fd, &st) == 0)
			return (int64_t)st.st_size;
		return AVERROR(errno);
	}

	int sys_whence = whence & ~AVSEEK_FORCE;
	off_t res = lseek(mux->fd, (off_t)offset, sys_whence);
	if (res < 0) {
		mux->last_io_errno = errno;
		return AVERROR(errno);
	}

	return (int64_t)res;
}

static const AVOutputFormat *resolve_output_format(const char *path, const char *ext)
{
	const AVOutputFormat *fmt = NULL;

	/* For ordinary filesystem paths (e.g. Auto-Remux rewriting .mp4 -> .mkv),
	 * prefer the actual filename extension first; use explicit ext for
	 * extensionless content:// URIs or fallback. */
	if (path && *path && !is_content_uri(path)) {
		fmt = av_guess_format(NULL, path, NULL);
	}

	if (!fmt && ext && *ext) {
		char synthetic[64];
		snprintf(synthetic, sizeof(synthetic), "output.%s", ext);
		fmt = av_guess_format(NULL, synthetic, NULL);
		if (!fmt)
			fmt = av_guess_format(ext, NULL, NULL);
	}

	return fmt;
}

static int open_fd_for_path(const char *path, bool *seekable_out, int *errno_out)
{
	int fd = -1;
	*seekable_out = false;
	if (errno_out)
		*errno_out = 0;

	if (is_content_uri(path)) {
		fd = obs_android_storage_open(path, "wb");
		if (fd < 0) {
			if (errno_out)
				*errno_out = EACCES;
			return -1;
		}
	} else {
		fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
		if (fd < 0) {
			if (errno_out)
				*errno_out = errno;
			return -1;
		}
	}

	*seekable_out = (lseek(fd, 0, SEEK_CUR) >= 0);
	return fd;
}

static void free_headers(struct android_inproc_mux *mux)
{
	bfree(mux->video_header.data);
	mux->video_header.data = NULL;
	mux->video_header.size = 0;
	mux->video_header.received = false;

	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		bfree(mux->audio_headers[i].data);
		mux->audio_headers[i].data = NULL;
		mux->audio_headers[i].size = 0;
		mux->audio_headers[i].received = false;
	}
}

static bool close_current_file(struct android_inproc_mux *mux, bool allow_publish)
{
	bool ok = allow_publish && mux->header_written && !os_atomic_load_bool(&mux->failed);

	if (mux->oc) {
		if (ok) {
			int ret = av_write_trailer(mux->oc);
			if (ret < 0) {
				ok = false;
				record_error(mux, averr_to_ffm_code(ret, mux->last_io_errno),
					     "av_write_trailer failed for '%s': %s",
					     log_path(mux), av_err2str(ret));
			}
		}

		if (mux->oc->pb) {
			if (mux->uses_avio_open) {
				avio_closep(&mux->oc->pb);
				mux->uses_avio_open = false;
			} else {
				if (ok) {
					avio_flush(mux->oc->pb);
					if (mux->oc->pb->error < 0) {
						ok = false;
						int pb_err = mux->oc->pb->error;
						record_error(mux, averr_to_ffm_code(pb_err, mux->last_io_errno),
							     "avio_flush failed for '%s': %s",
							     log_path(mux), av_err2str(pb_err));
					}
				}
				av_freep(&mux->oc->pb->buffer);
				avio_context_free(&mux->oc->pb);
			}
		}

		avformat_free_context(mux->oc);
		mux->oc = NULL;
	}

	mux->video_stream = NULL;
	for (int i = 0; i < MAX_AUDIO_MIXES; i++)
		mux->audio_streams[i] = NULL;
	mux->num_audio_streams = 0;
	mux->header_written = false;

	if (mux->fd >= 0) {
		if (close(mux->fd) < 0) {
			int err = errno;
			ok = false;
			record_error(mux, errno_to_ffm_code(err),
				     "close() failed for '%s': %s",
				     mux->current_path.array ? mux->current_path.array : "",
				     strerror(err));
		}
		mux->fd = -1;
	}

	if (mux->current_owns_document && !dstr_is_empty(&mux->current_path)) {
		if (!obs_android_finish_replay_document(mux->current_path.array, ok)) {
			if (ok) {
				record_error(mux, FFM_ERROR,
					     "Recording finished but MediaStore publish failed (pending URI retained: %s)",
					     mux->current_path.array);
			} else {
				mux_log(mux, LOG_WARNING, "Could not discard recording document '%s'",
					mux->current_path.array);
			}
		} else {
			mux->current_owns_document = false;
		}
	}
	return ok && !os_atomic_load_bool(&mux->failed);
}

static uint8_t *alloc_extradata(const uint8_t *src, size_t size)
{
	if (!src || size == 0)
		return NULL;
	uint8_t *dst = av_mallocz(size + AV_INPUT_BUFFER_PADDING_SIZE);
	if (dst)
		memcpy(dst, src, size);
	return dst;
}

static bool create_video_stream(struct android_inproc_mux *mux)
{
	const char *name = mux->video.codec.array;
	const AVCodecDescriptor *desc = avcodec_descriptor_get_by_name(name);
	if (!desc) {
		record_error(mux, FFM_UNSUPPORTED, "Couldn't find video codec descriptor '%s'",
			     name ? name : "(null)");
		return false;
	}

	AVStream *stream = avformat_new_stream(mux->oc, NULL);
	if (!stream) {
		record_error(mux, FFM_ERROR, "Couldn't create video stream for '%s'", name);
		return false;
	}
	stream->id = (int)mux->oc->nb_streams - 1;

	AVCodecParameters *par = stream->codecpar;
	par->codec_type = desc->type;
	par->codec_id = desc->id;
	par->codec_tag = (uint32_t)mux->video.codec_tag;
	par->bit_rate = (int64_t)mux->video.bitrate * 1000;
	par->width = mux->video.width;
	par->height = mux->video.height;
	par->color_primaries = (enum AVColorPrimaries)mux->video.color_primaries;
	par->color_trc = (enum AVColorTransferCharacteristic)mux->video.color_trc;
	par->color_space = (enum AVColorSpace)mux->video.colorspace;
	par->color_range = (enum AVColorRange)mux->video.color_range;
	par->chroma_location = (enum AVChromaLocation)mux->video.chroma_sample_location;

	if (mux->video_header.size > 0) {
		par->extradata = alloc_extradata(mux->video_header.data, mux->video_header.size);
		if (!par->extradata) {
			record_error(mux, FFM_ERROR, "Out of memory allocating video extradata");
			return false;
		}
		par->extradata_size = (int)mux->video_header.size;
	}

	AVRational tb = {mux->video.fps_den > 0 ? mux->video.fps_den : 1,
			 mux->video.fps_num > 0 ? mux->video.fps_num : 30};
	mux->video_codec_tb = tb;
	stream->time_base = tb;
	stream->avg_frame_rate = av_inv_q(tb);

	const int max_lum = mux->video.max_luminance;
	if (max_lum > 0) {
		size_t content_size = 0;
		AVContentLightMetadata *content = av_content_light_metadata_alloc(&content_size);
		if (content) {
			content->MaxCLL = (unsigned)max_lum;
			content->MaxFALL = (unsigned)max_lum;
			av_packet_side_data_add(&par->coded_side_data, &par->nb_coded_side_data,
						AV_PKT_DATA_CONTENT_LIGHT_LEVEL,
						(uint8_t *)content, content_size, 0);
		}

		AVMasteringDisplayMetadata *mastering = av_mastering_display_metadata_alloc();
		if (mastering) {
			mastering->display_primaries[0][0] = av_make_q(17, 25);
			mastering->display_primaries[0][1] = av_make_q(8, 25);
			mastering->display_primaries[1][0] = av_make_q(53, 200);
			mastering->display_primaries[1][1] = av_make_q(69, 100);
			mastering->display_primaries[2][0] = av_make_q(3, 20);
			mastering->display_primaries[2][1] = av_make_q(3, 50);
			mastering->white_point[0] = av_make_q(3127, 10000);
			mastering->white_point[1] = av_make_q(329, 1000);
			mastering->min_luminance = av_make_q(0, 1);
			mastering->max_luminance = av_make_q(max_lum, 1);
			mastering->has_primaries = 1;
			mastering->has_luminance = 1;
			av_packet_side_data_add(&par->coded_side_data, &par->nb_coded_side_data,
						AV_PKT_DATA_MASTERING_DISPLAY_METADATA,
						(uint8_t *)mastering, sizeof(*mastering), 0);
		}
	}

	mux->video_stream = stream;
	return true;
}

static bool create_audio_stream(struct android_inproc_mux *mux, int idx)
{
	const struct stored_audio_params *ap = &mux->audio[idx];
	const char *name = ap->codec.array;
	const AVCodecDescriptor *desc = avcodec_descriptor_get_by_name(name);
	if (!desc) {
		record_error(mux, FFM_UNSUPPORTED, "Couldn't find audio codec descriptor '%s'",
			     name ? name : "(null)");
		return false;
	}

	AVStream *stream = avformat_new_stream(mux->oc, NULL);
	if (!stream) {
		record_error(mux, FFM_ERROR, "Couldn't create audio stream %d for '%s'", idx, name);
		return false;
	}
	stream->id = (int)mux->oc->nb_streams - 1;

	if (!dstr_is_empty(&ap->name))
		av_dict_set(&stream->metadata, "title", ap->name.array, 0);

	int sr = ap->sample_rate > 0 ? ap->sample_rate : 48000;
	AVRational tb = {1, sr};
	stream->time_base = tb;
	mux->audio_codec_tb[idx] = tb;

	AVCodecParameters *par = stream->codecpar;
	par->codec_type = desc->type;
	par->codec_id = desc->id;
	if (!(desc->props & AV_CODEC_PROP_LOSSLESS))
		par->bit_rate = (int64_t)ap->bitrate * 1000;
	par->sample_rate = sr;

	const AVCodec *enc = avcodec_find_encoder(desc->id);
	if (!enc || !(enc->capabilities & AV_CODEC_CAP_VARIABLE_FRAME_SIZE))
		par->frame_size = ap->frame_size;

	av_channel_layout_default(&par->ch_layout, ap->channels);
	if (ap->channels == 5)
		par->ch_layout = (AVChannelLayout)AV_CHANNEL_LAYOUT_4POINT1;

	par->initial_padding = ap->initial_padding;

	if (mux->audio_headers[idx].size > 0) {
		par->extradata = alloc_extradata(mux->audio_headers[idx].data, mux->audio_headers[idx].size);
		if (!par->extradata) {
			record_error(mux, FFM_ERROR, "Out of memory allocating audio extradata");
			return false;
		}
		par->extradata_size = (int)mux->audio_headers[idx].size;
	}

	mux->audio_streams[idx] = stream;
	mux->num_audio_streams++;
	return true;
}

static bool init_avformat_and_write_header(struct android_inproc_mux *mux)
{
	const AVOutputFormat *fmt = resolve_output_format(mux->current_path.array, mux->extension.array);
	if (!fmt) {
		record_error(mux, FFM_UNSUPPORTED, "Couldn't find muxer for '%s' (ext '%s')",
			     mux->current_path.array ? mux->current_path.array : "",
			     mux->extension.array ? mux->extension.array : "");
		return false;
	}

	int ret = avformat_alloc_output_context2(&mux->oc, fmt, NULL, mux->current_path.array);
	if (ret < 0 || !mux->oc) {
		record_error(mux, FFM_ERROR, "avformat_alloc_output_context2 failed: %s", av_err2str(ret));
		return false;
	}
	mux->oc->interrupt_callback.callback = android_inproc_interrupt_cb;
	mux->oc->interrupt_callback.opaque = mux;
	mux->orig_io_open = mux->oc->io_open;
	mux->oc->opaque = mux;
	mux->oc->io_open = android_inproc_io_open;

	if (mux->has_video) {
		if (!create_video_stream(mux))
			return false;
	}

	for (int i = 0; i < mux->num_audio_tracks; i++) {
		if (!create_audio_stream(mux, i))
			return false;
	}

	if (!mux->video_stream && mux->num_audio_streams == 0) {
		record_error(mux, FFM_ERROR, "No valid video or audio streams to mux");
		return false;
	}

	AVDictionary *dict = NULL;
	if (!dstr_is_empty(&mux->muxer_settings)) {
		ret = av_dict_parse_string(&dict, mux->muxer_settings.array, "=", " ", 0);
		if (ret < 0) {
			mux_log(mux, LOG_WARNING, "Failed to parse muxer settings: %s", av_err2str(ret));
			av_dict_free(&dict);
		}
	}

	if (!mux->is_network && strcmp(fmt->name, "hls") == 0) {
		av_dict_set(&dict, "hls_playlist_type", "vod", AV_DICT_DONT_OVERWRITE);
		av_dict_set(&dict, "hls_flags", "temp_file", AV_DICT_DONT_OVERWRITE);
	}

	if (dict) {
		AVDictionaryEntry *ca_ent = av_dict_get(dict, "ca_file", NULL, 0);
		if (!ca_ent)
			ca_ent = av_dict_get(dict, "cafile", NULL, 0);
		if (ca_ent && ca_ent->value && *ca_ent->value && dstr_is_empty(&mux->tls_ca_file))
			dstr_copy(&mux->tls_ca_file, ca_ent->value);

		AVDictionaryEntry *ver_ent = av_dict_get(dict, "tls_verify", NULL, 0);
		if (ver_ent && ver_ent->value && *ver_ent->value && dstr_is_empty(&mux->tls_verify_opt))
			dstr_copy(&mux->tls_verify_opt, ver_ent->value);

		if ((fmt->flags & AVFMT_NOFILE) != 0) {
			av_dict_set(&dict, "ca_file", NULL, 0);
			av_dict_set(&dict, "cafile", NULL, 0);
			av_dict_set(&dict, "tls_verify", NULL, 0);
		}
	}

	if ((fmt->flags & AVFMT_NOFILE) == 0) {
		if (mux->is_network) {
			android_ffmpeg_apply_tls_opts(mux->current_path.array, &dict, mux->tls_ca_file.array,
						      mux->tls_verify_opt.array);
			ret = avio_open2(&mux->oc->pb, mux->current_path.array, AVIO_FLAG_WRITE,
					 &mux->oc->interrupt_callback, &dict);
			if (ret < 0) {
				av_dict_free(&dict);
				record_error(mux, averr_to_ffm_code(ret, 0),
					     "avio_open2 failed for '%s': %s",
					     log_path(mux), av_err2str(ret));
				return false;
			}
			mux->uses_avio_open = true;
		} else {
			unsigned char *avio_buf = av_malloc(INPROC_AVIO_BUFFER_SIZE);
			if (!avio_buf) {
				av_dict_free(&dict);
				record_error(mux, FFM_ERROR, "Out of memory allocating AVIO buffer");
				return false;
			}

			mux->oc->pb = avio_alloc_context(avio_buf, INPROC_AVIO_BUFFER_SIZE, 1, mux, NULL,
							 android_avio_write,
							 mux->seekable ? android_avio_seek : NULL);
			if (!mux->oc->pb) {
				av_free(avio_buf);
				av_dict_free(&dict);
				record_error(mux, FFM_ERROR, "avio_alloc_context failed");
				return false;
			}
			mux->oc->pb->seekable = mux->seekable ? AVIO_SEEKABLE_NORMAL : 0;
		}
	}

	mux->last_io_errno = 0;
	ret = avformat_write_header(mux->oc, &dict);
	av_dict_free(&dict);

	if (ret < 0) {
		record_error(mux, averr_to_ffm_code(ret, mux->last_io_errno),
			     "avformat_write_header failed for '%s': %s",
			     log_path(mux), av_err2str(ret));
		return false;
	}

	mux->header_written = true;
	mux_log(mux, LOG_INFO, "Muxer '%s' header written (network=%d, seekable=%d, video=%d, audio=%d)",
		fmt->name ? fmt->name : "unknown", mux->is_network ? 1 : 0, mux->seekable ? 1 : 0,
		mux->video_stream ? 1 : 0, mux->num_audio_streams);
	return true;
}

static bool all_headers_received(const struct android_inproc_mux *mux)
{
	if (mux->has_video && !mux->video_header.received)
		return false;
	for (int i = 0; i < mux->num_audio_tracks; i++) {
		if (!mux->audio_headers[i].received)
			return false;
	}
	return true;
}

static void handle_header_item(struct android_inproc_mux *mux, struct mux_queue_item *item)
{
	struct header_buf *dst = NULL;
	if (item->info.type == FFM_PACKET_VIDEO) {
		dst = &mux->video_header;
	} else if (item->info.type == FFM_PACKET_AUDIO && (int)item->info.index < mux->num_audio_tracks) {
		dst = &mux->audio_headers[item->info.index];
	}

	if (!dst)
		return;

	bfree(dst->data);
	dst->data = item->data;
	dst->size = item->data_size;
	dst->received = true;
	item->data = NULL; /* ownership transferred */
	item->data_size = 0;

	if (!mux->header_written && all_headers_received(mux)) {
		init_avformat_and_write_header(mux);
	}
}

static void handle_packet_item(struct android_inproc_mux *mux, struct mux_queue_item *item)
{
	if (!mux->header_written) {
		if (!init_avformat_and_write_header(mux))
			return;
	}

	AVStream *stream = NULL;
	AVRational src_tb = {1, 1};
	bool divide_by_num = false;

	if (item->info.type == FFM_PACKET_VIDEO) {
		stream = mux->video_stream;
		if (item->timebase_den > 0) {
			src_tb = (AVRational){1, item->timebase_den};
		} else {
			src_tb = mux->video_codec_tb;
			divide_by_num = true;
		}
	} else if (item->info.type == FFM_PACKET_AUDIO && (int)item->info.index < mux->num_audio_streams) {
		stream = mux->audio_streams[item->info.index];
		if (item->timebase_den > 0) {
			src_tb = (AVRational){1, item->timebase_den};
		} else {
			src_tb = mux->audio_codec_tb[item->info.index];
			divide_by_num = true;
		}
	}

	if (!stream)
		return;

	av_packet_unref(mux->avpkt);
	int ret = av_new_packet(mux->avpkt, (int)item->data_size);
	if (ret < 0) {
		record_error(mux, FFM_ERROR, "av_new_packet(%zu) failed: %s",
			     item->data_size, av_err2str(ret));
		return;
	}

	if (item->data_size > 0 && item->data)
		memcpy(mux->avpkt->data, item->data, item->data_size);

	int64_t pts_in = divide_by_num ? (item->info.pts / src_tb.num) : item->info.pts;
	int64_t dts_in = divide_by_num ? (item->info.dts / src_tb.num) : item->info.dts;

	mux->avpkt->stream_index = stream->index;
	mux->avpkt->pts = av_rescale_q_rnd(pts_in, src_tb, stream->time_base,
					   AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
	mux->avpkt->dts = av_rescale_q_rnd(dts_in, src_tb, stream->time_base,
					   AV_ROUND_NEAR_INF | AV_ROUND_PASS_MINMAX);
	if (item->info.keyframe)
		mux->avpkt->flags |= AV_PKT_FLAG_KEY;

	mux->last_io_errno = 0;
	ret = av_interleaved_write_frame(mux->oc, mux->avpkt);
	if (!mux->is_network && (ret == AVERROR_INVALIDDATA || ret == AVERROR(EINVAL))) {
		mux_log(mux, LOG_WARNING, "Ignoring non-fatal packet error: %s", av_err2str(ret));
		return;
	}
	if (ret < 0) {
		record_error(mux, averr_to_ffm_code(ret, mux->last_io_errno),
			     "av_interleaved_write_frame failed: %s", av_err2str(ret));
	}
}

static void handle_change_file_item(struct android_inproc_mux *mux, struct mux_queue_item *item)
{
	const bool published = close_current_file(mux, true);
	free_headers(mux);

	if (os_atomic_load_bool(&mux->failed) || os_atomic_load_bool(&mux->abort_requested))
		return; /* item->owns_document stays true; free_queue_item() discards the unused doc */

	/* The output thread delivers notifications after publication. The I/O worker
	 * may outlive the output when storage stalls. */
	if (published) {
		struct android_mux_file_change *change = bzalloc(sizeof(*change));
		change->completed_path = bstrdup(mux->current_path.array);
		change->next_path = bstrdup(item->new_path);
		pthread_mutex_lock(&mux->queue_mutex);
		if (mux->change_tail)
			mux->change_tail->next = change;
		else
			mux->change_head = change;
		mux->change_tail = change;
		pthread_mutex_unlock(&mux->queue_mutex);
	}

	dstr_copy(&mux->current_path, item->new_path);
	mux->current_owns_document = item->owns_document;
	item->owns_document = false; /* ownership transferred to mux */

	int open_err = 0;
	mux->fd = open_fd_for_path(mux->current_path.array, &mux->seekable, &open_err);
	if (mux->fd < 0) {
		record_error(mux, errno_to_ffm_code(open_err),
			     "Couldn't open next split file '%s': %s",
			     mux->current_path.array ? mux->current_path.array : "",
			     strerror(open_err));
		close_current_file(mux, false);
		return;
	}

}

static void free_queue_item(struct mux_queue_item *item)
{
	if (!item)
		return;
	if (item->kind == ITEM_CHANGE_FILE && item->owns_document && item->new_path && *item->new_path) {
		obs_android_finish_replay_document(item->new_path, false);
		item->owns_document = false;
	}
	bfree(item->data);
	bfree(item->new_path);
	bfree(item);
}

static void free_mux_struct(struct android_inproc_mux *mux);

static void *io_thread_main(void *arg)
{
	struct android_inproc_mux *mux = arg;
	os_set_thread_name("obs-android-inproc-mux");
	obs_ffmpeg_set_private_network_io(mux->is_network);

	for (;;) {
		pthread_mutex_lock(&mux->queue_mutex);
		while (!mux->queue_head && !mux->stop_requested) {
			pthread_cond_wait(&mux->queue_cond, &mux->queue_mutex);
		}

		struct mux_queue_item *item = mux->queue_head;
		if (!item) {
			/* stop_requested && queue empty */
			pthread_mutex_unlock(&mux->queue_mutex);
			break;
		}

		mux->queue_head = item->next;
		if (!mux->queue_head)
			mux->queue_tail = NULL;
		if (mux->queued_bytes >= item->data_size)
			mux->queued_bytes -= item->data_size;
		else
			mux->queued_bytes = 0;

		pthread_cond_signal(&mux->space_cond);
		pthread_mutex_unlock(&mux->queue_mutex);

		if (!os_atomic_load_bool(&mux->failed) && !os_atomic_load_bool(&mux->abort_requested)) {
			switch (item->kind) {
			case ITEM_HEADER:
				handle_header_item(mux, item);
				break;
			case ITEM_PACKET:
				handle_packet_item(mux, item);
				break;
			case ITEM_CHANGE_FILE:
				handle_change_file_item(mux, item);
				break;
			}
		}

		free_queue_item(item);
	}

	/* On force stop (abort_requested without prior I/O error), we skipped
	 * remaining queued packets above, but still finalize and publish the
	 * already-written file cleanly instead of deleting it. */
	close_current_file(mux, true);

	pthread_mutex_lock(&mux->queue_mutex);
	mux->io_thread_exited = true;
	bool self_free = mux->detached_cleanup;
	pthread_cond_broadcast(&mux->exit_cond);
	pthread_mutex_unlock(&mux->queue_mutex);

	if (self_free)
		free_mux_struct(mux);
	return NULL;
}

static bool enqueue_item(struct android_inproc_mux *mux, struct mux_queue_item *item)
{
	struct timespec deadline = {0};
	bool have_deadline = false;

	pthread_mutex_lock(&mux->queue_mutex);

	while (!mux->stop_requested && !os_atomic_load_bool(&mux->abort_requested) &&
	       !os_atomic_load_bool(&mux->failed) &&
	       mux->queued_bytes + item->data_size > INPROC_MAX_QUEUE_BYTES &&
	       mux->queue_head != NULL) {
		if (!have_deadline) {
			clock_gettime(CLOCK_MONOTONIC, &deadline);
			deadline.tv_nsec += (long)INPROC_ENQUEUE_TIMEOUT_MS * 1000000L;
			if (deadline.tv_nsec >= 1000000000L) {
				deadline.tv_sec += deadline.tv_nsec / 1000000000L;
				deadline.tv_nsec %= 1000000000L;
			}
			have_deadline = true;
		}
		int wret = pthread_cond_timedwait(&mux->space_cond, &mux->queue_mutex, &deadline);
		if (wret == ETIMEDOUT) {
			size_t qb = mux->queued_bytes;
			pthread_mutex_unlock(&mux->queue_mutex);
			record_error(mux, FFM_ERROR,
				     "Storage write stalled (muxer queue full at %zu bytes for %d ms)",
				     qb, INPROC_ENQUEUE_TIMEOUT_MS);
			free_queue_item(item);
			return false;
		}
	}

	if (mux->stop_requested || os_atomic_load_bool(&mux->abort_requested) ||
	    os_atomic_load_bool(&mux->failed)) {
		pthread_mutex_unlock(&mux->queue_mutex);
		free_queue_item(item);
		return false;
	}

	item->next = NULL;
	if (mux->queue_tail)
		mux->queue_tail->next = item;
	else
		mux->queue_head = item;
	mux->queue_tail = item;
	mux->queued_bytes += item->data_size;

	pthread_cond_signal(&mux->queue_cond);
	pthread_mutex_unlock(&mux->queue_mutex);
	return true;
}

static void free_mux_struct(struct android_inproc_mux *mux)
{
	if (!mux)
		return;

	free_headers(mux);
	if (mux->avpkt)
		av_packet_free(&mux->avpkt);

	struct mux_queue_item *it = mux->queue_head;
	while (it) {
		struct mux_queue_item *next = it->next;
		free_queue_item(it);
		it = next;
	}

	android_inproc_mux_free_file_changes(mux->change_head);
	dstr_free(&mux->output_name);
	dstr_free(&mux->extension);
	dstr_free(&mux->muxer_settings);
	dstr_free(&mux->tls_ca_file);
	dstr_free(&mux->tls_verify_opt);
	dstr_free(&mux->current_path);
	dstr_free(&mux->printable_path);
	dstr_free(&mux->video.codec);
	for (int i = 0; i < MAX_AUDIO_MIXES; i++) {
		dstr_free(&mux->audio[i].codec);
		dstr_free(&mux->audio[i].name);
	}

	pthread_cond_destroy(&mux->exit_cond);
	pthread_cond_destroy(&mux->space_cond);
	pthread_cond_destroy(&mux->queue_cond);
	pthread_mutex_destroy(&mux->queue_mutex);
	pthread_mutex_destroy(&mux->err_mutex);
	bfree(mux);
}

struct android_inproc_mux *android_inproc_mux_start(const struct android_inproc_mux_params *params,
						    char *err_buf, size_t err_buf_size, int *err_code)
{
	if (err_code)
		*err_code = FFM_ERROR;
	if (err_buf && err_buf_size)
		err_buf[0] = 0;

	if (!params || !params->path || !*params->path) {
		if (err_buf && err_buf_size)
			snprintf(err_buf, err_buf_size, "Empty output path");
		return NULL;
	}

	if (params->is_network)
		avformat_network_init();

	const AVOutputFormat *fmt = resolve_output_format(params->path, params->extension);
	if (!fmt) {
		if (params->owns_document)
			obs_android_finish_replay_document(params->path, false);
		if (err_code)
			*err_code = FFM_UNSUPPORTED;
		if (err_buf && err_buf_size)
			snprintf(err_buf, err_buf_size, "Unsupported output container format '%s'",
				 params->extension ? params->extension : (params->printable_path ? params->printable_path : params->path));
		return NULL;
	}

	bool seekable = false;
	int fd = -1;
	if (!params->is_network && (fmt->flags & AVFMT_NOFILE) == 0) {
		int open_err = 0;
		fd = open_fd_for_path(params->path, &seekable, &open_err);
		if (fd < 0) {
			if (params->owns_document)
				obs_android_finish_replay_document(params->path, false);
			if (err_code)
				*err_code = errno_to_ffm_code(open_err);
			if (err_buf && err_buf_size)
				snprintf(err_buf, err_buf_size, "Couldn't open '%s': %s",
					 params->printable_path ? params->printable_path : params->path,
					 strerror(open_err));
			return NULL;
		}
	}

	struct android_inproc_mux *mux = bzalloc(sizeof(*mux));
	mux->fd = fd;
	mux->seekable = seekable;
	mux->is_network = params->is_network;
	mux->current_owns_document = params->owns_document;

	pthread_mutex_init(&mux->queue_mutex, NULL);
	pthread_condattr_t cattr;
	pthread_condattr_init(&cattr);
	pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC);
	pthread_cond_init(&mux->queue_cond, &cattr);
	pthread_cond_init(&mux->space_cond, &cattr);
	pthread_cond_init(&mux->exit_cond, &cattr);
	pthread_condattr_destroy(&cattr);
	pthread_mutex_init(&mux->err_mutex, NULL);

	dstr_copy(&mux->output_name, params->output_name ? params->output_name : "");
	dstr_copy(&mux->current_path, params->path);
	dstr_copy(&mux->printable_path, params->printable_path ? params->printable_path : "");
	dstr_copy(&mux->extension, params->extension ? params->extension : "");
	dstr_copy(&mux->muxer_settings, params->muxer_settings ? params->muxer_settings : "");
	if (params->tls_ca_file && *params->tls_ca_file)
		dstr_copy(&mux->tls_ca_file, params->tls_ca_file);

	mux->has_video = params->has_video;
	if (params->has_video) {
		dstr_copy(&mux->video.codec, params->video.codec ? params->video.codec : "");
		mux->video.bitrate = params->video.bitrate;
		mux->video.width = params->video.width;
		mux->video.height = params->video.height;
		mux->video.color_primaries = params->video.color_primaries;
		mux->video.color_trc = params->video.color_trc;
		mux->video.colorspace = params->video.colorspace;
		mux->video.color_range = params->video.color_range;
		mux->video.chroma_sample_location = params->video.chroma_sample_location;
		mux->video.max_luminance = params->video.max_luminance;
		mux->video.fps_num = params->video.fps_num;
		mux->video.fps_den = params->video.fps_den;
		mux->video.codec_tag = params->video.codec_tag;
	}

	mux->num_audio_tracks = params->num_audio_tracks;
	if (mux->num_audio_tracks > MAX_AUDIO_MIXES)
		mux->num_audio_tracks = MAX_AUDIO_MIXES;
	for (int i = 0; i < mux->num_audio_tracks; i++) {
		dstr_copy(&mux->audio[i].codec, params->audio[i].codec ? params->audio[i].codec : "");
		dstr_copy(&mux->audio[i].name, params->audio[i].name ? params->audio[i].name : "");
		mux->audio[i].bitrate = params->audio[i].bitrate;
		mux->audio[i].sample_rate = params->audio[i].sample_rate;
		mux->audio[i].frame_size = params->audio[i].frame_size;
		mux->audio[i].initial_padding = params->audio[i].initial_padding;
		mux->audio[i].channels = params->audio[i].channels;
	}

	mux->avpkt = av_packet_alloc();
	if (!mux->avpkt) {
		if (mux->fd >= 0) {
			close(mux->fd);
			mux->fd = -1;
		}
		if (mux->current_owns_document && !dstr_is_empty(&mux->current_path)) {
			obs_android_finish_replay_document(mux->current_path.array, false);
			mux->current_owns_document = false;
		}
		free_mux_struct(mux);
		if (err_buf && err_buf_size)
			snprintf(err_buf, err_buf_size, "av_packet_alloc failed");
		return NULL;
	}

	if (pthread_create(&mux->io_thread, NULL, io_thread_main, mux) != 0) {
		if (mux->fd >= 0) {
			close(mux->fd);
			mux->fd = -1;
		}
		if (mux->current_owns_document && !dstr_is_empty(&mux->current_path)) {
			obs_android_finish_replay_document(mux->current_path.array, false);
			mux->current_owns_document = false;
		}
		free_mux_struct(mux);
		if (err_buf && err_buf_size)
			snprintf(err_buf, err_buf_size, "Failed to create muxer I/O thread");
		return NULL;
	}
	mux->thread_started = true;

	if (err_code)
		*err_code = FFM_SUCCESS;
	return mux;
}

bool android_inproc_mux_send_header(struct android_inproc_mux *mux, enum ffm_packet_type type,
				    uint32_t track_idx, const uint8_t *data, size_t size)
{
	if (!mux || os_atomic_load_bool(&mux->failed) || os_atomic_load_bool(&mux->abort_requested))
		return false;

	struct mux_queue_item *item = bzalloc(sizeof(*item));
	item->kind = ITEM_HEADER;
	item->info.type = type;
	item->info.index = track_idx;
	item->info.size = (uint32_t)size;
	if (size > 0 && data) {
		item->data = bmemdup(data, size);
		item->data_size = size;
	}

	return enqueue_item(mux, item);
}

bool android_inproc_mux_send_packet(struct android_inproc_mux *mux, const struct ffm_packet_info *info,
				    int32_t timebase_den, const uint8_t *data)
{
	if (!mux || !info || os_atomic_load_bool(&mux->failed) || os_atomic_load_bool(&mux->abort_requested))
		return false;

	struct mux_queue_item *item = bzalloc(sizeof(*item));
	item->kind = ITEM_PACKET;
	item->info = *info;
	item->timebase_den = timebase_den;
	if (info->size > 0 && data) {
		item->data = bmemdup(data, info->size);
		item->data_size = info->size;
	}

	return enqueue_item(mux, item);
}

bool android_inproc_mux_change_file(struct android_inproc_mux *mux, const char *new_path,
				    bool owns_document)
{
	if (!mux || !new_path || !*new_path || os_atomic_load_bool(&mux->failed) ||
	    os_atomic_load_bool(&mux->abort_requested)) {
		if (owns_document && new_path && *new_path)
			obs_android_finish_replay_document(new_path, false);
		return false;
	}

	struct mux_queue_item *item = bzalloc(sizeof(*item));
	item->kind = ITEM_CHANGE_FILE;
	item->new_path = bstrdup(new_path);
	item->owns_document = owns_document;

	return enqueue_item(mux, item);
}

void android_inproc_mux_request_stop(struct android_inproc_mux *mux, bool force)
{
	if (!mux)
		return;

	pthread_mutex_lock(&mux->queue_mutex);
	if (force)
		os_atomic_set_bool(&mux->abort_requested, true);
	pthread_cond_broadcast(&mux->space_cond);
	pthread_cond_broadcast(&mux->queue_cond);
	pthread_mutex_unlock(&mux->queue_mutex);
}

bool android_inproc_mux_get_error(struct android_inproc_mux *mux, int *code_out,
				  char *err_buf, size_t err_buf_size)
{
	if (!mux)
		return false;

	pthread_mutex_lock(&mux->err_mutex);
	bool failed = mux->failed;
	if (code_out)
		*code_out = failed ? mux->err_code : FFM_SUCCESS;
	if (err_buf && err_buf_size)
		snprintf(err_buf, err_buf_size, "%s", failed ? mux->err_msg : "");
	pthread_mutex_unlock(&mux->err_mutex);
	return failed;
}

static struct android_mux_file_change *take_file_changes_locked(struct android_inproc_mux *mux)
{
	struct android_mux_file_change *changes = mux->change_head;
	mux->change_head = NULL;
	mux->change_tail = NULL;
	return changes;
}

struct android_mux_file_change *android_inproc_mux_take_file_changes(struct android_inproc_mux *mux)
{
	if (!mux)
		return NULL;
	pthread_mutex_lock(&mux->queue_mutex);
	struct android_mux_file_change *changes = take_file_changes_locked(mux);
	pthread_mutex_unlock(&mux->queue_mutex);
	return changes;
}

void android_inproc_mux_free_file_changes(struct android_mux_file_change *changes)
{
	while (changes) {
		struct android_mux_file_change *next = changes->next;
		bfree(changes->completed_path);
		bfree(changes->next_path);
		bfree(changes);
		changes = next;
	}
}

int android_inproc_mux_destroy(struct android_inproc_mux *mux, char *err_buf, size_t err_buf_size,
			      struct android_mux_file_change **changes)
{
	if (changes)
		*changes = NULL;
	if (!mux)
		return FFM_SUCCESS;

	pthread_mutex_lock(&mux->queue_mutex);
	mux->stop_requested = true;
	pthread_cond_broadcast(&mux->queue_cond);
	pthread_cond_broadcast(&mux->space_cond);

	bool joined = true;
	if (mux->thread_started) {
		int wait_ms = os_atomic_load_bool(&mux->failed) ? INPROC_JOIN_TIMEOUT_FAILED_MS
								: INPROC_JOIN_TIMEOUT_NORMAL_MS;
		struct timespec deadline;
		clock_gettime(CLOCK_MONOTONIC, &deadline);
		deadline.tv_sec += wait_ms / 1000;
		deadline.tv_nsec += (long)(wait_ms % 1000) * 1000000L;
		if (deadline.tv_nsec >= 1000000000L) {
			deadline.tv_sec++;
			deadline.tv_nsec -= 1000000000L;
		}

		while (!mux->io_thread_exited) {
			if (pthread_cond_timedwait(&mux->exit_cond, &mux->queue_mutex, &deadline) == ETIMEDOUT)
				break;
		}

		if (!mux->io_thread_exited) {
			joined = false;
		}
	}

	if (changes)
		*changes = take_file_changes_locked(mux);

	int code = FFM_SUCCESS;
	if (!joined) {
		/* I/O thread is still blocked inside storage write(); detach so we
		 * never deadlock libobs's encoder callback thread or shared streaming. */
		if (!android_inproc_mux_get_error(mux, &code, err_buf, err_buf_size)) {
			code = FFM_ERROR;
			if (err_buf && err_buf_size) {
				snprintf(err_buf, err_buf_size,
					 "Storage write timed out while stopping recording");
			}
		}
		os_atomic_set_bool(&mux->abort_requested, true);
		mux->detached_cleanup = true;
		pthread_detach(mux->io_thread);
		mux->thread_started = false;
		pthread_mutex_unlock(&mux->queue_mutex);
		return code;
	}
	pthread_mutex_unlock(&mux->queue_mutex);

	if (mux->thread_started) {
		pthread_join(mux->io_thread, NULL);
		mux->thread_started = false;
	}

	if (!android_inproc_mux_get_error(mux, &code, err_buf, err_buf_size)) {
		code = FFM_SUCCESS;
		if (err_buf && err_buf_size)
			err_buf[0] = 0;
	}

	free_mux_struct(mux);
	return code;
}
