#pragma once

#include <obs.h>

#include <cstdint>
#include <string>
#include <vector>

/*
 * Plugin configuration: a global switch and a list of extra outputs, each of
 * which runs in lockstep with OBS's recording (or streaming) output.
 *
 * Saved as JSON at obs_module_config_path("config.json").
 */

enum class SyncTarget { Recording, Streaming };

struct OutputConfig {
	std::string name;
	bool enabled = true;
	std::string preset = "custom"; // proxy, wav, flac, 540, 720, 2k, 2.5k, 4k, custom
	SyncTarget sync = SyncTarget::Recording;

	/* "same" (= recording format) or a key of FormatTable(). */
	std::string format = "same";
	std::string subdir; // relative to the recording's directory, "" = same directory
	std::string suffix; // appended to the recording's file name stem

	bool split = false;
	int64_t split_mb = 4095;

	/* Frame-exact match with the recording (the tail is remapped to the
	 * recording's frames; needs B-frames off). Otherwise B-frames may be
	 * used and the tail is cut like OBS's own recording. */
	bool exact = true;

	/* video */
	bool video = true;
	std::string video_encoder = "same"; // "same" (= recording encoder) or an encoder id
	int quality = 30;                   // CRF/CQP applied to encoder defaults
	/* User-edited encoder settings, keyed by encoder id (obs_data object of
	 * objects). Encoders without an entry use defaults + `quality`. */
	obs_data_t *video_settings = nullptr;
	bool rescale = true;
	int long_side = 640; // 0 = auto
	int short_side = 0;  // 0 = auto
	std::string scale_filter = "bicubic"; // bilinear, area, bicubic, lanczos

	/* audio */
	bool audio = true;
	/* "same" (= share the recording's audio encoders) or a key of AudioCodecTable(). */
	std::string audio_codec = "aac";
	std::string audio_encoder = "auto"; // "auto" or an encoder id
	std::string audio_rate_control = "vbr"; // AAC only: vbr / cbr
	int audio_bitrate = 256;                // kbps (CBR AAC, Opus)
	int audio_vbr_quality = 127;            // VBR AAC (CoreAudio) 0..127
	/* true: use the tracks OBS's recording (or stream, per `sync`) uses
	 * with the profile active when it starts; false: `audio_tracks`. */
	bool audio_tracks_auto = true;
	/* WAV/FLAC hold one audio track: with several tracks write one file per
	 * track (true, default) or all tracks in one Matroska audio file. */
	bool audio_split_tracks = true;
	uint32_t audio_tracks = 1; // bitmask of mixers (manual setting)

	/* The tracks this output records right now. */
	uint32_t EffectiveAudioTracks() const;

	OutputConfig();
	OutputConfig(const OutputConfig &o);
	OutputConfig &operator=(const OutputConfig &o);
	~OutputConfig();

	obs_data_t *ToData() const;
	static OutputConfig FromData(obs_data_t *d);

	/* Settings to create `encoder_id` with: defaults, quality, user edits. */
	obs_data_t *GetVideoSettings(const char *encoder_id) const;
	void SetVideoSettings(const char *encoder_id, obs_data_t *settings);
	void ResetVideoSettings(const char *encoder_id);
	bool HasVideoSettings(const char *encoder_id) const;
};

struct PluginConfig {
	bool enabled = true;
	/* Base folder of the extra outputs (each output adds its subdir):
	 * false = the recording's folder (for a custom FFmpeg recording to a URL,
	 * which has none, `save_dir` or else the standard recording folder);
	 * true = always `save_dir`. */
	bool custom_save_dir = false;
	std::string save_dir;
	std::vector<OutputConfig> outputs;

	static PluginConfig Default();
	static PluginConfig Load();
	bool Save() const;
};

PluginConfig &GlobalConfig();

/* ------------------------------------------------------------------------- */
/* Presets                                                                   */

struct PresetInfo {
	const char *id;
	const char *text_key; // locale key for the display name
	uint32_t min_source_long_side; // preset offered only if the source is at least this big
};

const std::vector<PresetInfo> &Presets();
/* source_long_side: long side of the current recording resolution. */
OutputConfig MakePreset(const std::string &id, uint32_t source_long_side);

/* ------------------------------------------------------------------------- */
/* Containers and codecs                                                     */

struct FormatInfo {
	const char *id;
	const char *label;
	const char *ext;
	const char *muxer_settings;
	bool audio_only;
	std::vector<const char *> video_codecs; // empty + !audio_only = any
	std::vector<const char *> audio_codecs; // empty = any
};

const std::vector<FormatInfo> &FormatTable();
const FormatInfo *FindFormat(const std::string &id);
/* OBS's RecFormat2 value -> our format id (hybrid_mp4 -> mp4, m3u8 -> mkv, ...). */
std::string FormatFromObsRecFormat(const char *rec_format);
bool FormatSupportsVideoCodec(const FormatInfo &f, const char *codec);
/* Containers that can hold only one audio stream (WAV, FLAC). */
bool FormatSingleAudioTrack(const FormatInfo &f);
bool FormatSupportsAudioCodec(const FormatInfo &f, const char *codec);
const char *DefaultAudioCodecForFormat(const FormatInfo &f);

struct AudioCodecInfo {
	const char *id;    // also the ffmpeg codec name (aac, opus, pcm_s16le, ...)
	const char *label; // locale key or literal
	std::vector<const char *> encoders; // OBS encoder ids, in order of preference
	bool lossless;
};

const std::vector<AudioCodecInfo> &AudioCodecTable();
const AudioCodecInfo *FindAudioCodec(const std::string &id);
/* First registered encoder for the codec, or nullptr. */
const char *PickAudioEncoder(const AudioCodecInfo &codec, const std::string &preferred);
bool EncoderRegistered(const char *id);
/* Whether VBR AAC is available (our CoreAudio VBR encoder could be registered). */
bool AacVbrAvailable();
/* VBR AAC is used when the chosen AAC encoder is CoreAudio and VBR is available. */
bool AacVbrUsable(const std::string &preferred_encoder);
/* CBR bitrates (kbps) the AAC encoder accepts for the current audio format:
 * CoreAudio's own list, otherwise 32-kbps steps up to the AAC-LC maximum
 * (6144 bit/ch/frame: 576 at 48 kHz stereo, 512 at 44.1 kHz stereo). */
std::vector<int> AacBitrateChoices(const char *encoder_id);
/* Clamp/snap a bitrate to the choices above. */
int SnapAacBitrate(const char *encoder_id, int kbps);
/* Best AV1 encoder: NVIDIA, then AMD, then Intel hardware, then software. */
std::string PreferredAv1Encoder();
/* Codec of the recording's audio (track 1), "" if unknown. */
std::string MainAudioCodec(SyncTarget target);

/* Encoder setting helpers */
void ApplyQuality(const char *encoder_id, obs_data_t *settings, int quality);
/* Disables B-frames (required for frame-exact tail matching). Returns false
 * if the encoder is unknown and B-frames could not be ruled out. */
bool DisableBFrames(const char *encoder_id, obs_data_t *settings);
/* GPU (texture) encoders get each frame one frame earlier than CPU (raw)
 * encoders with the same timestamp, so a frame-exact output must use the
 * same path as the recording's encoder. */
bool EncoderUsesTexture(const char *encoder_id);
/* CPU-path variant of a texture encoder (e.g. obs_nvenc_hevc_tex ->
 * obs_nvenc_hevc_soft), "" if none is registered. */
std::string CpuPathTwin(const std::string &encoder_id);

/* Settings that would bring B-frames back even with bf=0 (NVENC's "uhq"
 * tuning forces 4 B-frames). Returns true if something was changed. */
bool LimitForExact(const char *encoder_id, obs_data_t *settings);
enum obs_scale_type ScaleTypeFromString(const std::string &s);
/* Output size for base (cx, cy) under the rescale settings (even, never upscaled). */
void ComputeScaledSize(const OutputConfig &c, uint32_t cx, uint32_t cy, uint32_t &out_cx, uint32_t &out_cy);
