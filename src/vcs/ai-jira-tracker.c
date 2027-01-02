/*
 * ai-jira-tracker.c - Jira Cloud issues
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * REST API version 2, whose texts are strings: version 3 has the same
 * operations and wants every body as a document tree. Atlassian's OpenAPI
 * description of version 2 (dac-static.atlassian.com/cloud/jira/platform/
 * swagger.v3.json, read 2027-01-01) has each call made here and marks none
 * deprecated: GET issue, GET search/jql, POST comment, GET and POST
 * transitions. Only the older "search" without /jql was withdrawn.
 */

#include "vcs/ai-jira-tracker.h"
#include "vcs/ai-issue-private.h"

#include "core/ai-json-util.h"

#include <string.h>

struct _AiJiraTracker
{
	GObject parent_instance;
	gchar *url;
	gchar *email;
	gchar *token;
};

static void ai_jira_tracker_iface_init(AiIssueTrackerInterface *iface);

/**
 * AiJiraTracker:
 *
 * Jira Cloud.
 */
G_DEFINE_TYPE_WITH_CODE(AiJiraTracker, ai_jira_tracker, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_ISSUE_TRACKER, ai_jira_tracker_iface_init))

#define FIELDS "summary,description,status,assignee,labels"

/* Letters, digits and "_", a dash, a number: nothing that changes a path. */
static gboolean
jira_key_is_valid(const gchar *key, GError **error)
{
	static GRegex *pattern = NULL;
	static gsize once = 0;

	if (g_once_init_enter(&once))
	{
		pattern = g_regex_new("^[A-Za-z][A-Za-z0-9_]*-[1-9][0-9]*$", G_REGEX_DOLLAR_ENDONLY, 0, NULL);
		g_once_init_leave(&once, 1);
	}
	if (g_regex_match(pattern, key, 0, NULL))
		return TRUE;
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A Jira key looks like PROJ-12");
	return FALSE;
}

static gboolean
jira_request(AiJiraTracker *self, const gchar *method, const gchar *path, JsonNode *body, GCancellable *cancellable,
             JsonNode **answer, GError **error)
{
	g_autofree gchar *base = NULL;
	g_autofree gchar *url = NULL;
	gchar *authorization;
	gboolean ok;

	if (self->url == NULL || self->email == NULL || self->token == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
		                    "Jira needs JIRA_URL, JIRA_EMAIL and JIRA_API_TOKEN");
		return FALSE;
	}
	base = ai_issue_base_url(self->url, error);
	if (base == NULL)
		return FALSE;
	url = g_strconcat(base, "/rest/api/2/", path, NULL);
	authorization = ai_issue_basic(self->email, self->token);
	ok = ai_issue_http("Jira", method, url, authorization, body, cancellable, answer, error);
	ai_issue_wipe(&authorization);
	return ok;
}

static AiIssue *
jira_read(AiJiraTracker *self, JsonObject *object)
{
	JsonObject *fields = ai_json_get_object(object, "fields");
	const gchar *key = ai_json_get_string(object, "key", NULL);
	g_autofree gchar *base = ai_issue_base_url(self->url, NULL);
	g_autofree gchar *page = NULL;
	AiIssue *issue;
	JsonArray *array;
	guint i;

	if (key == NULL || fields == NULL)
		return NULL;
	page = g_strdup_printf("%s/browse/%s", base, key);
	issue = ai_issue_make(key, ai_json_get_string(fields, "summary", NULL),
	                      ai_json_get_string(fields, "description", NULL),
	                      ai_json_get_string(ai_json_get_object(fields, "status"), "name", NULL), page,
	                      ai_json_get_string(ai_json_get_object(fields, "assignee"), "displayName", NULL));
	array = ai_json_get_array(fields, "labels");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		ai_issue_add_label(issue, ai_json_array_get_string(array, i, NULL));
	array = ai_json_get_array(ai_json_get_object(fields, "comment"), "comments");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *comment = ai_json_array_get_object(array, i);

		ai_issue_add_comment(issue, ai_json_get_string(ai_json_get_object(comment, "author"), "displayName", NULL),
		                     ai_json_get_string(comment, "body", NULL), ai_json_get_string(comment, "created", NULL));
	}
	return issue;
}

static AiIssue *
jira_get(AiIssueTracker *tracker, const gchar *key, GCancellable *cancellable, GError **error)
{
	AiJiraTracker *self = AI_JIRA_TRACKER(tracker);
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *path = g_strdup_printf("issue/%s?fields=" FIELDS ",comment", key);
	AiIssue *issue;

	if (!jira_key_is_valid(key, error) || !jira_request(self, "GET", path, NULL, cancellable, &answer, error))
		return NULL;
	issue = jira_read(self, ai_issue_object(answer));
	if (issue == NULL)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Jira: the answer is not an issue");
	return issue;
}

#define MINE "assignee = currentUser() AND resolution = Unresolved ORDER BY updated DESC"

/* JQL as it is, and plain words as JQL: no clause is without an operator. */
static gchar *
jira_dup_jql(const gchar *query)
{
	g_autofree gchar *upper = NULL;
	g_autofree gchar *word = NULL;
	GString *quoted;
	const gchar *p;

	if (query == NULL)
		return g_strdup(MINE);
	word = g_strstrip(g_strdup(query));
	if (jira_key_is_valid(word, NULL))
		return g_strdup_printf("key = %s", word);
	upper = g_ascii_strup(word, -1);
	if (strpbrk(word, "=~<>") != NULL || strstr(upper, " IN ") != NULL || strstr(upper, " IN(") != NULL || strstr(upper, " IS ") != NULL ||
	    strstr(upper, " WAS ") != NULL || strstr(upper, " CHANGED") != NULL)
		return g_steal_pointer(&word);
	quoted = g_string_new("text ~ \"");
	for (p = word; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(quoted, '\\');
		g_string_append_c(quoted, g_ascii_iscntrl(*p) ? ' ' : *p);
	}
	g_string_append(quoted, "\" ORDER BY updated DESC");
	return g_string_free(quoted, FALSE);
}

static GList *
jira_search(AiIssueTracker *tracker, const gchar *query, guint limit, GCancellable *cancellable, GError **error)
{
	AiJiraTracker *self = AI_JIRA_TRACKER(tracker);
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *wanted = jira_dup_jql(query);
	g_autofree gchar *jql = g_uri_escape_string(wanted, NULL, FALSE);
	g_autofree gchar *path = g_strdup_printf("search/jql?jql=%s&maxResults=%u&fields=" FIELDS, jql, limit);
	JsonArray *array;
	GList *list = NULL;
	guint i;

	if (!jira_request(self, "GET", path, NULL, cancellable, &answer, error))
		return NULL;
	array = ai_json_get_array(ai_issue_object(answer), "issues");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		AiIssue *issue = jira_read(self, ai_json_array_get_object(array, i));

		if (issue != NULL)
			list = g_list_prepend(list, issue);
	}
	return g_list_reverse(list);
}

static gboolean
jira_comment(AiIssueTracker *tracker, const gchar *key, const gchar *body, GCancellable *cancellable, GError **error)
{
	g_autoptr(JsonNode) data = ai_issue_json("body", body, NULL);
	g_autofree gchar *path = g_strdup_printf("issue/%s/comment", key);

	return jira_key_is_valid(key, error) &&
		jira_request(AI_JIRA_TRACKER(tracker), "POST", path, data, cancellable, NULL, error);
}

/* A workflow has steps and not states: the one that leads to @state, or is
 * called that, is looked for among those this issue can take now. */
static gboolean
jira_set_state(AiIssueTracker *tracker, const gchar *key, const gchar *state, GCancellable *cancellable, GError **error)
{
	AiJiraTracker *self = AI_JIRA_TRACKER(tracker);
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(JsonNode) data = NULL;
	g_autoptr(GString) known = g_string_new(NULL);
	g_autofree gchar *path = g_strdup_printf("issue/%s/transitions", key);
	const gchar *id = NULL;
	JsonArray *array;
	JsonObject *transition;
	guint i;

	if (!jira_key_is_valid(key, error) || !jira_request(self, "GET", path, NULL, cancellable, &answer, error))
		return FALSE;
	array = ai_json_get_array(ai_issue_object(answer), "transitions");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);
		const gchar *to = ai_json_get_string(ai_json_get_object(item, "to"), "name", "");

		if (id == NULL && (g_ascii_strcasecmp(to, state) == 0 ||
		                   g_ascii_strcasecmp(ai_json_get_string(item, "name", ""), state) == 0))
			id = ai_json_get_string(item, "id", NULL);
		g_string_append_printf(known, "%s%s", known->len > 0 ? ", " : "", to);
	}
	if (id == NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s cannot go to '%s'. It can go to: %s", key, state,
		            known->len > 0 ? known->str : "nothing");
		return FALSE;
	}
	transition = json_object_new();
	json_object_set_string_member(transition, "id", id);
	data = ai_issue_json(NULL, NULL);
	json_object_set_object_member(json_node_get_object(data), "transition", transition);
	return jira_request(self, "POST", path, data, cancellable, NULL, error);
}

static gchar *
jira_dup_name(AiIssueTracker *tracker)
{
	(void)tracker;
	return g_strdup("Jira");
}

static void
ai_jira_tracker_iface_init(AiIssueTrackerInterface *iface)
{
	iface->get = jira_get;
	iface->search = jira_search;
	iface->comment = jira_comment;
	iface->set_state = jira_set_state;
	iface->dup_name = jira_dup_name;
}

static void
ai_jira_tracker_finalize(GObject *object)
{
	AiJiraTracker *self = AI_JIRA_TRACKER(object);

	g_free(self->url);
	g_free(self->email);
	ai_issue_wipe(&self->token);
	G_OBJECT_CLASS(ai_jira_tracker_parent_class)->finalize(object);
}

static void
ai_jira_tracker_class_init(AiJiraTrackerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_jira_tracker_finalize;
}

static void
ai_jira_tracker_init(AiJiraTracker *self)
{
	(void)self;
}

/**
 * ai_jira_tracker_new:
 * @url: (nullable): the site, such as `https://example.atlassian.net`; %NULL for `JIRA_URL`
 * @email: (nullable): the account; %NULL for `JIRA_EMAIL`
 * @token: (nullable): an API token; %NULL for `JIRA_API_TOKEN`
 *
 * There is no way to read a credential back: it is sent with each request,
 * to the address given here and nowhere else, and is in no error.
 *
 * Returns: (transfer full): a tracker; what is missing is only an error
 *   when it is used
 */
AiJiraTracker *
ai_jira_tracker_new(const gchar *url, const gchar *email, const gchar *token)
{
	AiJiraTracker *self = g_object_new(AI_TYPE_JIRA_TRACKER, NULL);

	self->url = ai_issue_setting(url, "JIRA_URL");
	self->email = ai_issue_setting(email, "JIRA_EMAIL");
	self->token = ai_issue_setting(token, "JIRA_API_TOKEN");
	return self;
}
