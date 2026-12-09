#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

/*
 * What a finished recording file holds, read with the FFmpeg libraries OBS
 * ships (loaded at run time; only long-stable parts of their ABI are used).
 */
struct MediaInfo {
	int64_t frames = -1;       // video packets
	std::vector<int64_t> tail; // sorted frame indices (from the first frame) of the last packets
	double audio_span_sec = -1.0; // first audio packet start .. last audio packet end
};

/* Reads every packet (no decoding). `fps` converts video timestamps to frame
 * indices. Returns false if FFmpeg is unavailable or the file cannot be read. */
bool ProbeMedia(const std::string &path, double fps, MediaInfo &out, const std::atomic<bool> *cancel = nullptr);
