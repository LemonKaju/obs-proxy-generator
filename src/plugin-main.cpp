/*
obs-proxy-generator
Copyright (C) 2026 Lemon <1492310+LemonKaju@users.noreply.github.com>

This program is free software; you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation; either version 2 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License along
with this program. If not, see <https://www.gnu.org/licenses/>
*/

#include <obs-module.h>
#include <obs-frontend-api.h>
#include <plugin-support.h>

#include "config.hpp"
#include "coreaudio-aac.hpp"
#include "notices.hpp"
#include "sync-session.hpp"

#include <cstdlib>
#include <memory>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

void RegisterNullOutput();
void RegisterGateEncoder();
void RegisterAnchorEncoder();
void RegisterObserverOutput();
void RegisterKeeperOutput();
void OpenSettingsDialog();
void DestroyUiContext();

/* Accessed on the UI thread only. */
static std::vector<std::shared_ptr<SyncSession>> sessions;
/* between the *_STARTING and *_STOPPED events */
static bool main_running[2] = {false, false};

static size_t target_index(SyncTarget target)
{
	return target == SyncTarget::Streaming ? 1 : 0;
}

/* Problems are shown once the recording/stream and our outputs are done. */
static void show_notices()
{
	for (SyncTarget t : {SyncTarget::Recording, SyncTarget::Streaming}) {
		if (main_running[target_index(t)])
			continue;
		bool live = false;
		for (auto &s : sessions)
			live |= s->Target() == t;
		if (!live)
			ShowPendingNotices(t);
	}
}

void ReapFinishedSessions()
{
	for (auto it = sessions.begin(); it != sessions.end();) {
		if ((*it)->Finished()) {
			(*it)->Teardown();
			it = sessions.erase(it);
		} else {
			++it;
		}
	}
	show_notices();
}

static void teardown_all()
{
	for (auto &s : sessions) {
		s->ForceStopAndWait(2000000000ULL);
		s->Teardown();
	}
	sessions.clear();
	/* drop pending UI callbacks while this module's code is still loaded */
	DestroyUiContext();
	ClearNotices();
}

static void start_session(SyncTarget target)
{
	ReapFinishedSessions();
	for (auto &s : sessions) {
		if (s->Target() == target)
			s->ForceStopAndWait(2000000000ULL);
	}
	ReapFinishedSessions();
	main_running[target_index(target)] = true;

	const PluginConfig &cfg = GlobalConfig();
	if (!cfg.enabled)
		return;
	std::vector<OutputConfig> outputs;
	for (auto &o : cfg.outputs) {
		if (o.enabled && o.sync == target)
			outputs.push_back(o);
	}
	if (outputs.empty())
		return;

	auto session = SyncSession::Create(target, outputs);
	if (session->Prepare())
		sessions.push_back(session);
	else
		session->Teardown();
}

static void main_stopped(SyncTarget target)
{
	main_running[target_index(target)] = false;
	for (auto &s : sessions) {
		if (s->Target() == target)
			s->OnMainStopped();
	}
	ReapFinishedSessions();
}

static void on_frontend_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTING:
		start_session(SyncTarget::Recording);
		break;
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		main_stopped(SyncTarget::Recording);
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STARTING:
		start_session(SyncTarget::Streaming);
		break;
	case OBS_FRONTEND_EVENT_STREAMING_STOPPED:
		main_stopped(SyncTarget::Streaming);
		break;
	case OBS_FRONTEND_EVENT_FINISHED_LOADING:
		/* test hook (tools/test): open the settings dialog on startup */
		if (getenv("OBS_PROXY_GENERATOR_OPEN_SETTINGS"))
			OpenSettingsDialog();
		break;
	case OBS_FRONTEND_EVENT_SCRIPTING_SHUTDOWN:
	case OBS_FRONTEND_EVENT_EXIT:
		teardown_all();
		break;
	default:
		break;
	}
}

bool obs_module_load(void)
{
	RegisterNullOutput();
	RegisterGateEncoder();
	RegisterAnchorEncoder();
	RegisterObserverOutput();
	RegisterKeeperOutput();
	RegisterSyncMuxOutput();
	RegisterCoreAudioVbrEncoder();
	GlobalConfig() = PluginConfig::Load();
	obs_frontend_add_tools_menu_item(obs_module_text("ToolsMenu"), [](void *) { OpenSettingsDialog(); },
					 nullptr);
	obs_frontend_add_event_callback(on_frontend_event, nullptr);
	obs_log(LOG_INFO, "plugin loaded successfully (version %s)", PLUGIN_VERSION);
	return true;
}

void obs_module_unload(void)
{
	obs_frontend_remove_event_callback(on_frontend_event, nullptr);
	teardown_all();
	obs_log(LOG_INFO, "plugin unloaded");
}
