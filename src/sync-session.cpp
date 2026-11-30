#include "sync-session.hpp"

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
#include <functional>

void ReapFinishedSessions();

/* ------------------------------------------------------------------------- */
/* Null output: keeps an encoder running (and its encoder group satisfied)    */
/* when the real output could not be started.                                 */

static const char *NULL_OUTPUT_ID = "obs_proxy_recorder_null_output";

static const char *null_output_name(void *)
{
	return "Proxy Recorder Null Output";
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

static const char *GATE_ENCODER_ID = "obs_proxy_recorder_gate";

static const char *gate_name(void *)
{
	return "Proxy Recorder Sync Gate";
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
static void post_to_ui(std::function<void()> fn)
{
	QMetaObject::invokeMethod(QCoreApplication::instance(), std::move(fn), Qt::QueuedConnection);
}

static void queue_reap()
{
	post_to_ui([] { ReapFinishedSessions(); });
}

static uint64_t frame_interval_ns()
{
	struct obs_video_info ovi = {};
	if (!obs_get_video_info(&ovi) || !ovi.fps_num)
		return 0;
	return util_mul_div64(1000000000ULL, ovi.fps_den, ovi.fps_num);
}

static const char *pick_aac_encoder()
{
	static const char *candidates[] = {"CoreAudio_AAC", "libfdk_aac", "ffmpeg_aac"};
	for (const char *want : candidates) {
		const char *id = nullptr;
		for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
			if (strcmp(id, want) == 0)
				return want;
		}
	}
	return "ffmpeg_aac";
}

static void split_path(const std::string &path, std::string &dir, std::string &stem, std::string &ext)
{
	size_t slash = path.find_last_of("/\\");
	dir = slash == std::string::npos ? std::string(".") : path.substr(0, slash);
	std::string file = slash == std::string::npos ? path : path.substr(slash + 1);
	size_t dot = file.find_last_of('.');
	stem = dot == std::string::npos ? file : file.substr(0, dot);
	ext = dot == std::string::npos ? std::string() : file.substr(dot);
}

/* ------------------------------------------------------------------------- */

std::shared_ptr<SyncSession> SyncSession::Create()
{
	return std::shared_ptr<SyncSession>(new SyncSession());
}

SyncSession::~SyncSession()
{
	Teardown();
}

obs_encoder_t *SyncSession::FindMainVideoEncoder()
{
	/* The frontend assigns the encoder to the recording output only inside
	 * StartRecording(), i.e. after RECORDING_STARTING. Resolve it the same
	 * way the frontend will, by its well-known name. */
	config_t *cfg = obs_frontend_get_profile_config();
	const char *mode = cfg ? config_get_string(cfg, "Output", "Mode") : nullptr;
	const char *name = nullptr;

	if (mode && astrcmpi(mode, "Advanced") == 0) {
		const char *rec_type = config_get_string(cfg, "AdvOut", "RecType");
		if (rec_type && astrcmpi(rec_type, "FFmpeg") == 0) {
			obs_log(LOG_WARNING, "[sync] custom FFmpeg recording is not supported");
			return nullptr;
		}
		const char *rec_enc = config_get_string(cfg, "AdvOut", "RecEncoder");
		name = (rec_enc && astrcmpi(rec_enc, "none") == 0) ? "advanced_video_stream"
								    : "advanced_video_recording";
	} else {
		const char *quality = cfg ? config_get_string(cfg, "SimpleOutput", "RecQuality") : nullptr;
		if (quality && strcmp(quality, "Lossless") == 0) {
			obs_log(LOG_WARNING, "[sync] simple-mode lossless recording is not supported");
			return nullptr;
		}
		name = (quality && strcmp(quality, "Stream") == 0) ? "simple_video_stream" : "simple_video_recording";
	}

	obs_encoder_t *enc = obs_get_encoder_by_name(name);
	if (!enc) {
		obs_log(LOG_WARNING, "[sync] encoder '%s' not found, falling back to output's encoder", name);
		enc = obs_encoder_get_ref(obs_output_get_video_encoder(main_output));
	}
	if (enc)
		obs_log(LOG_INFO, "[sync] main video encoder: '%s' (%s)", obs_encoder_get_name(enc),
			obs_encoder_get_id(enc));
	return enc;
}

bool SyncSession::CreateProxy(uint32_t base_cx, uint32_t base_cy)
{
	auto x = std::make_unique<ExtraOutput>();
	x->label = "Proxy";
	x->suffix = "_Proxy";
	x->subdir = "Proxies";
	x->stop_ns = &stop_called_ns;

	/* Long side 640px, short side derived from the aspect ratio. */
	const uint32_t long_side = 640;
	uint32_t cx = base_cx, cy = base_cy;
	if (base_cx >= base_cy && base_cx > long_side) {
		cx = long_side;
		cy = (uint32_t)((uint64_t)base_cy * long_side / base_cx);
	} else if (base_cy > base_cx && base_cy > long_side) {
		cy = long_side;
		cx = (uint32_t)((uint64_t)base_cx * long_side / base_cy);
	}
	cx &= ~1u;
	cy &= ~1u;

	obs_data_t *vs = obs_data_create();
	obs_data_set_string(vs, "rate_control", "CRF");
	obs_data_set_int(vs, "crf", 30);
	/* No B-frames: the muxer cuts at the first packet whose DTS passes the
	 * stop time, so with B-frames the kept set of frames can have a hole at
	 * the tail and the duration grows by a frame or two. */
	obs_data_set_string(vs, "x264opts", "bframes=0");
	x->video_encoder = obs_video_encoder_create("obs_x264", "proxy-recorder video (Proxy)", vs, nullptr);
	obs_data_release(vs);
	if (!x->video_encoder)
		return false;
	if (cx != base_cx || cy != base_cy) {
		obs_encoder_set_scaled_size(x->video_encoder, cx, cy);
		obs_encoder_set_gpu_scale_type(x->video_encoder, OBS_SCALE_BICUBIC);
	}
	obs_encoder_set_video(x->video_encoder, obs_get_video());

	const char *aac = pick_aac_encoder();
	obs_data_t *as = obs_data_create();
	obs_data_set_int(as, "bitrate", 192);
	x->audio_encoder = obs_audio_encoder_create(aac, "proxy-recorder audio (Proxy)", as, 0, nullptr);
	obs_data_release(as);
	if (!x->audio_encoder)
		return false;
	obs_encoder_set_audio(x->audio_encoder, obs_get_audio());

	x->output = obs_output_create(SYNC_MUX_OUTPUT_ID, "proxy-recorder output (Proxy)", nullptr, nullptr);
	if (!x->output)
		return false;
	obs_output_set_video_encoder(x->output, x->video_encoder);
	obs_output_set_audio_encoder(x->output, x->audio_encoder, 0);
	SyncMuxSetPlan(x->output, plan);

	obs_log(LOG_INFO, "[sync] proxy: %ux%u -> %ux%u, x264 CRF30 no-B, %s", base_cx, base_cy, cx, cy, aac);
	extras.push_back(std::move(x));
	return true;
}

bool SyncSession::Prepare()
{
	main_output = obs_frontend_get_recording_output();
	if (!main_output) {
		obs_log(LOG_WARNING, "[sync] no recording output");
		return false;
	}

	main_video_encoder = FindMainVideoEncoder();
	if (!main_video_encoder)
		return false;

	struct obs_video_info ovi = {};
	obs_get_video_info(&ovi);
	uint32_t cx = obs_encoder_get_width(main_video_encoder);
	uint32_t cy = obs_encoder_get_height(main_video_encoder);
	if (!cx || !cy) {
		cx = ovi.output_width;
		cy = ovi.output_height;
	}

	if (!CreateProxy(cx, cy)) {
		obs_log(LOG_ERROR, "[sync] failed to create proxy output");
		return false;
	}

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
	obs_output_add_packet_callback(main_output, OnMainPacket, this);
	signals_connected = true;

	frame_interval_ns = ::frame_interval_ns();

	/* The frontend calls obs_output_start() right after this event returns;
	 * start our outputs once that has happened. */
	post_to_ui([self = shared_from_this()] { self->StartExtras(); });
	return true;
}

bool SyncSession::CreateGate()
{
	auto g = std::make_unique<ExtraOutput>();
	g->label = "Gate";
	g->is_gate = true;
	g->video_encoder = obs_video_encoder_create(GATE_ENCODER_ID, "proxy-recorder sync gate", nullptr, nullptr);
	if (!g->video_encoder)
		return false;
	/* Tiny GPU-scaled mix of its own: the per-frame download is negligible
	 * and it never forces a full-size CPU readback of the main canvas. */
	obs_encoder_set_scaled_size(g->video_encoder, 64, 36);
	obs_encoder_set_gpu_scale_type(g->video_encoder, OBS_SCALE_BILINEAR);
	obs_encoder_set_video(g->video_encoder, obs_get_video());
	if (!obs_encoder_set_group(g->video_encoder, group)) {
		obs_encoder_release(g->video_encoder);
		return false;
	}
	g->output = obs_output_create(NULL_OUTPUT_ID, "proxy-recorder sync gate output", nullptr, nullptr);
	obs_output_set_video_encoder(g->output, g->video_encoder);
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
		QTimer::singleShot(500, QCoreApplication::instance(),
				   [self = shared_from_this()] { self->StopExtras(false); });
	}
}

void SyncSession::StartExtras()
{
	if (!obs_output_active(main_output)) {
		obs_log(LOG_WARNING, "[sync] main recording did not start; extra outputs not started");
		if (group) {
			obs_encoder_group_destroy(group);
			group = nullptr;
		}
		main_stopped = true;
		queue_reap();
		return;
	}

	obs_data_t *ms = obs_output_get_settings(main_output);
	std::string main_path = obs_data_get_string(ms, "path");
	obs_data_release(ms);

	std::string dir, stem, ext;
	split_path(main_path, dir, stem, ext);

	for (auto &x : extras) {
		if (x->is_gate)
			continue;
		std::string sub = dir + "/" + x->subdir;
		os_mkdirs(sub.c_str());
		x->path = sub + "/" + stem + x->suffix + ext;

		obs_data_t *s = obs_data_create();
		obs_data_set_string(s, "path", x->path.c_str());
		obs_output_update(x->output, s);
		obs_data_release(s);

		signal_handler_connect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop, x.get());
		obs_output_add_packet_callback(x->output, OnExtraPacket, x.get());

		if (main_path.empty()) {
			obs_log(LOG_WARNING, "[sync] main output has no path; %s disabled", x->label.c_str());
			StartNullFallback(*x);
		} else if (obs_output_start(x->output)) {
			x->started = true;
			obs_log(LOG_INFO, "[sync] %s started: %s", x->label.c_str(), x->path.c_str());
		} else {
			const char *err = obs_output_get_last_error(x->output);
			obs_log(LOG_ERROR, "[sync] %s failed to start: %s", x->label.c_str(), err ? err : "(unknown)");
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
	QTimer::singleShot(delay_ms, QCoreApplication::instance(), [self = shared_from_this()] { self->StartGate(); });
}

void SyncSession::StartNullFallback(ExtraOutput &x)
{
	if (!x.null_output) {
		x.null_output = obs_output_create(NULL_OUTPUT_ID, "proxy-recorder null output", nullptr, nullptr);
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

void SyncSession::OnExtraStop(void *param, calldata_t *)
{
	auto *x = static_cast<ExtraOutput *>(param);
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
		plan->audio_last_sys_dts = main_audio_last;
		plan->resolved = true;
	}
	obs_log(LOG_INFO, "[sync] main cut resolved (%s): %lld frames, %lld tail frames off-grid, last audio dts %lld",
		why, (long long)main_kept_video, (long long)holes, (long long)main_audio_last);
}

void SyncSession::OnMainPacket(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *, void *param)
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
		self->main_audio_last = pkt->sys_dts_usec;
	}
}

void SyncSession::OnExtraPacket(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *, void *param)
{
	auto *x = static_cast<ExtraOutput *>(param);
	TracePacket(x->trace_mutex, x->trace, pkt);
	/* Our stop_ts is sampled a few microseconds after stop_called_ns, with no
	 * frame tick in between, so the same cut applies. */
	count_packet(pkt, x->first_video_dts, x->video_packets, x->stop_ns ? x->stop_ns->load() : 0);
}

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
	if (!stop_called_ns) {
		/* stopping signal was missed (e.g. forced stop) */
		stop_called_ns = os_gettime_ns();
		StopExtras(true);
	}
	{
		std::lock_guard<std::mutex> lock(main_mutex);
		ResolvePlanLocked("main output stopped");
	}
	/* Our outputs finalize as soon as they have every packet the plan needs;
	 * if their encoders stall, write what is there after a grace period. */
	QTimer::singleShot(5000, QCoreApplication::instance(), [self = shared_from_this()] {
		for (auto &x : self->extras) {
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
	if (signals_connected && main_output) {
		signal_handler_disconnect(obs_output_get_signal_handler(main_output), "stopping", OnMainStopping,
					  this);
		obs_output_remove_packet_callback(main_output, OnMainPacket, this);
		signals_connected = false;
		LogSummary();
	}

	if (group) {
		obs_encoder_group_destroy(group);
		group = nullptr;
	}

	for (auto &x : extras) {
		if (x->output) {
			signal_handler_disconnect(obs_output_get_signal_handler(x->output), "stop", OnExtraStop,
						  x.get());
			obs_output_remove_packet_callback(x->output, OnExtraPacket, x.get());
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
		obs_encoder_release(x->audio_encoder);
		x->video_encoder = nullptr;
		x->audio_encoder = nullptr;
	}
	extras.clear();

	obs_encoder_release(main_video_encoder);
	main_video_encoder = nullptr;
	obs_output_release(main_output);
	main_output = nullptr;
}
