/*
 * ai-bitbucket-tracker.c - Bitbucket Cloud issues
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The issue tracker of one repository, where it is turned on.
 * developer.atlassian.com/cloud/bitbucket/rest/api-group-issue-tracker.
 */

#include "vcs/ai-bitbucket-tracker.h"
#include "vcs/ai-issue-private.h"

#include "core/ai-json-util.h"

#include <string.h>

struct _AiBitbucketTracker
{
	GObject parent_instance;
	gchar *repository;
	gchar *user;
	gchar *token;
	gchar *endpoint;
};

static void ai_bitbucket_tracker_iface_init(AiIssueTrackerInterface *iface);

G_DEFINE_TYPE_WITH_CODE(AiBitbucketTracker, ai_bitbucket_tracker, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_ISSUE_TRACKER, ai_bitbucket_tracker_iface_init))

static const gchar *const states[] = {
	"new", "open", "resolved", "on hold", "invalid", "duplicate", "wontfix", "closed", NULL
};

static gboolean
bitbucket_request(AiBitbucketTracker *self, const gchar *method, const gchar *path, JsonNode *body,
                  GCancellable *cancellable, JsonNode **answer, GError **error)
{
	g_autofree gchar *base = NULL;
	g_autofree gchar *repository = NULL;
	g_autofree gchar *url = NULL;
	g_auto(GStrv) parts = self->repository != NULL ? g_strsplit(self->repository, "/", -1) : NULL;
	gchar *authorization;
	gboolean ok;

	if (self->token == NULL || parts == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
		                    "Bitbucket needs BITBUCKET_REPOSITORY and BITBUCKET_TOKEN");
		return FALSE;
	}
	if (g_strv_length(parts) != 2 || *parts[0] == '\0' || *parts[1] == '\0' || *parts[0] == '.' || *parts[1] == '.')
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A Bitbucket repository looks like team/app");
		return FALSE;
	}
	base = ai_issue_base_url(self->endpoint, error);
	if (base == NULL)
		return FALSE;
	repository = g_uri_escape_string(self->repository, "/", FALSE);
	url = g_strdup_printf("%s/repositories/%s/issues%s", base, repository, path);
	authorization = self->user != NULL ? ai_issue_basic(self->user, self->token) : g_strconcat("Bearer ", self->token, NULL);
	ok = ai_issue_http("Bitbucket", method, url, authorization, body, cancellable, answer, error);
	ai_issue_wipe(&authorization);
	return ok;
}

/* "12" or "#12". */
static guint64
bitbucket_number(const gchar *key, GError **error)
{
	guint64 number = 0;
	const gchar *digits = *key == '#' ? key + 1 : key;

	if (g_ascii_string_to_unsigned(digits, 10, 1, G_MAXINT32, &number, NULL))
		return number;
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A Bitbucket issue is a number");
	return 0;
}

static AiIssue *
bitbucket_read(JsonObject *object)
{
	gint64 id = ai_json_get_int(object, "id", 0);
	g_autofree gchar *key = g_strdup_printf("%" G_GINT64_FORMAT, id);
	AiIssue *issue;

	if (id <= 0)
		return NULL;
	issue = ai_issue_make(key, ai_json_get_string(object, "title", NULL),
	                      ai_json_get_string(ai_json_get_object(object, "content"), "raw", NULL),
	                      ai_json_get_string(object, "state", NULL),
	                      ai_json_get_string(ai_json_get_object(ai_json_get_object(object, "links"), "html"), "href", NULL),
	                      ai_json_get_string(ai_json_get_object(object, "assignee"), "display_name", NULL));
	ai_issue_add_label(issue, ai_json_get_string(object, "kind", NULL));
	ai_issue_add_label(issue, ai_json_get_string(object, "priority", NULL));
	return issue;
}

static AiIssue *
bitbucket_get(AiIssueTracker *tracker, const gchar *key, GCancellable *cancellable, GError **error)
{
	AiBitbucketTracker *self = AI_BITBUCKET_TRACKER(tracker);
	guint64 number = bitbucket_number(key, error);
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(JsonNode) comments = NULL;
	g_autofree gchar *path = g_strdup_printf("/%" G_GUINT64_FORMAT, number);
	g_autofree gchar *comments_path = g_strconcat(path, "/comments?pagelen=100", NULL);
	g_autoptr(AiIssue) issue = NULL;
	JsonArray *array;
	guint i;

	if (number == 0 || !bitbucket_request(self, "GET", path, NULL, cancellable, &answer, error))
		return NULL;
	issue = bitbucket_read(ai_issue_object(answer));
	if (issue == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Bitbucket: the answer is not an issue");
		return NULL;
	}
	if (!bitbucket_request(self, "GET", comments_path, NULL, cancellable, &comments, error))
		return NULL;
	array = ai_json_get_array(ai_issue_object(comments), "values");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *comment = ai_json_array_get_object(array, i);

		/* A change of state is a comment without text. */
		ai_issue_add_comment(issue, ai_json_get_string(ai_json_get_object(comment, "user"), "display_name", NULL),
		                     ai_json_get_string(ai_json_get_object(comment, "content"), "raw", NULL),
		                     ai_json_get_string(comment, "created_on", NULL));
	}
	return g_steal_pointer(&issue);
}

static GList *
bitbucket_search(AiIssueTracker *tracker, const gchar *query, guint limit, GCancellable *cancellable, GError **error)
{
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(GString) filter = g_string_new("title ~ \"");
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *path = NULL;
	const gchar *p;
	JsonArray *array;
	GList *list = NULL;
	guint i;

	for (p = query; *p != '\0'; p++)
	{
		if (*p == '"' || *p == '\\')
			g_string_append_c(filter, '\\');
		g_string_append_c(filter, *p);
	}
	g_string_append_c(filter, '"');
	escaped = g_uri_escape_string(filter->str, NULL, FALSE);
	path = g_strdup_printf("?pagelen=%u&q=%s", limit, escaped);
	if (!bitbucket_request(AI_BITBUCKET_TRACKER(tracker), "GET", path, NULL, cancellable, &answer, error))
		return NULL;
	array = ai_json_get_array(ai_issue_object(answer), "values");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		AiIssue *issue = bitbucket_read(ai_json_array_get_object(array, i));

		if (issue != NULL)
			list = g_list_prepend(list, issue);
	}
	return g_list_reverse(list);
}

static gboolean
bitbucket_comment(AiIssueTracker *tracker, const gchar *key, const gchar *body, GCancellable *cancellable,
                  GError **error)
{
	guint64 number = bitbucket_number(key, error);
	g_autoptr(JsonNode) data = ai_issue_json(NULL, NULL);
	g_autofree gchar *path = g_strdup_printf("/%" G_GUINT64_FORMAT "/comments", number);
	g_autofree gchar *valid = g_utf8_make_valid(body, -1);
	JsonObject *content = json_object_new();

	json_object_set_string_member(content, "raw", valid);
	json_object_set_object_member(json_node_get_object(data), "content", content);
	return number != 0 &&
		bitbucket_request(AI_BITBUCKET_TRACKER(tracker), "POST", path, data, cancellable, NULL, error);
}

static gboolean
bitbucket_set_state(AiIssueTracker *tracker, const gchar *key, const gchar *state, GCancellable *cancellable,
                    GError **error)
{
	guint64 number = bitbucket_number(key, error);
	g_autofree gchar *lower = g_ascii_strdown(state, -1);
	g_autofree gchar *path = g_strdup_printf("/%" G_GUINT64_FORMAT, number);
	g_autoptr(JsonNode) data = ai_issue_json("state", lower, NULL);

	if (number == 0)
		return FALSE;
	if (!g_strv_contains(states, lower))
	{
		g_autofree gchar *known = g_strjoinv(", ", (gchar **)states);

		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s cannot go to '%s'. It can go to: %s", key, state, known);
		return FALSE;
	}
	return bitbucket_request(AI_BITBUCKET_TRACKER(tracker), "PUT", path, data, cancellable, NULL, error);
}

static gchar *
bitbucket_dup_name(AiIssueTracker *tracker)
{
	(void)tracker;
	return g_strdup("Bitbucket");
}

static void
ai_bitbucket_tracker_iface_init(AiIssueTrackerInterface *iface)
{
	iface->get = bitbucket_get;
	iface->search = bitbucket_search;
	iface->comment = bitbucket_comment;
	iface->set_state = bitbucket_set_state;
	iface->dup_name = bitbucket_dup_name;
}

static void
ai_bitbucket_tracker_finalize(GObject *object)
{
	AiBitbucketTracker *self = AI_BITBUCKET_TRACKER(object);

	g_free(self->repository);
	g_free(self->user);
	ai_issue_wipe(&self->token);
	g_free(self->endpoint);
	G_OBJECT_CLASS(ai_bitbucket_tracker_parent_class)->finalize(object);
}

static void
ai_bitbucket_tracker_class_init(AiBitbucketTrackerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_bitbucket_tracker_finalize;
}

static void
ai_bitbucket_tracker_init(AiBitbucketTracker *self)
{
	(void)self;
}

/**
 * ai_bitbucket_tracker_new:
 * @repository: (nullable): workspace and repository, such as `team/app`; %NULL for `BITBUCKET_REPOSITORY`
 * @user: (nullable): the e-mail address of the Atlassian account an API token belongs to; without one the token is sent as a bearer token; %NULL for `BITBUCKET_USERNAME`
 * @token: (nullable): an API token with @user, or an access token; %NULL for `BITBUCKET_TOKEN`
 * @endpoint: (nullable): the API's address; %NULL for `BITBUCKET_API_URL`, or else https://api.bitbucket.org/2.0
 *
 * Atlassian announced the end of Bitbucket Cloud's issue tracker, and of
 * this API with it, for 20 August 2026. Against api.bitbucket.org expect
 * every request to fail.
 *
 * There is no way to read a credential back: it is sent with each request,
 * to the address given here and nowhere else, and is in no error.
 *
 * Returns: (transfer full): a tracker; what is missing is only an error
 *   when it is used
 */
AiBitbucketTracker *
ai_bitbucket_tracker_new(const gchar *repository, const gchar *user, const gchar *token, const gchar *endpoint)
{
	AiBitbucketTracker *self = g_object_new(AI_TYPE_BITBUCKET_TRACKER, NULL);

	self->repository = ai_issue_setting(repository, "BITBUCKET_REPOSITORY");
	self->user = ai_issue_setting(user, "BITBUCKET_USERNAME");
	self->token = ai_issue_setting(token, "BITBUCKET_TOKEN");
	self->endpoint = ai_issue_setting(endpoint, "BITBUCKET_API_URL");
	if (self->endpoint == NULL)
		self->endpoint = g_strdup("https://api.bitbucket.org/2.0");
	return self;
}
