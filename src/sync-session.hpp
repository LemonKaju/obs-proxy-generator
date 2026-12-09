#pragma once

#include <obs.h>

#include "config.hpp"
#include "main-profile.hpp"
#include "sync-mux-output.hpp"

#include <atomic>
#include <deque>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

/*
 * One extra output (proxy / scaled copy / audio-only) that runs in lockstep
 * with OBS's main recording (or streaming) output.
 */
struct ExtraOutput {
	std::string label;
	OutputConfig cfg;
	SyncTarget target = SyncTarget::Recording;
	const FormatInfo *format = nullptr; // resolved container

	obs_output_t *output = nullptr;
	/* For audio-only outputs this is an "anchor" encoder that only exists to
	 * put the output on the encoder group's start frame. */
	obs_encoder_t *video_encoder = nullptr;
	std::vector<obs_encoder_t *> audio_encoders; // our own (not shared) audio encoders
	/* raw recordings: audio-only output that runs `audio_encoders` from before
	 * the recording starts and hands their packets to `output` */
	obs_output_t *keeper = nullptr;
	std::atomic<bool> begun{false}; // raw recordings: capture started on the first frame
	bool on_mix = false;            // raw recordings: encoder on a GPU-scaled video mix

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
	/* --- recordings without libobs encoders (ffmpeg_output), see sync-session-raw.cpp --- */
	bool raw = false;
	MainProfileInfo main_info;
	bool PrepareRaw();
	bool CreateExtraRaw(const OutputConfig &cfg, uint32_t base_cx, uint32_t base_cy);
	void AttachAudioRaw(ExtraOutput &x);
	void StartExtrasRaw();
	void OnMainStoppedRaw();
	void ResolveRawPlan(int attempt);
	void ApplyRawPlan(int64_t count, std::vector<int64_t> tail, double audio_span_sec, const char *source);
	/* counts the recording's packets (non-AVI files); joined on teardown */
	std::thread probe_thread;
	std::atomic<bool> probe_cancel{false};
	void DisconnectRaw();
	void ResolveAudioStartLocked();
	void SetAudioStart(uint64_t ts_ns, const char *why);
	void ResolveNames(std::string &dir, std::string &stem);
	/* first video input (before the recording's): every frame delivered */
	static void RawFrameFirst(void *param, struct video_data *frame);
	/* re-appended behind the recording's input until its first frame */
	static void RawFrameAfterMain(void *param, struct video_data *frame);
	/* audio input called before the recording's (audio inputs run newest first) */
	static void RawAudio(void *param, size_t mix_idx, struct audio_data *data);
	static void OnMainActivate(void *param, calldata_t *cd);
	static void OnKeeperPacket(struct encoder_packet *pkt, void *param);
	/* GPU-scaled outputs live on video mixes of their own (own frame stream,
	 * same timestamps): one watcher per mix starts them on the frame whose
	 * timestamp is the recording's first, once that is decided. */
	struct MixWatch {
		SyncSession *self = nullptr;
		video_t *video = nullptr;
		obs_encoder_t *warm = nullptr;     // keeps the mix rendering before the start
		obs_output_t *warm_out = nullptr;
		bool connected = false;
		std::atomic<bool> started{false};
		std::vector<ExtraOutput *> extras;
	};
	std::vector<std::unique_ptr<MixWatch>> raw_mixes;
	std::atomic<uint64_t> raw_decided_ts{0}; // last frame the probe saw the recording not start on
	std::atomic<bool> raw_main_activated{false};
	bool raw_main_starting = false; // the recording's "starting" signal was seen
	static void OnMainStarting(void *param, calldata_t *cd);
	void SetUpMixWatches();
	static void RawMixFrame(void *param, struct video_data *frame);
	video_t *raw_video = nullptr;
	audio_t *raw_audio = nullptr;
	size_t raw_audio_mix = 0;
	bool raw_first_connected = false;
	std::atomic<bool> raw_after_connected{false};
	std::atomic<bool> raw_audio_connected{false};
	static const size_t RAW_RING = 16384;
	std::vector<uint64_t> raw_ring = std::vector<uint64_t>(RAW_RING); // frame timestamps by delivery index
	std::atomic<uint64_t> raw_deliveries{0};
	int raw_stale_total = -1;
	bool raw_seen_zero = false;
	std::atomic<bool> raw_started{false};
	uint64_t raw_t0_index = 0;
	uint64_t raw_t0_ts = 0;
	uint64_t raw_stop_deliveries = 0;
	struct AudioRec {
		uint64_t ts;
		uint64_t end;
		int64_t delivery; // latest video delivery started then (-1: none)
	};
	std::mutex raw_audio_mutex;
	std::vector<AudioRec> raw_audio_recs;
	bool raw_audio_start_known = false;
	uint64_t raw_audio_start_ns = 0;

	SyncSession() = default;

	/* Runs `fn` on the UI thread after `ms` (< 0: next event-loop pass),
	 * unless the session has been torn down by then. */
	void Later(int ms, std::function<void(SyncSession &)> fn);
	bool torn_down = false; // UI thread
	std::string main_file_path; // the recording's own file ("" if none)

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
