#include "whip-output.h"
#include "whip-utils.h"
#ifdef __ANDROID__
#include <util/curl/curl-helper.h>
#endif

#include <obs.hpp>

#ifdef __ANDROID__
namespace {

bool find_annexb_start_code(const uint8_t *data, size_t size, size_t from, size_t &sc_pos, size_t &nal_start)
{
	for (size_t i = from; i + 3 <= size; i++) {
		if (data[i] == 0 && data[i + 1] == 0) {
			if (data[i + 2] == 1) {
				sc_pos = i;
				nal_start = i + 3;
				return true;
			}
			if (i + 4 <= size && data[i + 2] == 0 && data[i + 3] == 1) {
				sc_pos = i;
				nal_start = i + 4;
				return true;
			}
		}
	}
	return false;
}

bool is_annexb_buffer(const uint8_t *data, size_t size)
{
	if (!data || size < 4)
		return false;
	return (data[0] == 0 && data[1] == 0 && data[2] == 1) ||
	       (data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1);
}

/* Ensure H.264/H.265 keyframes sent over WHIP carry in-band parameter sets
 * without disturbing local recording muxers (e.g. hvc1 MP4) or moving an
 * Access Unit Delimiter (AUD) away from the start of the access unit. */
bool ensure_whip_keyframe_headers(struct encoder_packet *packet, std::vector<uint8_t> &out)
{
	if (!packet || !packet->keyframe || !packet->encoder || !packet->data || packet->size < 4)
		return false;
	const char *codec = obs_encoder_get_codec(packet->encoder);
	if (!codec)
		return false;
	const bool is_hevc = strcmp(codec, "hevc") == 0;
	const bool is_h264 = strcmp(codec, "h264") == 0;
	if (!is_h264 && !is_hevc)
		return false;

	const uint8_t *data = packet->data;
	const size_t size = packet->size;
	bool has_vps = !is_hevc;
	bool has_sps = false;
	bool has_pps = false;
	bool leading_aud = true;
	size_t insert_offset = 0;

	size_t sc_pos = 0, nal_start = 0;
	if (!find_annexb_start_code(data, size, 0, sc_pos, nal_start))
		return false;

	while (nal_start < size) {
		size_t next_sc = size, next_nal = size;
		const bool has_next = find_annexb_start_code(data, size, nal_start, next_sc, next_nal);
		const size_t nal_end = has_next ? next_sc : size;
		if (nal_start < nal_end) {
			const unsigned nal_type = is_hevc ? ((data[nal_start] >> 1) & 0x3F) : (data[nal_start] & 0x1F);
			const bool is_aud = is_hevc ? (nal_type == 35) : (nal_type == 9);
			if (leading_aud) {
				if (is_aud)
					insert_offset = nal_end;
				else
					leading_aud = false;
			}
			if (is_hevc) {
				if (nal_type == 32)
					has_vps = true;
				else if (nal_type == 33)
					has_sps = true;
				else if (nal_type == 34)
					has_pps = true;
			} else {
				if (nal_type == 7)
					has_sps = true;
				else if (nal_type == 8)
					has_pps = true;
			}
		}
		if (!has_next)
			break;
		sc_pos = next_sc;
		nal_start = next_nal;
	}

	if (has_vps && has_sps && has_pps)
		return false;

	uint8_t *extra = nullptr;
	size_t extra_size = 0;
	if (!obs_encoder_get_extra_data(packet->encoder, &extra, &extra_size) || !is_annexb_buffer(extra, extra_size))
		return false;

	out.resize(extra_size + size);
	if (insert_offset > 0)
		memcpy(out.data(), data, insert_offset);
	memcpy(out.data() + insert_offset, extra, extra_size);
	if (insert_offset < size)
		memcpy(out.data() + insert_offset + extra_size, data + insert_offset, size - insert_offset);
	return true;
}

} // namespace
#endif

/*
 * Sets the maximum size for a video fragment. Effective range is
 * 576-1470, with a lower value equating to more packets created,
 * but also better network compatability.
 */
static uint16_t MAX_VIDEO_FRAGMENT_SIZE = 1200;

const int signaling_media_id_length = 16;
const char signaling_media_id_valid_char[] = "0123456789"
					     "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
					     "abcdefghijklmnopqrstuvwxyz";

const std::string user_agent = generate_user_agent();

const char *audio_mid = "0";
const uint8_t audio_payload_type = 111;

const char *video_mid = "1";
const uint8_t video_payload_type = 96;

// ~3 seconds of 8.5 Megabit video
const int video_nack_buffer_size = 4000;

const std::string rtpHeaderExtUriMid = "urn:ietf:params:rtp-hdrext:sdes:mid";
const std::string rtpHeaderExtUriRid = "urn:ietf:params:rtp-hdrext:sdes:rtp-stream-id";

WHIPOutput::WHIPOutput(obs_data_t *, obs_output_t *output)
	: output(output),
	  endpoint_url(),
	  bearer_token(),
	  resource_url(),
	  running(false),
	  lifecycle_mutex(),
	  lifecycle_cv(),
	  lifecycle_thread(),
	  worker_busy(false),
	  start_requested(false),
	  start_accepted(false),
	  stop_requested(false),
	  stop_signal(false),
	  stop_error_code(OBS_OUTPUT_SUCCESS),
	  destroying(false),
	  session_active(false),
	  session_generation(0),
	  base_ssrc(generate_random_u32()),
	  peer_connection(nullptr),
	  audio_track(nullptr),
	  video_track(nullptr),
	  total_bytes_sent(0),
	  connect_time_ms(0),
	  start_time_ns(0),
	  last_audio_timestamp(0),
	  has_audio_timestamp(false)
{
	lifecycle_thread = std::thread(&WHIPOutput::LifecycleLoop, this);
}

WHIPOutput::~WHIPOutput()
{
	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		destroying = true;
		stop_requested = true;
		stop_signal = true;
		start_requested = false;
	}
	lifecycle_cv.notify_all();

	if (lifecycle_thread.joinable()) {
		lifecycle_thread.join();
	}
}

void WHIPOutput::RequestStop(bool signal, int error_code, uint64_t generation)
{
	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		if (generation != 0 && generation != session_generation) {
			return;
		}
		stop_requested = true;
		if (signal) {
			stop_signal = true;
			/* Cancel any pending start from this cycle so stop never executes before start. */
			start_requested = false;
			if (stop_error_code != OBS_OUTPUT_ENCODE_ERROR) {
				stop_error_code = OBS_OUTPUT_SUCCESS;
			}
		}
		if (error_code == OBS_OUTPUT_ENCODE_ERROR) {
			/* Preserve encoder failures even when libobs calls obs_output_force_stop() first. */
			stop_error_code = OBS_OUTPUT_ENCODE_ERROR;
		} else if (!stop_signal && stop_error_code == OBS_OUTPUT_SUCCESS && error_code != OBS_OUTPUT_SUCCESS) {
			stop_error_code = error_code;
		}
	}
	lifecycle_cv.notify_all();
}

void WHIPOutput::LifecycleLoop()
{
	for (;;) {
		bool do_start = false;
		bool do_stop = false;
		bool do_signal = false;
		int err_code = OBS_OUTPUT_SUCCESS;

		{
			std::unique_lock<std::mutex> l(lifecycle_mutex);
			lifecycle_cv.wait(l, [this]() { return start_requested || stop_requested || destroying; });

			if (stop_requested) {
				do_stop = true;
				do_signal = stop_signal;
				err_code = stop_error_code;
				stop_requested = false;
				stop_signal = false;
				stop_error_code = OBS_OUTPUT_SUCCESS;
				if (destroying) {
					start_requested = false;
				}
			} else if (start_requested) {
				do_start = true;
				start_requested = false;
			} else if (destroying) {
				break;
			}
			worker_busy = true;
		}

		if (do_stop) {
			StopThread(do_signal, err_code);
		} else if (do_start) {
			StartThread();
		}

		{
			std::lock_guard<std::mutex> l(lifecycle_mutex);
			worker_busy = false;
		}
		lifecycle_cv.notify_all();
	}
}

bool WHIPOutput::Start()
{
	std::unique_lock<std::mutex> l(lifecycle_mutex);
	lifecycle_cv.wait(l, [this]() { return (!worker_busy && !start_requested && !stop_requested) || destroying; });
	if (destroying) {
		return false;
	}

	if (!obs_output_can_begin_data_capture(output, 0)) {
		return false;
	}
	if (!obs_output_initialize_encoders(output, 0)) {
		return false;
	}

	{
		std::lock_guard<std::mutex> ml(media_mutex);
		videoLayerStates.clear();
		last_audio_timestamp = 0;
		has_audio_timestamp = false;

		for (uint32_t idx = 0; idx < MAX_OUTPUT_VIDEO_ENCODERS; idx++) {
			auto encoder = obs_output_get_video_encoder2(output, idx);
			if (encoder == nullptr) {
				break;
			}

			auto v = std::make_shared<videoLayerState>();
			// base_ssrc is ssrc for audio track. We do `+ 1` for the video, then idx for each Simulcast layer.
			v->ssrc = base_ssrc + 1 + idx;
			v->rid = std::to_string(idx);
			videoLayerStates[encoder] = v;
		}
	}

	start_requested = true;
	start_accepted = true;
	l.unlock();
	lifecycle_cv.notify_all();

	return true;
}

void WHIPOutput::Stop(bool signal)
{
	RequestStop(signal, OBS_OUTPUT_SUCCESS);
}

void WHIPOutput::Data(struct encoder_packet *packet)
{
	if (!packet) {
		RequestStop(false, OBS_OUTPUT_ENCODE_ERROR);
		return;
	}

	std::unique_lock<std::mutex> lock(media_mutex);

	if (audio_track && audio_sr_reporter && packet->type == OBS_ENCODER_AUDIO) {
		int64_t duration = has_audio_timestamp ? std::max<int64_t>(0, packet->dts_usec - last_audio_timestamp)
						       : 0;
		Send(packet->data, packet->size, duration, audio_track, audio_sr_reporter);
		last_audio_timestamp = packet->dts_usec;
		has_audio_timestamp = true;
	} else if (video_track && video_sr_reporter && packet->type == OBS_ENCODER_VIDEO) {
		auto rtp_config = video_sr_reporter->rtpConfig;
		auto it = videoLayerStates.find(packet->encoder);
		auto layerState = (it != videoLayerStates.end()) ? it->second : nullptr;
		if (layerState == nullptr) {
			lock.unlock();
			RequestStop(false, OBS_OUTPUT_ENCODE_ERROR);
			return;
		}

		rtp_config->sequenceNumber = layerState->sequenceNumber;
		rtp_config->ssrc = layerState->ssrc;
		rtp_config->rid = layerState->rid;
		rtp_config->timestamp = layerState->rtpTimestamp;
		int64_t duration = layerState->hasLastVideoTimestamp
					   ? std::max<int64_t>(0, packet->dts_usec - layerState->lastVideoTimestamp)
					   : 0;

#ifdef __ANDROID__
		std::vector<uint8_t> patched;
		if (ensure_whip_keyframe_headers(packet, patched))
			Send(patched.data(), patched.size(), duration, video_track, video_sr_reporter);
		else
			Send(packet->data, packet->size, duration, video_track, video_sr_reporter);
#else
		Send(packet->data, packet->size, duration, video_track, video_sr_reporter);
#endif

		layerState->sequenceNumber = rtp_config->sequenceNumber;
		layerState->lastVideoTimestamp = packet->dts_usec;
		layerState->hasLastVideoTimestamp = true;
		layerState->rtpTimestamp = rtp_config->timestamp;
	}
}

void WHIPOutput::ConfigureAudioTrack(std::string media_stream_id, std::string cname)
{
	if (!obs_output_get_audio_encoder(output, 0)) {
		do_log(LOG_DEBUG, "Not configuring audio track: Audio encoder not assigned");
		return;
	}

	auto media_stream_track_id = std::string(media_stream_id + "-audio");

	uint32_t ssrc = base_ssrc;

	rtc::Description::Audio audio_description(audio_mid, rtc::Description::Direction::SendOnly);
	audio_description.addOpusCodec(audio_payload_type);
	audio_description.addSSRC(ssrc, cname, media_stream_id, media_stream_track_id);
	audio_track = peer_connection->addTrack(audio_description);

	auto rtp_config = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, cname, audio_payload_type,
									rtc::OpusRtpPacketizer::DefaultClockRate);
	auto packetizer = std::make_shared<rtc::OpusRtpPacketizer>(rtp_config);
	audio_sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_config);
	auto nack_responder = std::make_shared<rtc::RtcpNackResponder>();

	packetizer->addToChain(audio_sr_reporter);
	packetizer->addToChain(nack_responder);
	audio_track->setMediaHandler(packetizer);
}

void WHIPOutput::ConfigureVideoTrack(std::string media_stream_id, std::string cname)
{
	if (!obs_output_get_video_encoder(output)) {
		do_log(LOG_DEBUG, "Not configuring video track: Video encoder not assigned");
		return;
	}

	auto media_stream_track_id = std::string(media_stream_id + "-video");
	std::shared_ptr<rtc::RtpPacketizer> packetizer;

	// More predictable SSRC values between audio and video
	uint32_t ssrc = base_ssrc + 1;

	rtc::Description::Video video_description(video_mid, rtc::Description::Direction::SendOnly);
	video_description.addSSRC(ssrc, cname, media_stream_id, media_stream_track_id);

	video_description.addExtMap(rtc::Description::Entry::ExtMap(1, rtpHeaderExtUriMid));
	video_description.addExtMap(rtc::Description::Entry::ExtMap(2, rtpHeaderExtUriRid));

	if (videoLayerStates.size() >= 2) {
		std::vector<std::pair<int, std::string>> sortedRids;

		for (const auto &[encoder, state] : videoLayerStates) {
			sortedRids.push_back({std::stoi(state->rid), state->rid});
		}

		std::sort(sortedRids.begin(), sortedRids.end(),
			  [](const auto &a, const auto &b) { return a.first < b.first; });

		for (const auto &[_, rid] : sortedRids) {
			video_description.addRid(rid);
		}
	}

	auto rtp_config = std::make_shared<rtc::RtpPacketizationConfig>(ssrc, cname, video_payload_type,
#if RTC_VERSION_MAJOR == 0 && RTC_VERSION_MINOR > 22 || RTC_VERSION_MAJOR > 0
									rtc::H264RtpPacketizer::ClockRate);
#else
									rtc::H264RtpPacketizer::defaultClockRate);
#endif

	rtp_config->midId = 1;
	rtp_config->ridId = 2;
	rtp_config->mid = video_mid;

	const obs_encoder_t *encoder = obs_output_get_video_encoder2(output, 0);
	if (!encoder) {
		return;
	}

	OBSDataAutoRelease settings = obs_encoder_get_settings(encoder);
	auto video_bitrate = (int)obs_data_get_int(settings, "bitrate");

	const char *codec = obs_encoder_get_codec(encoder);
	if (strcmp("h264", codec) == 0) {
		video_description.addH264Codec(video_payload_type);
		packetizer = std::make_shared<rtc::H264RtpPacketizer>(rtc::H264RtpPacketizer::Separator::StartSequence,
								      rtp_config, MAX_VIDEO_FRAGMENT_SIZE);
#ifdef ENABLE_HEVC
	} else if (strcmp("hevc", codec) == 0) {
		video_description.addH265Codec(video_payload_type);
		packetizer = std::make_shared<rtc::H265RtpPacketizer>(rtc::H265RtpPacketizer::Separator::StartSequence,
								      rtp_config, MAX_VIDEO_FRAGMENT_SIZE);
#endif
	} else if (strcmp("av1", codec) == 0) {
		video_description.addAV1Codec(video_payload_type);
		packetizer = std::make_shared<rtc::AV1RtpPacketizer>(rtc::AV1RtpPacketizer::Packetization::TemporalUnit,
								     rtp_config, MAX_VIDEO_FRAGMENT_SIZE);
	} else {
		do_log(LOG_ERROR, "Video codec not supported: %s", codec);
		return;
	}

	video_sr_reporter = std::make_shared<rtc::RtcpSrReporter>(rtp_config);
	packetizer->addToChain(video_sr_reporter);
	packetizer->addToChain(std::make_shared<rtc::RtcpNackResponder>(video_nack_buffer_size));

#ifdef __ANDROID__
	/*
	 * Pace at 2.5x the configured bitrate (floor 2 Mbps, no hard upper cap)
	 * with a 2 ms interval to smooth keyframe bursts without starving or
	 * backlogging high-bitrate streams. Skip fixed-rate pacing in unbounded
	 * CQ mode (rate_mode == 0) where actual bitrate can exceed any fixed cap.
	 */
	const bool is_unbounded_cq =
		obs_data_has_default_value(settings, "rate_mode") && obs_data_get_int(settings, "rate_mode") == 0;
	if (video_bitrate > 0 && !is_unbounded_cq) {
		const double pacing_bps = std::max(static_cast<double>(video_bitrate) * 2500.0, 2000000.0);
		packetizer->addToChain(std::make_shared<rtc::PacingHandler>(pacing_bps, std::chrono::milliseconds(2)));
	}
#else
	if (video_bitrate != 0) {
		packetizer->addToChain(std::make_shared<rtc::PacingHandler>(static_cast<double>(video_bitrate * 10000),
									    std::chrono::milliseconds(5)));
	}
#endif

	video_track = peer_connection->addTrack(video_description);
	video_track->setMediaHandler(packetizer);
}

/**
 * @brief Store connect info provided by the service.
 *
 * @return bool
 */
bool WHIPOutput::Init()
{
	obs_service_t *service = obs_output_get_service(output);
	if (!service) {
		obs_output_signal_stop(output, OBS_OUTPUT_ERROR);
		return false;
	}

	endpoint_url = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_SERVER_URL);
	if (endpoint_url.empty()) {
		obs_output_signal_stop(output, OBS_OUTPUT_BAD_PATH);
		return false;
	}

	bearer_token = obs_service_get_connect_info(service, OBS_SERVICE_CONNECT_INFO_BEARER_TOKEN);

	return true;
}

/**
 * @brief Set up the PeerConnection and media tracks.
 *
 * @return bool
 */
bool WHIPOutput::Setup()
{
	rtc::Configuration cfg;

#if RTC_VERSION_MAJOR == 0 && RTC_VERSION_MINOR > 20 || RTC_VERSION_MAJOR > 0
	cfg.disableAutoGathering = true;
#endif

	uint64_t gen = 0;
	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		gen = ++session_generation;
		session_active = true;
	}

	peer_connection = std::make_shared<rtc::PeerConnection>(cfg);

	peer_connection->onStateChange([this, gen](rtc::PeerConnection::State state) {
		switch (state) {
		case rtc::PeerConnection::State::New:
			do_log(LOG_INFO, "PeerConnection state is now: New");
			break;
		case rtc::PeerConnection::State::Connecting:
			do_log(LOG_INFO, "PeerConnection state is now: Connecting");
			start_time_ns.store(os_gettime_ns());
			break;
		case rtc::PeerConnection::State::Connected:
			do_log(LOG_INFO, "PeerConnection state is now: Connected");
			connect_time_ms = (int)((os_gettime_ns() - start_time_ns.load()) / 1000000.0);
			do_log(LOG_INFO, "Connect time: %dms", connect_time_ms.load());
			break;
		case rtc::PeerConnection::State::Disconnected:
			do_log(LOG_INFO, "PeerConnection state is now: Disconnected");
			RequestStop(false, OBS_OUTPUT_DISCONNECTED, gen);
			break;
		case rtc::PeerConnection::State::Failed:
			do_log(LOG_INFO, "PeerConnection state is now: Failed");
			RequestStop(false, OBS_OUTPUT_ERROR, gen);
			break;
		case rtc::PeerConnection::State::Closed:
			do_log(LOG_INFO, "PeerConnection state is now: Closed");
			break;
		}
	});

	std::string media_stream_id, cname;
	media_stream_id.reserve(signaling_media_id_length);
	cname.reserve(signaling_media_id_length);

	for (int i = 0; i < signaling_media_id_length; ++i) {
		media_stream_id += signaling_media_id_valid_char[rand() % (sizeof(signaling_media_id_valid_char) - 1)];

		cname += signaling_media_id_valid_char[rand() % (sizeof(signaling_media_id_valid_char) - 1)];
	}

	ConfigureAudioTrack(media_stream_id, cname);
	ConfigureVideoTrack(media_stream_id, cname);

	peer_connection->setLocalDescription();

	return true;
}

// Given a Link header extract URL/Username/Credential and create rtc::IceServer
// <turn:turn.example.net>; username="user"; credential="myPassword";
//
// https://www.ietf.org/archive/id/draft-ietf-wish-whip-13.html#section-4.4
void WHIPOutput::ParseLinkHeader(std::string val, std::vector<rtc::IceServer> &iceServers)
{
	std::string url, username, password;

	auto extractUrl = [](std::string input) -> std::string {
		auto head = input.find("<") + 1;
		auto tail = input.find(">");

		if (head == std::string::npos || tail == std::string::npos) {
			return "";
		}
		return input.substr(head, tail - head);
	};

	auto extractValue = [](std::string input) -> std::string {
		auto head = input.find("\"") + 1;
		auto tail = input.find_last_of("\"");

		if (head == std::string::npos || tail == std::string::npos) {
			return "";
		}
		return input.substr(head, tail - head);
	};

	while (true) {
		std::string token = val;
		auto pos = token.find(";");
		if (pos != std::string::npos) {
			token = val.substr(0, pos);
		}

		if ((token.find("<stun:", 0) == 0) || (token.find("<turn:", 0) == 0)) {
			url = extractUrl(token);
		} else if (token.find("username=") != std::string::npos) {
			username = extractValue(token);
		} else if (token.find("credential=") != std::string::npos) {
			password = extractValue(token);
		}

		if (pos == std::string::npos) {
			break;
		}
		val.erase(0, pos + 1);
	}

	try {
		auto iceServer = rtc::IceServer(url);
		iceServer.username = username;
		iceServer.password = password;
		iceServers.push_back(iceServer);
	} catch (const std::invalid_argument &err) {
		do_log(LOG_WARNING, "Failed to construct ICE Server from %s: %s", val.c_str(), err.what());
	}
}

bool WHIPOutput::Connect()
{
	struct curl_slist *headers = NULL;
	headers = curl_slist_append(headers, "Content-Type: application/sdp");
	if (!bearer_token.empty()) {
		auto bearer_token_header = std::string("Authorization: Bearer ") + bearer_token;
		headers = curl_slist_append(headers, bearer_token_header.c_str());
	}

	std::string read_buffer;
	std::vector<std::string> http_headers;

	auto offer_sdp = std::string(peer_connection->localDescription().value());

#ifdef DEBUG_SDP
	do_log(LOG_DEBUG, "Offer SDP:\n%s", offer_sdp.c_str());
#endif

	// Add user-agent to our requests
	headers = curl_slist_append(headers, user_agent.c_str());

	char error_buffer[CURL_ERROR_SIZE] = {};

	CURL *c = curl_easy_init();
#ifdef __ANDROID__
	curl_obs_set_android_ca_path(c);
#endif
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_writefunction);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, (void *)&read_buffer);
	curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, curl_header_function);
	curl_easy_setopt(c, CURLOPT_HEADERDATA, (void *)&http_headers);
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(c, CURLOPT_URL, endpoint_url.c_str());
	curl_easy_setopt(c, CURLOPT_POST, 1L);
	curl_easy_setopt(c, CURLOPT_COPYPOSTFIELDS, offer_sdp.c_str());
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_UNRESTRICTED_AUTH, 1L);
	curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error_buffer);

	auto doCleanup = [&](bool connectFailed) {
		curl_easy_cleanup(c);
		curl_slist_free_all(headers);
		if (connectFailed) {
			obs_output_signal_stop(output, OBS_OUTPUT_CONNECT_FAILED);
		}
	};

	auto displayError = [&](const char *what, const char *errorMessage) {
		struct dstr error_message;
		dstr_init_copy(&error_message, obs_module_text(errorMessage));
		dstr_replace(&error_message, "%1", what);
		obs_output_set_last_error(output, error_message.array);
		dstr_free(&error_message);
	};

	CURLcode res = curl_easy_perform(c);
	if (res != CURLE_OK) {
		do_log(LOG_ERROR, "Connect failed: %s", error_buffer[0] ? error_buffer : curl_easy_strerror(res));
		doCleanup(true);
		return false;
	}

	long response_code;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &response_code);
	if (response_code != 201) {
		do_log(LOG_ERROR, "Connect failed: HTTP endpoint returned response code %ld", response_code);
		doCleanup(false);
		obs_output_signal_stop(output, OBS_OUTPUT_INVALID_STREAM);
		return false;
	}

	if (read_buffer.empty()) {
		do_log(LOG_ERROR, "Connect failed: No data returned from HTTP endpoint request");
		doCleanup(true);
		return false;
	}

	long redirect_count = 0;
	curl_easy_getinfo(c, CURLINFO_REDIRECT_COUNT, &redirect_count);

	std::string last_location_header;
	size_t location_header_count = 0;
	for (auto &http_header : http_headers) {
		auto value = value_for_header("location", http_header);
		if (value.empty()) {
			continue;
		}

		location_header_count++;
		last_location_header = value;
	}

	if (location_header_count < static_cast<size_t>(redirect_count) + 1) {
		do_log(LOG_ERROR, "WHIP server did not provide a resource URL via the Location header");
		doCleanup(true);
		return false;
	}

	std::unique_ptr<CURLU, decltype(&curl_url_cleanup)> url_builder(curl_url(), &curl_url_cleanup);
	if (!url_builder) {
		do_log(LOG_ERROR, "Failed to allocate URL builder");
		doCleanup(true);
		return false;
	}

	// Parse Link headers to extract STUN/TURN server configuration URLs
	std::vector<rtc::IceServer> iceServers;
	for (auto &http_header : http_headers) {
		auto value = value_for_header("link", http_header);
		if (value.empty()) {
			continue;
		}

		// Parse multiple links separated by ','
		for (auto end = value.find(","); end != std::string::npos; end = value.find(",")) {
			this->ParseLinkHeader(value.substr(0, end), iceServers);
			value = value.substr(end + 1);
		}
		this->ParseLinkHeader(value, iceServers);
	}

	// If Location header doesn't start with `http` it is a relative URL.
	// Construct a absolute URL using the host of the effective URL
	if (last_location_header.find("http") != 0) {
		char *effective_url = nullptr;
		curl_easy_getinfo(c, CURLINFO_EFFECTIVE_URL, &effective_url);
		if (effective_url == nullptr) {
			do_log(LOG_ERROR, "Failed to build Resource URL");
			doCleanup(true);
			return false;
		}

		curl_url_set(url_builder.get(), CURLUPART_URL, effective_url, 0);
		curl_url_set(url_builder.get(), CURLUPART_PATH, last_location_header.c_str(), 0);
		curl_url_set(url_builder.get(), CURLUPART_QUERY, "", 0);
	} else {
		curl_url_set(url_builder.get(), CURLUPART_URL, last_location_header.c_str(), 0);
	}

	char *url = nullptr;
	CURLUcode rc = curl_url_get(url_builder.get(), CURLUPART_URL, &url, CURLU_NO_DEFAULT_PORT);
	if (rc) {
		do_log(LOG_ERROR, "WHIP server provided a invalid resource URL via the Location header");
		doCleanup(true);
		return false;
	}

	resource_url = url;
	curl_free(url);
	do_log(LOG_DEBUG, "WHIP Resource URL is: %s", resource_url.c_str());
	url_builder.reset();

#ifdef DEBUG_SDP
	do_log(LOG_DEBUG, "Answer SDP:\n%s", read_buffer.c_str());
#endif

	auto response = std::string(read_buffer);
	response.erase(0, response.find("v=0"));

	// If we are sending multiple layers assert that the remote accepted them all
	if (videoLayerStates.size() != 1) {
		auto layersAccepted = simulcast_layers_in_answer(response);
		if (videoLayerStates.size() != layersAccepted) {
			do_log(LOG_ERROR, "WHIP only accepted %lu layers", layersAccepted);
			displayError(std::to_string(layersAccepted).c_str(), "Error.SimulcastLayersRejected");
			doCleanup(true);
			return false;
		}
	}

	try {
		rtc::Description answer(response, "answer");
		peer_connection->setRemoteDescription(answer);
	} catch (const std::invalid_argument &err) {
		do_log(LOG_ERROR, "WHIP server responded with invalid SDP: %s", err.what());
		doCleanup(true);
		struct dstr error_message;
		dstr_init_copy(&error_message, obs_module_text("Error.InvalidSDP"));
		dstr_replace(&error_message, "%1", err.what());
		obs_output_set_last_error(output, error_message.array);
		dstr_free(&error_message);
		return false;
	} catch (const std::exception &err) {
		do_log(LOG_ERROR, "Failed to set remote description: %s", err.what());
		doCleanup(true);
		struct dstr error_message;
		dstr_init_copy(&error_message, obs_module_text("Error.NoRemoteDescription"));
		dstr_replace(&error_message, "%1", err.what());
		obs_output_set_last_error(output, error_message.array);
		dstr_free(&error_message);
		return false;
	}
	doCleanup(false);

#if RTC_VERSION_MAJOR == 0 && RTC_VERSION_MINOR > 20 || RTC_VERSION_MAJOR > 0
	peer_connection->gatherLocalCandidates(iceServers);
#endif

	return true;
}

void WHIPOutput::StartThread()
{
	if (!Init()) {
		{
			std::lock_guard<std::mutex> l(lifecycle_mutex);
			start_accepted = false;
		}
		std::lock_guard<std::mutex> ml(media_mutex);
		videoLayerStates.clear();
		return;
	}

	if (!Setup()) {
		{
			std::lock_guard<std::mutex> l(lifecycle_mutex);
			start_accepted = false;
		}
		std::lock_guard<std::mutex> ml(media_mutex);
		videoLayerStates.clear();
		return;
	}

	if (!Connect()) {
		std::shared_ptr<rtc::PeerConnection> pc;
		{
			std::lock_guard<std::mutex> ml(media_mutex);
			pc = std::move(peer_connection);
			audio_track = nullptr;
			video_track = nullptr;
			audio_sr_reporter = nullptr;
			video_sr_reporter = nullptr;
			videoLayerStates.clear();
			last_audio_timestamp = 0;
			has_audio_timestamp = false;
		}
		{
			std::lock_guard<std::mutex> l(lifecycle_mutex);
			session_active = false;
			start_accepted = false;
		}
		if (pc != nullptr) {
			pc->onStateChange(nullptr);
			pc->close();
		}
		return;
	}

	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		if (stop_requested || destroying) {
			return;
		}
	}

	if (!obs_output_begin_data_capture(output, 0)) {
		do_log(LOG_ERROR, "Failed to begin data capture for WHIP output");
		StopThread(false, OBS_OUTPUT_ERROR);
		return;
	}

	running = true;
	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		start_accepted = false;
	}
}

void WHIPOutput::SendDelete()
{
	if (resource_url.empty()) {
		do_log(LOG_DEBUG, "No resource URL available, not sending DELETE");
		return;
	}

	struct curl_slist *headers = NULL;
	if (!bearer_token.empty()) {
		auto bearer_token_header = std::string("Authorization: Bearer ") + bearer_token;
		headers = curl_slist_append(headers, bearer_token_header.c_str());
	}

	// Add user-agent to our requests
	headers = curl_slist_append(headers, user_agent.c_str());

	char error_buffer[CURL_ERROR_SIZE] = {};

	CURL *c = curl_easy_init();
#ifdef __ANDROID__
	curl_obs_set_android_ca_path(c);
#endif
	curl_easy_setopt(c, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(c, CURLOPT_URL, resource_url.c_str());
	curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, "DELETE");
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_ERRORBUFFER, error_buffer);

	auto doCleanup = [&]() {
		curl_easy_cleanup(c);
		curl_slist_free_all(headers);
	};

	CURLcode res = curl_easy_perform(c);
	if (res != CURLE_OK) {
		do_log(LOG_WARNING, "DELETE request for resource URL failed: %s",
		       error_buffer[0] ? error_buffer : curl_easy_strerror(res));
		doCleanup();
		return;
	}

	long response_code;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &response_code);
	if (response_code != 200) {
		do_log(LOG_WARNING, "DELETE request for resource URL failed. HTTP Code: %ld", response_code);
		doCleanup();
		return;
	}

	do_log(LOG_DEBUG, "Successfully performed DELETE request for resource URL");
	resource_url.clear();
	doCleanup();
}

void WHIPOutput::StopThread(bool signal, int error_code)
{
	bool was_active = false;
	bool was_accepted = false;
	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		was_active = session_active;
		was_accepted = start_accepted;
		session_active = false;
		start_accepted = false;
		++session_generation;
	}

	std::shared_ptr<rtc::PeerConnection> pc;
	{
		std::lock_guard<std::mutex> ml(media_mutex);
		pc = std::move(peer_connection);
		audio_track = nullptr;
		video_track = nullptr;
		audio_sr_reporter = nullptr;
		video_sr_reporter = nullptr;
		videoLayerStates.clear();
		last_audio_timestamp = 0;
		has_audio_timestamp = false;
	}

	if (pc != nullptr) {
		pc->onStateChange(nullptr);
		pc->close();
	}

	SendDelete();

	{
		std::lock_guard<std::mutex> l(lifecycle_mutex);
		if (stop_error_code == OBS_OUTPUT_ENCODE_ERROR) {
			error_code = OBS_OUTPUT_ENCODE_ERROR;
			stop_error_code = OBS_OUTPUT_SUCCESS;
			if (!stop_signal) {
				stop_requested = false;
			}
		}
		if (stop_signal) {
			signal = true;
			stop_signal = false;
			if (stop_error_code == OBS_OUTPUT_SUCCESS) {
				stop_requested = false;
			}
		}
	}

	/*
	 * "signal" exists because we have to preserve the "running" state
	 * across reconnect attempts. If we don't emit a signal if
	 * something calls obs_output_stop() and it's reconnecting, you'll
	 * desync the UI, as the output will be "stopped" and not
	 * "reconnecting", but the "stop" signal will have never been
	 * emitted.
	 */
	if (error_code == OBS_OUTPUT_ENCODE_ERROR) {
		obs_output_signal_stop(output, OBS_OUTPUT_ENCODE_ERROR);
		running = false;
	} else if ((running || was_accepted) && signal) {
		obs_output_signal_stop(output, OBS_OUTPUT_SUCCESS);
		running = false;
	} else if ((was_active || was_accepted) && error_code != OBS_OUTPUT_SUCCESS) {
		obs_output_signal_stop(output, error_code);
	}

	total_bytes_sent = 0;
	connect_time_ms = 0;
	start_time_ns.store(0);
}

void WHIPOutput::Send(void *data, uintptr_t size, int64_t duration, std::shared_ptr<rtc::Track> track,
		      std::shared_ptr<rtc::RtcpSrReporter> rtcp_sr_reporter)
{
	if (track == nullptr || !track->isOpen()) {
		return;
	}
	if (duration < 0) {
		duration = 0;
	}

	std::vector<rtc::byte> sample{(rtc::byte *)data, (rtc::byte *)data + size};

	auto rtp_config = rtcp_sr_reporter->rtpConfig;

	// Sample time is in microseconds, we need to convert it to seconds
	auto elapsed_seconds = double(duration) / (1000.0 * 1000.0);

	// Get elapsed time in clock rate
	uint32_t elapsed_timestamp = rtp_config->secondsToTimestamp(elapsed_seconds);

	// Set new timestamp
	rtp_config->timestamp = rtp_config->timestamp + elapsed_timestamp;

#if RTC_VERSION_MAJOR == 0 && RTC_VERSION_MINOR < 23
	// Get elapsed time in clock rate from last RTCP sender report
	auto report_elapsed_timestamp = rtp_config->timestamp - rtcp_sr_reporter->lastReportedTimestamp();

	// Check if last report was at least 1 second ago
	if (rtp_config->timestampToSeconds(report_elapsed_timestamp) > 1) {
		rtcp_sr_reporter->setNeedsToReport();
	}
#endif

	try {
		track->send(sample);
		total_bytes_sent += sample.size();
	} catch (const std::exception &e) {
		do_log(LOG_ERROR, "error: %s ", e.what());
	}
}

void register_whip_output()
{
	const uint32_t base_flags = OBS_OUTPUT_ENCODED | OBS_OUTPUT_SERVICE | OBS_OUTPUT_MULTI_TRACK_AV;

	const char *audio_codecs = "opus";
#ifdef ENABLE_HEVC
	const char *video_codecs = "h264;hevc;av1";
#else
	const char *video_codecs = "h264;av1";
#endif

	struct obs_output_info info = {};
	info.id = "whip_output";
	info.flags = OBS_OUTPUT_AV | base_flags;
	info.get_name = [](void *) -> const char * {
		return obs_module_text("Output.Name");
	};
	info.create = [](obs_data_t *settings, obs_output_t *output) -> void * {
		return new WHIPOutput(settings, output);
	};
	info.destroy = [](void *priv_data) {
		delete static_cast<WHIPOutput *>(priv_data);
	};
	info.start = [](void *priv_data) -> bool {
		return static_cast<WHIPOutput *>(priv_data)->Start();
	};
	info.stop = [](void *priv_data, uint64_t) {
		static_cast<WHIPOutput *>(priv_data)->Stop();
	};
	info.encoded_packet = [](void *priv_data, struct encoder_packet *packet) {
		static_cast<WHIPOutput *>(priv_data)->Data(packet);
	};
	info.get_defaults = [](obs_data_t *) {
	};
	info.get_properties = [](void *) -> obs_properties_t * {
		return obs_properties_create();
	};
	info.get_total_bytes = [](void *priv_data) -> uint64_t {
		return (uint64_t)static_cast<WHIPOutput *>(priv_data)->GetTotalBytes();
	};
	info.get_connect_time_ms = [](void *priv_data) -> int {
		return static_cast<WHIPOutput *>(priv_data)->GetConnectTime();
	};
	info.encoded_video_codecs = video_codecs;
	info.encoded_audio_codecs = audio_codecs;
	info.protocols = "WHIP";

	obs_register_output(&info);

	info.id = "whip_output_video";
	info.flags = OBS_OUTPUT_VIDEO | base_flags;
	info.encoded_audio_codecs = nullptr;
	obs_register_output(&info);

	info.id = "whip_output_audio";
	info.flags = OBS_OUTPUT_AUDIO | base_flags;
	info.encoded_video_codecs = nullptr;
	info.encoded_audio_codecs = audio_codecs;
	obs_register_output(&info);
}
