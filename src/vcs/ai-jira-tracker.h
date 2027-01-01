/*
 * ai-jira-tracker.h - Jira Cloud issues
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include "vcs/ai-issue-tracker.h"

G_BEGIN_DECLS

#define AI_TYPE_JIRA_TRACKER (ai_jira_tracker_get_type())
G_DECLARE_FINAL_TYPE(AiJiraTracker, ai_jira_tracker, AI, JIRA_TRACKER, GObject)

AiJiraTracker *ai_jira_tracker_new(const gchar *url, const gchar *email, const gchar *token);

G_END_DECLS
