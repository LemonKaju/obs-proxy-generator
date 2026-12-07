#pragma once

#include "config.hpp"

#include <string>

/*
 * What OBS's own recording/streaming is configured to do, read from the
 * current profile (works before the outputs are started).
 */
enum class MainKind {
	Encoded,  // libobs encoders + a muxer output (the usual case)
	Lossless, // simple mode "Lossless": ffmpeg_output, AVI / Ut Video / PCM
	FFmpeg,   // advanced mode "Custom Output (FFmpeg)": ffmpeg_output
};

struct MainProfileInfo {
	bool advanced = false;
	MainKind kind = MainKind::Encoded;
	std::string encoder_name; // well-known name of the main video encoder (Encoded only)
	std::string format;       // our format id ("mkv", "mp4", ...) used for "same"
	std::string rec_dir;      // folder the recording is written to ("" if it goes to a URL)
	std::string filename_format;
	bool no_space = false;
	bool split = false; // OBS's own automatic file splitting (advanced mode)

	/* ffmpeg_output recordings (Lossless / FFmpeg) */
	bool to_url = false;      // FFmpeg output to a URL instead of a file
	std::string ff_format;    // FFmpeg muxer name ("avi", "matroska", ...)
	std::string ff_vcodec;    // FFmpeg video encoder name ("utvideo", "libx264", ...)
	std::string ff_acodec;    // FFmpeg audio encoder name ("pcm_s16le", "aac", ...)
	std::string std_rec_dir;  // advanced mode: the standard recording folder (RecFilePath)

	bool raw() const { return kind != MainKind::Encoded; }
};

MainProfileInfo GetMainProfileInfo(SyncTarget target);

/* Id of the main video encoder (e.g. "obs_x264"), or "" if unknown or the
 * recording has no libobs encoder (Lossless / FFmpeg). */
std::string MainVideoEncoderId(SyncTarget target);
/* Base resolution the main recording has (OBS output resolution, or the
 * recording's rescale size). */
void MainVideoSize(SyncTarget target, uint32_t &cx, uint32_t &cy);
/* Audio tracks (bitmask) OBS's recording / stream uses with the current
 * profile, decided the same way as the frontend; 1 if unknown. */
uint32_t MainAudioTracks(SyncTarget target);

/* Video encoder used for "same as recording" when the recording has no libobs
 * encoder to copy (Lossless / FFmpeg): H.264 on NVIDIA, AMD, Intel hardware,
 * else x264 (the first one usable here). */
std::string RawMainFallbackVideoEncoder();
/* Our audio codec id for an FFmpeg audio encoder name ("libopus" -> "opus"),
 * "" if we have no such codec. */
std::string AudioCodecFromFFmpegName(const std::string &name);
