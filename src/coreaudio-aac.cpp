/*
 * VBR AAC-LC encoder on top of Apple's CoreAudioToolbox (Windows: installed
 * with iTunes / Apple Application Support).
 *
 * OBS's own CoreAudio encoder (plugins/coreaudio-encoder, GPL-2.0-or-later)
 * is hard-wired to CBR. This is a reduced port of it that runs the converter
 * in kAudioCodecBitRateControlMode_Variable with a VBR quality setting.
 */

#include "coreaudio-aac.hpp"

#include <obs-module.h>
#include <plugin-support.h>

#include <cstring>
#include <mutex>
#include <unordered_map>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <ShlObj.h>

const char *COREAUDIO_VBR_ENCODER_ID = "obs_proxy_generator_aac_vbr";

/* ------------------------------------------------------------------------- */
/* Minimal CoreAudio declarations (see OBS's windows-imports.h)              */

typedef unsigned long UInt32;
typedef signed long SInt32;
typedef signed long long SInt64;
typedef double Float64;
typedef SInt32 OSStatus;
typedef unsigned char Boolean;

struct OpaqueAudioConverter;
typedef OpaqueAudioConverter *AudioConverterRef;

struct AudioBuffer {
	UInt32 mNumberChannels;
	UInt32 mDataByteSize;
	void *mData;
};
struct AudioBufferList {
	UInt32 mNumberBuffers;
	AudioBuffer mBuffers[1];
};
struct AudioStreamBasicDescription {
	Float64 mSampleRate;
	UInt32 mFormatID;
	UInt32 mFormatFlags;
	UInt32 mBytesPerPacket;
	UInt32 mFramesPerPacket;
	UInt32 mBytesPerFrame;
	UInt32 mChannelsPerFrame;
	UInt32 mBitsPerChannel;
	UInt32 mReserved;
};
struct AudioStreamPacketDescription {
	SInt64 mStartOffset;
	UInt32 mVariableFramesInPacket;
	UInt32 mDataByteSize;
};
struct AudioConverterPrimeInfo {
	UInt32 leadingFrames;
	UInt32 trailingFrames;
};
struct AudioChannelLayout {
	UInt32 mChannelLayoutTag;
	UInt32 mChannelBitmap;
	UInt32 mNumberChannelDescriptions;
	UInt32 mChannelDescriptions[5];
};

typedef OSStatus (*AudioConverterComplexInputDataProc)(AudioConverterRef, UInt32 *, AudioBufferList *,
						       AudioStreamPacketDescription **, void *);

enum : UInt32 {
	kAudioFormatLinearPCM = 'lpcm',
	kAudioFormatMPEG4AAC = 'aac ',
	kAudioFormatFlagsNativeFloatPacked = (1u << 0) | (1u << 3),
	kAudioFormatProperty_FormatInfo = 'fmti',
	kAudioCodecPropertyBitRateControlMode = 'acbf',
	kAudioCodecPropertySoundQualityForVBR = 'vbrq',
	kAudioCodecBitRateControlMode_Variable = 3,
	kAudioConverterCodecQuality = 'cdqu',
	kAudioConverterQuality_Max = 0x7F,
	kAudioConverterPrimeInfo = 'prim',
	kAudioConverterChannelMap = 'chmp',
	kAudioConverterInputChannelLayout = 'icl ',
	kAudioConverterOutputChannelLayout = 'ocl ',
	kAudioConverterCompressionMagicCookie = 'cmgc',
	kAudioConverterCurrentOutputStreamDescription = 'acod',
	kAudioConverterCurrentInputStreamDescription = 'acid',
	kAudioConverterPropertyMaximumOutputPacketSize = 'xops',
};

typedef OSStatus (*AudioConverterNew_t)(const AudioStreamBasicDescription *, const AudioStreamBasicDescription *,
					AudioConverterRef *);
typedef OSStatus (*AudioConverterDispose_t)(AudioConverterRef);
typedef OSStatus (*AudioConverterGetProperty_t)(AudioConverterRef, UInt32, UInt32 *, void *);
typedef OSStatus (*AudioConverterGetPropertyInfo_t)(AudioConverterRef, UInt32, UInt32 *, Boolean *);
typedef OSStatus (*AudioConverterSetProperty_t)(AudioConverterRef, UInt32, UInt32, const void *);
typedef OSStatus (*AudioConverterFillComplexBuffer_t)(AudioConverterRef, AudioConverterComplexInputDataProc, void *,
						      UInt32 *, AudioBufferList *, AudioStreamPacketDescription *);
typedef OSStatus (*AudioFormatGetProperty_t)(UInt32, UInt32, const void *, UInt32 *, void *);

static AudioConverterNew_t AudioConverterNew;
static AudioConverterDispose_t AudioConverterDispose;
static AudioConverterGetProperty_t AudioConverterGetProperty;
static AudioConverterGetPropertyInfo_t AudioConverterGetPropertyInfo;
static AudioConverterSetProperty_t AudioConverterSetProperty;
static AudioConverterFillComplexBuffer_t AudioConverterFillComplexBuffer;
static AudioFormatGetProperty_t AudioFormatGetProperty;
static HMODULE toolbox;

static HMODULE load_from_known_folder(REFKNOWNFOLDERID rfid, const wchar_t *sub)
{
	wchar_t *base = nullptr;
	if (SHGetKnownFolderPath(rfid, 0, nullptr, &base) != S_OK)
		return nullptr;
	wchar_t path[MAX_PATH];
	_snwprintf(path, MAX_PATH, L"%s\\%s\\CoreAudioToolbox.dll", base, sub);
	CoTaskMemFree(base);
	return LoadLibraryExW(path, nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
}

static bool load_toolbox()
{
	/* Same search order as OBS's coreaudio-encoder (it is usually already loaded). */
	toolbox = LoadLibraryExW(L"CoreAudioToolbox.dll", nullptr, LOAD_LIBRARY_SAFE_CURRENT_DIRS);
	if (!toolbox)
		toolbox = load_from_known_folder(FOLDERID_ProgramFilesCommon, L"Apple\\Apple Application Support");
	if (!toolbox)
		toolbox = load_from_known_folder(FOLDERID_ProgramFiles, L"iTunes");
	if (!toolbox)
		return false;

#define LOAD(sym)                                                        \
	if (!(sym = reinterpret_cast<sym##_t>(GetProcAddress(toolbox, #sym)))) { \
		FreeLibrary(toolbox);                                    \
		toolbox = nullptr;                                       \
		return false;                                            \
	}
	LOAD(AudioConverterNew);
	LOAD(AudioConverterDispose);
	LOAD(AudioConverterGetProperty);
	LOAD(AudioConverterGetPropertyInfo);
	LOAD(AudioConverterSetProperty);
	LOAD(AudioConverterFillComplexBuffer);
	LOAD(AudioFormatGetProperty);
#undef LOAD
	return true;
}

/* ------------------------------------------------------------------------- */

#define ca_log(level, fmt, ...) \
	obs_log(level, "[aac-vbr: '%s'] " fmt, obs_encoder_get_name(ca->encoder), ##__VA_ARGS__)

struct VbrEncoder {
	obs_encoder_t *encoder = nullptr;
	AudioConverterRef converter = nullptr;
	size_t channels = 0;
	uint32_t sample_rate = 0;
	size_t in_frame_bytes = 0;
	size_t in_bytes_required = 0;
	size_t frames_per_packet = 0;
	uint32_t priming = 0;
	uint64_t total_samples = 0;
	std::vector<uint8_t> input, encode, output, extra;

	~VbrEncoder()
	{
		if (converter)
			AudioConverterDispose(converter);
	}
};

static std::mutex priming_mutex;
static std::unordered_map<obs_encoder_t *, int> priming_by_encoder;

int CoreAudioVbrPriming(obs_encoder_t *encoder)
{
	std::lock_guard<std::mutex> lock(priming_mutex);
	auto it = priming_by_encoder.find(encoder);
	return it == priming_by_encoder.end() ? -1 : it->second;
}

static const char *vbr_name(void *)
{
	return "CoreAudio AAC (VBR)";
}

static void vbr_destroy(void *data)
{
	auto *ca = static_cast<VbrEncoder *>(data);
	{
		std::lock_guard<std::mutex> lock(priming_mutex);
		priming_by_encoder.erase(ca->encoder);
	}
	delete ca;
}

static void vbr_defaults(obs_data_t *settings)
{
	obs_data_set_default_int(settings, "vbr_quality", 127);
}

static obs_properties_t *vbr_properties(void *)
{
	obs_properties_t *props = obs_properties_create();
	obs_properties_add_int_slider(props, "vbr_quality", "VBR quality", 0, 127, 1);
	return props;
}

static void *vbr_create(obs_data_t *settings, obs_encoder_t *encoder)
{
	auto *ca = new VbrEncoder();
	ca->encoder = encoder;
	audio_t *audio = obs_encoder_audio(encoder);
	const struct audio_output_info *aoi = audio_output_get_info(audio);
	ca->channels = audio_output_get_channels(audio);
	ca->sample_rate = audio_output_get_sample_rate(audio);
	ca->in_frame_bytes = sizeof(float) * ca->channels;

	AudioStreamBasicDescription in = {};
	in.mSampleRate = ca->sample_rate;
	in.mFormatID = kAudioFormatLinearPCM;
	in.mFormatFlags = kAudioFormatFlagsNativeFloatPacked;
	in.mBytesPerPacket = (UInt32)ca->in_frame_bytes;
	in.mFramesPerPacket = 1;
	in.mBytesPerFrame = (UInt32)ca->in_frame_bytes;
	in.mChannelsPerFrame = (UInt32)ca->channels;
	in.mBitsPerChannel = 32;

	AudioStreamBasicDescription out = {};
	out.mSampleRate = ca->sample_rate;
	out.mFormatID = kAudioFormatMPEG4AAC;
	out.mChannelsPerFrame = (UInt32)ca->channels;
	UInt32 size = sizeof(out);

	OSStatus code;
#define CHECK(call)                                                           \
	if ((code = (call)) != 0) {                                           \
		ca_log(LOG_ERROR, "%s failed: %ld", #call, (long)code);       \
		delete ca;                                                    \
		return nullptr;                                               \
	}
	CHECK(AudioFormatGetProperty(kAudioFormatProperty_FormatInfo, 0, nullptr, &size, &out));
	CHECK(AudioConverterNew(&in, &out, &ca->converter));

	UInt32 mode = kAudioCodecBitRateControlMode_Variable;
	CHECK(AudioConverterSetProperty(ca->converter, kAudioCodecPropertyBitRateControlMode, sizeof(mode), &mode));
	UInt32 quality = (UInt32)obs_data_get_int(settings, "vbr_quality");
	if (quality > 127)
		quality = 127;
	CHECK(AudioConverterSetProperty(ca->converter, kAudioCodecPropertySoundQualityForVBR, sizeof(quality),
					&quality));
	UInt32 codec_quality = kAudioConverterQuality_Max;
	CHECK(AudioConverterSetProperty(ca->converter, kAudioConverterCodecQuality, sizeof(codec_quality),
					&codec_quality));

	size = sizeof(in);
	CHECK(AudioConverterGetProperty(ca->converter, kAudioConverterCurrentInputStreamDescription, &size, &in));
	size = sizeof(out);
	CHECK(AudioConverterGetProperty(ca->converter, kAudioConverterCurrentOutputStreamDescription, &size, &out));
	AudioConverterPrimeInfo prime = {};
	size = sizeof(prime);
	CHECK(AudioConverterGetProperty(ca->converter, kAudioConverterPrimeInfo, &size, &prime));
#undef CHECK

	/* Channel order differences between CoreAudio AAC and OBS/FFmpeg
	 * (same mapping as OBS's encoder). */
	if (ca->channels == 3) {
		SInt32 map[3] = {2, 0, 1};
		AudioConverterSetProperty(ca->converter, kAudioConverterChannelMap, sizeof(map), map);
	} else if (ca->channels == 4) {
		AudioChannelLayout acl = {};
		acl.mChannelLayoutTag = (116u << 16) | 4;
		AudioConverterSetProperty(ca->converter, kAudioConverterInputChannelLayout, sizeof(acl), &acl);
		AudioConverterSetProperty(ca->converter, kAudioConverterOutputChannelLayout, sizeof(acl), &acl);
		SInt32 map[4] = {2, 0, 1, 3};
		AudioConverterSetProperty(ca->converter, kAudioConverterChannelMap, sizeof(map), map);
	} else if (ca->channels == 5) {
		SInt32 map[5] = {2, 0, 1, 3, 4};
		AudioConverterSetProperty(ca->converter, kAudioConverterChannelMap, sizeof(map), map);
	} else if (ca->channels == 6) {
		SInt32 map[6] = {2, 0, 1, 4, 5, 3};
		AudioConverterSetProperty(ca->converter, kAudioConverterChannelMap, sizeof(map), map);
	} else if (ca->channels == 8) {
		SInt32 map[8] = {2, 0, 1, 6, 7, 4, 5, 3};
		AudioConverterSetProperty(ca->converter, kAudioConverterChannelMap, sizeof(map), map);
	}
	(void)aoi;

	ca->in_frame_bytes = in.mBytesPerFrame;
	ca->frames_per_packet = out.mFramesPerPacket / in.mFramesPerPacket;
	ca->in_bytes_required = ca->frames_per_packet * ca->in_frame_bytes;
	ca->priming = prime.leadingFrames;

	UInt32 max_packet = 0;
	size = sizeof(max_packet);
	if (AudioConverterGetProperty(ca->converter, kAudioConverterPropertyMaximumOutputPacketSize, &size,
				      &max_packet) != 0 ||
	    !max_packet)
		max_packet = 32768;
	ca->output.resize(max_packet);

	{
		std::lock_guard<std::mutex> lock(priming_mutex);
		priming_by_encoder[encoder] = (int)ca->priming;
	}
	ca_log(LOG_INFO, "AAC-LC VBR quality %u, %u Hz, %zu ch, frame %zu, priming %u", (unsigned)quality,
	       ca->sample_rate, ca->channels, ca->frames_per_packet, ca->priming);
	return ca;
}

static OSStatus input_proc(AudioConverterRef, UInt32 *packets, AudioBufferList *data, AudioStreamPacketDescription **,
			   void *user)
{
	auto *ca = static_cast<VbrEncoder *>(user);
	if (ca->input.size() < ca->in_bytes_required) {
		*packets = 0;
		data->mBuffers[0].mData = nullptr;
		return 1; // "no more data for now"
	}
	ca->encode.assign(ca->input.begin(), ca->input.begin() + ca->in_bytes_required);
	ca->input.erase(ca->input.begin(), ca->input.begin() + ca->in_bytes_required);

	*packets = (UInt32)(ca->in_bytes_required / ca->in_frame_bytes);
	data->mNumberBuffers = 1;
	data->mBuffers[0].mData = ca->encode.data();
	data->mBuffers[0].mNumberChannels = (UInt32)ca->channels;
	data->mBuffers[0].mDataByteSize = (UInt32)ca->in_bytes_required;
	return 0;
}

static bool vbr_encode(void *data, struct encoder_frame *frame, struct encoder_packet *packet, bool *received)
{
	auto *ca = static_cast<VbrEncoder *>(data);
	ca->input.insert(ca->input.end(), frame->data[0], frame->data[0] + frame->linesize[0]);
	*received = false;
	if (ca->input.size() < ca->in_bytes_required)
		return true;

	UInt32 packets = 1;
	AudioBufferList list = {};
	list.mNumberBuffers = 1;
	list.mBuffers[0].mNumberChannels = (UInt32)ca->channels;
	list.mBuffers[0].mDataByteSize = (UInt32)ca->output.size();
	list.mBuffers[0].mData = ca->output.data();
	AudioStreamPacketDescription desc = {};

	OSStatus code = AudioConverterFillComplexBuffer(ca->converter, input_proc, ca, &packets, &list, &desc);
	if (code && code != 1) {
		ca_log(LOG_ERROR, "AudioConverterFillComplexBuffer failed: %ld", (long)code);
		return false;
	}
	if (!packets)
		return true;

	*received = true;
	packet->pts = (int64_t)ca->total_samples - ca->priming;
	packet->dts = packet->pts;
	packet->timebase_num = 1;
	packet->timebase_den = (int32_t)ca->sample_rate;
	packet->type = OBS_ENCODER_AUDIO;
	packet->keyframe = true;
	packet->size = desc.mDataByteSize;
	packet->data = static_cast<uint8_t *>(list.mBuffers[0].mData) + desc.mStartOffset;
	ca->total_samples += ca->frames_per_packet;
	return true;
}

static void vbr_audio_info(void *, struct audio_convert_info *info)
{
	info->format = AUDIO_FORMAT_FLOAT;
}

static size_t vbr_frame_size(void *data)
{
	return static_cast<VbrEncoder *>(data)->frames_per_packet;
}

/* esds -> AudioSpecificConfig (as in OBS's encoder, from HandBrake/FFmpeg) */
static int read_len(uint8_t *&p)
{
	int len = 0;
	for (int i = 0; i < 4; i++) {
		int c = *p++;
		len = (len << 7) | (c & 0x7f);
		if (!(c & 0x80))
			break;
	}
	return len;
}

static void parse_esds(uint8_t *esds, std::vector<uint8_t> &out)
{
	int tag = *esds++;
	read_len(esds);
	esds += 2; // ES ID
	if (tag == 0x03)
		esds++; // priority
	tag = *esds++;
	read_len(esds);
	if (tag != 0x04)
		return;
	esds += 1 + 1 + 3 + 4 + 4; // object type, stream type, buffer size, max/avg bitrate
	tag = *esds++;
	int len = read_len(esds);
	if (tag == 0x05)
		out.assign(esds, esds + len);
}

static bool vbr_extra_data(void *data, uint8_t **extra, size_t *size)
{
	auto *ca = static_cast<VbrEncoder *>(data);
	if (ca->extra.empty()) {
		UInt32 cookie_size = 0;
		if (AudioConverterGetPropertyInfo(ca->converter, kAudioConverterCompressionMagicCookie, &cookie_size,
						  nullptr) == 0 &&
		    cookie_size) {
			std::vector<uint8_t> cookie(cookie_size);
			if (AudioConverterGetProperty(ca->converter, kAudioConverterCompressionMagicCookie, &cookie_size,
						      cookie.data()) == 0)
				parse_esds(cookie.data(), ca->extra);
		}
	}
	if (ca->extra.empty())
		return false;
	*extra = ca->extra.data();
	*size = ca->extra.size();
	return true;
}

bool RegisterCoreAudioVbrEncoder()
{
	if (!load_toolbox()) {
		obs_log(LOG_INFO, "CoreAudioToolbox not found: VBR AAC unavailable");
		return false;
	}
	struct obs_encoder_info info = {};
	info.id = COREAUDIO_VBR_ENCODER_ID;
	info.type = OBS_ENCODER_AUDIO;
	info.codec = "aac";
	info.get_name = vbr_name;
	info.create = vbr_create;
	info.destroy = vbr_destroy;
	info.encode = vbr_encode;
	info.get_frame_size = vbr_frame_size;
	info.get_audio_info = vbr_audio_info;
	info.get_extra_data = vbr_extra_data;
	info.get_defaults = vbr_defaults;
	info.get_properties = vbr_properties;
	info.caps = OBS_ENCODER_CAP_INTERNAL;
	obs_register_encoder(&info);
	obs_log(LOG_INFO, "CoreAudio VBR AAC encoder registered");
	return true;
}

#else
const char *COREAUDIO_VBR_ENCODER_ID = "obs_proxy_generator_aac_vbr";
bool RegisterCoreAudioVbrEncoder()
{
	return false;
}
int CoreAudioVbrPriming(obs_encoder_t *)
{
	return -1;
}
#endif
