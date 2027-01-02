/*
 * ai-linear-tracker.c - Linear issues
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One GraphQL endpoint. Values travel as variables and never as part of a
 * query. An error comes with HTTP 200 and an `errors` member.
 * linear.app/developers/graphql. Queries, mutations and fields are those of
 * packages/sdk/src/schema.graphql in Linear's own SDK, read 2027-01-01:
 * searchIssues(term: String!, first: Int), which took the place of the
 * deprecated issueSearch and may be asked thirty times a minute.
 */

#include "vcs/ai-linear-tracker.h"
#include "vcs/ai-issue-private.h"

#include "core/ai-json-util.h"

#include <string.h>

struct _AiLinearTracker
{
	GObject parent_instance;
	gchar *token;
	gchar *endpoint;
};

static void ai_linear_tracker_iface_init(AiIssueTrackerInterface *iface);

/**
 * AiLinearTracker:
 *
 * Linear.
 */
G_DEFINE_TYPE_WITH_CODE(AiLinearTracker, ai_linear_tracker, G_TYPE_OBJECT,
	G_IMPLEMENT_INTERFACE(AI_TYPE_ISSUE_TRACKER, ai_linear_tracker_iface_init))

#define FIELDS "id identifier title description url state{name} assignee{name} labels{nodes{name}}"

/* @variables is taken. */
static JsonNode *
linear_request(AiLinearTracker *self, const gchar *query, JsonObject *variables, GCancellable *cancellable,
               GError **error)
{
	g_autoptr(JsonNode) data = ai_issue_json("query", query, NULL);
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *url = NULL;
	gchar *authorization;
	JsonObject *result;
	JsonNode *node;
	gboolean ok;

	json_object_set_object_member(json_node_get_object(data), "variables", variables);
	if (self->token == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "Linear needs LINEAR_API_KEY");
		return NULL;
	}
	url = ai_issue_base_url(self->endpoint, error);
	if (url == NULL)
		return NULL;
	/* A personal key is sent as it is, anything else as a bearer token. */
	authorization = g_strconcat(g_str_has_prefix(self->token, "lin_api_") ? "" : "Bearer ", self->token, NULL);
	ok = ai_issue_http("Linear", "POST", url, authorization, data, cancellable, &answer, error);
	ai_issue_wipe(&authorization);
	if (!ok)
		return NULL;
	result = ai_json_get_object(ai_issue_object(answer), "data");
	if (json_object_has_member(ai_issue_object(answer), "errors") || result == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Linear: the request was refused");
		return NULL;
	}
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_set_object(node, result);
	return node;
}

static AiIssue *
linear_read(JsonObject *object)
{
	const gchar *key = ai_json_get_string(object, "identifier", NULL);
	AiIssue *issue;
	JsonArray *array;
	guint i;

	if (key == NULL)
		return NULL;
	issue = ai_issue_make(key, ai_json_get_string(object, "title", NULL), ai_json_get_string(object, "description", NULL),
	                      ai_json_get_string(ai_json_get_object(object, "state"), "name", NULL),
	                      ai_json_get_string(object, "url", NULL),
	                      ai_json_get_string(ai_json_get_object(object, "assignee"), "name", NULL));
	array = ai_json_get_array(ai_json_get_object(object, "labels"), "nodes");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		ai_issue_add_label(issue, ai_json_get_string(ai_json_array_get_object(array, i), "name", NULL));
	array = ai_json_get_array(ai_json_get_object(object, "comments"), "nodes");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *comment = ai_json_array_get_object(array, i);

		ai_issue_add_comment(issue, ai_json_get_string(ai_json_get_object(comment, "user"), "name", NULL),
		                     ai_json_get_string(comment, "body", NULL), ai_json_get_string(comment, "createdAt", NULL));
	}
	return issue;
}

static JsonObject *
linear_variable(const gchar *name, const gchar *value)
{
	JsonObject *variables = json_object_new();
	g_autofree gchar *valid = g_utf8_make_valid(value, -1);

	json_object_set_string_member(variables, name, valid);
	return variables;
}

/* The issue with @fields more; its "id" is there when this is not NULL. */
static JsonNode *
linear_fetch(AiLinearTracker *self, const gchar *key, const gchar *fields, JsonObject **object,
             GCancellable *cancellable, GError **error)
{
	g_autofree gchar *query = g_strdup_printf("query($id:String!){issue(id:$id){" FIELDS " %s}}", fields);
	g_autoptr(JsonNode) data = linear_request(self, query, linear_variable("id", key), cancellable, error);

	if (data == NULL)
		return NULL;
	*object = ai_json_get_object(ai_issue_object(data), "issue");
	if (ai_json_get_string(*object, "id", NULL) == NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Linear: there is no issue %s", key);
		return NULL;
	}
	return g_steal_pointer(&data);
}

static AiIssue *
linear_get(AiIssueTracker *tracker, const gchar *key, GCancellable *cancellable, GError **error)
{
	JsonObject *object = NULL;
	g_autoptr(JsonNode) data = linear_fetch(AI_LINEAR_TRACKER(tracker), key,
	                                        "comments(first:100){nodes{body createdAt user{name}}}", &object,
	                                        cancellable, error);
	AiIssue *issue = data != NULL ? linear_read(object) : NULL;

	if (data != NULL && issue == NULL)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Linear: the answer is not an issue");
	return issue;
}

static GList *
linear_search(AiIssueTracker *tracker, const gchar *query, guint limit, GCancellable *cancellable, GError **error)
{
	JsonObject *variables = query != NULL ? linear_variable("term", query) : json_object_new();
	g_autoptr(JsonNode) data = NULL;
	JsonArray *array;
	GList *list = NULL;
	guint i;

	json_object_set_int_member(variables, "first", limit);
	data = linear_request(AI_LINEAR_TRACKER(tracker), query != NULL
	                      ? "query($term:String!,$first:Int){searchIssues(term:$term,first:$first){nodes{" FIELDS "}}}"
	                      : "query($first:Int){viewer{assignedIssues(first:$first,orderBy:updatedAt,"
	                        "filter:{state:{type:{nin:[\"completed\",\"canceled\"]}}}){nodes{" FIELDS "}}}}",
	                      variables, cancellable, error);
	if (data == NULL)
		return NULL;
	array = ai_json_get_array(query != NULL ? ai_json_get_object(ai_issue_object(data), "searchIssues")
	                          : ai_json_get_object(ai_json_get_object(ai_issue_object(data), "viewer"), "assignedIssues"), "nodes");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		AiIssue *issue = linear_read(ai_json_array_get_object(array, i));

		if (issue != NULL)
			list = g_list_prepend(list, issue);
	}
	return g_list_reverse(list);
}

static gboolean
linear_succeeded(JsonNode *data, const gchar *mutation, GError **error)
{
	if (data == NULL)
		return FALSE;
	if (ai_json_get_boolean(ai_json_get_object(ai_issue_object(data), mutation), "success", FALSE))
		return TRUE;
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "Linear did not confirm the change");
	return FALSE;
}

static gboolean
linear_comment(AiIssueTracker *tracker, const gchar *key, const gchar *body, GCancellable *cancellable, GError **error)
{
	AiLinearTracker *self = AI_LINEAR_TRACKER(tracker);
	JsonObject *object = NULL;
	JsonObject *variables;
	g_autoptr(JsonNode) issue = linear_fetch(self, key, "", &object, cancellable, error);
	g_autoptr(JsonNode) data = NULL;

	if (issue == NULL)
		return FALSE;
	variables = linear_variable("body", body);
	json_object_set_string_member(variables, "id", ai_json_get_string(object, "id", ""));
	data = linear_request(self, "mutation($id:String!,$body:String!){commentCreate(input:{issueId:$id,body:$body}){success}}",
	                      variables, cancellable, error);
	return linear_succeeded(data, "commentCreate", error);
}

static gboolean
linear_set_state(AiIssueTracker *tracker, const gchar *key, const gchar *state, GCancellable *cancellable, GError **error)
{
	AiLinearTracker *self = AI_LINEAR_TRACKER(tracker);
	JsonObject *object = NULL;
	JsonObject *variables;
	g_autoptr(JsonNode) issue = linear_fetch(self, key, "team{states{nodes{id name}}}", &object, cancellable, error);
	g_autoptr(JsonNode) data = NULL;
	g_autoptr(GString) known = g_string_new(NULL);
	const gchar *state_id = NULL;
	JsonArray *array;
	guint i;

	if (issue == NULL)
		return FALSE;
	array = ai_json_get_array(ai_json_get_object(ai_json_get_object(object, "team"), "states"), "nodes");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *item = ai_json_array_get_object(array, i);
		const gchar *name = ai_json_get_string(item, "name", "");

		if (state_id == NULL && g_ascii_strcasecmp(name, state) == 0)
			state_id = ai_json_get_string(item, "id", NULL);
		g_string_append_printf(known, "%s%s", known->len > 0 ? ", " : "", name);
	}
	if (state_id == NULL)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "%s cannot go to '%s'. It can go to: %s", key, state,
		            known->len > 0 ? known->str : "nothing");
		return FALSE;
	}
	variables = linear_variable("state", state_id);
	json_object_set_string_member(variables, "id", ai_json_get_string(object, "id", ""));
	data = linear_request(self, "mutation($id:String!,$state:String!){issueUpdate(id:$id,input:{stateId:$state}){success}}",
	                      variables, cancellable, error);
	return linear_succeeded(data, "issueUpdate", error);
}

static gchar *
linear_dup_name(AiIssueTracker *tracker)
{
	(void)tracker;
	return g_strdup("Linear");
}

static void
ai_linear_tracker_iface_init(AiIssueTrackerInterface *iface)
{
	iface->get = linear_get;
	iface->search = linear_search;
	iface->comment = linear_comment;
	iface->set_state = linear_set_state;
	iface->dup_name = linear_dup_name;
}

static void
ai_linear_tracker_finalize(GObject *object)
{
	AiLinearTracker *self = AI_LINEAR_TRACKER(object);

	ai_issue_wipe(&self->token);
	g_free(self->endpoint);
	G_OBJECT_CLASS(ai_linear_tracker_parent_class)->finalize(object);
}

static void
ai_linear_tracker_class_init(AiLinearTrackerClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_linear_tracker_finalize;
}

static void
ai_linear_tracker_init(AiLinearTracker *self)
{
	(void)self;
}

/**
 * ai_linear_tracker_new:
 * @token: (nullable): an API key, or an OAuth token; %NULL for `LINEAR_API_KEY`
 * @endpoint: (nullable): the API's address; %NULL for `LINEAR_API_URL`, or else https://api.linear.app/graphql
 *
 * There is no way to read a credential back: it is sent with each request,
 * to the address given here and nowhere else, and is in no error.
 *
 * Returns: (transfer full): a tracker; what is missing is only an error
 *   when it is used
 */
AiLinearTracker *
ai_linear_tracker_new(const gchar *token, const gchar *endpoint)
{
	AiLinearTracker *self = g_object_new(AI_TYPE_LINEAR_TRACKER, NULL);

	self->token = ai_issue_setting(token, "LINEAR_API_KEY");
	self->endpoint = ai_issue_setting(endpoint, "LINEAR_API_URL");
	if (self->endpoint == NULL)
		self->endpoint = g_strdup("https://api.linear.app/graphql");
	return self;
}
