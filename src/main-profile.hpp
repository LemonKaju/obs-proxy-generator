#pragma once

#include "config.hpp"

#include <string>

/*
 * What OBS's own recording/streaming is configured to do, read from the
 * current profile (works before the outputs are started).
 */
struct MainProfileInfo {
	bool advanced = false;
	bool supported = true;   // false for custom-FFmpeg / lossless recording
	std::string encoder_name; // well-known name of the main video encoder
	std::string format;       // our format id ("mkv", "mp4", ...)
	std::string rec_dir;
	std::string filename_format;
	bool no_space = false;
	bool split = false; // OBS's own automatic file splitting (advanced mode)
};

MainProfileInfo GetMainProfileInfo(SyncTarget target);

/* Id of the main video encoder (e.g. "obs_x264"), or "" if unknown. */
std::string MainVideoEncoderId(SyncTarget target);
/* Base resolution the main encoder sees (OBS output resolution, or the
 * recording's rescale size). */
void MainVideoSize(SyncTarget target, uint32_t &cx, uint32_t &cy);
/* Audio tracks (bitmask) OBS's recording / stream uses with the current
 * profile, decided the same way as the frontend; 1 if unknown. */
uint32_t MainAudioTracks(SyncTarget target);
