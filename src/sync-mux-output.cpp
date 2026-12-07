/*
 * Sync muxer output.
 *
 * The process/pipe handling follows OBS's plugins/obs-ffmpeg/obs-ffmpeg-mux.c
 * (Copyright (C) 2023 Lain Bailey, GPL-2.0-or-later) so that the stock
 * obs-ffmpeg-mux helper shipped with OBS does the actual container writing.
 */

#include "sync-mux-output.hpp"
#include "coreaudio-aac.hpp"

#include <obs-module.h>
#include <util/dstr.h>
#include <util/pipe.h>
#include <util/platform.h>

#include <plugin-support.h>

#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#define FFMPEG_MUX "obs-ffmpeg-mux.exe"
#else
#include <dlfcn.h>
#define FFMPEG_MUX "obs-ffmpeg-mux"
#endif

const char *SYNC_MUX_OUTPUT_ID = "obs_proxy_generator_sync_mux";
const char *SYNC_MUX_RAW_OUTPUT_ID = "obs_proxy_generator_sync_mux_raw";

/* Wire format shared with obs-ffmpeg-mux (plugins/obs-ffmpeg/ffmpeg-mux/ffmpeg-mux.h),
 * unchanged from OBS 30.2 to 33.0. */
enum ffm_packet_type {
	FFM_PACKET_VIDEO,
	FFM_PACKET_AUDIO,
	FFM_PACKET_CHANGE_FILE,
};

struct ffm_packet_info {
	int64_t pts;
	int64_t dts;
	uint32_t size;
	uint32_t index;
	enum ffm_packet_type type;
	bool keyframe;
};

/* Packets newer than this (relative to the newest received packet) are held
 * back until the main recording's cut is known. Must exceed the main
 * encoder's worst-case latency. */
static const int64_t HOLD_USEC = 3000000;

#define mlog(level, fmt, ...) \
	obs_log(level, "[sync-mux: '%s'] " fmt, obs_output_get_name(m->output), ##__VA_ARGS__)

struct SyncMux {
	obs_output_t *output = nullptr;

	std::mutex mutex;
	os_process_pipe_t *pipe = nullptr;
	std::string path;
	bool active = false;
	bool sent_headers = false;
	bool stopping = false;
	bool finalized = false;
	int64_t stop_usec = 0;
	uint64_t total_bytes = 0;

	/* settings */
	bool audio_only = false;  // video packets (from the anchor encoder) are not written
	bool exact = true;        // false: video cut like ffmpeg_muxer (B-frames possible)
	uint64_t split_bytes = 0; // 0 = never split
	std::string base_path;    // path without extension, for split parts
	std::string ext;

	/* file splitting */
	int part = 1;
	uint64_t cur_size = 0;
	bool found_video = false;
	int64_t video_offset = 0;
	bool found_audio[MAX_AUDIO_MIXES] = {};
	int64_t audio_offsets[MAX_AUDIO_MIXES] = {};

	/* samples of track 0 written to the current part, and finished parts */
	uint64_t samples_written = 0;
	std::vector<std::pair<std::string, uint64_t>> parts;

	std::shared_ptr<CutPlan> plan;
	std::deque<encoder_packet> held;

	/* raw-recording mode (SYNC_MUX_RAW_OUTPUT_ID) */
	bool raw = false;
	bool begun = false;
	std::vector<obs_encoder_t *> ext_audio; // owned by the session
	std::deque<encoder_packet> pre_audio;   // until the plan's audio start is known
	bool audio_based[MAX_AUDIO_MIXES] = {};
	int64_t audio_base[MAX_AUDIO_MIXES] = {};

	int64_t first_video_pts = INT64_MIN;
	int64_t max_video_index = -1;
	int64_t max_audio_sys_dts = INT64_MIN;
	double max_audio_frame_usec = 0.0; // duration of that packet
	int64_t max_video_sys_dts = INT64_MIN;
	int64_t written_video = 0;
	int64_t packets_written = 0;
	int64_t received_video = 0;
};

/* Audio encoder of track `idx`: our external ones (raw mode) or the output's. */
static obs_encoder_t *audio_enc(SyncMux *m, size_t idx)
{
	if (m->raw)
		return idx < m->ext_audio.size() ? m->ext_audio[idx] : nullptr;
	return obs_output_get_audio_encoder(m->output, idx);
}

/* ------------------------------------------------------------------------- */
/* obs-ffmpeg-mux command line                                               */

static uint32_t (*get_priming_samples)(const obs_encoder_t *) = nullptr;

static void resolve_optional_api()
{
#ifdef _WIN32
	HMODULE obs = GetModuleHandleW(L"obs.dll");
	if (obs)
		get_priming_samples = reinterpret_cast<uint32_t (*)(const obs_encoder_t *)>(
			GetProcAddress(obs, "obs_encoder_get_priming_samples"));
#else
	get_priming_samples = reinterpret_cast<uint32_t (*)(const obs_encoder_t *)>(
		dlsym(RTLD_DEFAULT, "obs_encoder_get_priming_samples"));
#endif
}

/* FFmpeg enum values (libavutil/pixfmt.h), stable ABI. */
enum {
	PRI_BT709 = 1,
	PRI_SMPTE170M = 6,
	PRI_BT2020 = 9,
	TRC_BT709 = 1,
	TRC_SMPTE170M = 6,
	TRC_IEC61966_2_1 = 13,
	TRC_SMPTE2084 = 16,
	TRC_ARIB_STD_B67 = 18,
	SPC_BT709 = 1,
	SPC_SMPTE170M = 6,
	SPC_BT2020_NCL = 9,
	RANGE_MPEG = 1,
	RANGE_JPEG = 2,
	CHROMA_UNSPECIFIED = 0,
	CHROMA_LEFT = 1,
	CHROMA_CENTER = 2,
	CHROMA_TOPLEFT = 3,
};

static int chroma_location(enum video_format format, int spc)
{
	switch (format) {
	case VIDEO_FORMAT_I420:
	case VIDEO_FORMAT_NV12:
	case VIDEO_FORMAT_I010:
	case VIDEO_FORMAT_P010:
	case VIDEO_FORMAT_I40A:
		return spc == SPC_BT2020_NCL ? CHROMA_TOPLEFT : CHROMA_LEFT;
	case VIDEO_FORMAT_I422:
	case VIDEO_FORMAT_YUY2:
	case VIDEO_FORMAT_YVYU:
	case VIDEO_FORMAT_UYVY:
	case VIDEO_FORMAT_I210:
	case VIDEO_FORMAT_P216:
	case VIDEO_FORMAT_I42A:
		return CHROMA_LEFT;
	case VIDEO_FORMAT_I444:
	case VIDEO_FORMAT_I412:
	case VIDEO_FORMAT_P416:
	case VIDEO_FORMAT_YUVA:
		return CHROMA_CENTER;
	default:
		return CHROMA_UNSPECIFIED;
	}
}

static void add_video_params(SyncMux *m, os_process_args_t *args, obs_encoder_t *venc)
{
	obs_data_t *settings = obs_encoder_get_settings(venc);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	obs_data_release(settings);

	const struct video_output_info *info = video_output_get_info(obs_get_video());
	int pri = 0, trc = 0, spc = 0;
	switch (info->colorspace) {
	case VIDEO_CS_601:
		pri = PRI_SMPTE170M;
		trc = TRC_SMPTE170M;
		spc = SPC_SMPTE170M;
		break;
	case VIDEO_CS_DEFAULT:
	case VIDEO_CS_709:
		pri = PRI_BT709;
		trc = TRC_BT709;
		spc = SPC_BT709;
		break;
	case VIDEO_CS_SRGB:
		pri = PRI_BT709;
		trc = TRC_IEC61966_2_1;
		spc = SPC_BT709;
		break;
	case VIDEO_CS_2100_PQ:
		pri = PRI_BT2020;
		trc = TRC_SMPTE2084;
		spc = SPC_BT2020_NCL;
		break;
	case VIDEO_CS_2100_HLG:
		pri = PRI_BT2020;
		trc = TRC_ARIB_STD_B67;
		spc = SPC_BT2020_NCL;
		break;
	}
	const int range = info->range == VIDEO_RANGE_FULL ? RANGE_JPEG : RANGE_MPEG;
	const int max_lum = trc == TRC_SMPTE2084 ? (int)obs_get_video_hdr_nominal_peak_level()
						 : (trc == TRC_ARIB_STD_B67 ? 1000 : 0);

	os_process_args_add_arg(args, obs_encoder_get_codec(venc));
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", (int)obs_output_get_width(m->output));
	os_process_args_add_argf(args, "%d", (int)obs_output_get_height(m->output));
	os_process_args_add_argf(args, "%d", pri);
	os_process_args_add_argf(args, "%d", trc);
	os_process_args_add_argf(args, "%d", spc);
	os_process_args_add_argf(args, "%d", range);
	os_process_args_add_argf(args, "%d", chroma_location(info->format, spc));
	os_process_args_add_argf(args, "%d", max_lum);
	os_process_args_add_argf(args, "%d", (int)info->fps_num);
	os_process_args_add_argf(args, "%d", (int)info->fps_den);
	os_process_args_add_argf(args, "%d", 0); /* codec tag */
}

static void add_audio_params(os_process_args_t *args, obs_encoder_t *aenc, bool mid_stream)
{
	obs_data_t *settings = obs_encoder_get_settings(aenc);
	int bitrate = (int)obs_data_get_int(settings, "bitrate");
	obs_data_release(settings);

	os_process_args_add_arg(args, obs_encoder_get_name(aenc));
	os_process_args_add_argf(args, "%d", bitrate);
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_sample_rate(aenc));
	os_process_args_add_argf(args, "%d", (int)obs_encoder_get_frame_size(aenc));
	/* obs-ffmpeg-mux of OBS 32+ expects the encoder priming (padding). */
	if (obs_get_version() >= MAKE_SEMANTIC_VERSION(32, 0, 0)) {
		/* Raw mode cuts the audio in mid-stream: there is no priming left. */
		int priming = mid_stream ? 0 : CoreAudioVbrPriming(aenc);
		if (priming < 0)
			priming = get_priming_samples ? (int)get_priming_samples(aenc) : 0;
		os_process_args_add_argf(args, "%d", priming);
	}
	os_process_args_add_argf(args, "%d", (int)audio_output_get_channels(obs_get_audio()));
}

static os_process_args_t *build_args(SyncMux *m)
{
	obs_encoder_t *venc = obs_output_get_video_encoder(m->output);
	obs_encoder_t *aencs[MAX_AUDIO_MIXES];
	int tracks = 0;
	while (tracks < MAX_AUDIO_MIXES) {
		obs_encoder_t *a = audio_enc(m, (size_t)tracks);
		if (!a)
			break;
		aencs[tracks++] = a;
	}

	char *exe = os_get_executable_path_ptr(FFMPEG_MUX);
	os_process_args_t *args = os_process_args_create(exe);
	bfree(exe);

	os_process_args_add_arg(args, m->path.c_str());
	if (m->audio_only)
		venc = nullptr;
	os_process_args_add_argf(args, "%d", venc ? 1 : 0);
	os_process_args_add_argf(args, "%d", tracks);
	if (venc)
		add_video_params(m, args, venc);
	if (tracks) {
		os_process_args_add_arg(args, obs_encoder_get_codec(aencs[0]));
		for (int i = 0; i < tracks; i++)
			add_audio_params(args, aencs[i], m->raw);
	}
	os_process_args_add_arg(args, ""); /* stream key */
	obs_data_t *settings = obs_output_get_settings(m->output);
	os_process_args_add_arg(args, obs_data_get_string(settings, "muxer_settings"));
	obs_data_release(settings);
	return args;
}

/* ------------------------------------------------------------------------- */
/* Pipe I/O (caller holds m->mutex)                                          */

static bool write_raw(SyncMux *m, const ffm_packet_info &info, const uint8_t *data)
{
	if (!m->pipe)
		return false;
	if (os_process_pipe_write(m->pipe, (const uint8_t *)&info, sizeof(info)) != sizeof(info))
		return false;
	if (info.size && os_process_pipe_write(m->pipe, data, info.size) != info.size)
		return false;
	m->total_bytes += info.size;
	return true;
}

struct AudioPacketInfo {
	double frame_usec = 0.0;
	double sample_rate = 0.0;
	size_t pcm_frame_bytes = 0; // bytes per sample frame for raw PCM, else 0
};

static AudioPacketInfo audio_packet_info(SyncMux *m, const encoder_packet &pkt)
{
	AudioPacketInfo ai;
	obs_encoder_t *aenc = audio_enc(m, pkt.track_idx);
	ai.sample_rate = aenc ? (double)obs_encoder_get_sample_rate(aenc) : 0.0;
	if (ai.sample_rate <= 0.0)
		ai.sample_rate = pkt.timebase_den > 0 ? (double)pkt.timebase_den : 48000.0;
	const char *codec = aenc ? obs_encoder_get_codec(aenc) : "";
	size_t bps = 0;
	if (strcmp(codec, "pcm_s16le") == 0)
		bps = 2;
	else if (strcmp(codec, "pcm_s24le") == 0)
		bps = 3;
	else if (strcmp(codec, "pcm_f32le") == 0)
		bps = 4;
	if (bps)
		ai.pcm_frame_bytes = bps * audio_output_get_channels(obs_get_audio());
	const double samples = ai.pcm_frame_bytes ? (double)(pkt.size / ai.pcm_frame_bytes)
						  : (aenc ? (double)obs_encoder_get_frame_size(aenc) : 1024.0);
	ai.frame_usec = samples * 1000000.0 / ai.sample_rate;
	return ai;
}

static bool send_headers(SyncMux *m);

/* Starts the next part of a size-split file (same protocol as OBS's own
 * file splitting: CHANGE_FILE, headers again, timestamps restart at 0). */
static bool change_file(SyncMux *m)
{
	m->parts.emplace_back(m->path, m->samples_written);
	m->samples_written = 0;
	m->part++;
	m->path = m->base_path + "_part" + std::to_string(m->part) + m->ext;
	ffm_packet_info info = {};
	info.type = FFM_PACKET_CHANGE_FILE;
	info.size = (uint32_t)m->path.size();
	if (!write_raw(m, info, (const uint8_t *)m->path.data()))
		return false;
	if (!send_headers(m))
		return false;
	m->cur_size = 0;
	m->found_video = false;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++)
		m->found_audio[i] = false;
	mlog(LOG_INFO, "split: continuing in '%s'", m->path.c_str());
	return true;
}

static bool write_packet(SyncMux *m, const encoder_packet &pkt, int64_t pts, int64_t dts, size_t size)
{
	const bool video = pkt.type == OBS_ENCODER_VIDEO;
	if (video && m->audio_only)
		return true;

	if (m->split_bytes && m->cur_size && m->cur_size + size > m->split_bytes &&
	    (m->audio_only || (video && pkt.keyframe))) {
		if (!change_file(m))
			return false;
	}

	/* From the second part on, every stream starts at 0 again. */
	if (m->part > 1) {
		const size_t t = pkt.track_idx < MAX_AUDIO_MIXES ? pkt.track_idx : 0;
		if (video && !m->found_video) {
			m->found_video = true;
			m->video_offset = pts;
		} else if (!video && !m->found_audio[t]) {
			m->found_audio[t] = true;
			m->audio_offsets[t] = dts;
		}
		const int64_t off = video ? m->video_offset : m->audio_offsets[t];
		pts -= off;
		dts -= off;
	}

	ffm_packet_info info = {};
	info.pts = pts;
	info.dts = dts;
	info.size = (uint32_t)size;
	info.index = (uint32_t)pkt.track_idx;
	info.type = video ? FFM_PACKET_VIDEO : FFM_PACKET_AUDIO;
	info.keyframe = pkt.keyframe;
	if (!write_raw(m, info, pkt.data))
		return false;
	m->packets_written++;
	m->cur_size += size;
	if (!video && pkt.track_idx == 0) {
		const AudioPacketInfo ai = audio_packet_info(m, pkt);
		m->samples_written += ai.pcm_frame_bytes ? size / ai.pcm_frame_bytes
							 : (uint64_t)(ai.frame_usec * ai.sample_rate / 1000000.0 + 0.5);
	}
	return true;
}

static bool write_packet(SyncMux *m, const encoder_packet &pkt, int64_t pts, int64_t dts)
{
	return write_packet(m, pkt, pts, dts, pkt.size);
}

static bool send_headers(SyncMux *m)
{
	obs_encoder_t *venc = obs_output_get_video_encoder(m->output);
	uint8_t *data = nullptr;
	size_t size = 0;

	if (venc && !m->audio_only) {
		if (!obs_encoder_get_extra_data(venc, &data, &size))
			return false;
		ffm_packet_info info = {};
		info.size = (uint32_t)size;
		info.type = FFM_PACKET_VIDEO;
		if (!write_raw(m, info, data))
			return false;
	}
	for (size_t idx = 0;; idx++) {
		obs_encoder_t *aenc = audio_enc(m, idx);
		if (!aenc)
			break;
		data = nullptr;
		size = 0;
		if (!obs_encoder_get_extra_data(aenc, &data, &size))
			return false;
		ffm_packet_info info = {};
		info.size = (uint32_t)size;
		info.index = (uint32_t)idx;
		info.type = FFM_PACKET_AUDIO;
		if (!write_raw(m, info, data))
			return false;
	}
	return true;
}

static bool write_unchanged(SyncMux *m, const encoder_packet &pkt)
{
	if (pkt.type == OBS_ENCODER_VIDEO)
		m->written_video++;
	return write_packet(m, pkt, pkt.pts, pkt.dts);
}

/* Closes the pipe (obs-ffmpeg-mux finalizes the file on EOF). Returns true if
 * the caller should call obs_output_end_data_capture() (outside the lock). */
/* obs-ffmpeg-mux never sees the encoder's final STREAMINFO (OBS does not
 * flush encoders), so a .flac file is left with "unknown" length. Fill in the
 * total sample count (36 bits at byte 18..25 of the file, after "fLaC" and the
 * STREAMINFO block header). */
static void patch_flac_length(const std::string &path, uint64_t samples)
{
	FILE *f = os_fopen(path.c_str(), "r+b");
	if (!f)
		return;
	uint8_t head[26];
	if (fread(head, 1, sizeof(head), f) == sizeof(head) && memcmp(head, "fLaC", 4) == 0 && (head[4] & 0x7f) == 0) {
		uint64_t v = 0;
		for (int i = 18; i < 26; i++)
			v = (v << 8) | head[i];
		v = (v & ~0xFFFFFFFFFull) | (samples & 0xFFFFFFFFFull);
		for (int i = 25; i >= 18; i--) {
			head[i] = (uint8_t)(v & 0xff);
			v >>= 8;
		}
		fseek(f, 18, SEEK_SET);
		fwrite(head + 18, 1, 8, f);
	}
	fclose(f);
}

static bool close_pipe(SyncMux *m)
{
	if (!m->active)
		return false;
	if (!m->pipe) {
		/* raw mode, never named (the recording did not start) */
		m->active = false;
		mlog(LOG_INFO, "closed without a file");
		return true;
	}
	int ret = os_process_pipe_destroy(m->pipe);
	if (m->packets_written == 0)
		os_unlink(m->path.c_str()); // nothing was recorded
	m->parts.emplace_back(m->path, m->samples_written);
	if (astrcmpi(m->ext.c_str(), ".flac") == 0) {
		for (auto &[part_path, samples] : m->parts)
			patch_flac_length(part_path, samples);
	}
	m->parts.clear();
	m->pipe = nullptr;
	m->active = false;
	m->sent_headers = false;
	mlog(LOG_INFO, "Output of file '%s' stopped (helper exit %d, %lld video frames)", m->path.c_str(), ret,
	     (long long)m->written_video);
	return true;
}

static void release_held(SyncMux *m)
{
	for (auto &pkt : m->held)
		obs_encoder_packet_release(&pkt);
	m->held.clear();
	for (auto &pkt : m->pre_audio)
		obs_encoder_packet_release(&pkt);
	m->pre_audio.clear();
}

/* Refcounted copy of src's data from byte `off` on, in libobs's packet layout
 * (a long refcount right before the data; released with
 * obs_encoder_packet_release). obs_encoder_packet_create_instance is not
 * exported. */
static void packet_copy_tail(encoder_packet &dst, const encoder_packet &src, size_t off)
{
	dst = src;
	const size_t size = src.size - off;
	auto *refs = static_cast<long *>(bmalloc(sizeof(long) + size));
	*refs = 1;
	dst.data = reinterpret_cast<uint8_t *>(refs + 1);
	memcpy(dst.data, src.data + off, size);
	dst.size = size;
}

/* A packet to keep. Interleaved (A/V) outputs get refcounted instances from
 * libobs; single-type outputs (the raw flavor, the keeper) get the encoder's
 * own packet, which must be copied (obs_encoder_packet_ref would write a
 * refcount in front of the encoder's buffer). */
static void keep_packet(SyncMux *m, encoder_packet &dst, struct encoder_packet *src)
{
	if (m->raw)
		packet_copy_tail(dst, *src, 0);
	else
		obs_encoder_packet_ref(&dst, src);
}

static void note_audio(SyncMux *m, const encoder_packet &pkt)
{
	if (pkt.track_idx == 0 && pkt.sys_dts_usec > m->max_audio_sys_dts) {
		m->max_audio_sys_dts = pkt.sys_dts_usec;
		m->max_audio_frame_usec = audio_packet_info(m, pkt).frame_usec;
	}
}

/* Raw mode: moves buffered audio that lies within the recording's audio into
 * `held`, shifted so that the recording's audio start is 0. Raw PCM is cut to
 * the sample; other codecs start with the packet nearest to the start. */
static void drain_pre_audio(SyncMux *m)
{
	double start = -1.0;
	if (m->plan) {
		std::lock_guard<std::mutex> lock(m->plan->mutex);
		start = m->plan->audio_start_usec;
	}
	if (start < 0.0)
		return;
	while (!m->pre_audio.empty()) {
		encoder_packet pkt = m->pre_audio.front();
		m->pre_audio.pop_front();
		const size_t t = pkt.track_idx < MAX_AUDIO_MIXES ? pkt.track_idx : 0;
		if (!m->audio_based[t]) {
			const AudioPacketInfo ai = audio_packet_info(m, pkt);
			const double s = (double)pkt.sys_dts_usec;
			const double dur = ai.frame_usec;
			if (ai.pcm_frame_bytes) {
				if (s + dur <= start + 0.5) {
					obs_encoder_packet_release(&pkt);
					continue;
				}
				const int64_t skip = s < start ? (int64_t)llround((start - s) * ai.sample_rate / 1e6) : 0;
				const size_t off = (size_t)skip * ai.pcm_frame_bytes;
				if (off >= pkt.size) {
					obs_encoder_packet_release(&pkt);
					continue;
				}
				if (off) {
					encoder_packet cut;
					packet_copy_tail(cut, pkt, off);
					cut.pts = pkt.pts + skip;
					cut.dts = pkt.dts + skip;
					cut.sys_dts_usec = pkt.sys_dts_usec + (int64_t)llround((double)skip * 1e6 / ai.sample_rate);
					obs_encoder_packet_release(&pkt);
					pkt = cut;
				}
			} else if (s + dur / 2.0 <= start) {
				obs_encoder_packet_release(&pkt);
				continue;
			}
			m->audio_based[t] = true;
			m->audio_base[t] = pkt.dts;
			mlog(LOG_INFO, "audio track %zu starts %.3f ms after the recording's audio", t,
			     ((double)pkt.sys_dts_usec - start) / 1000.0);
		}
		pkt.pts -= m->audio_base[t];
		pkt.dts -= m->audio_base[t];
		note_audio(m, pkt);
		m->held.push_back(pkt);
	}
}

/* Write the held tail according to the main recording's cut and close. */
static bool finalize_locked(SyncMux *m, bool plan_usable)
{
	if (m->finalized)
		return false;
	m->finalized = true;

	if (m->raw && !m->begun) {
		/* the recording never got its first frame: nothing to write */
		release_held(m);
		mlog(LOG_INFO, "finalize: recording did not start, no file written");
		return close_pipe(m);
	}

	if (m->raw)
		drain_pre_audio(m);

	int64_t video_count = INT64_MAX;
	int64_t tail_start = INT64_MAX;
	std::vector<int64_t> tail;
	bool audio_known = false;
	double audio_end = 0.0; // usec; the main audio ends here
	bool use_plan = false;

	if (plan_usable && m->plan) {
		std::lock_guard<std::mutex> lock(m->plan->mutex);
		if (m->plan->resolved) {
			use_plan = true;
			video_count = m->plan->video_count;
			tail = m->plan->video_tail_pts;
			tail_start = video_count - (int64_t)tail.size();
			if (m->raw) {
				audio_known = m->plan->audio_end_usec > 0.0;
				audio_end = m->plan->audio_end_usec;
			} else if (m->plan->audio_last_sys_dts != INT64_MIN) {
				audio_known = true;
				double frame = m->plan->audio_frame_usec;
				audio_end = (double)m->plan->audio_last_sys_dts + (frame > 0.0 ? frame : 0.0);
			}
		}
	}

	int64_t dropped_v = 0, dropped_a = 0, truncated_a = 0, remapped = 0;
	for (auto &pkt : m->held) {
		bool ok = true;
		if (!use_plan) {
			/* fallback: plain ffmpeg_muxer rule on our own stop time */
			if (pkt.sys_dts_usec < m->stop_usec)
				ok = write_unchanged(m, pkt);
		} else if (pkt.type == OBS_ENCODER_VIDEO && !m->exact && m->raw) {
			/* as many frames as the recording, in decode order */
			if (m->written_video < video_count)
				ok = write_unchanged(m, pkt);
			else
				dropped_v++;
		} else if (pkt.type == OBS_ENCODER_VIDEO && !m->exact) {
			/* same rule as the recording's own muxer */
			if (pkt.sys_dts_usec < m->stop_usec)
				ok = write_unchanged(m, pkt);
			else
				dropped_v++;
		} else if (pkt.type == OBS_ENCODER_VIDEO) {
			int64_t idx = pkt.pts - m->first_video_pts;
			if (idx >= video_count) {
				dropped_v++;
			} else if (idx >= tail_start) {
				int64_t pts = tail[(size_t)(idx - tail_start)] + m->first_video_pts;
				if (pts != pkt.pts)
					remapped++;
				m->written_video++;
				/* Keep the contiguous dts (sample durations in MP4/MOV are dts
				 * deltas, so the duration stays frame-count based like the main
				 * file) and move only pts; pts >= dts holds since the main's
				 * sorted kept pts are never below their index. */
				ok = write_packet(m, pkt, pts, pkt.dts);
			} else {
				ok = write_unchanged(m, pkt);
			}
		} else if (!audio_known) {
			if (pkt.sys_dts_usec < m->stop_usec)
				ok = write_unchanged(m, pkt);
			else
				dropped_a++;
		} else {
			/* Keep what the main recording's audio covers: a packet is kept
			 * if most of it lies before the main audio's end; raw PCM is
			 * cut to the exact sample. */
			const AudioPacketInfo ai = audio_packet_info(m, pkt);
			const double start = (double)pkt.sys_dts_usec;
			const double dur = ai.frame_usec;
			if (ai.pcm_frame_bytes && start < audio_end && start + dur > audio_end + 0.5) {
				const double keep_samples = (audio_end - start) * ai.sample_rate / 1000000.0;
				size_t bytes = (size_t)(keep_samples + 0.5) * ai.pcm_frame_bytes;
				if (bytes > pkt.size)
					bytes = pkt.size;
				if (bytes)
					ok = write_packet(m, pkt, pkt.pts, pkt.dts, bytes);
				truncated_a++;
			} else if (start + (ai.pcm_frame_bytes ? dur : dur / 2.0) <= audio_end + 0.5) {
				ok = write_unchanged(m, pkt);
			} else {
				dropped_a++;
			}
		}
		if (!ok) {
			mlog(LOG_WARNING, "pipe write failed during finalize");
			break;
		}
	}
	release_held(m);

	mlog(LOG_INFO,
	     "finalize: %s, video target=%lld written=%lld (remapped %lld, dropped %lld), audio dropped %lld "
	     "truncated %lld",
	     use_plan ? "matched to main recording" : "FALLBACK (main cut unknown)",
	     (long long)(use_plan ? video_count : -1), (long long)m->written_video, (long long)remapped,
	     (long long)dropped_v, (long long)dropped_a, (long long)truncated_a);
	return close_pipe(m);
}

/* Writes what is safely older than any possible cut. Returns false on a pipe error. */
static bool flush_old(SyncMux *m, int64_t newest_usec)
{
	if (m->stopping || !m->pipe)
		return true;
	/* Some encoders (NVENC) have their headers only after the first frame;
	 * audio pushed in (raw mode) can come before that. */
	if (!m->sent_headers && !m->audio_only && m->received_video == 0)
		return true;
	if (!m->sent_headers) {
		if (!send_headers(m))
			return false;
		m->sent_headers = true;
	}
	while (!m->held.empty() && m->held.front().sys_dts_usec < newest_usec - HOLD_USEC) {
		encoder_packet &front = m->held.front();
		bool ok = write_unchanged(m, front);
		obs_encoder_packet_release(&front);
		m->held.pop_front();
		if (!ok)
			return false;
	}
	return true;
}

static bool ready_to_finalize(SyncMux *m)
{
	if (!m->plan)
		return false;
	std::lock_guard<std::mutex> lock(m->plan->mutex);
	if (!m->plan->resolved)
		return false;
	bool has_audio = audio_enc(m, 0) != nullptr;
	bool video_ok = m->exact  ? m->max_video_index >= m->plan->video_count - 1
			: m->raw ? m->received_video >= m->plan->video_count
				 : m->max_video_sys_dts >= m->stop_usec;
	const double have = (double)m->max_audio_sys_dts + m->max_audio_frame_usec;
	bool audio_ok;
	if (m->raw)
		audio_ok = !has_audio || m->plan->audio_end_usec <= 0.0 || have >= m->plan->audio_end_usec;
	else
		audio_ok = !has_audio || m->plan->audio_last_sys_dts == INT64_MIN ||
			   have >= (double)m->plan->audio_last_sys_dts + m->plan->audio_frame_usec;
	return video_ok && audio_ok;
}

/* ------------------------------------------------------------------------- */
/* obs_output_info callbacks                                                 */

static const char *mux_name(void *)
{
	return "Video Proxy Generator Sync Muxer";
}

/* obs_output_get_type_data() returns the per-type pointer, not the instance
 * data, so keep our own lookup from output to instance. */
static std::mutex instances_mutex;
static std::unordered_map<obs_output_t *, SyncMux *> instances;

static SyncMux *find_instance(obs_output_t *output)
{
	std::lock_guard<std::mutex> lock(instances_mutex);
	auto it = instances.find(output);
	return it == instances.end() ? nullptr : it->second;
}

static void *mux_create(obs_data_t *, obs_output_t *output)
{
	auto *m = new SyncMux();
	m->output = output;
	m->raw = strcmp(obs_output_get_id(output), SYNC_MUX_RAW_OUTPUT_ID) == 0;
	std::lock_guard<std::mutex> lock(instances_mutex);
	instances[output] = m;
	return m;
}

static void mux_destroy(void *data)
{
	auto *m = static_cast<SyncMux *>(data);
	{
		std::lock_guard<std::mutex> lock(instances_mutex);
		instances.erase(m->output);
	}
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		release_held(m);
		if (m->pipe)
			os_process_pipe_destroy(m->pipe);
	}
	delete m;
}

static bool mux_start(void *data)
{
	auto *m = static_cast<SyncMux *>(data);
	if (!obs_output_can_begin_data_capture(m->output, 0))
		return false;
	if (!obs_output_initialize_encoders(m->output, 0))
		return false;

	obs_data_t *settings = obs_output_get_settings(m->output);
	std::string path = obs_data_get_string(settings, "path");
	const bool audio_only = obs_data_get_bool(settings, "audio_only");
	const bool exact = !obs_data_has_user_value(settings, "exact") || obs_data_get_bool(settings, "exact");
	const uint64_t split_bytes = (uint64_t)obs_data_get_int(settings, "split_bytes");
	obs_data_release(settings);

	if (!m->raw) {
		FILE *test = os_fopen(path.c_str(), "wb");
		if (!test) {
			obs_output_set_last_error(m->output, "Unable to write to the proxy path");
			return false;
		}
		fclose(test);
		os_unlink(path.c_str());
	}

	std::lock_guard<std::mutex> lock(m->mutex);
	m->path = path;
	m->audio_only = audio_only;
	m->exact = exact;
	m->split_bytes = split_bytes;
	{
		size_t dot = path.find_last_of('.');
		size_t slash = path.find_last_of("/\\");
		if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
			m->base_path = path.substr(0, dot);
			m->ext = path.substr(dot);
		} else {
			m->base_path = path;
			m->ext.clear();
		}
	}
	m->part = 1;
	m->cur_size = 0;
	m->samples_written = 0;
	m->parts.clear();
	m->pipe = nullptr;
	if (!m->raw) {
		os_process_args_t *args = build_args(m);
		m->pipe = os_process_pipe_create2(args, "w");
		os_process_args_destroy(args);
		if (!m->pipe) {
			obs_output_set_last_error(m->output, "Failed to start obs-ffmpeg-mux");
			return false;
		}
	}

	m->active = true;
	m->sent_headers = false;
	m->stopping = false;
	m->finalized = false;
	m->stop_usec = 0;
	m->total_bytes = 0;
	m->first_video_pts = INT64_MIN;
	m->max_video_index = -1;
	m->max_audio_sys_dts = INT64_MIN;
	m->max_audio_frame_usec = 0.0;
	m->max_video_sys_dts = INT64_MIN;
	m->written_video = 0;
	m->packets_written = 0;
	m->received_video = 0;
	m->begun = false;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		m->audio_based[i] = false;
		m->audio_base[i] = 0;
	}
	release_held(m);

	if (m->raw) {
		/* SyncMuxOpen() names the file, SyncMuxBegin() starts capturing */
		mlog(LOG_INFO, "prepared (waiting for the recording's first frame)");
		return true;
	}
	obs_output_begin_data_capture(m->output, 0);
	mlog(LOG_INFO, "Writing file '%s'...", m->path.c_str());
	return true;
}

static void mux_stop(void *data, uint64_t ts)
{
	auto *m = static_cast<SyncMux *>(data);
	bool end = false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		mlog(LOG_INFO, "stop requested (ts=%llu, active=%d)", (unsigned long long)ts, (int)m->active);
		if (!m->active)
			return;
		m->stopping = true;
		m->stop_usec = (int64_t)(ts / 1000);
		if (ts == 0) {
			/* forced stop: write what we have, unconditionally */
			m->stop_usec = INT64_MAX;
			end = finalize_locked(m, false);
		}
	}
	if (end)
		obs_output_end_data_capture(m->output);
}

static void mux_packet(void *data, struct encoder_packet *pkt)
{
	auto *m = static_cast<SyncMux *>(data);
	bool end = false;
	bool fail = false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		if (!m->active || m->finalized)
			return;
		if (!pkt) {
			mlog(LOG_ERROR, "encoder error");
			end = close_pipe(m);
			fail = true;
		} else {
			if (!m->sent_headers && m->pipe) {
				if (!send_headers(m)) {
					mlog(LOG_ERROR, "failed to send headers");
					close_pipe(m);
					fail = true;
				}
				m->sent_headers = true;
			}

			if (!fail) {
				if (pkt->type == OBS_ENCODER_VIDEO) {
					m->received_video++;
					if (m->first_video_pts == INT64_MIN)
						m->first_video_pts = pkt->pts;
					int64_t idx = pkt->pts - m->first_video_pts;
					if (idx > m->max_video_index)
						m->max_video_index = idx;
					if (pkt->sys_dts_usec > m->max_video_sys_dts)
						m->max_video_sys_dts = pkt->sys_dts_usec;
				} else {
					note_audio(m, *pkt);
				}

				if (pkt->type == OBS_ENCODER_VIDEO && m->audio_only) {
					/* anchor frames only drive the frame count */
					if (m->stopping && ready_to_finalize(m))
						end = finalize_locked(m, true);
					goto done;
				}

				encoder_packet ref;
				keep_packet(m, ref, pkt);
				m->held.push_back(ref);

				if (m->raw)
					drain_pre_audio(m);

				/* Flush what is safely older than any possible cut. */
				if (!m->stopping) {
					if (!flush_old(m, pkt->sys_dts_usec)) {
						mlog(LOG_ERROR, "pipe write failed");
						close_pipe(m);
						fail = true;
					}
				} else if (ready_to_finalize(m)) {
					end = finalize_locked(m, true);
				}
			}
		}
	done:;
	}
	if (fail)
		obs_output_signal_stop(m->output, OBS_OUTPUT_ERROR);
	else if (end)
		obs_output_end_data_capture(m->output);
}

static uint64_t mux_total_bytes(void *data)
{
	auto *m = static_cast<SyncMux *>(data);
	std::lock_guard<std::mutex> lock(m->mutex);
	return m->total_bytes;
}

void RegisterSyncMuxOutput()
{
	resolve_optional_api();

	struct obs_output_info info = {};
	info.id = SYNC_MUX_OUTPUT_ID;
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK;
	info.get_name = mux_name;
	info.create = mux_create;
	info.destroy = mux_destroy;
	info.start = mux_start;
	info.stop = mux_stop;
	info.encoded_packet = mux_packet;
	info.get_total_bytes = mux_total_bytes;
	obs_register_output(&info);

	/* raw-recording flavor: libobs only drives its video encoder */
	info.id = SYNC_MUX_RAW_OUTPUT_ID;
	info.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED;
	obs_register_output(&info);
}

void SyncMuxSetPlan(obs_output_t *output, std::shared_ptr<CutPlan> plan)
{
	auto *m = find_instance(output);
	if (!m) {
		obs_log(LOG_ERROR, "[sync-mux] SetPlan: not a sync muxer output");
		return;
	}
	std::lock_guard<std::mutex> lock(m->mutex);
	m->plan = std::move(plan);
}

void SyncMuxSetExternalAudio(obs_output_t *output, const std::vector<obs_encoder_t *> &encoders)
{
	auto *m = find_instance(output);
	if (!m)
		return;
	std::lock_guard<std::mutex> lock(m->mutex);
	m->ext_audio = encoders;
}

bool SyncMuxOpen(obs_output_t *output, const std::string &path)
{
	auto *m = find_instance(output);
	if (!m || !m->raw)
		return false;
	std::lock_guard<std::mutex> lock(m->mutex);
	if (!m->active || m->pipe || m->finalized)
		return false;
	m->path = path;
	size_t dot = path.find_last_of('.');
	size_t slash = path.find_last_of("/\\");
	if (dot != std::string::npos && (slash == std::string::npos || dot > slash)) {
		m->base_path = path.substr(0, dot);
		m->ext = path.substr(dot);
	} else {
		m->base_path = path;
		m->ext.clear();
	}
	FILE *test = os_fopen(path.c_str(), "wb");
	if (!test) {
		mlog(LOG_ERROR, "Unable to write to '%s'", path.c_str());
		return false;
	}
	fclose(test);
	os_unlink(path.c_str());

	os_process_args_t *args = build_args(m);
	m->pipe = os_process_pipe_create2(args, "w");
	os_process_args_destroy(args);
	if (!m->pipe) {
		mlog(LOG_ERROR, "Failed to start obs-ffmpeg-mux");
		return false;
	}
	mlog(LOG_INFO, "Writing file '%s'...", m->path.c_str());
	return true;
}

bool SyncMuxBegin(obs_output_t *output)
{
	auto *m = find_instance(output);
	if (!m || !m->raw)
		return false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		if (!m->active || m->begun || m->finalized)
			return false;
		m->begun = true;
	}
	return obs_output_begin_data_capture(output, 0);
}

void SyncMuxPushAudio(obs_output_t *output, struct encoder_packet *pkt)
{
	auto *m = find_instance(output);
	if (!m || !pkt)
		return;
	bool end = false, fail = false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		if (!m->active || m->finalized || !m->raw)
			return;
		encoder_packet ref;
		keep_packet(m, ref, pkt);
		m->pre_audio.push_back(ref);
		drain_pre_audio(m);
		if (!m->stopping) {
			if (!flush_old(m, pkt->sys_dts_usec)) {
				mlog(LOG_ERROR, "pipe write failed");
				close_pipe(m);
				fail = true;
			}
		} else if (ready_to_finalize(m)) {
			end = finalize_locked(m, true);
		}
	}
	if (fail)
		obs_output_signal_stop(m->output, OBS_OUTPUT_ERROR);
	else if (end)
		obs_output_end_data_capture(m->output);
}

void SyncMuxPlanUpdated(obs_output_t *output)
{
	auto *m = find_instance(output);
	if (!m)
		return;
	bool end = false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		if (!m->active || m->finalized)
			return;
		if (m->raw)
			drain_pre_audio(m);
		if (m->stopping && ready_to_finalize(m))
			end = finalize_locked(m, true);
	}
	if (end)
		obs_output_end_data_capture(m->output);
}

void SyncMuxFinalizeNow(obs_output_t *output)
{
	auto *m = find_instance(output);
	if (!m)
		return;
	bool end = false;
	{
		std::lock_guard<std::mutex> lock(m->mutex);
		if (!m->active || !m->stopping || m->finalized)
			return;
		mlog(LOG_WARNING, "finalizing without all expected packets (have %lld frames)",
		     (long long)(m->max_video_index + 1));
		end = finalize_locked(m, true);
	}
	if (end)
		obs_output_end_data_capture(m->output);
}
