/*
 * ai-model-live.c - Model lists two CLIs give and their clients do not read
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * codex answers `model/list` on `codex app-server` (its schema is what
 * `codex app-server generate-json-schema` writes; checked against codex
 * 0.163.0, signed out).  grok prints `grok models` (checked against grok
 * 1.0.122).  Neither runs a model, and neither is started in a project, so
 * no project's configuration, hooks or MCP servers are read.
 */

#include "config.h"

#include <string.h>
#include <json-glib/json-glib.h>

#include "core/ai-cli-client-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-model-info-private.h"
#include "core/ai-probe-private.h"
#include "providers/ai-codex-cli-client.h"
#include "providers/ai-grok-build-client.h"

/* The id of the model/list request; 1 is the handshake. */
#define CODEX_LIST_ID (2)

static const gchar codex_questions[] =
	"{\"id\":1,\"method\":\"initialize\",\"params\":{\"clientInfo\":"
	"{\"name\":\"ai-glib\",\"title\":\"ai-glib\",\"version\":\"1\"}}}\n"
	"{\"method\":\"initialized\"}\n"
	"{\"id\":2,\"method\":\"model/list\",\"params\":{\"limit\":200}}\n";

typedef struct
{
	GSubprocessLauncher *launcher;
	gchar               *explicit_path;
	gchar               *name;
	guint                timeout_ms;
	gboolean             codex;
} LiveJob;

static void
live_job_free(gpointer data)
{
	LiveJob *job = data;

	g_object_unref(job->launcher);
	g_free(job->explicit_path);
	g_free(job->name);
	g_free(job);
}

static GPtrArray *
new_models(void)
{
	return g_ptr_array_new_with_free_func((GDestroyNotify)ai_model_info_unref);
}

GPtrArray *
ai_model_live_parse_grok(const gchar *text)
{
	GPtrArray *models = new_models();
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	guint i;

	for (i = 0; lines[i] != NULL; i++)
	{
		gchar *line = g_strstrip(lines[i]);
		AiModelInfo *info;
		gchar *end;

		/* "* grok-4.6 (default)" or "- grok-4.5". */
		if ((line[0] != '*' && line[0] != '-') || line[1] != ' ')
			continue;
		line = g_strchug(line + 2);
		end = strchr(line, ' ');
		if (end != NULL)
			*end++ = '\0';
		/* The list has the image and video models too. */
		if (line[0] == '\0' || g_str_has_prefix(line, "grok-imagine"))
			continue;
		info = ai_model_info_new_internal("grok-build", line, AI_MODEL_ORIGIN_LIVE);
		info->is_default = end != NULL && strstr(end, "(default)") != NULL;
		g_ptr_array_add(models, info);
	}

	return models;
}

/* A JSON array of strings, or of objects with a string in @member. */
static gchar **
dup_words(JsonArray *array, const gchar *member)
{
	GPtrArray *words;
	guint n = array != NULL ? json_array_get_length(array) : 0;
	guint i;

	if (n == 0)
		return NULL;
	words = g_ptr_array_new();
	for (i = 0; i < n; i++)
	{
		const gchar *word = member != NULL
			? ai_json_get_string(ai_json_array_get_object(array, i), member, NULL)
			: ai_json_array_get_string(array, i, NULL);

		if (word != NULL && word[0] != '\0')
			g_ptr_array_add(words, g_strdup(word));
	}
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

static AiModelInfo *
codex_model(JsonObject *entry)
{
	const gchar *id = ai_json_get_string(entry, "id", NULL);
	AiModelInfo *info;

	if (id == NULL || id[0] == '\0' || ai_json_get_boolean(entry, "hidden", FALSE))
		return NULL;

	info = ai_model_info_new_internal("codex-cli", id, AI_MODEL_ORIGIN_LIVE);
	info->name = g_strdup(ai_json_get_string(entry, "displayName", NULL));
	info->default_effort =
		g_strdup(ai_json_get_string(entry, "defaultReasoningEffort", NULL));
	info->efforts = dup_words(ai_json_get_array(entry, "supportedReasoningEfforts"),
	                          "reasoningEffort");
	info->input = dup_words(ai_json_get_array(entry, "inputModalities"), NULL);
	info->replacement = g_strdup(ai_json_get_string(entry, "upgrade", NULL));
	info->is_default = ai_json_get_boolean(entry, "isDefault", FALSE);

	return info;
}

/* The answer to model/list on this line, or NULL.  @parser keeps it. */
static JsonObject *
codex_answer(JsonParser *parser, const gchar *line)
{
	JsonObject *obj;

	if (line[0] != '{' || !json_parser_load_from_data(parser, line, -1, NULL))
		return NULL;
	obj = ai_json_root_object(parser);
	if (ai_json_get_int(obj, "id", 0) != CODEX_LIST_ID ||
	    ai_json_get_node(obj, "method") != NULL)
		return NULL;

	return obj;
}

GPtrArray *
ai_model_live_parse_codex(const gchar *text, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
	JsonObject *answer = NULL;
	JsonArray *data;
	GPtrArray *models;
	guint n;
	guint i;

	for (i = 0; lines[i] != NULL && answer == NULL; i++)
		answer = codex_answer(parser, lines[i]);
	data = ai_json_get_array(ai_json_get_object(answer, "result"), "data");
	if (data == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		            "codex gave no model list: %s",
		            ai_json_get_string(ai_json_get_object(answer, "error"),
		                               "message", "no answer to model/list"));
		return NULL;
	}

	models = new_models();
	n = json_array_get_length(data);
	for (i = 0; i < n; i++)
	{
		AiModelInfo *info = codex_model(ai_json_array_get_object(data, i));

		if (info != NULL)
			g_ptr_array_add(models, info);
	}

	return models;
}

/* codex app-server stays up: done when the line with our answer is whole. */
static gboolean
codex_answered(const GString *out, gpointer user_data)
{
	gsize *scanned = user_data;

	for (;;)
	{
		const gchar *line = out->str + *scanned;
		const gchar *end = memchr(line, '\n', out->len - *scanned);
		g_autoptr(JsonParser) parser = NULL;
		g_autofree gchar *copy = NULL;

		if (end == NULL)
			return FALSE;
		copy = g_strndup(line, (gsize)(end - line));
		*scanned = (gsize)(end + 1 - out->str);
		parser = json_parser_new();
		if (codex_answer(parser, copy) != NULL)
			return TRUE;
	}
}

static void
live_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	static const gchar * const codex_args[] = { "app-server", NULL };
	static const gchar * const grok_args[] = { "models", NULL };
	LiveJob *job = data;
	g_auto(AiProbeResult) result = { 0 };
	g_autofree gchar *path = NULL;
	const gchar *argv[3];
	GPtrArray *models;
	GError *error = NULL;
	gsize scanned = 0;

	(void)source;

	path = ai_cli_client_executable_check(job->explicit_path, job->name,
	                                      cancellable, &error);
	if (path == NULL)
	{
		g_task_return_error(task, error);
		return;
	}
	argv[0] = path;
	argv[1] = job->codex ? codex_args[0] : grok_args[0];
	argv[2] = NULL;
	if (!ai_probe_run(job->launcher, argv, job->codex ? codex_questions : NULL,
	                  job->codex ? codex_answered : NULL, &scanned,
	                  job->timeout_ms, cancellable, &result, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	if (result.timed_out)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_TIMEOUT,
		                        "%s did not list its models in %u seconds",
		                        job->name != NULL ? job->name : path,
		                        job->timeout_ms / 1000);
		return;
	}

	models = job->codex ? ai_model_live_parse_codex(result.out, &error)
	                    : ai_model_live_parse_grok(result.out);
	if (models != NULL && models->len == 0)
	{
		g_ptr_array_unref(models);
		models = NULL;
		g_set_error(&error, AI_ERROR, AI_ERROR_CLI_PARSE_ERROR,
		            "%s listed no models", job->name != NULL ? job->name : path);
	}
	if (models == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, models, (GDestroyNotify)g_ptr_array_unref);
}

gboolean
ai_model_live_supported(AiCliClient *client)
{
	return AI_IS_CODEX_CLI_CLIENT(client) || AI_IS_GROK_BUILD_CLIENT(client);
}

void
ai_model_live_list_async(
	AiCliClient         *client,
	guint                timeout_ms,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = g_task_new(client, cancellable, callback, user_data);
	LiveJob *job = g_new0(LiveJob, 1);
	GError *error = NULL;

	/* The client is read here; the worker gets copies. */
	job->codex = AI_IS_CODEX_CLI_CLIENT(client);
	job->timeout_ms = timeout_ms;
	job->launcher = ai_cli_client_create_launcher(client,
		(job->codex ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0) |
		G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
	g_subprocess_launcher_set_cwd(job->launcher, "/");
	g_task_set_task_data(task, job, live_job_free);
	if (!ai_cli_client_executable_lookup(client, &job->explicit_path, &job->name,
	                                     &error))
	{
		g_task_return_error(task, error);
		return;
	}
	g_task_run_in_thread(task, live_thread);
}

GPtrArray *
ai_model_live_list_finish(
	AiCliClient   *client,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(g_task_is_valid(result, client), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}
