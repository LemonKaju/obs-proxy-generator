#include "main-profile.hpp"

#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/dstr.h>

#include <cstdio>
#include <cstring>

static std::string cfg_str(config_t *cfg, const char *section, const char *key)
{
	const char *v = config_get_string(cfg, section, key);
	return v ? v : "";
}

/* FFmpeg muxer name (AdvOut/FFFormat) -> our format id for "same". */
static std::string format_from_ffmpeg_muxer(const std::string &muxer)
{
	if (muxer == "matroska")
		return "mkv";
	if (muxer == "mp4" || muxer == "mov" || muxer == "flv" || muxer == "webm" || muxer == "mpegts")
		return muxer;
	return "mkv"; // avi and anything else we cannot write
}

MainProfileInfo GetMainProfileInfo(SyncTarget target)
{
	MainProfileInfo info;
	config_t *cfg = obs_frontend_get_profile_config();
	if (!cfg)
		return info;

	const char *mode = config_get_string(cfg, "Output", "Mode");
	info.advanced = mode && astrcmpi(mode, "Advanced") == 0;
	const char *fmt = config_get_string(cfg, "Output", "FilenameFormatting");
	info.filename_format = fmt ? fmt : "%CCYY-%MM-%DD %hh-%mm-%ss";

	const char *rec_format = nullptr;
	if (info.advanced) {
		const char *rec_type = config_get_string(cfg, "AdvOut", "RecType");
		const bool ffmpeg = rec_type && astrcmpi(rec_type, "FFmpeg") == 0;
		const char *rec_enc = config_get_string(cfg, "AdvOut", "RecEncoder");
		const bool rec_uses_stream = rec_enc && astrcmpi(rec_enc, "none") == 0;
		info.encoder_name = (target == SyncTarget::Streaming || rec_uses_stream) ? "advanced_video_stream"
											 : "advanced_video_recording";
		rec_format = config_get_string(cfg, "AdvOut", "RecFormat2");
		info.std_rec_dir = cfg_str(cfg, "AdvOut", "RecFilePath");
		info.rec_dir = info.std_rec_dir;
		info.no_space = config_get_bool(cfg, "AdvOut", "RecFileNameWithoutSpace");
		info.split = target == SyncTarget::Recording && config_get_bool(cfg, "AdvOut", "RecSplitFile") && !ffmpeg;
		if (ffmpeg && target == SyncTarget::Recording) {
			/* AdvancedOutput.cpp: ffmpegRecording = FFOutputToFile */
			info.kind = MainKind::FFmpeg;
			info.encoder_name.clear();
			info.to_url = !config_get_bool(cfg, "AdvOut", "FFOutputToFile");
			info.rec_dir = info.to_url ? "" : cfg_str(cfg, "AdvOut", "FFFilePath");
			info.no_space = config_get_bool(cfg, "AdvOut", "FFFileNameWithoutSpace");
			info.ff_format = cfg_str(cfg, "AdvOut", "FFFormat");
			info.ff_vcodec = cfg_str(cfg, "AdvOut", "FFVEncoder");
			info.ff_acodec = cfg_str(cfg, "AdvOut", "FFAEncoder");
			info.format = format_from_ffmpeg_muxer(info.ff_format);
			return info;
		}
	} else {
		const char *quality = config_get_string(cfg, "SimpleOutput", "RecQuality");
		const bool rec_uses_stream = quality && strcmp(quality, "Stream") == 0;
		info.encoder_name = (target == SyncTarget::Streaming || rec_uses_stream) ? "simple_video_stream"
											 : "simple_video_recording";
		rec_format = config_get_string(cfg, "SimpleOutput", "RecFormat2");
		info.rec_dir = cfg_str(cfg, "SimpleOutput", "FilePath");
		info.no_space = config_get_bool(cfg, "SimpleOutput", "FileNameWithoutSpace");
		if (target == SyncTarget::Recording && quality && strcmp(quality, "Lossless") == 0) {
			/* SimpleOutput::LoadRecordingPreset_Lossless */
			info.kind = MainKind::Lossless;
			info.encoder_name.clear();
			info.ff_format = "avi";
			info.ff_vcodec = "utvideo";
			info.ff_acodec = "pcm_s16le";
			info.format = "mkv";
			return info;
		}
	}
	info.format = FormatFromObsRecFormat(rec_format);
	return info;
}

std::string MainVideoEncoderId(SyncTarget target)
{
	MainProfileInfo info = GetMainProfileInfo(target);
	if (info.encoder_name.empty())
		return "";
	obs_encoder_t *enc = obs_get_encoder_by_name(info.encoder_name.c_str());
	std::string id = enc ? obs_encoder_get_id(enc) : "";
	obs_encoder_release(enc);
	return id;
}

static uint32_t track_bit(int64_t track_number)
{
	return track_number >= 1 && track_number <= MAX_AUDIO_MIXES ? 1u << (track_number - 1) : 1u;
}

/* Mirrors frontend/utility/SimpleOutput.cpp and AdvancedOutput.cpp. */
uint32_t MainAudioTracks(SyncTarget target)
{
	config_t *cfg = obs_frontend_get_profile_config();
	if (!cfg)
		return 1;
	const char *mode = config_get_string(cfg, "Output", "Mode");
	const bool advanced = mode && astrcmpi(mode, "Advanced") == 0;
	const uint32_t all = (1u << MAX_AUDIO_MIXES) - 1;

	if (!advanced) {
		if (target == SyncTarget::Streaming)
			return 1; // simple mode streams track 1
		const char *quality = config_get_string(cfg, "SimpleOutput", "RecQuality");
		const char *format = config_get_string(cfg, "SimpleOutput", "RecFormat2");
		const bool lossless = quality && strcmp(quality, "Lossless") == 0;
		if (!lossless &&
		    ((quality && strcmp(quality, "Stream") == 0) || (format && strcmp(format, "flv") == 0)))
			return 1; // recording shares the stream's single track
		/* (Lossless: ffmpeg_output mixers = RecTracks) */
		uint32_t tracks = (uint32_t)config_get_int(cfg, "SimpleOutput", "RecTracks") & all;
		return tracks ? tracks : 1u;
	}

	if (target == SyncTarget::Streaming)
		return track_bit(config_get_int(cfg, "AdvOut", "TrackIndex"));
	const char *rec_type = config_get_string(cfg, "AdvOut", "RecType");
	if (rec_type && astrcmpi(rec_type, "FFmpeg") == 0) {
		uint32_t mixes = (uint32_t)config_get_int(cfg, "AdvOut", "FFAudioMixes") & all;
		return mixes ? mixes : 1u;
	}
	const char *format = config_get_string(cfg, "AdvOut", "RecFormat2");
	if (format && strcmp(format, "flv") == 0)
		return track_bit(config_get_int(cfg, "AdvOut", "FLVTrack"));
	uint32_t tracks = (uint32_t)config_get_int(cfg, "AdvOut", "RecTracks") & all;
	if (!tracks) // legacy configurations, as in AdvancedOutput.cpp
		return track_bit(config_get_int(cfg, "AdvOut", "TrackIndex"));
	return tracks;
}

void MainVideoSize(SyncTarget target, uint32_t &cx, uint32_t &cy)
{
	cx = cy = 0;
	MainProfileInfo info = GetMainProfileInfo(target);
	if (info.kind == MainKind::FFmpeg) {
		config_t *cfg = obs_frontend_get_profile_config();
		const std::string res = cfg ? cfg_str(cfg, "AdvOut", "FFRescaleRes") : "";
		int w = 0, h = 0;
		if (cfg && config_get_bool(cfg, "AdvOut", "FFRescale") && sscanf(res.c_str(), "%dx%d", &w, &h) == 2 &&
		    w > 0 && h > 0) {
			cx = (uint32_t)w;
			cy = (uint32_t)h;
		}
	} else if (!info.encoder_name.empty()) {
		obs_encoder_t *enc = obs_get_encoder_by_name(info.encoder_name.c_str());
		if (enc) {
			cx = obs_encoder_get_width(enc);
			cy = obs_encoder_get_height(enc);
			obs_encoder_release(enc);
		}
	}
	if (!cx || !cy) {
		struct obs_video_info ovi = {};
		if (obs_get_video_info(&ovi)) {
			cx = ovi.output_width;
			cy = ovi.output_height;
		}
	}
}

std::string RawMainFallbackVideoEncoder()
{
	/* Per vendor: the GPU-path id (its CPU-path twin is used at run time,
	 * see CpuPathTwin) or else a CPU-path one. */
	static const char *const order[] = {
		"obs_nvenc_h264_tex", "jim_nvenc",         "obs_nvenc_h264_soft", "ffmpeg_nvenc", // NVIDIA
		"h264_texture_amf",   "h264_fallback_amf",                                      // AMD
		"obs_qsv11_v2",       "obs_qsv11_soft_v2",                                      // Intel
	};
	for (const char *id : order) {
		if (!EncoderRegistered(id) || (obs_get_encoder_caps(id) & OBS_ENCODER_CAP_DEPRECATED))
			continue;
		if (EncoderUsesTexture(id) && CpuPathTwin(id).empty())
			continue; // no CPU path to record with
		return id;
	}
	return "obs_x264";
}

std::string AudioCodecFromFFmpegName(const std::string &name)
{
	if (name == "aac" || name == "libfdk_aac" || name == "aac_mf")
		return "aac";
	if (name == "libopus" || name == "opus")
		return "opus";
	if (name == "pcm_s16le" || name == "pcm_s24le" || name == "pcm_f32le" || name == "flac" || name == "alac")
		return name;
	return "";
}
