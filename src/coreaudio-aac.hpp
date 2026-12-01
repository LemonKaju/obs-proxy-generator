#pragma once

/* VBR AAC-LC encoder using Apple's CoreAudioToolbox (see coreaudio-aac.cpp). */
extern const char *COREAUDIO_VBR_ENCODER_ID;
/* Registers the encoder if CoreAudioToolbox can be loaded. */
bool RegisterCoreAudioVbrEncoder();

struct obs_encoder;
/* Encoder priming (leading frames) of one of our VBR encoders, or -1 if the
 * encoder is not ours. The SDK we build against predates the
 * get_priming_samples callback (OBS 32+), so obs-ffmpeg-mux is told directly. */
int CoreAudioVbrPriming(struct obs_encoder *encoder);
