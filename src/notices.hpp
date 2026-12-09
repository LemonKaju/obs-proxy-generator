#pragma once

#include "config.hpp"

#include <string>

/*
 * Extra outputs that could not be written. Problems are collected while a
 * recording/stream runs (any thread) and shown once it is over, so that a
 * dialog never gets in the way while recording.
 */
void NoteFailure(SyncTarget target, const std::string &label, const char *reason, const char *detail);
/* UI thread: shows (non-modal) and clears what was collected for `target`. */
void ShowPendingNotices(SyncTarget target);
/* UI thread, plugin shutdown: drops pending notices and closes open ones. */
void ClearNotices();
