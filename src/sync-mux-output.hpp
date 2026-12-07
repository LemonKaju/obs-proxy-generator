#pragma once

#include <obs.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/*
 * What the main recording actually kept, derived from the order in which its
 * packets reached its muxer (see SyncSession::OnMainPacket). The sync muxer
 * output reproduces exactly this at the tail.
 */
struct CutPlan {
	std::mutex mutex;
	bool resolved = false;

	/* Number of video frames the main recording kept. */
	int64_t video_count = 0;
	/* Sorted pts (relative to the first frame, in frame units) of the last
	 * kept frames; element k belongs to frame index video_count - size + k. */
	std::vector<int64_t> video_tail_pts;
	/* Largest sys_dts_usec of a kept audio packet (track 0), or INT64_MIN. */
	int64_t audio_last_sys_dts = INT64_MIN;
	/* Duration of one main audio packet; the main audio ends at
	 * audio_last_sys_dts + audio_frame_usec. 0 = unknown. */
	double audio_frame_usec = 0.0;

	/* Recording without libobs encoders (ffmpeg_output: Lossless / custom
	 * FFmpeg). Our audio comes from encoders that started before the
	 * recording; it is cut to [audio_start_usec, audio_end_usec) of the
	 * system clock (raw PCM to the sample, other codecs to the nearest packet
	 * boundary) and moved to start at 0. */
	bool raw = false;
	double audio_start_usec = -1.0; // < 0: not known yet
	double audio_end_usec = 0.0;    // valid once resolved; 0 = unknown
};

/*
 * Encoded A/V output that drives obs-ffmpeg-mux directly (same pipe protocol
 * as OBS's ffmpeg_muxer) but holds back the last few seconds of packets so
 * that, at stop, it can write exactly the frames/timestamps the main
 * recording kept.
 */
extern const char *SYNC_MUX_OUTPUT_ID;
/* Same muxer for ffmpeg_output recordings: video-only as far as libobs is
 * concerned (audio is pushed in with SyncMuxPushAudio), started in two steps:
 * obs_output_start() prepares (encoders initialized, nothing captured yet),
 * SyncMuxOpen() names the file and SyncMuxBegin() starts capturing. */
extern const char *SYNC_MUX_RAW_OUTPUT_ID;
void RegisterSyncMuxOutput();
void SyncMuxSetPlan(obs_output_t *output, std::shared_ptr<CutPlan> plan);
/* Finalize with whatever has been received (fallback when packets stop). */
void SyncMuxFinalizeNow(obs_output_t *output);

/* Raw-recording mode (SYNC_MUX_RAW_OUTPUT_ID) */
void SyncMuxSetExternalAudio(obs_output_t *output, const std::vector<obs_encoder_t *> &encoders);
bool SyncMuxOpen(obs_output_t *output, const std::string &path);
/* Starts capture (video encoder connects); may be called on the video thread. */
bool SyncMuxBegin(obs_output_t *output);
/* An audio packet of external encoder `pkt->track_idx`. */
void SyncMuxPushAudio(obs_output_t *output, struct encoder_packet *pkt);
/* Re-examine buffered audio after the plan's audio start became known. */
void SyncMuxPlanUpdated(obs_output_t *output);
