#pragma once

#include <obs.h>

#include "config.hpp"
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
 * with OBS's main recording (or streaming) output.
 */
struct ExtraOutput {
	std::string label;
	OutputConfig cfg;
	const FormatInfo *format = nullptr; // resolved container

	obs_output_t *output = nullptr;
	/* For audio-only outputs this is an "anchor" encoder that only exists to
	 * put the output on the encoder group's start frame. */
	obs_encoder_t *video_encoder = nullptr;
	std::vector<obs_encoder_t *> audio_encoders; // our own (not shared) audio encoders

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
 * Lifetime of one OBS recording/stream (STARTING -> all extra outputs stopped).
 */
class SyncSession : public std::enable_shared_from_this<SyncSession> {
public:
	static std::shared_ptr<SyncSession> Create(SyncTarget target, const std::vector<OutputConfig> &outputs);
	~SyncSession();

	SyncTarget Target() const { return target; }

	/* Called from the *_STARTING frontend event (UI thread). */
	bool Prepare();
	/* Queued right after the main output was started (UI thread). */
	void StartExtras();
	/* *_STOPPED frontend event */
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
	bool CreateExtra(const OutputConfig &cfg, uint32_t base_cx, uint32_t base_cy);
	std::vector<OutputConfig> SplitPerTrack(const OutputConfig &cfg);
	void AttachAudio(ExtraOutput &x);
	std::string MakePath(const ExtraOutput &x, const std::string &dir, const std::string &stem);
	bool CreateGate();
	void StartGate();
	void StartNullFallback(ExtraOutput &extra);
	void LogSummary();

	static void OnMainStopping(void *param, calldata_t *cd);
	static void OnExtraStop(void *param, calldata_t *cd);
	/* Every packet the main output's muxer receives, in its arrival order. */
	static void HandleMainPacket(struct encoder_packet *pkt, void *param);
#if LIBOBS_API_MAJOR_VER >= 31
	static void OnMainPacket(obs_output_t *output, struct encoder_packet *pkt, struct encoder_packet_time *pkt_time,
				 void *param);
	static void OnExtraPacket(obs_output_t *output, struct encoder_packet *pkt,
				  struct encoder_packet_time *pkt_time, void *param);
#endif
	/* OBS 30 has no output packet callbacks: an observer output on the main
	 * output's own encoders receives the same interleaved packet stream. */
	obs_output_t *observer = nullptr;
	void StartObserver();

	SyncTarget target = SyncTarget::Recording;
	std::vector<OutputConfig> configs;
	std::string main_format; // our format id used for "same"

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
	std::deque<int64_t> main_tail_pts; // arrival (decode) order
	int64_t main_audio_last = INT64_MIN;
	int64_t main_audio_prev = INT64_MIN; // the kept audio packet before main_audio_last
	/* OBS < 33 Hybrid MP4 (mp4_output) never writes the last packet of each
	 * track: its final flush only wrote packets whose duration it knew. */
	bool main_drops_last_packet = false;

	std::atomic<int64_t> main_first_video_dts{INT64_MIN};
	std::atomic<int64_t> main_video_packets{0};

	uint64_t stop_wait_ns = 0;
	std::atomic<uint64_t> stop_called_ns{0};
	uint64_t frame_interval_ns = 0;
	uint64_t stop_frame_phase_ns = 0;
};
