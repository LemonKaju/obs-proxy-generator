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

uint32_t MainRecordingTracks()
{
	config_t *cfg = obs_frontend_get_profile_config();
	if (!cfg)
		return 1;
	const char *mode = config_get_string(cfg, "Output", "Mode");
	const bool advanced = mode && astrcmpi(mode, "Advanced") == 0;
	int64_t tracks = config_get_int(cfg, advanced ? "AdvOut" : "SimpleOutput", "RecTracks");
	tracks &= (1 << MAX_AUDIO_MIXES) - 1;
	return tracks ? (uint32_t)tracks : 1u;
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
