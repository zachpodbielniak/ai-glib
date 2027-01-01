/*
 * ai-bitbucket-tracker.h - Bitbucket Cloud issues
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

#define AI_TYPE_BITBUCKET_TRACKER (ai_bitbucket_tracker_get_type())
G_DECLARE_FINAL_TYPE(AiBitbucketTracker, ai_bitbucket_tracker, AI, BITBUCKET_TRACKER, GObject)

AiBitbucketTracker *ai_bitbucket_tracker_new(const gchar *repository, const gchar *user, const gchar *token, const gchar *endpoint);

G_END_DECLS
