#include "config.hpp"
#include "coreaudio-aac.hpp"
#include "main-profile.hpp"

#include <obs-frontend-api.h>
#include <util/config-file.h>

#include <obs-module.h>
#include <util/platform.h>

#include <plugin-support.h>

#include <cstdlib>
#include <cstring>

/* ------------------------------------------------------------------------- */
/* OutputConfig                                                              */

OutputConfig::OutputConfig() : video_settings(obs_data_create()) {}

OutputConfig::OutputConfig(const OutputConfig &o)
{
	*this = o;
}

OutputConfig &OutputConfig::operator=(const OutputConfig &o)
{
	if (this == &o)
		return *this;
	obs_data_t *vs = obs_data_create();
	if (o.video_settings)
		obs_data_apply(vs, o.video_settings);
	obs_data_release(video_settings);

	name = o.name;
	enabled = o.enabled;
	preset = o.preset;
	sync = o.sync;
	format = o.format;
	subdir = o.subdir;
	suffix = o.suffix;
	split = o.split;
	split_mb = o.split_mb;
	exact = o.exact;
	video = o.video;
	video_encoder = o.video_encoder;
	quality = o.quality;
	video_settings = vs;
	rescale = o.rescale;
	long_side = o.long_side;
	short_side = o.short_side;
	scale_filter = o.scale_filter;
	audio = o.audio;
	audio_codec = o.audio_codec;
	audio_encoder = o.audio_encoder;
	audio_rate_control = o.audio_rate_control;
	audio_bitrate = o.audio_bitrate;
	audio_vbr_quality = o.audio_vbr_quality;
	audio_tracks_auto = o.audio_tracks_auto;
	audio_tracks = o.audio_tracks;
	return *this;
}

OutputConfig::~OutputConfig()
{
	obs_data_release(video_settings);
}

obs_data_t *OutputConfig::ToData() const
{
	obs_data_t *d = obs_data_create();
	obs_data_set_string(d, "name", name.c_str());
	obs_data_set_bool(d, "enabled", enabled);
	obs_data_set_string(d, "preset", preset.c_str());
	obs_data_set_string(d, "sync", sync == SyncTarget::Streaming ? "stream" : "record");
	obs_data_set_string(d, "format", format.c_str());
	obs_data_set_string(d, "subdir", subdir.c_str());
	obs_data_set_string(d, "suffix", suffix.c_str());
	obs_data_set_bool(d, "split", split);
	obs_data_set_int(d, "split_mb", split_mb);
	obs_data_set_bool(d, "exact", exact);
	obs_data_set_bool(d, "video", video);
	obs_data_set_string(d, "video_encoder", video_encoder.c_str());
	obs_data_set_int(d, "quality", quality);
	obs_data_set_obj(d, "video_settings", video_settings);
	obs_data_set_bool(d, "rescale", rescale);
	obs_data_set_int(d, "long_side", long_side);
	obs_data_set_int(d, "short_side", short_side);
	obs_data_set_string(d, "scale_filter", scale_filter.c_str());
	obs_data_set_bool(d, "audio", audio);
	obs_data_set_string(d, "audio_codec", audio_codec.c_str());
	obs_data_set_string(d, "audio_encoder", audio_encoder.c_str());
	obs_data_set_string(d, "audio_rate_control", audio_rate_control.c_str());
	obs_data_set_int(d, "audio_bitrate", audio_bitrate);
	obs_data_set_int(d, "audio_vbr_quality", audio_vbr_quality);
	obs_data_set_bool(d, "audio_tracks_auto", audio_tracks_auto);
	obs_data_set_int(d, "audio_tracks", audio_tracks);
	return d;
}

OutputConfig OutputConfig::FromData(obs_data_t *d)
{
	/* Fields missing from the file come from the preset the output was made from. */
	const std::string preset_id = obs_data_has_user_value(d, "preset") ? obs_data_get_string(d, "preset") : "custom";
	const OutputConfig def = MakePreset(preset_id, 0);
	OutputConfig c = def;
	auto str = [&](const char *key, const std::string &fallback) {
		return obs_data_has_user_value(d, key) ? std::string(obs_data_get_string(d, key)) : fallback;
	};
	auto num = [&](const char *key, int64_t fallback) {
		return obs_data_has_user_value(d, key) ? obs_data_get_int(d, key) : fallback;
	};
	auto flag = [&](const char *key, bool fallback) {
		return obs_data_has_user_value(d, key) ? obs_data_get_bool(d, key) : fallback;
	};

	c.name = str("name", def.name);
	c.enabled = flag("enabled", def.enabled);
	c.preset = str("preset", def.preset);
	c.sync = str("sync", "record") == "stream" ? SyncTarget::Streaming : SyncTarget::Recording;
	c.format = str("format", def.format);
	c.subdir = str("subdir", def.subdir);
	c.suffix = str("suffix", def.suffix);
	c.split = flag("split", def.split);
	c.split_mb = num("split_mb", def.split_mb);
	c.exact = flag("exact", def.exact);
	c.video = flag("video", def.video);
	c.video_encoder = str("video_encoder", def.video_encoder);
	c.quality = (int)num("quality", def.quality);
	obs_data_t *vs = obs_data_get_obj(d, "video_settings");
	if (vs) {
		obs_data_clear(c.video_settings);
		obs_data_apply(c.video_settings, vs);
		obs_data_release(vs);
	}
	c.rescale = flag("rescale", def.rescale);
	c.long_side = (int)num("long_side", def.long_side);
	c.short_side = (int)num("short_side", def.short_side);
	c.scale_filter = str("scale_filter", def.scale_filter);
	c.audio = flag("audio", def.audio);
	c.audio_codec = str("audio_codec", def.audio_codec);
	c.audio_encoder = str("audio_encoder", def.audio_encoder);
	c.audio_rate_control = str("audio_rate_control", def.audio_rate_control);
	c.audio_bitrate = (int)num("audio_bitrate", def.audio_bitrate);
	c.audio_vbr_quality = (int)num("audio_vbr_quality", def.audio_vbr_quality);
	c.audio_tracks = (uint32_t)num("audio_tracks", def.audio_tracks);
	if (!c.audio_tracks)
		c.audio_tracks = 1;
	c.audio_tracks_auto = flag("audio_tracks_auto", def.audio_tracks_auto);
	/* Up to 0.2.1 WAV/FLAC had "all tracks in one file (.mka)". That is now
	 * the Matroska Audio format itself (WAV/FLAC always write one file per
	 * track), so such settings move to it. */
	if (!flag("audio_split_tracks", true) && (c.format == "wav" || c.format == "flac"))
		c.format = "mka";
	return c;
}

obs_data_t *OutputConfig::GetVideoSettings(const char *encoder_id) const
{
	obs_data_t *s = obs_encoder_defaults(encoder_id);
	if (!s)
		s = obs_data_create();
	ApplyQuality(encoder_id, s, quality);
	obs_data_t *user = obs_data_get_obj(video_settings, encoder_id);
	if (user) {
		obs_data_apply(s, user);
		obs_data_release(user);
	}
	return s;
}

void OutputConfig::SetVideoSettings(const char *encoder_id, obs_data_t *settings)
{
	obs_data_t *copy = obs_data_create();
	obs_data_apply(copy, settings);
	obs_data_set_obj(video_settings, encoder_id, copy);
	obs_data_release(copy);
}

void OutputConfig::ResetVideoSettings(const char *encoder_id)
{
	obs_data_erase(video_settings, encoder_id);
}

uint32_t OutputConfig::EffectiveAudioTracks() const
{
	return audio_tracks_auto ? MainAudioTracks(sync) : audio_tracks;
}

bool OutputConfig::HasVideoSettings(const char *encoder_id) const
{
	return obs_data_has_user_value(video_settings, encoder_id);
}

/* ------------------------------------------------------------------------- */
/* PluginConfig                                                              */

PluginConfig PluginConfig::Default()
{
	PluginConfig c;
	c.outputs.push_back(MakePreset("proxy", 0));
	return c;
}

static std::string config_file_path()
{
	char *dir = obs_module_config_path("");
	if (dir) {
		os_mkdirs(dir);
		bfree(dir);
	}
	char *path = obs_module_config_path("config.json");
	std::string s = path ? path : "";
	bfree(path);
	return s;
}

PluginConfig PluginConfig::Load()
{
	std::string path = config_file_path();
	obs_data_t *d = path.empty() ? nullptr : obs_data_create_from_json_file_safe(path.c_str(), "bak");
	if (!d) {
		obs_log(LOG_INFO, "no saved configuration, using defaults");
		return Default();
	}

	PluginConfig c;
	c.enabled = obs_data_has_user_value(d, "enabled") ? obs_data_get_bool(d, "enabled") : true;
	c.custom_save_dir = obs_data_get_bool(d, "custom_save_dir");
	c.save_dir = obs_data_get_string(d, "save_dir");
	obs_data_array_t *arr = obs_data_get_array(d, "outputs");
	size_t n = obs_data_array_count(arr);
	for (size_t i = 0; i < n; i++) {
		obs_data_t *o = obs_data_array_item(arr, i);
		c.outputs.push_back(OutputConfig::FromData(o));
		obs_data_release(o);
	}
	obs_data_array_release(arr);
	obs_data_release(d);
	return c;
}

bool PluginConfig::Save() const
{
	obs_data_t *d = obs_data_create();
	obs_data_set_int(d, "version", 1);
	obs_data_set_bool(d, "enabled", enabled);
	obs_data_set_bool(d, "custom_save_dir", custom_save_dir);
	obs_data_set_string(d, "save_dir", save_dir.c_str());
	obs_data_array_t *arr = obs_data_array_create();
	for (auto &o : outputs) {
		obs_data_t *od = o.ToData();
		obs_data_array_push_back(arr, od);
		obs_data_release(od);
	}
	obs_data_set_array(d, "outputs", arr);
	obs_data_array_release(arr);

	std::string path = config_file_path();
	bool ok = !path.empty() && obs_data_save_json_pretty_safe(d, path.c_str(), "tmp", "bak");
	obs_data_release(d);
	if (!ok)
		obs_log(LOG_ERROR, "failed to save configuration to '%s'", path.c_str());
	return ok;
}

PluginConfig &GlobalConfig()
{
	static PluginConfig config;
	return config;
}

/* ------------------------------------------------------------------------- */
/* Presets                                                                   */

const std::vector<PresetInfo> &Presets()
{
	/* Source thresholds compare the long side: 720 = 1280, 2K = 1920,
	 * 2.5K = 2560, 3K = 2880, 5K = 5120. */
	static const std::vector<PresetInfo> presets = {
		{"proxy", "Preset.Proxy", 0},  {"wav", "Preset.Wav", 0},      {"flac", "Preset.Flac", 0},
		{"540", "Preset.540", 1280},   {"720", "Preset.720", 1920},   {"2k", "Preset.2K", 2560},
		{"2.5k", "Preset.2_5K", 2880}, {"4k", "Preset.4K", 5120},     {"custom", "Preset.Custom", 0},
	};
	return presets;
}

static OutputConfig scaled_preset(const char *id, const char *text_key, int long_side, const char *filter,
				  const char *suffix)
{
	OutputConfig c;
	c.preset = id;
	c.name = obs_module_text(text_key);
	c.format = "same";
	c.subdir = "";
	c.suffix = suffix;
	c.video = true;
	c.video_encoder = "same";
	c.quality = 15;
	c.exact = true; // a scaled recording may itself get a proxy made from it later
	c.rescale = true;
	c.long_side = long_side;
	c.short_side = 0;
	c.scale_filter = filter;
	c.audio = true;
	c.audio_codec = "same";
	c.audio_encoder = "auto";
	c.audio_tracks = 1;
	return c;
}

OutputConfig MakePreset(const std::string &id, uint32_t source_long_side)
{
	if (id == "wav" || id == "flac") {
		OutputConfig c;
		c.preset = id;
		c.name = obs_module_text(id == "wav" ? "Preset.Wav" : "Preset.Flac");
		c.format = id;
		c.subdir = "";
		c.suffix = "";
		c.video = false;
		c.audio = true;
		c.audio_codec = id == "wav" ? "pcm_s16le" : "flac";
		c.audio_encoder = "auto";
		c.audio_tracks = MainAudioTracks(SyncTarget::Recording);
		/* WAV is written with rf64=auto: an ordinary WAV up to 4 GiB, RF64
		 * beyond, so no split by default (4 GiB split stays as an option). */
		c.split = false;
		c.split_mb = 4095;
		return c;
	}
	if (id == "540")
		return scaled_preset("540", "Preset.540", 960, "bicubic", "_540");
	if (id == "720")
		return scaled_preset("720", "Preset.720", 1280, source_long_side >= 3840 ? "bicubic" : "lanczos",
				     "_720");
	if (id == "2k")
		return scaled_preset("2k", "Preset.2K", 1920, "lanczos", "_1080_2K");
	if (id == "2.5k")
		return scaled_preset("2.5k", "Preset.2_5K", 2560, "lanczos", "_1440_2.5K");
	if (id == "4k")
		return scaled_preset("4k", "Preset.4K", 3840, "lanczos", "_2160_4K");

	/* proxy (default) / custom */
	OutputConfig c;
	c.preset = id == "custom" ? "custom" : "proxy";
	c.name = obs_module_text(id == "custom" ? "Preset.Custom" : "Preset.Proxy");
	c.format = "same";
	c.subdir = "Proxies";
	c.suffix = "_Proxy";
	c.video = true;
	c.video_encoder = "same";
	c.quality = 30;
	c.rescale = true;
	c.long_side = 640;
	c.short_side = 0;
	c.scale_filter = "bicubic";
	c.audio = true;
	c.audio_codec = "aac";
	c.audio_encoder = "auto";
	c.audio_rate_control = "vbr";
	c.audio_bitrate = 256;
	c.audio_tracks = MainAudioTracks(SyncTarget::Recording); // starting point if switched to manual
	c.exact = true;
	return c;
}

/* ------------------------------------------------------------------------- */
/* Containers and codecs                                                     */

const std::vector<FormatInfo> &FormatTable()
{
	static const char *frag = "movflags=frag_keyframe+empty_moov+delay_moov";
	static const std::vector<FormatInfo> formats = {
		{"mkv", "Matroska (.mkv)", "mkv", "", false, {}, {}},
		{"mp4", "MPEG-4 (.mp4)", "mp4", "", false, {"h264", "hevc", "av1"}, {"aac", "opus", "alac", "flac"}},
		{"mov", "QuickTime (.mov)", "mov", "", false, {"h264", "hevc", "prores"},
		 {"aac", "alac", "pcm_s16le", "pcm_s24le", "pcm_f32le"}},
		{"fragmented_mp4", "Fragmented MP4 (.mp4)", "mp4", frag, false, {"h264", "hevc", "av1"},
		 {"aac", "opus", "alac", "flac"}},
		{"fragmented_mov", "Fragmented MOV (.mov)", "mov", frag, false, {"h264", "hevc", "prores"},
		 {"aac", "alac", "pcm_s16le", "pcm_s24le", "pcm_f32le"}},
		{"mpegts", "MPEG-TS (.ts)", "ts", "", false, {"h264", "hevc"}, {"aac", "opus"}},
		{"flv", "FLV (.flv)", "flv", "", false, {"h264"}, {"aac"}},
		{"webm", "WebM (.webm)", "webm", "", false, {"av1", "vp9", "vp8"}, {"opus"}},
		{"wav", "WAV (.wav)", "wav", "rf64=auto", true, {}, {"pcm_s16le", "pcm_s24le", "pcm_f32le"}},
		{"flac", "FLAC (.flac)", "flac", "", true, {}, {"flac"}},
		{"m4a", "MPEG-4 Audio (.m4a)", "m4a", "", true, {}, {"aac", "alac"}},
		{"mka", "Matroska Audio (.mka)", "mka", "", true, {}, {}},
	};
	return formats;
}

const FormatInfo *FindFormat(const std::string &id)
{
	for (auto &f : FormatTable()) {
		if (id == f.id)
			return &f;
	}
	return nullptr;
}

std::string PreferredAv1Encoder()
{
	/* NVIDIA > AMD > Intel hardware, then SVT-AV1 as the lowest priority.
	 * OBS only registers hardware encoders the machine can actually use.
	 * AOM AV1 is never picked automatically (far too slow for real time). */
	static const char *hardware[] = {
		"obs_nvenc_av1_tex", "jim_av1_nvenc", "obs_nvenc_av1_soft", "ffmpeg_nvenc_av1", // NVIDIA
		"av1_texture_amf",   "av1_fallback_amf", "av1_ffmpeg_amf",                     // AMD
		"obs_qsv11_av1",     "obs_qsv11_av1_soft",                                     // Intel
	};
	auto usable = [](const char *id) {
		return EncoderRegistered(id) && !(obs_get_encoder_caps(id) & OBS_ENCODER_CAP_DEPRECATED);
	};
	for (const char *id : hardware) {
		if (usable(id))
			return id;
	}

	/* other hardware AV1 encoders under ids we do not know yet, same vendor order */
	std::string best;
	int best_rank = 99;
	const char *id = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &id); i++) {
		const char *codec = obs_get_encoder_codec(id);
		if (obs_get_encoder_type(id) != OBS_ENCODER_VIDEO || !codec || strcmp(codec, "av1") != 0)
			continue;
		if (obs_get_encoder_caps(id) & (OBS_ENCODER_CAP_DEPRECATED | OBS_ENCODER_CAP_INTERNAL))
			continue;
		const std::string s = id;
		const int rank = s.find("nvenc") != std::string::npos ? 0
				 : s.find("amf") != std::string::npos ? 1
				 : s.find("qsv") != std::string::npos ? 2
								       : 99;
		if (rank < best_rank) {
			best_rank = rank;
			best = s;
		}
	}
	if (!best.empty())
		return best;

	return usable("ffmpeg_svt_av1") ? "ffmpeg_svt_av1" : "";
}

std::string MainAudioCodec(SyncTarget target)
{
	/* Names the frontend gives its audio encoders (SimpleOutput.cpp /
	 * AdvancedOutput.cpp). */
	static const char *rec_names[] = {"simple_aac_recording", "simple_opus_recording", "simple_aac_recording0",
					  "simple_opus_recording0", "adv_record_audio_0", "adv_record_audio_1"};
	static const char *stream_names[] = {"simple_aac", "simple_opus", "adv_stream_aac", "adv_stream_audio"};
	auto try_names = [](const char *const *names, size_t n) -> std::string {
		for (size_t i = 0; i < n; i++) {
			obs_encoder_t *e = obs_get_encoder_by_name(names[i]);
			if (e) {
				std::string codec = obs_encoder_get_codec(e);
				obs_encoder_release(e);
				return codec;
			}
		}
		return "";
	};
	if (target == SyncTarget::Streaming)
		return try_names(stream_names, sizeof(stream_names) / sizeof(*stream_names));
	const MainProfileInfo info = GetMainProfileInfo(target);
	if (info.raw()) // ffmpeg_output: FFmpeg's own encoder, by name
		return AudioCodecFromFFmpegName(info.ff_acodec);
	return try_names(rec_names, sizeof(rec_names) / sizeof(*rec_names));
}

std::string FormatFromObsRecFormat(const char *rec_format)
{
	std::string f = rec_format ? rec_format : "";
	if (f == "hybrid_mp4")
		return "mp4";
	if (f == "hybrid_mov")
		return "mov";
	if (f == "m3u8" || f.empty())
		return "mkv";
	if (FindFormat(f))
		return f;
	return "mkv";
}

static bool in_list(const std::vector<const char *> &list, const char *codec)
{
	if (!codec)
		return false;
	for (const char *c : list) {
		if (strcmp(c, codec) == 0)
			return true;
	}
	return false;
}

bool FormatSupportsVideoCodec(const FormatInfo &f, const char *codec)
{
	if (f.audio_only)
		return false;
	return f.video_codecs.empty() || in_list(f.video_codecs, codec);
}

bool FormatSingleAudioTrack(const FormatInfo &f)
{
	return strcmp(f.id, "wav") == 0 || strcmp(f.id, "flac") == 0;
}

bool FormatSupportsAudioCodec(const FormatInfo &f, const char *codec)
{
	return f.audio_codecs.empty() || in_list(f.audio_codecs, codec);
}

const char *DefaultAudioCodecForFormat(const FormatInfo &f)
{
	if (f.audio_codecs.empty() || in_list(f.audio_codecs, "aac"))
		return "aac";
	return f.audio_codecs.front();
}

const std::vector<AudioCodecInfo> &AudioCodecTable()
{
	static const std::vector<AudioCodecInfo> codecs = {
		{"aac", "AAC", {"CoreAudio_AAC", "libfdk_aac", "ffmpeg_aac"}, false},
		{"opus", "Opus", {"ffmpeg_opus"}, false},
		{"pcm_s16le", "Audio.PCM16", {"ffmpeg_pcm_s16le"}, true},
		{"pcm_s24le", "Audio.PCM24", {"ffmpeg_pcm_s24le"}, true},
		{"pcm_f32le", "Audio.PCM32F", {"ffmpeg_pcm_f32le"}, true},
		{"flac", "Audio.FLAC", {"ffmpeg_flac"}, true},
		{"alac", "Audio.ALAC", {"ffmpeg_alac"}, true},
	};
	return codecs;
}

const AudioCodecInfo *FindAudioCodec(const std::string &id)
{
	for (auto &c : AudioCodecTable()) {
		if (id == c.id)
			return &c;
	}
	return nullptr;
}

bool EncoderRegistered(const char *id)
{
	const char *type = nullptr;
	for (size_t i = 0; obs_enum_encoder_types(i, &type); i++) {
		if (strcmp(type, id) == 0)
			return true;
	}
	return false;
}

const char *PickAudioEncoder(const AudioCodecInfo &codec, const std::string &preferred)
{
	if (!preferred.empty() && preferred != "auto" && EncoderRegistered(preferred.c_str())) {
		for (const char *e : codec.encoders) {
			if (preferred == e)
				return e;
		}
	}
	for (const char *e : codec.encoders) {
		if (EncoderRegistered(e))
			return e;
	}
	return nullptr;
}

bool AacVbrAvailable()
{
	/* CoreAudio AAC, libfdk_aac and FFmpeg AAC as shipped with OBS are all
	 * hard-wired to CBR; VBR comes from our own CoreAudio encoder. */
	return EncoderRegistered(COREAUDIO_VBR_ENCODER_ID);
}

std::vector<int> AacBitrateChoices(const char *encoder_id)
{
	struct obs_audio_info oai = {};
	obs_get_audio_info(&oai);
	const uint32_t rate = oai.samples_per_sec ? oai.samples_per_sec : 48000;
	const uint32_t channels = get_audio_channels(oai.speakers) ? (uint32_t)get_audio_channels(oai.speakers) : 2;

	std::vector<int> out;
	if (encoder_id && strcmp(encoder_id, "CoreAudio_AAC") == 0) {
		/* CoreAudio only takes the bitrates it lists for the sample rate. */
		obs_properties_t *props = obs_get_encoder_properties(encoder_id);
		if (props) {
			obs_data_t *s = obs_encoder_defaults(encoder_id);
			obs_data_set_int(s, "samplerate", rate);
			obs_properties_apply_settings(props, s);
			obs_property_t *p = obs_properties_get(props, "bitrate");
			for (size_t i = 0; p && i < obs_property_list_item_count(p); i++) {
				if (!obs_property_list_item_disabled(p, i))
					out.push_back((int)obs_property_list_item_int(p, i));
			}
			obs_data_release(s);
			obs_properties_destroy(props);
		}
		if (!out.empty())
			return out;
	}
	const int max_kbps = (int)((6144ull * channels * rate / 1024 / 1000) / 32 * 32);
	for (int kbps = 32; kbps <= max_kbps; kbps += 32)
		out.push_back(kbps);
	if (out.empty())
		out.push_back(128);
	return out;
}

int SnapAacBitrate(const char *encoder_id, int kbps)
{
	const std::vector<int> choices = AacBitrateChoices(encoder_id);
	int best = choices.front();
	for (int c : choices) {
		if (std::abs(c - kbps) < std::abs(best - kbps) || (std::abs(c - kbps) == std::abs(best - kbps) && c > best))
			best = c;
	}
	return best;
}

bool AacVbrUsable(const std::string &preferred_encoder)
{
	if (!AacVbrAvailable())
		return false;
	const AudioCodecInfo *aac = FindAudioCodec("aac");
	const char *picked = aac ? PickAudioEncoder(*aac, preferred_encoder) : nullptr;
	return picked && strcmp(picked, "CoreAudio_AAC") == 0;
}

/* ------------------------------------------------------------------------- */
/* Encoder setting helpers                                                   */

static bool list_has_string(obs_property_t *p, const char *value)
{
	size_t n = obs_property_list_item_count(p);
	for (size_t i = 0; i < n; i++) {
		const char *v = obs_property_list_item_string(p, i);
		if (v && strcmp(v, value) == 0)
			return true;
	}
	return false;
}

void ApplyQuality(const char *encoder_id, obs_data_t *settings, int quality)
{
	obs_properties_t *props = obs_get_encoder_properties(encoder_id);
	if (!props)
		return;

	obs_property_t *rc = obs_properties_get(props, "rate_control");
	if (rc && obs_property_get_type(rc) == OBS_PROPERTY_LIST &&
	    obs_property_list_format(rc) == OBS_COMBO_FORMAT_STRING) {
		for (const char *mode : {"CRF", "CQP", "ICQ"}) {
			if (list_has_string(rc, mode)) {
				obs_data_set_string(settings, "rate_control", mode);
				break;
			}
		}
	}
	for (const char *key : {"crf", "cqp", "qp", "icq_quality"}) {
		obs_property_t *p = obs_properties_get(props, key);
		if (p && obs_property_get_type(p) == OBS_PROPERTY_INT)
			obs_data_set_int(settings, key, quality);
	}
	obs_properties_destroy(props);
}

bool EncoderUsesTexture(const char *encoder_id)
{
	return encoder_id && *encoder_id && (obs_get_encoder_caps(encoder_id) & OBS_ENCODER_CAP_PASS_TEXTURE) != 0;
}

std::string CpuPathTwin(const std::string &id)
{
	static const std::pair<const char *, const char *> twins[] = {
		{"obs_nvenc_h264_tex", "obs_nvenc_h264_soft"}, {"obs_nvenc_hevc_tex", "obs_nvenc_hevc_soft"},
		{"obs_nvenc_av1_tex", "obs_nvenc_av1_soft"},   {"jim_nvenc", "ffmpeg_nvenc"},
		{"jim_hevc_nvenc", "ffmpeg_hevc_nvenc"},       {"h264_texture_amf", "h264_fallback_amf"},
		{"h265_texture_amf", "h265_fallback_amf"},     {"av1_texture_amf", "av1_fallback_amf"},
		{"obs_qsv11_v2", "obs_qsv11_soft_v2"},         {"obs_qsv11_hevc", "obs_qsv11_hevc_soft"},
		{"obs_qsv11_av1", "obs_qsv11_av1_soft"},
	};
	std::string twin;
	for (auto &[tex, soft] : twins) {
		if (id == tex)
			twin = soft;
	}
	if (twin.empty() && id.size() > 4 && id.compare(id.size() - 4, 4, "_tex") == 0)
		twin = id.substr(0, id.size() - 4) + "_soft";
	if (twin.empty() || !EncoderRegistered(twin.c_str()) || EncoderUsesTexture(twin.c_str()))
		return "";
	return twin;
}

bool LimitForExact(const char *encoder_id, obs_data_t *settings)
{
	const std::string id = encoder_id;
	/* obs-nvenc: "Force at least 4 b-frames when using the UHQ tune" */
	if (id.find("nvenc") != std::string::npos && strcmp(obs_data_get_string(settings, "tune"), "uhq") == 0) {
		obs_data_set_string(settings, "tune", "hq");
		return true;
	}
	return false;
}

bool DisableBFrames(const char *encoder_id, obs_data_t *settings)
{
	std::string id = encoder_id;
	if (LimitForExact(encoder_id, settings))
		obs_log(LOG_WARNING, "[sync] %s: NVENC 'uhq' tuning forces B-frames; using 'hq' for frame-exact output",
			encoder_id);
	const char *codec = obs_get_encoder_codec(encoder_id);
	/* "bf" is honored by x264, NVENC, AMF and QSV (as an override). */
	obs_data_set_int(settings, "bf", 0);
	if (id.find("qsv") != std::string::npos)
		obs_data_set_int(settings, "bframes", 0);
	if (id == "obs_x264") {
		std::string opts = obs_data_get_string(settings, "x264opts");
		if (!opts.empty())
			opts += " ";
		opts += "bframes=0";
		obs_data_set_string(settings, "x264opts", opts.c_str());
	}

	static const char *known[] = {"obs_x264", "nvenc", "amf", "qsv", "av1", "vp9", "vp8"};
	for (const char *k : known) {
		if (id.find(k) != std::string::npos)
			return true;
	}
	/* AV1/VP9 have no reordered (B-)frames at the container level. */
	return codec && (strcmp(codec, "av1") == 0 || strcmp(codec, "vp9") == 0 || strcmp(codec, "vp8") == 0);
}

enum obs_scale_type ScaleTypeFromString(const std::string &s)
{
	if (s == "bilinear")
		return OBS_SCALE_BILINEAR;
	if (s == "area")
		return OBS_SCALE_AREA;
	if (s == "lanczos")
		return OBS_SCALE_LANCZOS;
	return OBS_SCALE_BICUBIC;
}

void ComputeScaledSize(const OutputConfig &c, uint32_t cx, uint32_t cy, uint32_t &out_cx, uint32_t &out_cy)
{
	out_cx = cx;
	out_cy = cy;
	if (!c.rescale || !cx || !cy || (c.long_side <= 0 && c.short_side <= 0))
		return;

	const bool landscape = cx >= cy;
	const uint64_t base_long = landscape ? cx : cy;
	const uint64_t base_short = landscape ? cy : cx;
	uint64_t l, s;
	if (c.long_side > 0 && c.short_side > 0) {
		l = (uint64_t)c.long_side;
		s = (uint64_t)c.short_side;
	} else if (c.long_side > 0) {
		l = (uint64_t)c.long_side;
		s = (base_short * l + base_long / 2) / base_long;
	} else {
		s = (uint64_t)c.short_side;
		l = (base_long * s + base_short / 2) / base_short;
	}
	/* Never upscale: an output larger than the recording makes no sense. */
	if (l > base_long || s > base_short) {
		l = base_long;
		s = base_short;
	}
	l &= ~1ull;
	s &= ~1ull;
	if (l < 2)
		l = 2;
	if (s < 2)
		s = 2;
	out_cx = (uint32_t)(landscape ? l : s);
	out_cy = (uint32_t)(landscape ? s : l);
}
