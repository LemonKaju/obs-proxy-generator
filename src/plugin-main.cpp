/*
obs-proxy-recorder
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

#include "sync-session.hpp"

#include <memory>
#include <vector>

OBS_DECLARE_MODULE()
OBS_MODULE_USE_DEFAULT_LOCALE(PLUGIN_NAME, "en-US")

void RegisterNullOutput();
void RegisterGateEncoder();

/* Accessed on the UI thread only. */
static std::vector<std::shared_ptr<SyncSession>> sessions;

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
}

static void teardown_all()
{
	for (auto &s : sessions) {
		s->ForceStopAndWait(2000000000ULL);
		s->Teardown();
	}
	sessions.clear();
}

static void on_frontend_event(enum obs_frontend_event event, void *)
{
	switch (event) {
	case OBS_FRONTEND_EVENT_RECORDING_STARTING: {
		ReapFinishedSessions();
		for (auto &s : sessions)
			s->ForceStopAndWait(2000000000ULL);
		ReapFinishedSessions();

		auto session = SyncSession::Create();
		if (session->Prepare())
			sessions.push_back(session);
		else
			session->Teardown();
		break;
	}
	case OBS_FRONTEND_EVENT_RECORDING_STOPPED:
		for (auto &s : sessions)
			s->OnMainStopped();
		ReapFinishedSessions();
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
	RegisterSyncMuxOutput();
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
