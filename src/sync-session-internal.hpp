#pragma once
/* Helpers shared by sync-session.cpp and sync-session-raw.cpp. */

#include "config.hpp"
#include "notices.hpp"

#include <functional>
#include <string>

extern const char *ANCHOR_ENCODER_ID;
extern const char *NULL_OUTPUT_ID;
extern const char *KEEPER_OUTPUT_ID;

/* Always deferred to a later UI event-loop iteration. */
void post_to_ui(std::function<void()> fn);
/* On the UI thread after `ms`. Pending calls are dropped when the plugin
 * shuts down (DestroyUiContext), so none can run after it is unloaded. */
void run_later(int ms, std::function<void()> fn);
bool SamePath(const std::string &a, const std::string &b);
void queue_reap();
uint64_t frame_interval_ns();
void split_path(const std::string &path, std::string &dir, std::string &stem, std::string &ext);
const FormatInfo *resolve_format(const OutputConfig &cfg, const std::string &main_format, const char *vcodec);

/* Keeper output: audio-only output whose packets go to a callback. */
void keeper_set_target(obs_output_t *keeper, void (*fn)(struct encoder_packet *, void *), void *param);
