#pragma once

#include <obs.h>

#include "sync-mux-output.hpp"

#include <atomic>
#include <deque>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/*
 * One extra output (proxy / scaled copy / audio-only) that runs in lockstep
 * with OBS's main recording output.
 */
struct ExtraOutput {
	std::string label;
	std::string suffix; // appended to the main file stem, e.g. "_Proxy"
	std::string subdir; // relative to the main file directory, e.g. "Proxies"

	obs_output_t *output = nullptr;
	obs_encoder_t *video_encoder = nullptr;
	obs_encoder_t *audio_encoder = nullptr;

	/* Started instead of `output` when the real output fails to start, so
	 * that the encoder group (and thus the main recording) is not stalled. */
	obs_output_t *null_output = nullptr;

	std::string path;
	bool is_gate = false; // sync gate (see RegisterGateEncoder), output is a null output
	bool started = false;
	std::atomic<bool> stopped{false};

	std::atomic<int64_t> first_video_dts{INT64_MIN};
	std::atomic<int64_t> video_packets{0};
	const std::atomic<uint64_t> *stop_ns = nullptr; // owned by the session

	/* debug: packet trace around the stop point */
	std::mutex trace_mutex;
	std::vector<std::pair<int, int64_t>> trace; // (type, sys_dts_usec)
};

void TracePacket(std::mutex &m, std::vector<std::pair<int, int64_t>> &trace, const struct encoder_packet *pkt);

/*
 * Lifetime of one OBS recording (STARTING -> all extra outputs stopped).
 */
class SyncSession : public std::enable_shared_from_this<SyncSession> {
public:
	static std::shared_ptr<SyncSession> Create();
	~SyncSession();

	/* Called from OBS_FRONTEND_EVENT_RECORDING_STARTING (UI thread). */
	bool Prepare();
	/* Queued right after the main output was started (UI thread). */
	void StartExtras();
	/* OBS_FRONTEND_EVENT_RECORDING_STOPPED */
	void OnMainStopped();

	bool Finished() const;
	void Teardown();

	/* Used when a new recording starts while this one is still finishing:
	 * force-stops our outputs and waits (bounded) until their encoders are
	 * idle, so the main encoder is free to join a new group. */
	void ForceStopAndWait(uint64_t timeout_ns);
	void StopExtras(bool force);

private:
	SyncSession() = default;

	obs_encoder_t *FindMainVideoEncoder();
	bool CreateProxy(uint32_t base_cx, uint32_t base_cy);
	bool CreateGate();
	void StartGate();
	void StartNullFallback(ExtraOutput &extra);
	void LogSummary();

	static void OnMainStopping(void *param, calldata_t *cd);
	static void OnExtraStop(void *param, calldata_t *cd);
	static void OnMainPacket(obs_output_t *output, struct encoder_packet *pkt, struct encoder_packet_time *pkt_time,
				 void *param);
	static void OnExtraPacket(obs_output_t *output, struct encoder_packet *pkt,
				  struct encoder_packet_time *pkt_time, void *param);

	obs_output_t *main_output = nullptr;
	obs_encoder_t *main_video_encoder = nullptr;
	obs_encoder_group_t *group = nullptr;
	bool grouped = false;
	bool main_stopped = false;
	bool signals_connected = false;

	std::vector<std::unique_ptr<ExtraOutput>> extras;

	std::mutex main_trace_mutex;
	std::vector<std::pair<int, int64_t>> main_trace;

	/* What the main recording keeps, tracked in its muxer's arrival order. */
	void ResolvePlanLocked(const char *why);
	std::shared_ptr<CutPlan> plan = std::make_shared<CutPlan>();
	std::mutex main_mutex;
	bool cut_resolved = false;
	int64_t main_kept_video = 0;
	int64_t main_first_pts = INT64_MIN;
	std::deque<int64_t> main_tail_pts;
	int64_t main_audio_last = INT64_MIN;

	std::atomic<int64_t> main_first_video_dts{INT64_MIN};
	std::atomic<int64_t> main_video_packets{0};

	uint64_t stop_wait_ns = 0;
	std::atomic<uint64_t> stop_called_ns{0};
	uint64_t frame_interval_ns = 0;
	uint64_t stop_frame_phase_ns = 0;
};
