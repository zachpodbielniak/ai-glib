/*
 * ai-issue-private.h - what the issue trackers share
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-issue-private.h is an internal header"
#endif

#include <json-glib/json-glib.h>

#include "vcs/ai-issue-tracker.h"

G_BEGIN_DECLS

/*
 * One request and its JSON answer, on the calling worker. @authorization is
 * the whole header value; neither it nor anything the server says is ever
 * in @error. @answer may be NULL when nothing is expected back.
 */
gboolean ai_issue_http(
	const gchar   *service,
	const gchar   *method,
	const gchar   *url,
	const gchar   *authorization,
	JsonNode      *body,
	GCancellable  *cancellable,
	JsonNode     **answer,
	GError       **error
);

/* "Basic ..." for a user and a secret. */
gchar *ai_issue_basic(const gchar *user, const gchar *secret);

/* The caller's own value, or the variable's, or NULL. */
gchar *ai_issue_setting(const gchar *given, const gchar *variable);

/* A secret that is overwritten before its memory is given back. */
void ai_issue_wipe(gchar **secret);

/* An http or https address without a trailing slash, query or user. */
gchar *ai_issue_base_url(const gchar *url, GError **error);

/*
 * TRUE, with @error set, when @text is the address of an issue that no
 * service keeps any more: Bitbucket Cloud's issues and their API are gone.
 */
gboolean ai_issue_link_is_gone(const gchar *text, GError **error);

/*
 * The key of an issue of a tracker in its address, or NULL for anything
 * else: https://SITE/browse/PROJ-12 is Jira's, and
 * https://linear.app/TEAM/issue/ENG-5/a-title is Linear's. Reads nothing.
 */
gchar *ai_issue_link_dup_key(const gchar *url);

/* The issue at such an address, from the tracker of the environment. Jira's
 * credential goes to JIRA_URL only, so an address elsewhere is refused. */
AiIssue *ai_issue_link_read(const gchar *url, GCancellable *cancellable, GError **error);

AiIssue *ai_issue_make(
	const gchar *key,
	const gchar *title,
	const gchar *body,
	const gchar *state,
	const gchar *url,
	const gchar *assignee
);
void ai_issue_add_label(AiIssue *self, const gchar *label);
void ai_issue_add_comment(AiIssue *self, const gchar *author, const gchar *body, const gchar *created);

JsonObject *ai_issue_object(JsonNode *node);

/* "name", "value", ..., NULL as a JSON object; NULL values are left out. */
JsonNode *ai_issue_json(const gchar *first, ...) G_GNUC_NULL_TERMINATED;

G_END_DECLS
