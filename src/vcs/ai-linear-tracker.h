/*
 * ai-linear-tracker.h - Linear issues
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

#define AI_TYPE_LINEAR_TRACKER (ai_linear_tracker_get_type())
G_DECLARE_FINAL_TYPE(AiLinearTracker, ai_linear_tracker, AI, LINEAR_TRACKER, GObject)

AiLinearTracker *ai_linear_tracker_new(const gchar *token, const gchar *endpoint);

G_END_DECLS
