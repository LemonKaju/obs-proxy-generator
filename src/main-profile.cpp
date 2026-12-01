#include "main-profile.hpp"

#include <obs-frontend-api.h>
#include <util/config-file.h>
#include <util/dstr.h>

#include <cstring>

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
		if (rec_type && astrcmpi(rec_type, "FFmpeg") == 0)
			info.supported = target == SyncTarget::Streaming;
		const char *rec_enc = config_get_string(cfg, "AdvOut", "RecEncoder");
		const bool rec_uses_stream = rec_enc && astrcmpi(rec_enc, "none") == 0;
		info.encoder_name = (target == SyncTarget::Streaming || rec_uses_stream) ? "advanced_video_stream"
											 : "advanced_video_recording";
		rec_format = config_get_string(cfg, "AdvOut", "RecFormat2");
		const char *dir = config_get_string(cfg, "AdvOut", "RecFilePath");
		info.rec_dir = dir ? dir : "";
		info.no_space = config_get_bool(cfg, "AdvOut", "RecFileNameWithoutSpace");
		info.split = target == SyncTarget::Recording && config_get_bool(cfg, "AdvOut", "RecSplitFile") &&
			     !(rec_type && astrcmpi(rec_type, "FFmpeg") == 0);
	} else {
		const char *quality = config_get_string(cfg, "SimpleOutput", "RecQuality");
		if (target == SyncTarget::Recording && quality && strcmp(quality, "Lossless") == 0)
			info.supported = false;
		const bool rec_uses_stream = quality && strcmp(quality, "Stream") == 0;
		info.encoder_name = (target == SyncTarget::Streaming || rec_uses_stream) ? "simple_video_stream"
											 : "simple_video_recording";
		rec_format = config_get_string(cfg, "SimpleOutput", "RecFormat2");
		const char *dir = config_get_string(cfg, "SimpleOutput", "FilePath");
		info.rec_dir = dir ? dir : "";
		info.no_space = config_get_bool(cfg, "SimpleOutput", "FileNameWithoutSpace");
	}
	info.format = FormatFromObsRecFormat(rec_format);
	return info;
}

std::string MainVideoEncoderId(SyncTarget target)
{
	MainProfileInfo info = GetMainProfileInfo(target);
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

	if (!advanced) {
		if (target == SyncTarget::Streaming)
			return 1; // simple mode streams track 1
		const char *quality = config_get_string(cfg, "SimpleOutput", "RecQuality");
		const char *format = config_get_string(cfg, "SimpleOutput", "RecFormat2");
		if ((quality && strcmp(quality, "Stream") == 0) || (format && strcmp(format, "flv") == 0))
			return 1; // recording shares the stream's single track
		int64_t tracks = config_get_int(cfg, "SimpleOutput", "RecTracks") & ((1 << MAX_AUDIO_MIXES) - 1);
		return tracks ? (uint32_t)tracks : 1u;
	}

	if (target == SyncTarget::Streaming)
		return track_bit(config_get_int(cfg, "AdvOut", "TrackIndex"));
	const char *format = config_get_string(cfg, "AdvOut", "RecFormat2");
	if (format && strcmp(format, "flv") == 0)
		return track_bit(config_get_int(cfg, "AdvOut", "FLVTrack"));
	int64_t tracks = config_get_int(cfg, "AdvOut", "RecTracks") & ((1 << MAX_AUDIO_MIXES) - 1);
	if (!tracks) // legacy configurations, as in AdvancedOutput.cpp
		return track_bit(config_get_int(cfg, "AdvOut", "TrackIndex"));
	return (uint32_t)tracks;
}

void MainVideoSize(SyncTarget target, uint32_t &cx, uint32_t &cy)
{
	cx = cy = 0;
	MainProfileInfo info = GetMainProfileInfo(target);
	obs_encoder_t *enc = obs_get_encoder_by_name(info.encoder_name.c_str());
	if (enc) {
		cx = obs_encoder_get_width(enc);
		cy = obs_encoder_get_height(enc);
		obs_encoder_release(enc);
	}
	if (!cx || !cy) {
		struct obs_video_info ovi = {};
		if (obs_get_video_info(&ovi)) {
			cx = ovi.output_width;
			cy = ovi.output_height;
		}
	}
}
