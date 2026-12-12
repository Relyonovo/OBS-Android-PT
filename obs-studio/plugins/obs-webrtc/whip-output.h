#pragma once

#include <obs-module.h>
#include <util/curl/curl-helper.h>
#include <util/platform.h>
#include <util/base.h>
#include <util/dstr.h>

#include <string>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <algorithm>

#include <rtc/rtc.hpp>

struct videoLayerState {
	uint16_t sequenceNumber = 0;
	uint32_t rtpTimestamp = 0;
	int64_t lastVideoTimestamp = 0;
	bool hasLastVideoTimestamp = false;
	uint32_t ssrc = 0;
	std::string rid;
};

class WHIPOutput {
public:
	WHIPOutput(obs_data_t *settings, obs_output_t *output);
	~WHIPOutput();

	bool Start();
	void Stop(bool signal = true);
	void Data(struct encoder_packet *packet);

	inline size_t GetTotalBytes() { return total_bytes_sent; }

	inline int GetConnectTime() { return connect_time_ms; }

private:
	void ConfigureAudioTrack(std::string media_stream_id, std::string cname);
	void ConfigureVideoTrack(std::string media_stream_id, std::string cname);
	bool Init();
	bool Setup();
	bool Connect();
	void StartThread();
	void SendDelete();
	void StopThread(bool signal, int error_code);
	void RequestStop(bool signal, int error_code, uint64_t generation = 0);
	void LifecycleLoop();
	void ParseLinkHeader(std::string linkHeader, std::vector<rtc::IceServer> &iceServers);
	void Send(void *data, uintptr_t size, int64_t duration, std::shared_ptr<rtc::Track> track,
		  std::shared_ptr<rtc::RtcpSrReporter> rtcp_sr_reporter);

	obs_output_t *output;

	std::string endpoint_url;
	std::string bearer_token;
	std::string resource_url;

	std::atomic<bool> running;

	std::mutex lifecycle_mutex;
	std::condition_variable lifecycle_cv;
	std::thread lifecycle_thread;
	bool worker_busy;
	bool start_requested;
	bool start_accepted;
	bool stop_requested;
	bool stop_signal;
	int stop_error_code;
	bool destroying;
	bool session_active;
	uint64_t session_generation;

	std::mutex media_mutex;

	uint32_t base_ssrc;
	std::shared_ptr<rtc::PeerConnection> peer_connection;
	std::shared_ptr<rtc::Track> audio_track;
	std::shared_ptr<rtc::Track> video_track;
	std::shared_ptr<rtc::RtcpSrReporter> audio_sr_reporter;
	std::shared_ptr<rtc::RtcpSrReporter> video_sr_reporter;

	std::map<obs_encoder_t *, std::shared_ptr<videoLayerState>> videoLayerStates;

	std::atomic<size_t> total_bytes_sent;
	std::atomic<int> connect_time_ms;
	std::atomic<int64_t> start_time_ns;
	int64_t last_audio_timestamp;
	bool has_audio_timestamp;
};

void register_whip_output();
