/*
 * Synchronization with recordings that have no libobs encoders: simple mode
 * "Lossless" and advanced mode "Custom Output (FFmpeg)". Both use
 * ffmpeg_output, which takes raw frames from OBS's video output and encodes
 * them itself, starting with whatever frame arrives first once it is
 * connected.
 *
 * Start: video_output delivers each frame to its inputs in connection order,
 * under a (recursive) mutex, and re-reads the input list on every step. Our
 * first input (connected before the recording's) re-appends a probe behind the
 * recording's input on every frame. When the probe sees the recording's frame
 * counter at 1, the recording has just taken this very frame as its first; the
 * probe then starts our outputs, whose encoders are appended behind it and get
 * the same frame in the same pass.
 *
 * Audio start: ffmpeg_output's audio begins at the latest video frame it had
 * when its first audio arrived (obs-output.c prepare_audio). Audio inputs are
 * called newest first, so an audio input connected after the recording's sees
 * every audio packet just before the recording does; together with the frame
 * delivery count this gives that start.
 *
 * End: ffmpeg_output does not flush its encoder, so the frames it wrote are
 * only known from the file: for AVI (Lossless always is) the stream headers
 * hold the frame and sample counts. Otherwise the length is estimated.
 */

#include "sync-session.hpp"
#include "sync-session-internal.hpp"
#include "main-profile.hpp"
#include "coreaudio-aac.hpp"
#include "media-probe.hpp"

#include <obs-module.h>
#include <util/platform.h>

#include <plugin-support.h>

#include <QCoreApplication>
#include <QTimer>

#include <algorithm>
#include <cinttypes>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>

/* ------------------------------------------------------------------------- */
/* AVI header: frame count of the video stream, length of the first audio    */
/* stream. Only the header LIST is read (FFmpeg's AVI muxer writes the final */
/* counts there, for OpenDML files as well).                                 */

namespace {
struct AviCounts {
	int64_t frames = -1;
	int64_t samples = -1;
	uint32_t sample_rate = 0;
};

uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

bool read_avi_counts(const std::string &path, AviCounts &out)
{
	FILE *f = os_fopen(path.c_str(), "rb");
	if (!f)
		return false;
	uint8_t head[12];
	bool ok = fread(head, 1, 12, f) == 12 && memcmp(head, "RIFF", 4) == 0 && memcmp(head + 8, "AVI ", 4) == 0;
	if (!ok) {
		fclose(f);
		return false;
	}

	/* walk RIFF 'AVI ' -> LIST 'hdrl' -> LIST 'strl' -> strh/strf */
	struct Level {
		int64_t end;
	};
	std::vector<Level> stack;
	stack.push_back({8 + (int64_t)le32(head + 4)});
	int64_t pos = 12;
	char cur_type[5] = {};
	uint32_t a_scale = 0, a_rate = 0, a_length = 0;
	bool have_audio = false, audio_done = false;
	while (!stack.empty()) {
		if (pos + 8 > stack.back().end) {
			pos = stack.back().end;
			stack.pop_back();
			continue;
		}
		uint8_t ch[12];
		if (os_fseeki64(f, pos, SEEK_SET) != 0 || fread(ch, 1, 8, f) != 8)
			break;
		const uint32_t size = le32(ch + 4);
		const int64_t next = pos + 8 + size + (size & 1);
		if (memcmp(ch, "LIST", 4) == 0) {
			if (fread(ch + 8, 1, 4, f) != 4)
				break;
			if (memcmp(ch + 8, "movi", 4) == 0)
				break; // headers are done
			if (memcmp(ch + 8, "hdrl", 4) == 0 || memcmp(ch + 8, "strl", 4) == 0) {
				stack.push_back({pos + 8 + size});
				pos += 12;
				continue;
			}
		} else if (memcmp(ch, "strh", 4) == 0 && size >= 36) {
			uint8_t h[36];
			if (fread(h, 1, 36, f) != 36)
				break;
			memcpy(cur_type, h, 4);
			if (memcmp(h, "vids", 4) == 0 && out.frames < 0) {
				out.frames = le32(h + 32);
			} else if (memcmp(h, "auds", 4) == 0 && !have_audio) {
				have_audio = true;
				a_scale = le32(h + 20);
				a_rate = le32(h + 24);
				a_length = le32(h + 32);
			}
		} else if (memcmp(ch, "strf", 4) == 0 && memcmp(cur_type, "auds", 4) == 0 && have_audio && !audio_done &&
			   size >= 8) {
			uint8_t w[8];
			if (fread(w, 1, 8, f) != 8)
				break;
			audio_done = true;
			out.sample_rate = le32(w + 4);
			if (a_rate && out.sample_rate)
				out.samples = (int64_t)llround((double)a_length * a_scale / a_rate * out.sample_rate);
		}
		pos = next;
	}
	fclose(f);
	return out.frames >= 0;
}
} // namespace

/* ------------------------------------------------------------------------- */

bool SyncSession::PrepareRaw()
{
	main_format = main_info.format;
	frame_interval_ns = ::frame_interval_ns();
	{
		std::lock_guard<std::mutex> lock(plan->mutex);
		plan->raw = true;
	}
	obs_log(LOG_INFO, "[sync] recording without libobs encoders (%s): %s / %s in %s%s",
		main_info.kind == MainKind::Lossless ? "Lossless" : "custom FFmpeg", main_info.ff_vcodec.c_str(),
		main_info.ff_acodec.c_str(), main_info.ff_format.c_str(), main_info.to_url ? ", to a URL" : "");

	uint32_t cx = 0, cy = 0;
	MainVideoSize(target, cx, cy);
	for (auto &cfg : configs) {
		for (const OutputConfig &one : SplitPerTrack(cfg)) {
			if (!CreateExtraRaw(one, cx, cy)) {
				obs_log(LOG_ERROR, "[sync] failed to create output '%s'", one.name.c_str());
				NoteFailure(target, one.name, obs_module_text("Notice.CreateFailed"), nullptr);
			}
		}
	}
	if (extras.empty())
		return false;

	raw_video = obs_get_video();
	raw_audio = obs_get_audio();
	raw_stale_total = obs_output_get_total_frames(main_output);
	/* Must be connected before the recording's input (it is not started yet). */
	if (!video_output_connect(raw_video, nullptr, RawFrameFirst, this)) {
		obs_log(LOG_ERROR, "[sync] could not watch video frames; extra outputs not started");
		NoteFailure(target, "", obs_module_text("Notice.NoWatch"), nullptr);
		return false;
	}
	raw_first_connected = true;

	signal_handler_t *sh = obs_output_get_signal_handler(main_output);
	signal_handler_connect(sh, "starting", OnMainStarting, this);
	signal_handler_connect(sh, "activate", OnMainActivate, this);
	signal_handler_connect(sh, "stopping", OnMainStopping, this);
	signals_connected = true;

	/* Everything that takes time happens now, before the recording can take
	 * its first frame: encoders are initialized, audio starts flowing. */
	for (auto &x : extras) {
		signal_handler_connect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop, x.get());
#if LIBOBS_API_MAJOR_VER >= 31
		obs_output_add_packet_callback(x->output, OnExtraPacket, x.get());
#endif
		if (x->keeper) {
			keeper_set_target(x->keeper, OnKeeperPacket, x.get());
			if (!obs_output_start(x->keeper))
				obs_log(LOG_ERROR, "[sync] %s: audio encoders failed to start", x->label.c_str());
		}
		x->started = obs_output_start(x->output);
		if (!x->started) {
			const char *err = obs_output_get_last_error(x->output);
			obs_log(LOG_ERROR, "[sync] %s failed to start: %s", x->label.c_str(), err ? err : "(unknown)");
			NoteFailure(target, x->label, obs_module_text("Notice.StartFailed"), err);
		}
	}

	SetUpMixWatches();
	Later(-1, [](SyncSession &s) { s.StartExtrasRaw(); });
	return true;
}

void SyncSession::SetUpMixWatches()
{
	for (auto &x : extras) {
		if (!x->started || !x->cfg.video)
			continue;
		video_t *v = obs_encoder_video(x->video_encoder); // moved to its mix when initialized
		if (!v || v == raw_video)
			continue;
		MixWatch *w = nullptr;
		for (auto &m : raw_mixes) {
			if (m->video == v)
				w = m.get();
		}
		if (!w) {
			auto m = std::make_unique<MixWatch>();
			m->self = this;
			m->video = v;
			/* a do-nothing encoder on the same mix keeps it rendering */
			m->warm = obs_video_encoder_create(ANCHOR_ENCODER_ID, "proxy-generator mix keeper", nullptr,
							   nullptr);
			if (m->warm) {
				obs_encoder_set_scaled_size(m->warm, obs_encoder_get_width(x->video_encoder),
							    obs_encoder_get_height(x->video_encoder));
				obs_encoder_set_gpu_scale_type(m->warm, ScaleTypeFromString(x->cfg.scale_filter));
				obs_encoder_set_video(m->warm, obs_get_video());
				m->warm_out = obs_output_create(NULL_OUTPUT_ID, "proxy-generator mix keeper", nullptr,
								nullptr);
				obs_output_set_video_encoder(m->warm_out, m->warm);
				if (!obs_output_start(m->warm_out))
					obs_log(LOG_ERROR, "[sync] mix keeper failed to start");
				else if (obs_encoder_video(m->warm) != v)
					obs_log(LOG_WARNING, "[sync] mix keeper is on another mix; scaled outputs may not start");
			}
			m->connected = video_output_connect(v, nullptr, RawMixFrame, m.get());
			w = m.get();
			raw_mixes.push_back(std::move(m));
		}
		w->extras.push_back(x.get());
		x->on_mix = true;
	}
	if (!raw_mixes.empty())
		obs_log(LOG_INFO, "[sync] %zu GPU-scaled video mix(es) watched", raw_mixes.size());
}

void SyncSession::RawMixFrame(void *param, struct video_data *frame)
{
	auto *w = static_cast<MixWatch *>(param);
	SyncSession *self = w->self;
	if (w->started.load(std::memory_order_acquire))
		return;
	const uint64_t ts = frame->timestamp;
	if (!self->raw_main_activated.load(std::memory_order_acquire))
		return; // the recording cannot have taken a frame yet

	/* Mixes have video threads of their own: wait until the recording's
	 * thread has decided about this timestamp. Bounded to about two frames:
	 * OBS's own outputs may share this mix (same scaled size) and wait too.
	 * Only frames between the recording's activation and its first frame
	 * get here. */
	const uint64_t interval = self->frame_interval_ns ? self->frame_interval_ns : 16666667ULL;
	const uint64_t deadline = os_gettime_ns() + std::max<uint64_t>(interval * 2, 20000000ULL);
	while (!self->raw_started.load(std::memory_order_acquire) &&
	       self->raw_decided_ts.load(std::memory_order_acquire) < ts && os_gettime_ns() < deadline)
		os_sleep_ms(1);
	if (!self->raw_started.load(std::memory_order_acquire))
		return;
	const uint64_t t0 = self->raw_t0_ts;
	if (ts < t0)
		return;
	if (ts > t0)
		obs_log(LOG_WARNING, "[sync] GPU-scaled outputs start %.1f ms after the recording's first frame",
			(double)(ts - t0) / 1e6);
	w->started.store(true, std::memory_order_release);
	/* our encoders are appended behind this watcher and get this frame */
	for (ExtraOutput *x : w->extras) {
		if (SyncMuxBegin(x->output))
			x->begun = true;
		else
			obs_log(LOG_ERROR, "[sync] %s: failed to start capturing", x->label.c_str());
	}
}

bool SyncSession::CreateExtraRaw(const OutputConfig &cfg, uint32_t base_cx, uint32_t base_cy)
{
	auto x = std::make_unique<ExtraOutput>();
	x->label = cfg.name.empty() ? cfg.preset : cfg.name;
	x->cfg = cfg;
	x->target = target;
	x->stop_ns = &stop_called_ns;
	const std::string enc_name = "proxy-generator video (" + x->label + ")";

	if (cfg.video) {
		/* The recording's own encoder is FFmpeg's, not one we can create. */
		std::string id = cfg.video_encoder == "same" ? RawMainFallbackVideoEncoder() : cfg.video_encoder;
		if (!EncoderRegistered(id.c_str())) {
			obs_log(LOG_WARNING, "[sync] %s: encoder '%s' unavailable, using %s", x->label.c_str(), id.c_str(),
				RawMainFallbackVideoEncoder().c_str());
			id = RawMainFallbackVideoEncoder();
		}
		const std::string settings_id = id;
		/* The recording takes frames from the CPU path; so must we (GPU
		 * encoders get their frames elsewhere, one frame apart). */
		if (EncoderUsesTexture(id.c_str())) {
			const std::string twin = CpuPathTwin(id);
			if (!twin.empty()) {
				obs_log(LOG_INFO, "[sync] %s: using %s instead of %s (the recording takes CPU frames)",
					x->label.c_str(), twin.c_str(), id.c_str());
				id = twin;
			} else {
				obs_log(LOG_WARNING, "[sync] %s: %s is GPU-path; it cannot start on the recording's frame",
					x->label.c_str(), id.c_str());
			}
		}
		x->format = resolve_format(cfg, main_format, obs_get_encoder_codec(id.c_str()));

		obs_data_t *vs = cfg.GetVideoSettings(settings_id.c_str());
		if (cfg.exact && !DisableBFrames(id.c_str(), vs))
			obs_log(LOG_WARNING, "[sync] %s: unknown encoder '%s', B-frames may break frame matching",
				x->label.c_str(), id.c_str());
		x->video_encoder = obs_video_encoder_create(id.c_str(), enc_name.c_str(), vs, nullptr);
		obs_data_release(vs);
		if (!x->video_encoder)
			return false;

		uint32_t cx, cy;
		ComputeScaledSize(cfg, base_cx, base_cy, cx, cy);
		/* GPU-scaled: the encoder moves to a video mix of its own (see
		 * SetUpMixWatches for how it still starts on the recording's frame) */
		if (cx != base_cx || cy != base_cy) {
			obs_encoder_set_scaled_size(x->video_encoder, cx, cy);
			obs_encoder_set_gpu_scale_type(x->video_encoder, ScaleTypeFromString(cfg.scale_filter));
		}
		obs_log(LOG_INFO, "[sync] %s: %ux%u -> %ux%u (%s), %s quality %d, %s, %s", x->label.c_str(), base_cx,
			base_cy, cx, cy, cfg.scale_filter.c_str(), id.c_str(), cfg.quality, x->format->id,
			cfg.exact ? "frame-exact" : "B-frames allowed");
	} else {
		x->format = resolve_format(cfg, main_format, nullptr);
		x->video_encoder = obs_video_encoder_create(ANCHOR_ENCODER_ID, enc_name.c_str(), nullptr, nullptr);
		if (!x->video_encoder)
			return false;
		obs_encoder_set_scaled_size(x->video_encoder, 64, 36);
		obs_log(LOG_INFO, "[sync] %s: audio only, %s", x->label.c_str(), x->format->id);
	}
	obs_encoder_set_video(x->video_encoder, obs_get_video());

	obs_data_t *os = obs_data_create();
	obs_data_set_string(os, "muxer_settings", x->format->muxer_settings);
	obs_data_set_bool(os, "audio_only", !cfg.video);
	obs_data_set_bool(os, "exact", cfg.exact || !cfg.video);
	const bool may_split = cfg.split && cfg.split_mb > 0 && !(cfg.video && cfg.exact);
	obs_data_set_int(os, "split_bytes", may_split ? cfg.split_mb * 1024 * 1024 : 0);
	const std::string out_name = "proxy-generator output (" + x->label + ")";
	x->output = obs_output_create(SYNC_MUX_RAW_OUTPUT_ID, out_name.c_str(), os, nullptr);
	obs_data_release(os);
	if (!x->output)
		return false;
	obs_output_set_video_encoder(x->output, x->video_encoder);
	SyncMuxSetPlan(x->output, plan);

	AttachAudioRaw(*x);
	extras.push_back(std::move(x));
	return true;
}

void SyncSession::AttachAudioRaw(ExtraOutput &x)
{
	const OutputConfig &cfg = x.cfg;
	if (!cfg.audio)
		return;

	std::string codec_id = cfg.audio_codec;
	if (codec_id == "same") {
		/* "same codec" as the recording's FFmpeg encoder, if we have one */
		codec_id = AudioCodecFromFFmpegName(main_info.ff_acodec);
		if (codec_id.empty() || !FormatSupportsAudioCodec(*x.format, codec_id.c_str()))
			codec_id = DefaultAudioCodecForFormat(*x.format);
	}
	if (!FindAudioCodec(codec_id) || !FormatSupportsAudioCodec(*x.format, codec_id.c_str()))
		codec_id = DefaultAudioCodecForFormat(*x.format);
	const AudioCodecInfo *codec = FindAudioCodec(codec_id);
	const char *enc_id = codec ? PickAudioEncoder(*codec, cfg.audio_encoder) : nullptr;
	if (!enc_id) {
		obs_log(LOG_ERROR, "[sync] %s: no encoder available for %s audio", x.label.c_str(), codec_id.c_str());
		return;
	}

	obs_data_t *as = obs_data_create();
	if (codec_id == "aac" && cfg.audio_rate_control == "vbr" && AacVbrUsable(cfg.audio_encoder)) {
		enc_id = COREAUDIO_VBR_ENCODER_ID;
		obs_data_set_int(as, "vbr_quality", cfg.audio_vbr_quality);
	} else if (!codec->lossless) {
		int bitrate = cfg.audio_bitrate;
		if (codec_id == "aac")
			bitrate = SnapAacBitrate(enc_id, bitrate);
		obs_data_set_int(as, "bitrate", bitrate);
	}

	const std::string keeper_name = "proxy-generator audio keeper (" + x.label + ")";
	x.keeper = obs_output_create(KEEPER_OUTPUT_ID, keeper_name.c_str(), nullptr, nullptr);
	if (!x.keeper) {
		obs_data_release(as);
		return;
	}
	const uint32_t tracks = cfg.EffectiveAudioTracks();
	size_t n = 0;
	for (size_t mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
		if (!(tracks & (1u << mix)))
			continue;
		const std::string name = "proxy-generator audio (" + x.label + ") " + std::to_string(mix + 1);
		obs_encoder_t *a = obs_audio_encoder_create(enc_id, name.c_str(), as, mix, nullptr);
		if (!a) {
			obs_log(LOG_ERROR, "[sync] %s: failed to create %s", x.label.c_str(), enc_id);
			continue;
		}
		obs_encoder_set_audio(a, obs_get_audio());
		obs_output_set_audio_encoder(x.keeper, a, n++);
		x.audio_encoders.push_back(a);
	}
	SyncMuxSetExternalAudio(x.output, x.audio_encoders);
	obs_log(LOG_INFO, "[sync] %s: audio %s (%s) x%zu track(s), bitrate %lld, vbr quality %lld", x.label.c_str(),
		codec_id.c_str(), enc_id, n, (long long)obs_data_get_int(as, "bitrate"),
		(long long)obs_data_get_int(as, "vbr_quality"));
	obs_data_release(as);
}

void SyncSession::OnMainStarting(void *param, calldata_t *)
{
	static_cast<SyncSession *>(param)->raw_main_starting = true; // inside obs_output_start (UI thread)
}

void SyncSession::StartExtrasRaw()
{
	/* Queued right after obs_output_start(): "starting" is signaled inside
	 * it on success. (ffmpeg_output only becomes active later, on its own
	 * thread; if that fails, the stop event ends the session.) */
	if (!raw_main_starting) {
		obs_log(LOG_WARNING, "[sync] main output did not start; extra outputs not started");
		main_stopped = true;
		DisconnectRaw();
		StopExtras(true);
		queue_reap();
		return;
	}
	std::string dir, stem;
	ResolveNames(dir, stem);
	if (main_info.to_url)
		obs_log(LOG_INFO, "[sync] the recording goes to a URL; extra outputs are saved in '%s'", dir.c_str());
	for (auto &x : extras) {
		if (!x->started)
			continue;
		x->path = MakePath(*x, dir, stem);
		if (dir.empty() || !SyncMuxOpen(x->output, x->path)) {
			obs_log(LOG_ERROR, "[sync] %s: cannot write '%s'", x->label.c_str(), x->path.c_str());
			NoteFailure(target, x->label,
				    obs_module_text(dir.empty() ? "Notice.NoFolder" : "Notice.StartFailed"),
				    obs_output_get_last_error(x->output));
		} else
			obs_log(LOG_INFO, "[sync] %s will be written to %s", x->label.c_str(), x->path.c_str());
	}
}

void SyncSession::OnKeeperPacket(struct encoder_packet *pkt, void *param)
{
	auto *x = static_cast<ExtraOutput *>(param);
	SyncMuxPushAudio(x->output, pkt);
}

/* ------------------------------------------------------------------------- */
/* Frame / audio observers (video and audio threads)                         */

void SyncSession::RawFrameFirst(void *param, struct video_data *frame)
{
	auto *self = static_cast<SyncSession *>(param);
	const uint64_t d = self->raw_deliveries.load(std::memory_order_relaxed);
	self->raw_ring[d % RAW_RING] = frame->timestamp;
	self->raw_deliveries.store(d + 1, std::memory_order_release);

	if (!self->raw_started.load(std::memory_order_acquire)) {
		/* Move the probe behind every input connected so far (the
		 * recording's included, once it is connected). It is behind us, so
		 * this pass still reaches it. */
		video_output_disconnect(self->raw_video, RawFrameAfterMain, self);
		video_output_connect(self->raw_video, nullptr, RawFrameAfterMain, self);
		self->raw_after_connected = true;
	}
}

void SyncSession::RawFrameAfterMain(void *param, struct video_data *frame)
{
	auto *self = static_cast<SyncSession *>(param);
	if (self->raw_started.load(std::memory_order_acquire))
		return;
	const int total = obs_output_get_total_frames(self->main_output);
	if (total == 0) {
		self->raw_seen_zero = true; // counter reset: the recording is starting
		self->raw_decided_ts.store(frame->timestamp, std::memory_order_release);
		return;
	}
	const bool fresh = self->raw_seen_zero || total != self->raw_stale_total;
	if (!fresh) {
		self->raw_decided_ts.store(frame->timestamp, std::memory_order_release);
		return; // previous recording's count
	}
	if (total > 1)
		obs_log(LOG_WARNING, "[sync] the recording already has %d frames; extra outputs start late", total);

	self->raw_t0_index = self->raw_deliveries.load(std::memory_order_acquire) - 1;
	self->raw_t0_ts = frame->timestamp;
	self->raw_started.store(true, std::memory_order_release);

	/* Our encoders are appended behind this probe and get this frame too. */
	int begun = 0;
	for (auto &x : self->extras) {
		if (!x->started || x->on_mix)
			continue;
		if (SyncMuxBegin(x->output)) {
			x->begun = true;
			begun++;
		} else {
			obs_log(LOG_ERROR, "[sync] %s: failed to start capturing", x->label.c_str());
		}
	}
	obs_log(LOG_INFO, "[sync] recording's first frame (ts %" PRIu64 ", delivery %" PRIu64 "): %d output(s) started",
		self->raw_t0_ts, self->raw_t0_index, begun);

	std::lock_guard<std::mutex> lock(self->raw_audio_mutex);
	if (!obs_output_get_mixers(self->main_output))
		self->SetAudioStart(self->raw_t0_ts, "recording has no audio");
	else
		self->ResolveAudioStartLocked();
}

void SyncSession::OnMainActivate(void *param, calldata_t *)
{
	/* On the recording's start thread, right after it connected its video and
	 * audio inputs: connecting now puts ours in front of its audio input. */
	auto *self = static_cast<SyncSession *>(param);
	self->raw_main_activated.store(true, std::memory_order_release);
	const uint32_t mixers = (uint32_t)obs_output_get_mixers(self->main_output);
	if (!mixers)
		return;
	size_t mix = 0;
	while (mix < MAX_AUDIO_MIXES && !(mixers & (1u << mix)))
		mix++;
	self->raw_audio_mix = mix;
	if (audio_output_connect(self->raw_audio, mix, nullptr, RawAudio, self))
		self->raw_audio_connected = true;
	else
		obs_log(LOG_WARNING, "[sync] could not watch the recording's audio; audio starts with the video");
}

void SyncSession::RawAudio(void *param, size_t, struct audio_data *data)
{
	auto *self = static_cast<SyncSession *>(param);
	std::lock_guard<std::mutex> lock(self->raw_audio_mutex);
	if (self->raw_audio_start_known || self->raw_audio_recs.size() >= 1024)
		return;
	const uint32_t rate = audio_output_get_sample_rate(self->raw_audio);
	AudioRec r;
	r.ts = data->timestamp;
	r.end = data->timestamp + (rate ? util_mul_div64(data->frames, 1000000000ULL, rate) : 0);
	const uint64_t d = self->raw_deliveries.load(std::memory_order_acquire);
	r.delivery = d ? (int64_t)(d - 1) : -1;
	self->raw_audio_recs.push_back(r);
	if (self->raw_started.load(std::memory_order_acquire))
		self->ResolveAudioStartLocked();
}

/* Replays ffmpeg_output's audio start (obs-output.c prepare_audio): at its
 * first audio packet with a video frame received, video_start_ts becomes that
 * latest frame's timestamp; audio then starts there, or with the first packet
 * that ends after it. */
void SyncSession::ResolveAudioStartLocked()
{
	if (raw_audio_start_known)
		return;
	uint64_t vs = 0;
	size_t i = 0;
	for (; i < raw_audio_recs.size(); i++) {
		const int64_t d = raw_audio_recs[i].delivery;
		if (d >= 0 && (uint64_t)d >= raw_t0_index) {
			vs = raw_ring[(uint64_t)d % RAW_RING];
			break;
		}
	}
	if (!vs)
		return;
	const uint32_t rate = audio_output_get_sample_rate(raw_audio);
	for (; i < raw_audio_recs.size(); i++) {
		const AudioRec &r = raw_audio_recs[i];
		if (r.end > vs) {
			/* cut like prepare_audio: whole samples (rounded down) from the
			 * packet start, i.e. on the audio sample grid */
			uint64_t start = r.ts;
			if (r.ts < vs && rate) {
				const uint64_t cut = util_mul_div64(vs - r.ts, rate, 1000000000ULL);
				start = r.ts + util_mul_div64(cut, 1000000000ULL, rate);
			}
			SetAudioStart(start, "recording's audio start");
			return;
		}
	}
}

void SyncSession::SetAudioStart(uint64_t ts_ns, const char *why)
{
	raw_audio_start_known = true;
	raw_audio_start_ns = ts_ns;
	{
		std::lock_guard<std::mutex> lock(plan->mutex);
		plan->audio_start_usec = (double)ts_ns / 1000.0;
	}
	obs_log(LOG_INFO, "[sync] audio starts %.3f ms after the first frame (%s)",
		raw_t0_ts ? ((double)ts_ns - (double)raw_t0_ts) / 1e6 : 0.0, why);
	for (auto &x : extras) {
		if (x->begun)
			SyncMuxPlanUpdated(x->output);
	}
}

/* ------------------------------------------------------------------------- */
/* Stop                                                                      */

void SyncSession::DisconnectRaw()
{
	/* first input first: it would reconnect the probe */
	if (raw_first_connected) {
		video_output_disconnect(raw_video, RawFrameFirst, this);
		raw_first_connected = false;
	}
	if (raw_after_connected) {
		video_output_disconnect(raw_video, RawFrameAfterMain, this);
		raw_after_connected = false;
	}
	if (raw_audio_connected) {
		audio_output_disconnect(raw_audio, raw_audio_mix, RawAudio, this);
		raw_audio_connected = false;
	}
	for (auto &m : raw_mixes) {
		if (m->connected) {
			video_output_disconnect(m->video, RawMixFrame, m.get());
			m->connected = false;
		}
		if (m->warm_out) {
			if (obs_output_active(m->warm_out))
				obs_output_stop(m->warm_out);
			obs_output_release(m->warm_out);
			m->warm_out = nullptr;
		}
		obs_encoder_release(m->warm);
		m->warm = nullptr;
	}
}

void SyncSession::OnMainStoppedRaw()
{
	DisconnectRaw();
	if (!raw_started) {
		obs_log(LOG_WARNING, "[sync] the recording never got a frame; extra outputs discarded");
		StopExtras(true);
		queue_reap();
		return;
	}
	{
		std::lock_guard<std::mutex> lock(raw_audio_mutex);
		if (!raw_audio_start_known)
			SetAudioStart(raw_t0_ts, "fallback: with the video");
	}
	ResolveRawPlan(0);
}

void SyncSession::ResolveRawPlan(int attempt)
{
	obs_data_t *ms = obs_output_get_settings(main_output);
	const std::string path = obs_data_get_string(ms, "url");
	obs_data_release(ms);
	const bool is_avi = main_info.kind == MainKind::Lossless || main_info.ff_format == "avi";

	if (!main_info.to_url && is_avi) {
		/* the counts are in the header: no need to read the (huge) file */
		AviCounts avi;
		if (read_avi_counts(path, avi) && avi.frames > 0) {
			const double span = avi.samples >= 0 && avi.sample_rate ? (double)avi.samples / avi.sample_rate
										 : -1.0;
			ApplyRawPlan(avi.frames, {}, span, "from the AVI header");
			return;
		}
		if (attempt < 15) {
			/* finalized once the recording's output has fully stopped */
			Later(200, [attempt](SyncSession &s) { s.ResolveRawPlan(attempt + 1); });
			return;
		}
		obs_log(LOG_WARNING, "[sync] could not read the length of '%s'", path.c_str());
	} else if (!main_info.to_url) {
		/* other containers: count the packets the file holds (the encoder
		 * of ffmpeg_output is never flushed, so its last frames are lost) */
		const int64_t size = os_get_file_size(path.c_str());
		const int64_t limit = 16LL << 30;
		if (size > 0 && size <= limit) {
			struct obs_video_info ovi = {};
			obs_get_video_info(&ovi);
			const double fps = ovi.fps_den ? (double)ovi.fps_num / ovi.fps_den : 0.0;
			/* The thread holds no reference: Teardown cancels and joins it
			 * (also when OBS shuts down), and the result is only applied
			 * if the session is still alive then. */
			std::weak_ptr<SyncSession> weak = weak_from_this();
			const std::atomic<bool> *cancel = &probe_cancel;
			if (probe_thread.joinable())
				probe_thread.join();
			probe_thread = std::thread([weak, path, fps, cancel] {
				MediaInfo info;
				const bool ok = ProbeMedia(path, fps, info, cancel) && info.frames > 0;
				if (cancel->load())
					return;
				post_to_ui([weak, ok, info] {
					auto self = weak.lock();
					if (!self || self->torn_down)
						return;
					if (ok)
						self->ApplyRawPlan(info.frames, info.tail, info.audio_span_sec,
								   "counted in the file");
					else
						self->ApplyRawPlan(-1, {}, -1.0, "estimated (file not readable)");
				});
			});
			return;
		}
		if (size <= 0 && attempt < 25) {
			/* still open while the recording's output finalizes it */
			Later(200, [attempt](SyncSession &s) { s.ResolveRawPlan(attempt + 1); });
			return;
		}
		obs_log(LOG_WARNING, "[sync] '%s' is %s; length estimated", path.c_str(),
			size > limit ? "too large to read" : "not readable");
	}
	ApplyRawPlan(-1, {}, -1.0, "estimated");
}

/* count < 0: estimate from the frames delivered before the stop */
void SyncSession::ApplyRawPlan(int64_t count, std::vector<int64_t> tail, double audio_span_sec, const char *source)
{
	const double audio_start = (double)raw_audio_start_ns / 1000.0;
	const int64_t delivered = raw_stop_deliveries > raw_t0_index ? (int64_t)(raw_stop_deliveries - raw_t0_index)
								     : 0;
	if (count < 0) {
		count = delivered;
		tail.clear();
		obs_log(LOG_WARNING, "[sync] recording length estimated (%lld frames): extra outputs may be longer by "
				     "the recording encoder's delay",
			(long long)count);
	}
	/* tail entries belong to the last frames; a plain run needs no remap */
	if ((int64_t)tail.size() > count)
		tail.erase(tail.begin(), tail.begin() + (tail.size() - (size_t)count));
	const double audio_end = audio_span_sec >= 0.0
					 ? audio_start + audio_span_sec * 1e6
					 : ((double)raw_t0_ts + (double)count * (double)frame_interval_ns) / 1000.0;

	int64_t holes = 0;
	for (size_t i = 0; i < tail.size(); i++) {
		if (tail[i] != count - (int64_t)tail.size() + (int64_t)i)
			holes++;
	}
	{
		std::lock_guard<std::mutex> lock(plan->mutex);
		plan->video_count = count;
		plan->video_tail_pts = std::move(tail);
		plan->audio_end_usec = audio_end;
		plan->resolved = true;
	}
	obs_log(LOG_INFO,
		"[sync] recording kept %lld frames (%lld delivered before stop, %lld tail frames off-grid), audio "
		"%.3f ms (%s)",
		(long long)count, (long long)delivered, (long long)holes, (audio_end - audio_start) / 1000.0, source);

	StopExtras(false);
	for (auto &x : extras) {
		if (x->begun)
			SyncMuxPlanUpdated(x->output);
	}
	Later(5000, [](SyncSession &s) {
		for (auto &x : s.extras) {
			if (x->output && obs_output_active(x->output))
				SyncMuxFinalizeNow(x->output);
		}
	});
	queue_reap();
}
