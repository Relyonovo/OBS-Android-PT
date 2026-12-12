/* SPDX-License-Identifier: GPL-2.0-or-later */
// 阶段 2 第 1 项：AAudio 采集源（内置麦克风 / 有线耳机麦克风）。
//
// A4（阶段 2 第 4 项）在它上面加了"选哪台输入设备"：设备 id 只能由 Java 的
// AudioDeviceInfo.getId() 给出（AAudio 自己枚举不了），所以清单走 libobs 的
// obs_android_audio_* 总线，本插件只做"拿 id → setDeviceId → 回读实到 id"。
//
// 此源负责 AAudio 输入。采集卡自带 USB 音频由 UVC 插件处理。
//
// 为什么这里不需要任何"音频输出后端"：libobs 的主音频链是 media-io/audio-io.c 里
// 自建的软件回调混合线程（audio_output_open 只 pthread_create + 建 mixer，不开设备），
// 所以 obs_reset_audio() 在 Android 上直接可用；AAudio 只在往扬声器监听时才需要，
// 那是阶段 5 的事。

#include <aaudio/AAudio.h>

#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <obs-module.h>
#include <obs-android.h>
#include <util/platform.h>
#include <util/threading.h>

/* Resolve API 36 MMAP entry points dynamically for builds targeting API 29. */
typedef int32_t (*fn_aaudio_set_mmap_policy)(int32_t);
typedef int32_t (*fn_aaudio_platform_mmap_policy)(int32_t device, int32_t direction);
typedef bool (*fn_aaudio_stream_is_mmap_used)(AAudioStream *);

static struct {
	fn_aaudio_set_mmap_policy set;
	fn_aaudio_platform_mmap_policy platform;
	fn_aaudio_stream_is_mmap_used used;
} g_mmap;

static void mmapResolveOnce(void)
{
	/* RTLD_NOW：一次把符号解析干净。libaaudio 本来就在进程的依赖图里，这里拿到的
	 * 是同一个库的句柄，只是用来按名字问"有没有这几个 API 36 的入口"。 */
	void *h = dlopen("libaaudio.so", RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		blog(LOG_WARNING, "aaudio: 无法加载 libaaudio.so，MMAP 状态查询不可用");
		return;
	}

	g_mmap.set = (fn_aaudio_set_mmap_policy) dlsym(h, "AAudio_setMMapPolicy");
	g_mmap.platform = (fn_aaudio_platform_mmap_policy) dlsym(h, "AAudio_getPlatformMMapPolicy");
	g_mmap.used = (fn_aaudio_stream_is_mmap_used) dlsym(h, "AAudioStream_isMMapUsed");

	blog(LOG_INFO, "aaudio: MMAP 接口解析完成 (API 36+)：set=%p，platform=%p，isUsed=%p%s",
	     (void *) g_mmap.set, (void *) g_mmap.platform, (void *) g_mmap.used,
	     (g_mmap.set || g_mmap.used) ? "" : "（当前系统未提供相关符号，MMAP 控制不可用）");
}

static inline void mmapResolve(void)
{
	static pthread_once_t once = PTHREAD_ONCE_INIT;
	pthread_once(&once, mmapResolveOnce);
}

struct aaudio_source {
	obs_source_t *source;

	AAudioStream *stream;
	pthread_t thread;
	bool thread_started;
	atomic_bool stopping;
	os_event_t *wake_event;

	/* settings */
	int32_t device_id;
	/* 设备重新枚举后 id 会变：记住产品名，重开时按名字找回同一台设备。 */
	char product[128];
	uint32_t last_pushes;
	uint64_t dropped_fast;
	uint64_t clock_start_ns;   /* 本次流的实时基准；重开时清零 */
	uint64_t frames_pushed;    /* 已推送的音频时长（帧数） */
	_Atomic uint32_t cb_count; /* callback writes, watchdog samples; wraps modulo 2^32 */
	uint32_t last_cb_count;
	uint64_t last_rate_check_ns;
	uint64_t last_push_ns;
	int32_t sample_rate;
	int32_t channels;
	aaudio_input_preset_t preset;
	int32_t sharing_mode;
	int32_t perf_mode;
	int32_t mmap_policy; /* AAUDIO_UNSPECIFIED 表示"不碰这个开关" */

	/* 本次真正要用的设备（总线确认过的那台），-1 = 不知道 */
	int32_t resolved_type;

	/* open 之后从 AAudio 读回来的实际参数 —— 共享模式下系统可能改这三个值 */
	int32_t rate;
	int32_t nch;
	enum audio_format obf;
	enum speaker_layout layout;

	_Atomic uint32_t pushes;
	_Atomic uint64_t frames_total;
	_Atomic int32_t last_peak;
	_Atomic int32_t last_cb_frames;
	uint32_t last_logged_pushes;
};

static aaudio_input_preset_t parse_preset(const char *s)
{
	if (!s)
		return AAUDIO_INPUT_PRESET_GENERIC;
	if (strcmp(s, "camcorder") == 0)
		return AAUDIO_INPUT_PRESET_CAMCORDER;
	if (strcmp(s, "voice_recognition") == 0)
		return AAUDIO_INPUT_PRESET_VOICE_RECOGNITION;
	if (strcmp(s, "voice_communication") == 0)
		return AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION;
	if (strcmp(s, "unprocessed") == 0)
		return AAUDIO_INPUT_PRESET_UNPROCESSED;
	return AAUDIO_INPUT_PRESET_GENERIC;
}

static const char *preset_name(aaudio_input_preset_t p)
{
	switch (p) {
	case AAUDIO_INPUT_PRESET_CAMCORDER:
		return "camcorder";
	case AAUDIO_INPUT_PRESET_VOICE_RECOGNITION:
		return "voice_recognition";
	case AAUDIO_INPUT_PRESET_VOICE_COMMUNICATION:
		return "voice_communication";
	case AAUDIO_INPUT_PRESET_UNPROCESSED:
		return "unprocessed";
	default:
		return "generic";
	}
}

/* 快照缓冲的条目上限：与 ObsAudioHost.MAX_ENTRIES、壳侧 obs_audio_host.cpp 的数组同为 16。
 * 三处不一致时以"截断 + 如实报数"为准，不会越界。 */
#define AUDIO_DEV_MAX 16

/* --- A4：三组设置项字符串 ↔ AAudio 枚举 ---------------------------------------
 * NDK 常量值：SHARING_MODE_EXCLUSIVE=0 / SHARED=1；PERFORMANCE_MODE_NONE=10 /
 * POWER_SAVING=11 / LOW_LATENCY=12；POLICY_NEVER=1 / AUTO=2 / ALWAYS=3。
 * 常量都能用，只有 AAudio_setMMapPolicy() 那组函数不行，所以上面才改成 dlsym。
 *
 * 另外头文件写明：AAUDIO_PERFORMANCE_MODE_POWER_SAVING 不支持输入流，请求了对输入流
 * 也会按 NONE 处理 —— 下拉框里照这句话写清楚，别让人以为选了能省电话费。 */
static int32_t parse_sharing_mode(const char *s)
{
	if (s && strcmp(s, "exclusive") == 0)
		return AAUDIO_SHARING_MODE_EXCLUSIVE;
	return AAUDIO_SHARING_MODE_SHARED;
}

static const char *sharing_mode_text(int32_t m)
{
	return (m == AAUDIO_SHARING_MODE_EXCLUSIVE) ? "exclusive" : "shared";
}

static int32_t parse_perf_mode(const char *s)
{
	if (s && strcmp(s, "low_latency") == 0)
		return AAUDIO_PERFORMANCE_MODE_LOW_LATENCY;
	if (s && strcmp(s, "power_saving") == 0)
		return AAUDIO_PERFORMANCE_MODE_POWER_SAVING;
	return AAUDIO_PERFORMANCE_MODE_NONE;
}

static const char *perf_mode_text(int32_t m)
{
	switch (m) {
	case AAUDIO_PERFORMANCE_MODE_LOW_LATENCY:
		return "low_latency";
	case AAUDIO_PERFORMANCE_MODE_POWER_SAVING:
		return "power_saving";
	default:
		return "none";
	}
}

static int32_t parse_mmap_policy(const char *s)
{
	if (s && strcmp(s, "never") == 0)
		return AAUDIO_POLICY_NEVER;
	if (s && strcmp(s, "auto") == 0)
		return AAUDIO_POLICY_AUTO;
	if (s && strcmp(s, "always") == 0)
		return AAUDIO_POLICY_ALWAYS;
	return AAUDIO_UNSPECIFIED;
}

static const char *mmap_policy_text(int32_t p)
{
	switch (p) {
	case AAUDIO_POLICY_NEVER:
		return "never";
	case AAUDIO_POLICY_AUTO:
		return "auto";
	case AAUDIO_POLICY_ALWAYS:
		return "always";
	default:
		return "unspecified";
	}
}

static void aaudio_settings_apply(struct aaudio_source *data, obs_data_t *settings)
{
	/* device_id 在 settings 里是**字符串**（十进制），不是整数。前端拿它走的是
	 * LoadListValues → obs_property_list_item_string（只读 OBS_COMBO_FORMAT_STRING），
	 * 而"音频设备"这个属性名在仓里所有兄弟插件（linux-pulseaudio / linux-alsa /
	 * mac-capture）都是 STRING 格式；OBSBasic::ResetAudioDevice 也用
	 * obs_data_set_string 往这个键写。原先这里按 INT 存/取，两端格式对不上：
	 * 属性页那条 obs_property_list_item_string 对 INT 表返回 NULL，下拉框名全空；
	 * 而 obs_data_get_int 读一个字符串项回 0，等于永远选"系统默认输入"。
	 * 转换只发生在 settings 边界，内部仍用 int32_t device_id 喂 AAudio。 */
	const char *dev = obs_data_get_string(settings, "device_id");
	data->device_id = (int32_t) strtol(dev ? dev : "0", NULL, 10);
	data->sample_rate = (int32_t) obs_data_get_int(settings, "sample_rate");
	data->channels = (int32_t) obs_data_get_int(settings, "channels");
	data->preset = parse_preset(obs_data_get_string(settings, "input_preset"));
	data->sharing_mode = parse_sharing_mode(obs_data_get_string(settings, "sharing_mode"));
	data->perf_mode = parse_perf_mode(obs_data_get_string(settings, "performance_mode"));
	data->mmap_policy = parse_mmap_policy(obs_data_get_string(settings, "mmap_policy"));

	if (data->channels < 1 || data->channels > 2) {
		blog(LOG_WARNING, "aaudio: 请求的声道数 %d 不在 1~2 范围内，已回退为 2 声道", (int) data->channels);
		data->channels = 2;
	}
	if (data->sample_rate < 8000 || data->sample_rate > 192000)
		data->sample_rate = 0; /* 0 = AAUDIO_UNSPECIFIED，交给系统 */
}

static void aaudio_stream_close(struct aaudio_source *data)
{
	if (!data->stream)
		return;

	aaudio_result_t res = AAudioStream_close(data->stream);
	if (res != AAUDIO_OK)
		blog(LOG_WARNING, "aaudio: AAudioStream_close 返回 %d (%s)", (int) res,
		     AAudio_convertResultToText(res));
	data->stream = NULL;
}

static const char *aaudio_mmap_used_text(AAudioStream *stream)
{
	if (!g_mmap.used)
		return "查询接口缺失(需 API 36)";
	return g_mmap.used(stream) ? "是" : "否";
}

/* 把 settings 里的 device_id 拿到总线清单上对一遍，决定到底要不要向 AAudio 指名设备。
 * 四种情形各说各的话 —— 与 A3 的 uvc_bridge_acquire 同一纪律：日志分不清
 * "没接线 / 清单里没有 / 就是没设备"，线上出问题就只能猜。
 *
 * 交给系统选时传 AAUDIO_UNSPECIFIED(=0)，与"哨兵值 0"是同一个数，所以清单里
 * id<=0 的条目压根不进下拉框（见 aaudio_properties）。 */
static void aaudio_resolve_device(struct aaudio_source *data, int32_t *out_id)
{
	*out_id = AAUDIO_UNSPECIFIED;
	data->resolved_type = -1;

	if (data->device_id <= 0) {
		blog(LOG_INFO, "aaudio: 音频输入设备使用系统默认设备");
		return;
	}

	struct obs_android_audio_device devs[AUDIO_DEV_MAX];
	int n = obs_android_audio_enum_devices(devs, AUDIO_DEV_MAX);

	if (n < 0) {
		blog(LOG_WARNING,
		     "aaudio: 音频宿主接口不可用（未注册或设备枚举失败），无法校验设备 id=%d，将直接交由 AAudio 选择",
		     (int) data->device_id);
		*out_id = data->device_id;
		return;
	}

	for (int i = 0; i < n; i++) {
		if (devs[i].id != data->device_id)
			continue;

		*out_id = devs[i].id;
		data->resolved_type = devs[i].type;
		snprintf(data->product, sizeof(data->product), "%s",
			 devs[i].product[0] ? devs[i].product : devs[i].label);
		blog(LOG_INFO, "aaudio: 已通过总线确认设备 id=%d type=%d（%s），当前清单共 %d 台", (int) devs[i].id,
		     (int) devs[i].type, devs[i].label[0] ? devs[i].label : devs[i].product, n);
		if (!devs[i].is_source)
			blog(LOG_WARNING, "aaudio: 所选设备在清单中标记为 is_source=false，可能无法打开采集流");
		return;
	}

	/* USB 设备复位/重插后 id 会换号，按产品名找回同一台，而不是掉回内置麦。 */
	if (data->product[0]) {
		for (int i = 0; i < n; i++) {
			if (!devs[i].is_source || devs[i].id <= 0)
				continue;
			if (strcmp(devs[i].product, data->product) != 0)
				continue;
			*out_id = devs[i].id;
			data->resolved_type = devs[i].type;
			data->device_id = devs[i].id;
			blog(LOG_INFO, "aaudio: 设备 id 变了，按产品名重新匹配到 %d（%s）", (int) devs[i].id,
			     devs[i].product);
			return;
		}
	}

	blog(LOG_WARNING, "aaudio: 请求的设备 id=%d 不在当前音频输入设备列表中（共 %d 台），已回退到系统默认设备",
	     (int) data->device_id, n);
}

static void aaudio_stream_close(struct aaudio_source *data);

static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream, void *user, void *audio, int32_t frames);

static bool aaudio_stream_open(struct aaudio_source *data)
{
	AAudioStreamBuilder *builder = NULL;
	aaudio_result_t res = AAudio_createStreamBuilder(&builder);
	if (res != AAUDIO_OK || !builder) {
		blog(LOG_ERROR, "aaudio: AAudio_createStreamBuilder 返回 %d (%s)", (int) res,
		     AAudio_convertResultToText(res));
		return false;
	}

	AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_INPUT);
	/* A1 的默认值仍是 shared + none（那轮实测：EXCLUSIVE 在模拟器的虚拟声卡上打不开）。
	 * A4 只是把这两个值变成可设置的，默认不动，好让 A1 的结论随时可复现。 */
	AAudioStreamBuilder_setSharingMode(builder, data->sharing_mode);
	AAudioStreamBuilder_setPerformanceMode(builder, data->perf_mode);
	/* 格式/采样率/声道数在下面按尝试逐次设置：实测（小米平板 25053RP5CC / Android 16）
	 * USB 采集卡的输入 profile 只声明 PCM_16_BIT 与 PCM_24_BIT_PACKED。AAudio 在未指定
	 * 格式时缺省就是 FLOAT，AudioPolicyManager 会据此挑 24bit profile 并打开失败，
	 * 最终 getInputForAttr 返回 -38(ENOSYS)、AAudio 包成 -895(INVALID_STATE)——
	 * 连"系统默认麦"也一样。所以必须先问 16bit。 */
	AAudioStreamBuilder_setInputPreset(builder, data->preset);
	/* 必须在 open 之前挂回调。 */
	AAudioStreamBuilder_setDataCallback(builder, aaudio_data_cb, data);

	int32_t want_id = AAUDIO_UNSPECIFIED;
	aaudio_resolve_device(data, &want_id);
	if (want_id != AAUDIO_UNSPECIFIED)
		AAudioStreamBuilder_setDeviceId(builder, want_id);

	/* MMAP 是进程级开关（头文件原话 "This will only affect the current process"），
	 * 所以只在真要试的那一次打开，开完流马上还原成 UNSPECIFIED（= 默认值），
	 * 免得串到同进程的其它流上去 —— 冒烟会连着开好几条。 */
	mmapResolve();
	bool mmap_armed = false;
	if (data->mmap_policy != AAUDIO_UNSPECIFIED) {
		if (g_mmap.set) {
			aaudio_result_t mres = g_mmap.set(data->mmap_policy);
			mmap_armed = (mres == AAUDIO_OK);
			blog(LOG_INFO, "aaudio: AAudio_setMMapPolicy(%s) 返回 %d（%s）",
			     mmap_policy_text(data->mmap_policy), (int) mres, AAudio_convertResultToText(mres));
		} else {
			blog(LOG_WARNING,
			     "aaudio: 请求的 mmap_policy=%s 不受当前系统支持（需要 Android API 36+），将使用系统默认路径",
			     mmap_policy_text(data->mmap_policy));
		}
	}

	/* 依次试：16bit（最普遍）→ 16bit/全默认 → float32 → float32/全默认。
	 * 若用户选了 EXCLUSIVE 但声卡不支持，再降级到 SHARED 重试一次。 */
	const struct {
		aaudio_format_t fmt;
		int32_t rate;
		int32_t ch;
	} attempts[] = {
		{AAUDIO_FORMAT_PCM_I16, data->sample_rate, data->channels},
		{AAUDIO_FORMAT_PCM_I16, AAUDIO_UNSPECIFIED, 0},
		{AAUDIO_FORMAT_PCM_FLOAT, data->sample_rate, data->channels},
		{AAUDIO_FORMAT_PCM_FLOAT, AAUDIO_UNSPECIFIED, 0},
	};
	const int attempt_count = (int)(sizeof(attempts) / sizeof(attempts[0]));
	const int32_t sharing_modes[2] = {data->sharing_mode, AAUDIO_SHARING_MODE_SHARED};
	const int sharing_count = (data->sharing_mode == AAUDIO_SHARING_MODE_EXCLUSIVE) ? 2 : 1;
	for (int sm = 0; sm < sharing_count && !data->stream; sm++) {
		AAudioStreamBuilder_setSharingMode(builder, sharing_modes[sm]);
		if (sm > 0)
			blog(LOG_WARNING, "aaudio: EXCLUSIVE 独占模式打开失败，自动回退 SHARED 共享模式重试");
		for (int i = 0; i < attempt_count; i++) {
			AAudioStreamBuilder_setFormat(builder, attempts[i].fmt);
			AAudioStreamBuilder_setSampleRate(builder, attempts[i].rate);
			AAudioStreamBuilder_setChannelCount(builder, attempts[i].ch);
			res = AAudioStreamBuilder_openStream(builder, &data->stream);
			if (res == AAUDIO_OK && data->stream) {
				data->sample_rate = attempts[i].rate;
				data->channels = attempts[i].ch;
				if (i > 0 || sm > 0)
					blog(LOG_INFO,
					     "aaudio: 第 %d 次尝试打开成功（sharing=%s format=%s rate=%d ch=%d）",
					     sm * attempt_count + i + 1, sharing_mode_text(sharing_modes[sm]),
					     attempts[i].fmt == AAUDIO_FORMAT_PCM_I16 ? "s16" : "float32",
					     (int)attempts[i].rate, (int)attempts[i].ch);
				break;
			}
			blog(LOG_WARNING, "aaudio: 第 %d 次尝试失败 %d (%s)：sharing=%s format=%s rate=%d ch=%d",
			     sm * attempt_count + i + 1, (int)res, AAudio_convertResultToText(res),
			     sharing_mode_text(sharing_modes[sm]),
			     attempts[i].fmt == AAUDIO_FORMAT_PCM_I16 ? "s16" : "float32", (int)attempts[i].rate,
			     (int)attempts[i].ch);
			data->stream = NULL;
		}
	}
	AAudioStreamBuilder_delete(builder);

	if (mmap_armed) {
		aaudio_result_t rres = g_mmap.set(AAUDIO_UNSPECIFIED);
		if (rres != AAUDIO_OK)
			blog(LOG_WARNING, "aaudio: 恢复默认 MMAP 策略失败 %d（%s），后续新建流仍可能沿用 %s",
			     (int) rres, AAudio_convertResultToText(rres), mmap_policy_text(data->mmap_policy));
	}

	if (res != AAUDIO_OK || !data->stream) {
		data->stream = NULL;
		blog(LOG_ERROR,
		     "aaudio: 打开输入流失败 %d (%s)：rate=%d，ch=%d，preset=%s，sharing=%s，perf=%s，mmap=%s，"
		     "目标设备=%d（配置值=%d）",
		     (int) res, AAudio_convertResultToText(res), (int) data->sample_rate, (int) data->channels,
		     preset_name(data->preset), sharing_mode_text(data->sharing_mode), perf_mode_text(data->perf_mode),
		     mmap_policy_text(data->mmap_policy), (int) want_id, (int) data->device_id);
		return false;
	}

	/* 平台按设备类型给出的 MMAP 支持度，问一次记进日志：这是"模拟器到底让不让用 MMAP"
	 * 的直接证据，问不到（符号是 NULL）就说明这台系统压根没这个接口。 */
	if (g_mmap.platform && data->resolved_type >= 0) {
		int32_t pv = g_mmap.platform(data->resolved_type, AAUDIO_DIRECTION_INPUT);
		char note[96] = "";
		if (pv < 0)
			snprintf(note, sizeof(note), "，错误=%s", AAudio_convertResultToText(pv));
		blog(LOG_INFO, "aaudio: AAudio_getPlatformMMapPolicy(type=%d, INPUT) = %d%s (1=never, 2=auto, 3=always)",
		     (int) data->resolved_type, (int) pv, note);
	}

	/* 实际拿到的参数才是准的 */
	data->rate = AAudioStream_getSampleRate(data->stream);
	data->nch = AAudioStream_getChannelCount(data->stream);

	aaudio_format_t fmt = AAudioStream_getFormat(data->stream);
	switch (fmt) {
	case AAUDIO_FORMAT_PCM_FLOAT:
		data->obf = AUDIO_FORMAT_FLOAT;
		break;
	case AAUDIO_FORMAT_PCM_I16:
		data->obf = AUDIO_FORMAT_16BIT;
		break;
	default:
		blog(LOG_ERROR, "aaudio: 设备返回了不支持的音频格式 %d（仅支持 float32 与 s16）", (int) fmt);
		aaudio_stream_close(data);
		return false;
	}

	if (data->nch == 1)
		data->layout = SPEAKERS_MONO;
	else if (data->nch == 2)
		data->layout = SPEAKERS_STEREO;
	else {
		blog(LOG_ERROR, "aaudio: 设备返回了不支持的声道数 %d（仅支持 1 或 2 声道）", (int) data->nch);
		aaudio_stream_close(data);
		return false;
	}

	int32_t burst = AAudioStream_getFramesPerBurst(data->stream);

	res = AAudioStream_requestStart(data->stream);
	if (res != AAUDIO_OK) {
		blog(LOG_ERROR, "aaudio: AAudioStream_requestStart 返回 %d (%s)", (int) res,
		     AAudio_convertResultToText(res));
		aaudio_stream_close(data);
		return false;
	}

	blog(LOG_INFO, "aaudio: requestStart 后 state=%d（2=STARTING 3=STARTED）",
	     (int) AAudioStream_getState(data->stream));

	int32_t got_id = AAudioStream_getDeviceId(data->stream);
	int32_t got_sharing = AAudioStream_getSharingMode(data->stream);
	int32_t got_perf = AAudioStream_getPerformanceMode(data->stream);

	blog(LOG_INFO,
	     "aaudio: 输入流已打开（请求：rate=%d，ch=%d，preset=%s，sharing=%s，perf=%s，mmap=%s，device=%d；"
	     "实际：rate=%d，ch=%d，format=%s，sharing=%s，perf=%d，device_id=%d，xrun=%d，mmap=%s，burst=%d，buf=%d/%d）",
	     (int) data->sample_rate, (int) data->channels, preset_name(data->preset),
	     sharing_mode_text(data->sharing_mode), perf_mode_text(data->perf_mode), mmap_policy_text(data->mmap_policy),
	     (int) want_id, (int) data->rate, (int) data->nch, (fmt == AAUDIO_FORMAT_PCM_FLOAT) ? "float32" : "s16",
	     sharing_mode_text(got_sharing), (int) got_perf, (int) got_id, (int) AAudioStream_getXRunCount(data->stream),
	     aaudio_mmap_used_text(data->stream), (int) burst,
	     (int) AAudioStream_getBufferSizeInFrames(data->stream),
	     (int) AAudioStream_getBufferCapacityInFrames(data->stream));

	return true;
}

/* 回调模式：AAudio 按硬件节奏交付，天然等于实时。read() 在这台机器的 HAL 上
 * 会立刻返回整块数据（实测 27 秒推进 3688 秒音频、OBS 缓冲被撑到 960 ms），
 * 所以采集不以 read 为准。 */
static aaudio_data_callback_result_t aaudio_data_cb(AAudioStream *stream, void *user, void *audio, int32_t frames)
{
	UNUSED_PARAMETER(stream);
	struct aaudio_source *data = user;
	if (!frames || !audio || !data->rate)
		return AAUDIO_CALLBACK_RESULT_CONTINUE;

	/* 令牌桶门控：USB 采集卡被复位后，HAL 会以远超实时的速度重复灌同一段数据
	 * （实测 160 倍）。按"已推音频时长 - 墙钟时长"限制超前量，允许 200 ms 的
	 * 突发，长期严格锁在实时；超出的块丢掉，不把时间线冲垮。 */
	const uint64_t now = os_gettime_ns();
	const uint64_t dur_ns = (uint64_t) frames * 1000000000ULL / (uint64_t) data->rate;
	atomic_fetch_add_explicit(&data->cb_count, 1, memory_order_relaxed);
	if (!data->clock_start_ns) {
		data->clock_start_ns = now;
		data->frames_pushed = 0;
	}
	const int64_t ahead_ns = (int64_t) (data->frames_pushed * 1000000000ULL / (uint64_t) data->rate) -
				 (int64_t) (now - data->clock_start_ns);
	if (ahead_ns > 200000000LL) {
		data->dropped_fast++;
		return AAUDIO_CALLBACK_RESULT_CONTINUE;
	}

	struct obs_source_audio out = {0};
	out.data[0] = audio;
	out.frames = (uint32_t) frames;
	out.format = data->obf;
	out.speakers = data->layout;
	out.samples_per_sec = (uint32_t) data->rate;
	/* 回调给的是刚采到的最后一段：块尾视为"现在"，块首据此回推。 */
	out.timestamp = now - dur_ns;

	const uint32_t prior_pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
	/* 实时回调内不做 blog() 或 AAudioStream_getState()：仅采样峰值写入原子变量，
	 * 由非实时监护线程定期输出诊断日志。 */
	if (data->obf == AUDIO_FORMAT_16BIT && data->nch > 0 &&
	    (prior_pushes < 5 || prior_pushes % 2000 == 0)) {
		const int16_t *pcm = audio;
		int peak = 0;
		const int samples = frames * (int) data->nch;
		for (int i = 0; i < samples; i++) {
			int v = pcm[i];
			if (v < 0)
				v = -v;
			if (v > peak)
				peak = v;
		}
		atomic_store_explicit(&data->last_peak, peak, memory_order_relaxed);
	}

	obs_source_output_audio(data->source, &out);

	atomic_fetch_add_explicit(&data->pushes, 1, memory_order_relaxed);
	data->frames_pushed += (uint64_t) frames;
	atomic_fetch_add_explicit(&data->frames_total, (uint64_t) frames, memory_order_relaxed);
	atomic_store_explicit(&data->last_cb_frames, frames, memory_order_relaxed);
	return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

/* 监护线程：只判断"还在不在出数据"。USB 采集卡被复位/重插后，AAudio 流会变成
 * 孤儿（回调空转、state 停在中转态、OBS 侧再也收不到新帧），必须自己重开；
 * 设备 id 也可能换号，aaudio_resolve_device 会按产品名找回同一台。 */
static void *aaudio_watch_thread(void *param)
{
	struct aaudio_source *data = param;
	unsigned wait_ms = 0;
	unsigned retry_ms = 1000;
	uint64_t route_revision = 0;
	while (!atomic_load(&data->stopping)) {
		if (wait_ms)
			os_event_timedwait(data->wake_event, wait_ms);
		if (atomic_load(&data->stopping))
			break;
		if (!data->stream) {
			const uint64_t revision = obs_android_audio_route_revision();
			if (revision != route_revision)
				retry_ms = 1000;
			route_revision = revision;
			if (obs_android_audio_ready() && !obs_android_audio_has_permission()) {
				/* Permission changes do not always produce a route event. */
				wait_ms = 2000;
				continue;
			}
			if (!aaudio_stream_open(data)) {
				wait_ms = retry_ms;
				if (retry_ms < 8000)
					retry_ms *= 2;
				continue;
			}
			data->last_push_ns = os_gettime_ns();
			data->last_rate_check_ns = data->last_push_ns;
			data->last_cb_count = atomic_load_explicit(&data->cb_count, memory_order_relaxed);
			retry_ms = 1000;
			wait_ms = 250;
			continue;
		}

		const uint64_t now = os_gettime_ns();
		const uint32_t pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
		if (pushes != data->last_pushes) {
			data->last_pushes = pushes;
			data->last_push_ns = now;
		}
		const aaudio_stream_state_t st = AAudioStream_getState(data->stream);
		if (pushes > 0 && (data->last_logged_pushes == 0 || pushes - data->last_logged_pushes >= 500)) {
			const uint64_t total_frames = atomic_load_explicit(&data->frames_total, memory_order_relaxed);
			const int32_t peak = atomic_load_explicit(&data->last_peak, memory_order_relaxed);
			const int32_t cb_frames = atomic_load_explicit(&data->last_cb_frames, memory_order_relaxed);
			blog(LOG_INFO, "aaudio: 回调诊断 pushes=%u peak=%d state=%d frames=%d 累计=%llu 帧(%.2fs)",
			     pushes, peak, (int)st, (int)cb_frames, (unsigned long long)total_frames,
			     data->rate > 0 ? (double)total_frames / (double)data->rate : 0.0);
			data->last_logged_pushes = pushes;
		}
		const bool stalled = now - data->last_push_ns > 1200000000ULL;

		/* 空转判定：正常约 50 次/秒（960 帧一块），超过 500 次/秒说明 HAL 在
		 * 拿重复数据兜圈子，state 还停在 3/4 之间，只能靠频率认出来。 */
		bool spinning = false;
		const uint64_t elapsed = now - data->last_rate_check_ns;
		if (elapsed >= 500000000ULL) {
			const uint32_t cb_count = atomic_load_explicit(&data->cb_count, memory_order_relaxed);
			const uint32_t delta = cb_count - data->last_cb_count;
			data->last_cb_count = cb_count;
			data->last_rate_check_ns = now;
			spinning = (uint64_t)delta * 2000000ULL > elapsed;
		}

		if (st == AAUDIO_STREAM_STATE_DISCONNECTED || st == AAUDIO_STREAM_STATE_CLOSED || stalled ||
		    spinning) {
			blog(LOG_WARNING, "aaudio: 输入流中断（state=%d，%.1f 秒无新数据）→ 重开", (int) st,
			     data->last_push_ns ? (double) (now - data->last_push_ns) / 1000000000.0 : 0.0);
			AAudioStream_requestStop(data->stream);
			aaudio_stream_close(data);
			data->last_push_ns = 0;
			data->clock_start_ns = 0;
			wait_ms = 550;
		}
	}
	return NULL;
}

static void aaudio_route_changed(void *param)
{
	struct aaudio_source *data = param;
	os_event_signal(data->wake_event);
}

static void aaudio_capture_stop(struct aaudio_source *data)
{
	if (data->thread_started) {
		atomic_store(&data->stopping, true);
		os_event_signal(data->wake_event);
		pthread_join(data->thread, NULL);
		obs_android_audio_remove_route_callback(aaudio_route_changed, data);
		data->thread_started = false;
	}

	aaudio_stream_close(data);
	/* close has returned; no callback can observe these resets. */
	data->clock_start_ns = 0;
	data->last_push_ns = 0;
	data->last_pushes = atomic_load_explicit(&data->pushes, memory_order_relaxed);
	data->last_cb_count = atomic_load_explicit(&data->cb_count, memory_order_relaxed);
	data->last_rate_check_ns = 0;
	/* Callback-owned counters are now stable. */
	blog(LOG_INFO, "aaudio: 采集已停止（共回调 %llu 次 / %llu 帧）",
	     (unsigned long long) atomic_load_explicit(&data->pushes, memory_order_relaxed),
	     (unsigned long long) atomic_load_explicit(&data->frames_total, memory_order_relaxed));
}

static bool aaudio_capture_start(struct aaudio_source *data)
{
	if (data->thread_started)
		return true;

	os_event_reset(data->wake_event);
	atomic_store(&data->stopping, false);
	obs_android_audio_add_route_callback(aaudio_route_changed, data);
	if (pthread_create(&data->thread, NULL, aaudio_watch_thread, data) != 0) {
		blog(LOG_ERROR, "aaudio: 创建监护线程失败");
		obs_android_audio_remove_route_callback(aaudio_route_changed, data);
		return false;
	}

	data->thread_started = true;
	return true;
}

static const char *aaudio_getname(void *unused)
{
	UNUSED_PARAMETER(unused);
	return obs_module_text("AAudioInput");
}

static void *aaudio_create(obs_data_t *settings, obs_source_t *source)
{
	struct aaudio_source *data = bzalloc(sizeof(*data));
	data->source = source;
	atomic_init(&data->cb_count, 0);
	atomic_init(&data->pushes, 0);
	atomic_init(&data->frames_total, 0);
	atomic_init(&data->last_peak, 0);
	atomic_init(&data->last_cb_frames, 0);
	atomic_init(&data->stopping, false);

	if (os_event_init(&data->wake_event, OS_EVENT_TYPE_AUTO) != 0) {
		blog(LOG_ERROR, "aaudio: os_event_init 失败");
		bfree(data);
		return NULL;
	}

	aaudio_settings_apply(data, settings);
	return data;
}

static void aaudio_destroy(void *ptr)
{
	struct aaudio_source *data = ptr;
	if (!data)
		return;

	aaudio_capture_stop(data);
	os_event_destroy(data->wake_event);
	bfree(data);
}

static void aaudio_activate(void *ptr)
{
	struct aaudio_source *data = ptr;
	aaudio_capture_start(data);
}

static void aaudio_deactivate(void *ptr)
{
	struct aaudio_source *data = ptr;
	aaudio_capture_stop(data);
}

static void aaudio_update(void *ptr, obs_data_t *settings)
{
	struct aaudio_source *data = ptr;
	bool running = data->thread_started;

	if (running)
		aaudio_capture_stop(data);

	aaudio_settings_apply(data, settings);

	if (running && obs_source_active(data->source))
		aaudio_capture_start(data);
}

static void aaudio_get_defaults(obs_data_t *settings)
{
	obs_data_set_default_string(settings, "device_id", "0");
	obs_data_set_default_int(settings, "sample_rate", 48000);
	obs_data_set_default_int(settings, "channels", 2);
	obs_data_set_default_string(settings, "input_preset", "generic");
	/* 默认就是 A1 那轮实测跑通的组合：共享 + NONE + 不碰 MMAP 开关。
	 * A4 只是把它们变成可选，不改默认，A1 的结论随时可复现。 */
	obs_data_set_default_string(settings, "sharing_mode", "shared");
	obs_data_set_default_string(settings, "performance_mode", "none");
	obs_data_set_default_string(settings, "mmap_policy", "unspecified");
}

static obs_properties_t *aaudio_properties(void *unused)
{
	obs_properties_t *props = obs_properties_create();

	UNUSED_PARAMETER(unused);

	/* A4：设备从"手填一个整数"改成下拉框。清单只能由 Java 的 AudioDeviceInfo 给
	 * （AAudio 自己枚举不了输入设备），所以走 libobs 的 obs_android_audio_* 总线，
	 * 与 A3 的 USB 摄像头属性页同构。
	 * 手填的口子并没关死：场景 JSON 里写个清单外的 id，aaudio_resolve_device 会
	 * 如实说"不在清单里"并回落到系统默认。 */
	obs_property_t *dev_list = obs_properties_add_list(props, "device_id", obs_module_text("Device"),
							   OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);

	struct obs_android_audio_device devs[AUDIO_DEV_MAX];
	int n = obs_android_audio_enum_devices(devs, AUDIO_DEV_MAX);

	/* id 以十进制字符串进下拉框（见 aaudio_settings_apply 上方那段）：OBS_COMBO_FORMAT_STRING
	 * 才能被前端的 obs_property_list_item_string 读出来。 */
	if (!obs_android_audio_ready()) {
		obs_property_list_add_string(dev_list, obs_module_text("Device.DefaultNoBus"), "0");
	} else if (n < 0) {
		obs_property_list_add_string(dev_list, obs_module_text("Device.DefaultParseFailed"), "0");
	} else {
		obs_property_list_add_string(
			dev_list,
			(n == 0) ? obs_module_text("Device.DefaultNoDevices") : obs_module_text("Device.DefaultAuto"),
			"0");

		int hidden = 0;
		for (int i = 0; i < n; i++) {
			/* id<=0 挡在下拉框外：0 在本工程是"交给系统选"的哨兵值，和 AAUDIO_UNSPECIFIED 撞号；
			 * is_source=false 的采不了集，摆出来只会误导。 */
			if (devs[i].id <= 0 || !devs[i].is_source) {
				hidden++;
				continue;
			}
			char id_str[16];
			snprintf(id_str, sizeof(id_str), "%d", (int) devs[i].id);
			obs_property_list_add_string(dev_list, devs[i].label, id_str);
		}
		if (hidden)
			blog(LOG_INFO, "aaudio: 音频宿主枚举到 %d 台设备，已过滤 %d 台无效或非输入设备", n, hidden);
		if (!obs_android_audio_has_permission())
			blog(LOG_WARNING, "aaudio: 缺少 RECORD_AUDIO 权限，可能无法读取设备名称或获取完整设备列表");
	}

	obs_property_set_long_description(dev_list, obs_module_text("Device.Description"));

	obs_property_t *rate_prop =
		obs_properties_add_int(props, "sample_rate", obs_module_text("SampleRate"), 0, 192000, 100);
	obs_property_set_long_description(rate_prop, obs_module_text("SampleRate.Description"));
	obs_properties_add_int(props, "channels", obs_module_text("Channels"), 1, 2, 1);

	obs_property_t *p = obs_properties_add_list(props, "input_preset", obs_module_text("InputPreset"),
						    OBS_COMBO_TYPE_LIST, OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("InputPreset.Generic"), "generic");
	obs_property_list_add_string(p, obs_module_text("InputPreset.Camcorder"), "camcorder");
	obs_property_list_add_string(p, obs_module_text("InputPreset.VoiceRecognition"), "voice_recognition");
	obs_property_list_add_string(p, obs_module_text("InputPreset.VoiceCommunication"), "voice_communication");
	obs_property_list_add_string(p, obs_module_text("InputPreset.Unprocessed"), "unprocessed");

	/* 这三条是 A4 要"试出低延迟能报什么"的开关。选项文本里写的都是 AAudio.h 的原话，
	 * 实得值以开流后回读的那条"输入流已打开"日志为准。 */
	p = obs_properties_add_list(props, "sharing_mode", obs_module_text("SharingMode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("SharingMode.Shared"), "shared");
	obs_property_list_add_string(p, obs_module_text("SharingMode.Exclusive"), "exclusive");
	obs_property_set_long_description(p, obs_module_text("SharingMode.Description"));

	p = obs_properties_add_list(props, "performance_mode", obs_module_text("PerformanceMode"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("PerformanceMode.None"), "none");
	obs_property_list_add_string(p, obs_module_text("PerformanceMode.LowLatency"), "low_latency");
	obs_property_list_add_string(p, obs_module_text("PerformanceMode.PowerSaving"), "power_saving");
	obs_property_set_long_description(p, obs_module_text("PerformanceMode.Description"));

	p = obs_properties_add_list(props, "mmap_policy", obs_module_text("MmapPolicy"), OBS_COMBO_TYPE_LIST,
				    OBS_COMBO_FORMAT_STRING);
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Unspecified"), "unspecified");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Never"), "never");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Auto"), "auto");
	obs_property_list_add_string(p, obs_module_text("MmapPolicy.Always"), "always");
	obs_property_set_long_description(p, obs_module_text("MmapPolicy.Description"));

	return props;
}

struct obs_source_info aaudio_input_info = {
	.id = "android_audio_input",
	.type = OBS_SOURCE_TYPE_INPUT,
	.output_flags = OBS_SOURCE_AUDIO | OBS_SOURCE_DO_NOT_DUPLICATE,
	.get_name = aaudio_getname,
	.create = aaudio_create,
	.destroy = aaudio_destroy,
	.activate = aaudio_activate,
	.deactivate = aaudio_deactivate,
	.update = aaudio_update,
	.get_defaults = aaudio_get_defaults,
	.get_properties = aaudio_properties,
	.icon_type = OBS_ICON_TYPE_AUDIO_INPUT,
};

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE("android-audio", "en-US")

bool obs_module_load(void)
{
	/* obs_register_source 返回 void，注册被拒只在 blog 里说一声，得自己回读确认 */
	obs_register_source(&aaudio_input_info);

	if (!obs_get_source_output_flags("android_audio_input")) {
		blog(LOG_ERROR, "android-audio: 注册源类型 'android_audio_input' 失败，请查看 libobs 错误日志");
		return false;
	}

	blog(LOG_INFO, "android-audio: 已注册源类型 'android_audio_input'（AAudio 采集）");
	return true;
}
