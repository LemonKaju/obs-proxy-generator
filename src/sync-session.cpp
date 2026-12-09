#include "sync-session.hpp"
#include "sync-session-internal.hpp"
#include "main-profile.hpp"
#include "coreaudio-aac.hpp"

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/dstr.h>
#include <util/platform.h>

#include <plugin-support.h>

#include <QCoreApplication>
#include <QMetaObject>
#include <QTimer>

#include <algorithm>
#include <cinttypes>
#include <cstring>
#include <bitset>
#include <unordered_map>
#include <functional>

void ReapFinishedSessions();

/* ------------------------------------------------------------------------- */
/* Null output: keeps an encoder running (and its encoder group satisfied)    */
/* when the real output could not be started.                                 */

const char *NULL_OUTPUT_ID = "obs_proxy_generator_null_output";

static const char *null_output_name(void *)
{
	return "Video Proxy Generator Null Output";
}

static void *null_output_create(obs_data_t *, obs_output_t *output)
{
	return output;
}

static void null_output_destroy(void *) {}

static bool null_output_start(void *data)
{
	auto output = static_cast<obs_output_t *>(data);
	if (!obs_output_can_begin_data_capture(output, 0))
		return false;
	if (!obs_output_initialize_encoders(output, 0))
		return false;
	return obs_output_begin_data_capture(output, 0);
}

static void null_output_stop(void *data, uint64_t)
{
	obs_output_end_data_capture(static_cast<obs_output_t *>(data));
}

static void null_output_packet(void *, struct encoder_packet *) {}

/* ------------------------------------------------------------------------- */
/* Gate encoder: a do-nothing video encoder that joins the encoder group and  */
/* is started last.                                                           */
/*                                                                            */
/* libobs sets group->start_timestamp in video_sleep() as soon as the last    */
/* member starts, but a mix only receives that frame if it was already marked */
/* active (update_active_states()) earlier in the same graphics-loop pass. A  */
/* member whose mix becomes active in that window never sees start_timestamp  */
/* and waits forever. By starting this gate last - after every real member's */
/* mix has been active for a few frames - only the gate itself can lose that  */
/* race, which is harmless.                                                   */

static const char *GATE_ENCODER_ID = "obs_proxy_generator_gate";
static const char *FAILING_ENCODER_ID = "obs_proxy_generator_test_failing";

static const char *gate_name(void *)
{
	return "Video Proxy Generator Sync Gate";
}

static void *gate_create(obs_data_t *, obs_encoder_t *encoder)
{
	return encoder;
}

static void gate_destroy(void *) {}

static bool gate_encode(void *, struct encoder_frame *, struct encoder_packet *, bool *received_packet)
{
	*received_packet = false;
	return true;
}

static void gate_video_info(void *, struct video_scale_info *info)
{
	info->format = VIDEO_FORMAT_NV12;
}

void RegisterGateEncoder()
{
	struct obs_encoder_info info = {};
	info.id = GATE_ENCODER_ID;
	info.type = OBS_ENCODER_VIDEO;
	info.codec = "h264";
	info.get_name = gate_name;
	info.create = gate_create;
	info.destroy = gate_destroy;
	info.encode = gate_encode;
	info.get_video_info = gate_video_info;
	info.caps = OBS_ENCODER_CAP_INTERNAL;
	obs_register_encoder(&info);

	/* test hook (tools/test --fail-encoder): an encoder that never
	 * initializes, used by the output whose preset id is in this variable */
	if (getenv("OBS_PROXY_GENERATOR_TEST_FAIL_ENCODER")) {
		struct obs_encoder_info fail = info;
		fail.id = FAILING_ENCODER_ID;
		fail.create = [](obs_data_t *, obs_encoder_t *) -> void * { return nullptr; };
		obs_register_encoder(&fail);
	}
}

/* ------------------------------------------------------------------------- */
/* Anchor encoder: the "video" of an audio-only output. It joins the encoder  */
/* group so that the output's audio encoders are paired with a video encoder  */
/* that starts on the main recording's first frame (libobs then trims audio   */
/* to that exact sample). It emits a 1-byte packet per frame so that output   */
/* interleaving and the sync muxer's frame counting work; the sync muxer      */
/* never writes them.                                                         */

const char *ANCHOR_ENCODER_ID = "obs_proxy_generator_anchor";
static uint8_t anchor_byte = 0;

static const char *anchor_name(void *)
{
	return "Video Proxy Generator Audio Anchor";
}

static bool anchor_encode(void *, struct encoder_frame *frame, struct encoder_packet *packet, bool *received_packet)
{
	packet->data = &anchor_byte;
	packet->size = 1;
	packet->pts = frame->pts;
	packet->dts = frame->pts;
	packet->keyframe = true;
	packet->type = OBS_ENCODER_VIDEO;
	*received_packet = true;
	return true;
}

static bool anchor_extra_data(void *, uint8_t **data, size_t *size)
{
	*data = &anchor_byte;
	*size = 0;
	return true;
}

void RegisterAnchorEncoder()
{
	struct obs_encoder_info info = {};
	info.id = ANCHOR_ENCODER_ID;
	info.type = OBS_ENCODER_VIDEO;
	info.codec = "h264";
	info.get_name = anchor_name;
	info.create = gate_create;
	info.destroy = gate_destroy;
	info.encode = anchor_encode;
	info.get_extra_data = anchor_extra_data;
	info.get_video_info = gate_video_info;
	info.caps = OBS_ENCODER_CAP_INTERNAL;
	obs_register_encoder(&info);
}

/* ------------------------------------------------------------------------- */
/* Observer output (OBS 30 builds): consumes the main output's encoders and   */
/* forwards every interleaved packet, i.e. what the main muxer sees.         */

static const char *OBSERVER_OUTPUT_ID = "obs_proxy_generator_observer";

struct Observer {
	obs_output_t *output = nullptr;
	std::mutex mutex;
	void (*fn)(struct encoder_packet *, void *) = nullptr;
	void *param = nullptr;
};

static std::mutex observers_mutex;
static std::unordered_map<obs_output_t *, Observer *> observers;

static const char *observer_name(void *)
{
	return "Video Proxy Generator Observer";
}

static void *observer_create(obs_data_t *, obs_output_t *output)
{
	auto *o = new Observer();
	o->output = output;
	std::lock_guard<std::mutex> lock(observers_mutex);
	observers[output] = o;
	return o;
}

static void observer_destroy(void *data)
{
	auto *o = static_cast<Observer *>(data);
	{
		std::lock_guard<std::mutex> lock(observers_mutex);
		observers.erase(o->output);
	}
	delete o;
}

static bool observer_start(void *data)
{
	auto *o = static_cast<Observer *>(data);
	if (!obs_output_can_begin_data_capture(o->output, 0))
		return false;
	if (!obs_output_initialize_encoders(o->output, 0))
		return false;
	return obs_output_begin_data_capture(o->output, 0);
}

static void observer_stop(void *data, uint64_t)
{
	obs_output_end_data_capture(static_cast<Observer *>(data)->output);
}

static void observer_packet(void *data, struct encoder_packet *pkt)
{
	auto *o = static_cast<Observer *>(data);
	if (!pkt)
		return;
	std::lock_guard<std::mutex> lock(o->mutex);
	if (o->fn)
		o->fn(pkt, o->param);
}

static void observer_set_target(obs_output_t *output, void (*fn)(struct encoder_packet *, void *), void *param)
{
	Observer *o = nullptr;
	{
		std::lock_guard<std::mutex> lock(observers_mutex);
		auto it = observers.find(output);
		if (it != observers.end())
			o = it->second;
	}
	if (!o)
		return;
	std::lock_guard<std::mutex> lock(o->mutex);
	o->fn = fn;
	o->param = param;
}

void RegisterObserverOutput()
{
	struct obs_output_info info = {};
	info.id = OBSERVER_OUTPUT_ID;
	info.flags = OBS_OUTPUT_AV | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK;
	info.get_name = observer_name;
	info.create = observer_create;
	info.destroy = observer_destroy;
	info.start = observer_start;
	info.stop = observer_stop;
	info.encoded_packet = observer_packet;
	obs_register_output(&info);
}

/* ------------------------------------------------------------------------- */
/* Keeper output (raw recordings): runs our audio encoders from before the    */
/* recording starts and hands every packet to the sync muxer.                 */

const char *KEEPER_OUTPUT_ID = "obs_proxy_generator_audio_keeper";

static const char *keeper_name(void *)
{
	return "Video Proxy Generator Audio Keeper";
}

void keeper_set_target(obs_output_t *keeper, void (*fn)(struct encoder_packet *, void *), void *param)
{
	observer_set_target(keeper, fn, param);
}

void RegisterKeeperOutput()
{
	struct obs_output_info info = {};
	info.id = KEEPER_OUTPUT_ID;
	info.flags = OBS_OUTPUT_AUDIO | OBS_OUTPUT_ENCODED | OBS_OUTPUT_MULTI_TRACK;
	info.get_name = keeper_name;
	info.create = observer_create; // same bookkeeping as the observer
	info.destroy = observer_destroy;
	info.start = observer_start;
	info.stop = observer_stop;
	info.encoded_packet = observer_packet;
	obs_register_output(&info);
}

void RegisterNullOutput()
{
	struct obs_output_info info = {};
	info.id = NULL_OUTPUT_ID;
	info.flags = OBS_OUTPUT_VIDEO | OBS_OUTPUT_ENCODED;
	info.get_name = null_output_name;
	info.create = null_output_create;
	info.destroy = null_output_destroy;
	info.start = null_output_start;
	info.stop = null_output_stop;
	info.encoded_packet = null_output_packet;
	obs_register_output(&info);
}

/* ------------------------------------------------------------------------- */

/* Always deferred to a later UI event-loop iteration (obs_queue_task(OBS_TASK_UI)
 * runs the task synchronously when already on the UI thread). */
/* Receiver of everything we run later on the UI thread. Deleting it drops its
 * posted events and pending timers, which hold functors whose code lives in
 * this module. Used from any thread (output signals, the probe thread). */
static std::mutex ui_context_mutex;
static QObject *ui_context_obj = nullptr;

static QObject *ui_context_locked()
{
	if (!ui_context_obj) {
		ui_context_obj = new QObject();
		ui_context_obj->moveToThread(QCoreApplication::instance()->thread());
	}
	return ui_context_obj;
}

/* UI thread, plugin shutdown */
void DestroyUiContext()
{
	QObject *obj;
	{
		std::lock_guard<std::mutex> lock(ui_context_mutex);
		obj = ui_context_obj;
		ui_context_obj = nullptr;
	}
	delete obj; // may release the last reference to a session (not under the lock)
}

void post_to_ui(std::function<void()> fn)
{
	std::lock_guard<std::mutex> lock(ui_context_mutex);
	QMetaObject::invokeMethod(ui_context_locked(), std::move(fn), Qt::QueuedConnection);
}

void run_later(int ms, std::function<void()> fn)
{
	std::lock_guard<std::mutex> lock(ui_context_mutex);
	QTimer::singleShot(ms, ui_context_locked(), std::move(fn));
}

void SyncSession::Later(int ms, std::function<void(SyncSession &)> fn)
{
	auto call = [self = shared_from_this(), fn = std::move(fn)] {
		if (!self->torn_down)
			fn(*self);
	};
	if (ms < 0)
		post_to_ui(std::move(call));
	else
		run_later(ms, std::move(call));
}

void queue_reap()
{
	post_to_ui([] { ReapFinishedSessions(); });
}

uint64_t frame_interval_ns()
{
	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi) || !ovi.fps_num)
		return 0;
	return util_mul_div64(1000000000ULL, ovi.fps_den, ovi.fps_num);
}

/* Same file on Windows: separators and ASCII case do not matter. */
bool SamePath(const std::string &a, const std::string &b)
{
	if (a.empty() || a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); i++) {
		char ca = a[i] == '\\' ? '/' : a[i];
		char cb = b[i] == '\\' ? '/' : b[i];
		if (ca >= 'A' && ca <= 'Z')
			ca = (char)(ca - 'A' + 'a');
		if (cb >= 'A' && cb <= 'Z')
			cb = (char)(cb - 'A' + 'a');
		if (ca != cb)
			return false;
	}
	return true;
}

void split_path(const std::string &path, std::string &dir, std::string &stem, std::string &ext)
{
	size_t slash = path.find_last_of("/\\");
	dir = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
	std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
	size_t dot = file.find_last_of('.');
	stem = dot == std::string::npos ? file : file.substr(0, dot);
	ext = dot == std::string::npos ? std::string() : file.substr(dot);
}

/* ------------------------------------------------------------------------- */

std::shared_ptr<SyncSession> SyncSession::Create(SyncTarget target, const std::vector<OutputConfig> &outputs)
{
	auto s = std::shared_ptr<SyncSession>(new SyncSession());
	s->target = target;
	s->configs = outputs;
	return s;
}

SyncSession::~SyncSession()
{
	Teardown();
}

obs_encoder_t *SyncSession::FindMainVideoEncoder()
{
	/* The frontend assigns the encoder to the output only inside
	 * StartRecording()/StartStreaming(), i.e. after the STARTING event.
	 * Resolve it the same way the frontend will, by its well-known name. */
	MainProfileInfo info = GetMainProfileInfo(target);
	main_format = info.format;
	if (info.split)
		obs_log(LOG_WARNING, "[sync] OBS automatic file splitting is on: extra outputs are not split and "
				     "will not match the individual recording files");

	obs_encoder_t *enc = obs_get_encoder_by_name(info.encoder_name.c_str());
	if (!enc) {
		obs_log(LOG_WARNING, "[sync] encoder '%s' not found, falling back to output's encoder",
			info.encoder_name.c_str());
		enc = obs_encoder_get_ref(obs_output_get_video_encoder(main_output));
	}
	if (enc)
		obs_log(LOG_INFO, "[sync] main video encoder: '%s' (%s)", obs_encoder_get_name(enc),
			obs_encoder_get_id(enc));
	return enc;
}

const FormatInfo *resolve_format(const OutputConfig &cfg, const std::string &main_format, const char *vcodec)
{
	const FormatInfo *f = FindFormat(cfg.format == "same" ? main_format : cfg.format);
	if (!f)
		f = FindFormat("mkv");
	if (cfg.video && f->audio_only) {
		obs_log(LOG_WARNING, "[sync] %s: '%s' cannot hold video, using mkv", cfg.name.c_str(), f->id);
		f = FindFormat("mkv");
	} else if (!cfg.video && !f->audio_only) {
		/* audio-only output with a video container: use the audio flavor */
		const std::string id = f->id;
		f = FindFormat(id.find("mp4") != std::string::npos || id.find("mov") != std::string::npos ? "m4a"
													      : "mka");
	}
	if (!cfg.video && FormatSingleAudioTrack(*f)) {
		const uint32_t tracks = cfg.EffectiveAudioTracks();
		if ((tracks & (tracks - 1)) != 0) {
			/* several tracks and one file wanted (per-track files were
			 * split off before this): WAV/FLAC cannot hold them */
			obs_log(LOG_INFO, "[sync] %s: %d tracks in one file, using Matroska audio", cfg.name.c_str(),
				(int)std::bitset<32>(tracks).count());
			f = FindFormat("mka");
		}
	}
	if (cfg.video && vcodec && !FormatSupportsVideoCodec(*f, vcodec)) {
		obs_log(LOG_WARNING, "[sync] %s: '%s' cannot hold %s video, using mkv", cfg.name.c_str(), f->id,
			vcodec);
		f = FindFormat("mkv");
	}
	return f;
}

/* WAV/FLAC with several audio tracks and per-track files: one output per
 * track, named <stem><suffix>_Track<n>. Everything else stays one output. */
std::vector<OutputConfig> SyncSession::SplitPerTrack(const OutputConfig &cfg)
{
	std::vector<OutputConfig> out;
	const FormatInfo *f = FindFormat(cfg.format == "same" ? main_format : cfg.format);
	const uint32_t tracks = cfg.EffectiveAudioTracks();
	const bool multi = (tracks & (tracks - 1)) != 0;
	if (cfg.video || !cfg.audio || cfg.audio_codec == "same" || !cfg.audio_split_tracks || !f ||
	    !FormatSingleAudioTrack(*f) || !multi) {
		out.push_back(cfg);
		return out;
	}
	for (int mix = 0; mix < MAX_AUDIO_MIXES; mix++) {
		if (!(tracks & (1u << mix)))
			continue;
		OutputConfig one = cfg;
		one.audio_tracks_auto = false;
		one.audio_tracks = 1u << mix;
		one.suffix += "_Track" + std::to_string(mix + 1);
		one.name += " (Track " + std::to_string(mix + 1) + ")";
		out.push_back(one);
	}
	return out;
}

bool SyncSession::CreateExtra(const OutputConfig &cfg, uint32_t base_cx, uint32_t base_cy)
{
	auto x = std::make_unique<ExtraOutput>();
	x->label = cfg.name.empty() ? cfg.preset : cfg.name;
	x->cfg = cfg;
	x->target = target;
	x->stop_ns = &stop_called_ns;
	const std::string enc_name = "proxy-generator video (" + x->label + ")";

	if (cfg.video) {
		std::string id = cfg.video_encoder == "same" ? obs_encoder_get_id(main_video_encoder) : cfg.video_encoder;
		if (!EncoderRegistered(id.c_str())) {
			obs_log(LOG_WARNING, "[sync] %s: encoder '%s' unavailable, using the recording's encoder",
				x->label.c_str(), id.c_str());
			id = obs_encoder_get_id(main_video_encoder);
		}
		/* Settings are stored under the chosen encoder even if a CPU-path
		 * twin is used below. */
		const std::string settings_id = id;
		if (cfg.exact) {
			const char *main_id = obs_encoder_get_id(main_video_encoder);
			const bool main_tex = EncoderUsesTexture(main_id);
			const bool out_tex = EncoderUsesTexture(id.c_str());
			if (out_tex && !main_tex) {
				const std::string twin = CpuPathTwin(id);
				if (!twin.empty()) {
					obs_log(LOG_INFO, "[sync] %s: recording uses a CPU-path encoder (%s); using %s instead of "
							  "%s so frames match",
						x->label.c_str(), main_id, twin.c_str(), id.c_str());
					id = twin;
				} else {
					obs_log(LOG_WARNING, "[sync] %s: %s is GPU-path but the recording's %s is not: "
							     "pictures may be one frame apart",
						x->label.c_str(), id.c_str(), main_id);
				}
			} else if (!out_tex && main_tex) {
				obs_log(LOG_WARNING, "[sync] %s: %s is CPU-path but the recording's %s is GPU-path: "
						     "pictures will be one frame late",
					x->label.c_str(), id.c_str(), main_id);
			}
		}
		x->format = resolve_format(cfg, main_format, obs_get_encoder_codec(id.c_str()));

		obs_data_t *vs = cfg.GetVideoSettings(settings_id.c_str());
		/* Frame-exact outputs: no B-frames. The tail is matched to the main
		 * recording by remapping pts, which needs dts == pts (see
		 * sync-mux-output). Other outputs keep the encoder's B-frames. */
		if (cfg.exact && !DisableBFrames(id.c_str(), vs))
			obs_log(LOG_WARNING, "[sync] %s: unknown encoder '%s', B-frames may break frame matching",
				x->label.c_str(), id.c_str());
		const char *fail = getenv("OBS_PROXY_GENERATOR_TEST_FAIL_ENCODER");
		if (fail && cfg.preset == fail) {
			obs_log(LOG_WARNING, "[sync] %s: test hook: encoder that fails to initialize", x->label.c_str());
			id = FAILING_ENCODER_ID;
		}
		x->video_encoder = obs_video_encoder_create(id.c_str(), enc_name.c_str(), vs, nullptr);
		obs_data_release(vs);
		if (!x->video_encoder)
			return false;

		uint32_t cx, cy;
		ComputeScaledSize(cfg, base_cx, base_cy, cx, cy);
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
		obs_encoder_set_gpu_scale_type(x->video_encoder, OBS_SCALE_BILINEAR);
		obs_log(LOG_INFO, "[sync] %s: audio only, %s", x->label.c_str(), x->format->id);
	}
	obs_encoder_set_video(x->video_encoder, obs_get_video());

	obs_data_t *os = obs_data_create();
	obs_data_set_string(os, "muxer_settings", x->format->muxer_settings);
	obs_data_set_bool(os, "audio_only", !cfg.video);
	obs_data_set_bool(os, "exact", cfg.exact || !cfg.video);
	/* A frame-exact video output is never split: a part could not match the
	 * recording. (Audio-only outputs may split, e.g. WAV at 4 GiB if the user asks.) */
	const bool may_split = cfg.split && cfg.split_mb > 0 && !(cfg.video && cfg.exact);
	obs_data_set_int(os, "split_bytes", may_split ? cfg.split_mb * 1024 * 1024 : 0);
	const std::string out_name = "proxy-generator output (" + x->label + ")";
	x->output = obs_output_create(SYNC_MUX_OUTPUT_ID, out_name.c_str(), os, nullptr);
	obs_data_release(os);
	if (!x->output) {
		obs_encoder_release(x->video_encoder);
		return false;
	}
	obs_output_set_video_encoder(x->output, x->video_encoder);
	SyncMuxSetPlan(x->output, plan);

	/* Initialize the video encoder now, before anything joins the encoder
	 * group: a member that cannot start would hold back every other member,
	 * the recording's encoder included (the null fallback output uses the
	 * same encoder, so it cannot help). An output whose encoder fails here
	 * is dropped and the recording runs without it. Audio encoders are
	 * attached later; they are not group members. */
	if (!obs_output_initialize_encoders(x->output, 0)) {
		const char *err = obs_output_get_last_error(x->output);
		obs_log(LOG_ERROR, "[sync] %s: video encoder failed to initialize: %s", x->label.c_str(),
			err && *err ? err : "(unknown)");
		NoteFailure(target, x->label, obs_module_text("Notice.EncoderFailed"), err);
		obs_output_release(x->output);
		obs_encoder_release(x->video_encoder);
		return true; // reported; not "failed to create"
	}

	extras.push_back(std::move(x));
	return true;
}

/* Audio encoders are attached just before our output starts (the main
 * output's encoders, which we may share, are only known by then). */
void SyncSession::AttachAudio(ExtraOutput &x)
{
	const OutputConfig &cfg = x.cfg;
	if (!cfg.audio)
		return;

	if (cfg.audio_codec == "same") {
		obs_encoder_t *main_a = obs_output_get_audio_encoder(main_output, 0);
		if (main_a && FormatSupportsAudioCodec(*x.format, obs_encoder_get_codec(main_a))) {
			/* Share the recording's own encoders: identical audio packets. */
			size_t n = 0;
			for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
				obs_encoder_t *a = obs_output_get_audio_encoder(main_output, i);
				if (!a)
					break;
				obs_output_set_audio_encoder(x.output, a, n++);
			}
			obs_log(LOG_INFO, "[sync] %s: sharing %zu audio encoder(s) of the main output", x.label.c_str(),
				n);
			return;
		}
		obs_log(LOG_WARNING, "[sync] %s: recording's audio codec does not fit %s, using %s", x.label.c_str(),
			x.format->id, DefaultAudioCodecForFormat(*x.format));
	}

	std::string codec_id = cfg.audio_codec;
	if (codec_id == "same" || !FindAudioCodec(codec_id) || !FormatSupportsAudioCodec(*x.format, codec_id.c_str()))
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
		/* CBR (also when VBR was asked for but this AAC encoder cannot do it) */
		int bitrate = cfg.audio_bitrate;
		if (codec_id == "aac")
			bitrate = SnapAacBitrate(enc_id, bitrate);
		obs_data_set_int(as, "bitrate", bitrate);
	}

	/* Resolved now, so "auto" follows the profile this recording/stream uses. */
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
		obs_output_set_audio_encoder(x.output, a, n++);
		x.audio_encoders.push_back(a);
	}
	obs_log(LOG_INFO, "[sync] %s: audio %s (%s) x%zu track(s), bitrate %lld, vbr quality %lld", x.label.c_str(),
		codec_id.c_str(), enc_id, n, (long long)obs_data_get_int(as, "bitrate"),
		(long long)obs_data_get_int(as, "vbr_quality"));
	obs_data_release(as);
}

/* Folder and file-name stem our files are named after: the recording's file,
 * or (streaming, recording to a URL) a name generated like a recording's. The
 * folder follows the plugin's save-folder setting. */
void SyncSession::ResolveNames(std::string &dir, std::string &stem)
{
	std::string main_path;
	if (target == SyncTarget::Recording && !(raw && main_info.to_url)) {
		obs_data_t *ms = obs_output_get_settings(main_output);
		main_path = obs_data_get_string(ms, raw ? "url" : "path");
		obs_data_release(ms);
	}
	std::string ext;
	dir.clear();
	stem.clear();
	main_file_path = main_path;
	if (!main_path.empty()) {
		split_path(main_path, dir, stem, ext);
	} else {
		char *name = os_generate_formatted_filename("mkv", !main_info.no_space, main_info.filename_format.c_str());
		std::string d;
		split_path(name ? name : "recording.mkv", d, stem, ext);
		bfree(name);
	}

	const PluginConfig &pc = GlobalConfig();
	if (pc.custom_save_dir && !pc.save_dir.empty())
		dir = pc.save_dir;
	else if (main_path.empty())
		dir = !pc.save_dir.empty()             ? pc.save_dir
		      : !main_info.std_rec_dir.empty() ? main_info.std_rec_dir
						       : main_info.rec_dir;
}

std::string SyncSession::MakePath(const ExtraOutput &x, const std::string &dir, const std::string &stem)
{
	std::string sub = dir;
	if (!x.cfg.subdir.empty())
		sub += "/" + x.cfg.subdir;
	os_mkdirs(sub.c_str());

	const std::string base = sub + "/" + stem + x.cfg.suffix;
	const std::string ext = std::string(".") + x.format->ext;
	auto taken = [&](const std::string &p) {
		if (os_file_exists(p.c_str()) || SamePath(p, main_file_path))
			return true;
		for (auto &o : extras) {
			if (o.get() != &x && o->path == p)
				return true;
		}
		return false;
	};
	/* Never overwrite the recording itself, another output's file, or an
	 * earlier recording's file. */
	std::string path = base + ext;
	for (int n = 2; taken(path); n++)
		path = base + " (" + std::to_string(n) + ")" + ext;
	return path;
}

bool SyncSession::Prepare()
{
	main_output = target == SyncTarget::Streaming ? obs_frontend_get_streaming_output()
						      : obs_frontend_get_recording_output();
	if (!main_output) {
		obs_log(LOG_WARNING, "[sync] no %s output", target == SyncTarget::Streaming ? "streaming" : "recording");
		return false;
	}

	main_info = GetMainProfileInfo(target);
	const char *main_type = obs_output_get_id(main_output);
	if (main_type && strcmp(main_type, "ffmpeg_output") == 0) {
		/* Lossless / custom FFmpeg: no libobs encoders to synchronize with */
		raw = true;
		return PrepareRaw();
	}

	main_video_encoder = FindMainVideoEncoder();
	if (!main_video_encoder) {
		NoteFailure(target, "", obs_module_text("Notice.NoMainEncoder"), nullptr);
		return false;
	}

	struct obs_video_info ovi = {};
	obs_get_video_info(&ovi);
	uint32_t cx = obs_encoder_get_width(main_video_encoder);
	uint32_t cy = obs_encoder_get_height(main_video_encoder);
	if (!cx || !cy) {
		cx = ovi.output_width;
		cy = ovi.output_height;
	}

	for (auto &cfg : configs) {
		for (const OutputConfig &one : SplitPerTrack(cfg)) {
			if (!CreateExtra(one, cx, cy)) {
				obs_log(LOG_ERROR, "[sync] failed to create output '%s'", one.name.c_str());
				NoteFailure(target, one.name, obs_module_text("Notice.CreateFailed"), nullptr);
				/* a half-built output is not in `extras`; nothing else to undo */
			}
		}
	}
	if (extras.empty())
		return false;

	/* Encoder group: every encoder in it starts on the very same frame. */
	if (obs_encoder_active(main_video_encoder)) {
		obs_log(LOG_WARNING, "[sync] main video encoder is already active (shared with streaming or "
				     "replay buffer?); start frame cannot be synchronized");
	} else {
		group = obs_encoder_group_create();
		grouped = obs_encoder_set_group(main_video_encoder, group);
		if (grouped) {
			for (auto &x : extras) {
				if (!obs_encoder_set_group(x->video_encoder, group))
					obs_log(LOG_WARNING, "[sync] %s: could not join encoder group", x->label.c_str());
			}
			/* Must join last so that it is a member before anything starts. */
			if (!CreateGate()) {
				/* Cannot happen unless libobs refuses; without a gate the
				 * race described above may stall a member, so give up
				 * on synchronization rather than risk it. */
				obs_log(LOG_ERROR, "[sync] gate encoder unavailable; start frame not synchronized");
				/* Nothing has started, so this destroys the group right
				 * away and clears every member's group pointer.
				 * (obs_encoder_set_group(enc, NULL) would leave a
				 * dangling pointer behind.) */
				obs_encoder_group_destroy(group);
				group = nullptr;
				grouped = false;
			}
		} else {
			obs_log(LOG_WARNING, "[sync] main video encoder could not join encoder group");
			obs_encoder_group_destroy(group);
			group = nullptr;
		}
	}

	signal_handler_connect(obs_output_get_signal_handler(main_output), "stopping", OnMainStopping, this);
#if LIBOBS_API_MAJOR_VER >= 31
	obs_output_add_packet_callback(main_output, OnMainPacket, this);
#endif
	signals_connected = true;

	frame_interval_ns = ::frame_interval_ns();

	const char *main_id = obs_output_get_id(main_output);
	main_drops_last_packet = main_id && strcmp(main_id, "mp4_output") == 0 &&
				 obs_get_version() < MAKE_SEMANTIC_VERSION(33, 0, 0);
	if (main_drops_last_packet)
		obs_log(LOG_INFO, "[sync] main is OBS < 33 Hybrid MP4: its last packet per track is not written");

	/* The frontend calls obs_output_start() right after this event returns;
	 * start our outputs once that has happened. */
	Later(-1, [](SyncSession &s) { s.StartExtras(); });
	return true;
}

bool SyncSession::CreateGate()
{
	auto g = std::make_unique<ExtraOutput>();
	g->label = "Gate";
	g->is_gate = true;
	g->video_encoder = obs_video_encoder_create(GATE_ENCODER_ID, "proxy-generator sync gate", nullptr, nullptr);
	if (!g->video_encoder)
		return false;
	/* Tiny GPU-scaled mix of its own: the per-frame download is negligible
	 * and it never forces a full-size CPU readback of the main canvas. */
	obs_encoder_set_scaled_size(g->video_encoder, 64, 36);
	obs_encoder_set_gpu_scale_type(g->video_encoder, OBS_SCALE_BILINEAR);
	obs_encoder_set_video(g->video_encoder, obs_get_video());
	g->output = obs_output_create(NULL_OUTPUT_ID, "proxy-generator sync gate output", nullptr, nullptr);
	if (!g->output) {
		obs_encoder_release(g->video_encoder);
		return false;
	}
	obs_output_set_video_encoder(g->output, g->video_encoder);
	/* joins once nothing else can fail: a member that never starts would
	 * hold back the whole group */
	if (!obs_output_initialize_encoders(g->output, 0) || !obs_encoder_set_group(g->video_encoder, group)) {
		obs_output_release(g->output);
		obs_encoder_release(g->video_encoder);
		return false;
	}
	extras.push_back(std::move(g));
	return true;
}

void SyncSession::StartGate()
{
	for (auto &x : extras) {
		if (!x->is_gate)
			continue;
		signal_handler_connect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop, x.get());
		x->started = obs_output_start(x->output);
		if (!x->started)
			obs_log(LOG_ERROR, "[sync] gate failed to start: group members will not start!");
	}

	/* Every member has started; the group has done its job. Destroying it
	 * now defers the real teardown until all members have stopped, after
	 * which the main encoder is no longer tied to our encoders. */
	if (group) {
		obs_encoder_group_destroy(group);
		group = nullptr;
	}

	if (stop_called_ns) {
		/* Main stop was requested before the group could start (very short
		 * recording). The main output is waiting for its first packet,
		 * which only arrives now; stop our outputs shortly after. */
		obs_log(LOG_WARNING, "[sync] recording stopped before sync start; extra outputs will be discarded");
		Later(500, [](SyncSession &s) { s.StopExtras(false); });
	}
}

void SyncSession::StartExtras()
{
	/* A stream output only becomes active once connected; its encoders (and
	 * thus the group) wait for that, so do not require it here. */
	if (target == SyncTarget::Recording && !obs_output_active(main_output)) {
		obs_log(LOG_WARNING, "[sync] main output did not start; extra outputs not started");
		if (group) {
			obs_encoder_group_destroy(group);
			group = nullptr;
		}
		main_stopped = true;
		queue_reap();
		return;
	}

	std::string dir, stem;
	ResolveNames(dir, stem);

	/* Duration of one main audio packet, to know where the main audio ends. */
	if (obs_encoder_t *main_a = obs_output_get_audio_encoder(main_output, 0)) {
		uint32_t rate = obs_encoder_get_sample_rate(main_a);
		size_t frames = obs_encoder_get_frame_size(main_a);
		std::lock_guard<std::mutex> lock(plan->mutex);
		plan->audio_frame_usec = rate ? (double)frames * 1000000.0 / rate : 0.0;
	}

#if LIBOBS_API_MAJOR_VER < 31
	/* Before anything in the group starts: sees the main stream from frame 0. */
	StartObserver();
#endif

	for (auto &x : extras) {
		if (x->is_gate)
			continue;
		x->path = MakePath(*x, dir, stem);
		AttachAudio(*x);

		obs_data_t *s = obs_data_create();
		obs_data_set_string(s, "path", x->path.c_str());
		obs_output_update(x->output, s);
		obs_data_release(s);

		signal_handler_connect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop, x.get());
#if LIBOBS_API_MAJOR_VER >= 31
		obs_output_add_packet_callback(x->output, OnExtraPacket, x.get());
#endif

		if (dir.empty()) {
			obs_log(LOG_WARNING, "[sync] no output directory; %s disabled", x->label.c_str());
			NoteFailure(target, x->label, obs_module_text("Notice.NoFolder"), nullptr);
			StartNullFallback(*x);
		} else if (obs_output_start(x->output)) {
			x->started = true;
			obs_log(LOG_INFO, "[sync] %s started: %s", x->label.c_str(), x->path.c_str());
		} else {
			const char *err = obs_output_get_last_error(x->output);
			obs_log(LOG_ERROR, "[sync] %s failed to start: %s", x->label.c_str(), err ? err : "(unknown)");
			NoteFailure(target, x->label, obs_module_text("Notice.StartFailed"), err);
			StartNullFallback(*x);
		}
	}

	if (!grouped)
		return;

	/* Give every member's video mix a few graphics-loop passes to become
	 * active before the gate (the last member) starts the group. */
	int delay_ms = (int)(frame_interval_ns * 4 / 1000000);
	if (delay_ms < 100)
		delay_ms = 100;
	Later(delay_ms, [](SyncSession &s) { s.StartGate(); });
}

void SyncSession::StartNullFallback(ExtraOutput &x)
{
	if (!x.null_output) {
		x.null_output = obs_output_create(NULL_OUTPUT_ID, "proxy-generator null output", nullptr, nullptr);
		obs_output_set_video_encoder(x.null_output, x.video_encoder);
		signal_handler_connect(obs_output_get_signal_handler(x.null_output), "stop", OnExtraStop, &x);
	}
	if (obs_output_start(x.null_output)) {
		x.started = true;
		obs_log(LOG_INFO, "[sync] %s: running null fallback output", x.label.c_str());
	} else {
		obs_log(LOG_ERROR, "[sync] %s: null fallback failed to start", x.label.c_str());
	}
}

void SyncSession::StopExtras(bool force)
{
	for (auto &x : extras) {
		if (!x->started)
			continue;
		if (raw && !x->begun) {
			/* prepared but never capturing: closes without a file (and
			 * maybe without a stop signal) */
			obs_output_force_stop(x->output);
			x->stopped = true;
			continue;
		}
		obs_output_t *out = obs_output_active(x->output) ? x->output : x->null_output;
		obs_log(LOG_INFO, "[sync] stopping %s (%s, active=%d)%s", x->label.c_str(),
			out ? obs_output_get_name(out) : "none", out ? (int)obs_output_active(out) : 0,
			force ? " [force]" : "");
		if (!out)
			continue;
		if (force)
			obs_output_force_stop(out);
		else
			obs_output_stop(out);
	}
}

void SyncSession::OnMainStopping(void *param, calldata_t *)
{
	auto *self = static_cast<SyncSession *>(param);

	if (self->raw) {
		/* frames delivered so far (the recording gets at most one more):
		 * fallback length when the recording's own cannot be read */
		self->raw_stop_deliveries = self->raw_deliveries.load();
		self->stop_called_ns = os_gettime_ns();
		return;
	}

	/* The main output samples its stop timestamp right after this signal
	 * returns, and our outputs sample theirs inside obs_output_stop(). Both
	 * cut at "first packet whose dts >= stop_ts", and dts lie on the video
	 * frame grid. Make sure no frame tick falls between the two samples by
	 * waiting past an imminent tick. */
	const uint64_t interval = self->frame_interval_ns;
	const uint64_t margin = 2000000; // 2 ms
	uint64_t now = os_gettime_ns();
	uint64_t last = obs_get_video_frame_time();
	if (interval && last && now > last) {
		uint64_t phase = (now - last) % interval;
		uint64_t remaining = interval - phase;
		self->stop_frame_phase_ns = phase;
		if (remaining < margin) {
			os_sleepto_ns(now + remaining + 300000);
			self->stop_wait_ns = os_gettime_ns() - now;
		}
	}

	self->stop_called_ns = os_gettime_ns();
	self->StopExtras(false);
}

void SyncSession::OnExtraStop(void *param, calldata_t *cd)
{
	auto *x = static_cast<ExtraOutput *>(param);
	const long long code = calldata_int(cd, "code");
	auto *out = static_cast<obs_output_t *>(calldata_ptr(cd, "output"));
	if (code != OBS_OUTPUT_SUCCESS && out && out == x->output)
		NoteFailure(x->target, x->label, obs_module_text("Notice.WriteFailed"), obs_output_get_last_error(out));
	x->stopped = true;
	queue_reap();
}

static inline void count_packet(struct encoder_packet *pkt, std::atomic<int64_t> &first, std::atomic<int64_t> &count,
				uint64_t stop_ns)
{
	if (pkt->type != OBS_ENCODER_VIDEO)
		return;
	int64_t expected = INT64_MIN;
	first.compare_exchange_strong(expected, pkt->sys_dts_usec);
	if (!stop_ns || pkt->sys_dts_usec < (int64_t)(stop_ns / 1000))
		count++;
}

void TracePacket(std::mutex &m, std::vector<std::pair<int, int64_t>> &trace, const struct encoder_packet *pkt)
{
	std::lock_guard<std::mutex> lock(m);
	trace.emplace_back((int)pkt->type, pkt->sys_dts_usec);
	if (trace.size() > 64)
		trace.erase(trace.begin());
}

static void dump_trace(const char *label, std::mutex &m, std::vector<std::pair<int, int64_t>> &trace,
		       int64_t stop_usec)
{
	std::lock_guard<std::mutex> lock(m);
	std::string s;
	for (auto &[type, dts] : trace) {
		if (dts < stop_usec - 60000)
			continue;
		char buf[48];
		snprintf(buf, sizeof(buf), " %c%+lld", type == OBS_ENCODER_VIDEO ? 'V' : 'A',
			 (long long)(dts - stop_usec));
		s += buf;
	}
	obs_log(LOG_INFO, "[sync] trace %s (us rel. to stop):%s", label, s.c_str());
}

static const size_t MAIN_TAIL_CAP = 4096;
static const size_t MAIN_TAIL_GUARD = 64; // > max B-frame reorder depth

void SyncSession::ResolvePlanLocked(const char *why)
{
	if (cut_resolved)
		return;
	cut_resolved = true;

	int64_t audio_last = main_audio_last;
	if (main_drops_last_packet) {
		/* The packet that arrived last on each track is missing from the
		 * main file (in decode order, so with B-frames it is not
		 * necessarily the frame with the highest pts). */
		if (main_kept_video > 0 && !main_tail_pts.empty()) {
			main_tail_pts.pop_back();
			main_kept_video--;
		}
		audio_last = main_audio_prev;
	}

	std::vector<int64_t> tail(main_tail_pts.begin(), main_tail_pts.end());
	std::sort(tail.begin(), tail.end());
	/* The oldest entries of a decode-order window may miss frames that were
	 * reordered before it; drop them (those frames are long written). */
	if ((int64_t)tail.size() == (int64_t)MAIN_TAIL_CAP)
		tail.erase(tail.begin(), tail.begin() + MAIN_TAIL_GUARD);

	int64_t holes = 0;
	for (size_t i = 0; i < tail.size(); i++) {
		int64_t expect = main_kept_video - (int64_t)tail.size() + (int64_t)i;
		if (tail[i] != expect)
			holes++;
	}

	{
		std::lock_guard<std::mutex> lock(plan->mutex);
		plan->video_count = main_kept_video;
		plan->video_tail_pts = std::move(tail);
		plan->audio_last_sys_dts = audio_last;
		plan->resolved = true;
	}
	obs_log(LOG_INFO, "[sync] main cut resolved (%s): %lld frames, %lld tail frames off-grid, last audio dts %lld",
		why, (long long)main_kept_video, (long long)holes, (long long)audio_last);
}

void SyncSession::StartObserver()
{
	obs_encoder_t *venc = obs_output_get_video_encoder(main_output);
	if (!venc) {
		obs_log(LOG_ERROR, "[sync] observer: main output has no video encoder; tail cannot be matched");
		return;
	}
	observer = obs_output_create(OBSERVER_OUTPUT_ID, "video-proxy-generator observer", nullptr, nullptr);
	if (!observer)
		return;
	obs_output_set_video_encoder(observer, venc);
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		obs_encoder_t *a = obs_output_get_audio_encoder(main_output, i);
		if (!a)
			break;
		obs_output_set_audio_encoder(observer, a, i);
	}
	observer_set_target(observer, HandleMainPacket, this);
	if (obs_output_start(observer))
		obs_log(LOG_INFO, "[sync] observer started on the main output's encoders");
	else
		obs_log(LOG_ERROR, "[sync] observer failed to start; tail cannot be matched");
}

#if LIBOBS_API_MAJOR_VER >= 31
void SyncSession::OnMainPacket(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *, void *param)
{
	HandleMainPacket(pkt, param);
}
#endif

void SyncSession::HandleMainPacket(struct encoder_packet *pkt, void *param)
{
	auto *self = static_cast<SyncSession *>(param);
	TracePacket(self->main_trace_mutex, self->main_trace, pkt);
	count_packet(pkt, self->main_first_video_dts, self->main_video_packets, self->stop_called_ns);

	/* Mirror ffmpeg_muxer / mp4_output: once stopping, the first packet (in
	 * arrival order) with sys_dts >= stop_ts ends the file. */
	std::lock_guard<std::mutex> lock(self->main_mutex);
	if (self->cut_resolved)
		return;
	const uint64_t stop = self->stop_called_ns.load();
	if (stop && pkt->sys_dts_usec >= (int64_t)(stop / 1000)) {
		self->ResolvePlanLocked("first packet past stop");
		return;
	}
	if (pkt->type == OBS_ENCODER_VIDEO) {
		if (self->main_first_pts == INT64_MIN)
			self->main_first_pts = pkt->pts;
		self->main_kept_video++;
		self->main_tail_pts.push_back(pkt->pts - self->main_first_pts);
		if (self->main_tail_pts.size() > MAIN_TAIL_CAP)
			self->main_tail_pts.pop_front();
	} else if (pkt->track_idx == 0 && pkt->sys_dts_usec > self->main_audio_last) {
		self->main_audio_prev = self->main_audio_last;
		self->main_audio_last = pkt->sys_dts_usec;
	}
}

#if LIBOBS_API_MAJOR_VER >= 31
void SyncSession::OnExtraPacket(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *, void *param)
{
	auto *x = static_cast<ExtraOutput *>(param);
	TracePacket(x->trace_mutex, x->trace, pkt);
	/* Our stop_ts is sampled a few microseconds after stop_called_ns, with no
	 * frame tick in between, so the same cut applies. */
	count_packet(pkt, x->first_video_dts, x->video_packets, x->stop_ns ? x->stop_ns->load() : 0);
}
#endif

void SyncSession::ForceStopAndWait(uint64_t timeout_ns)
{
	StopExtras(true);
	const uint64_t deadline = os_gettime_ns() + timeout_ns;
	for (;;) {
		bool busy = false;
		for (auto &x : extras)
			busy |= x->video_encoder && obs_encoder_active(x->video_encoder);
		if (!busy || os_gettime_ns() > deadline) {
			if (busy)
				obs_log(LOG_WARNING, "[sync] previous extra outputs still busy after force stop");
			return;
		}
		os_sleep_ms(5);
	}
}

void SyncSession::OnMainStopped()
{
	if (main_stopped)
		return;
	main_stopped = true;
	if (raw) {
		OnMainStoppedRaw();
		return;
	}
	if (!stop_called_ns) {
		/* stopping signal was missed (e.g. forced stop) */
		stop_called_ns = os_gettime_ns();
		StopExtras(true);
	}
	{
		std::lock_guard<std::mutex> lock(main_mutex);
		ResolvePlanLocked("main output stopped");
	}
	if (observer) {
		observer_set_target(observer, nullptr, nullptr);
		obs_output_force_stop(observer);
	}
	/* Our outputs finalize as soon as they have every packet the plan needs;
	 * if their encoders stall, write what is there after a grace period. */
	Later(5000, [](SyncSession &s) {
		for (auto &x : s.extras) {
			if (!x->is_gate && x->output && obs_output_active(x->output))
				SyncMuxFinalizeNow(x->output);
		}
	});
	queue_reap();
}

bool SyncSession::Finished() const
{
	if (!main_stopped)
		return false;
	for (auto &x : extras) {
		if (x->started && !x->stopped)
			return false;
	}
	return true;
}

void SyncSession::LogSummary()
{
	obs_log(LOG_INFO,
		"[sync] summary: main first_dts=%" PRId64 " frames(before stop)=%" PRId64 " | stop phase=%.3fms "
		"wait=%.3fms interval=%.3fms",
		main_first_video_dts.load(), main_video_packets.load(), stop_frame_phase_ns / 1e6,
		stop_wait_ns / 1e6, frame_interval_ns / 1e6);
	const int64_t stop_usec = (int64_t)(stop_called_ns / 1000);
	dump_trace("main", main_trace_mutex, main_trace, stop_usec);
	for (auto &x : extras) {
		if (!x->is_gate)
			dump_trace(x->label.c_str(), x->trace_mutex, x->trace, stop_usec);
	}
	for (auto &x : extras) {
		if (x->is_gate)
			continue;
		obs_log(LOG_INFO, "[sync] summary: %s first_dts=%" PRId64 " (delta %" PRId64 "us) packets=%" PRId64
				  " path=%s",
			x->label.c_str(), x->first_video_dts.load(),
			x->first_video_dts.load() - main_first_video_dts.load(), x->video_packets.load(),
			x->path.c_str());
	}
}

void SyncSession::Teardown()
{
	torn_down = true;
	probe_cancel = true;
	if (probe_thread.joinable())
		probe_thread.join();
	if (raw)
		DisconnectRaw();
	if (signals_connected && main_output) {
		signal_handler_disconnect(obs_output_get_signal_handler(main_output), "stopping", OnMainStopping,
					  this);
		signal_handler_disconnect(obs_output_get_signal_handler(main_output), "activate", OnMainActivate,
					  this);
		signal_handler_disconnect(obs_output_get_signal_handler(main_output), "starting", OnMainStarting,
					  this);
#if LIBOBS_API_MAJOR_VER >= 31
		obs_output_remove_packet_callback(main_output, OnMainPacket, this);
#endif
		signals_connected = false;
		LogSummary();
	}

	if (group) {
		obs_encoder_group_destroy(group);
		group = nullptr;
	}

	if (observer) {
		observer_set_target(observer, nullptr, nullptr);
		if (obs_output_active(observer))
			obs_output_force_stop(observer);
		obs_output_release(observer);
		observer = nullptr;
	}

	for (auto &x : extras) {
		if (x->keeper) {
			keeper_set_target(x->keeper, nullptr, nullptr);
			if (obs_output_active(x->keeper))
				obs_output_force_stop(x->keeper);
			obs_output_release(x->keeper);
			x->keeper = nullptr;
		}
		if (x->output) {
			signal_handler_disconnect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop,
						  x.get());
#if LIBOBS_API_MAJOR_VER >= 31
			obs_output_remove_packet_callback(x->output, OnExtraPacket, x.get());
#endif
			obs_output_release(x->output);
			x->output = nullptr;
		}
		if (x->null_output) {
			signal_handler_disconnect(obs_output_get_signal_handler(x->null_output), "stop", OnExtraStop,
						  x.get());
			obs_output_release(x->null_output);
			x->null_output = nullptr;
		}
		obs_encoder_release(x->video_encoder);
		x->video_encoder = nullptr;
		for (obs_encoder_t *a : x->audio_encoders)
			obs_encoder_release(a);
		x->audio_encoders.clear();
	}
	extras.clear();

	obs_encoder_release(main_video_encoder);
	main_video_encoder = nullptr;
	obs_output_release(main_output);
	main_output = nullptr;
}
