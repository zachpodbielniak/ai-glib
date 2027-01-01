/*
 * ai-watch-forge.c - Reads a pull request through gh, glab or tea
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The same connectors, routing and limits as the linked-work reader in
 * harness/ai-work-session.c, for the same reason: the person's own login
 * is used and no token is ever handled here. That reader returns text for
 * a model; a watch needs checks, reviews and mergeability as values, so
 * it asks its own questions. Everything here runs on a worker.
 *
 * GitHub answers a conditional request with 304 at no cost against its
 * rate limit, so once a head is known three of those come first and the
 * full read only when one of them changed.
 */

#include "config.h"

#include <stdlib.h>
#include <string.h>

#include "automation/ai-automation-private.h"
#include "automation/ai-watch-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-subprocess-util.h"
#include "harness/ai-work-session.h"

#define CONNECTOR_TIMEOUT_MS 20000
#define RESPONSE_MAX         (4 * 1024 * 1024)
#define BODY_MAX             (16 * 1024)

typedef enum
{
	FORGE_GITHUB,
	FORGE_GITLAB,
	FORGE_GITEA
} Forge;

typedef struct
{
	Forge  forge;
	gchar *host;     /* with a port when it is not the scheme's */
	gchar *base;     /* scheme://host */
	gchar *repo;
	gchar *number;
} Address;

static void
address_clear(Address *address)
{
	g_free(address->host);
	g_free(address->base);
	g_free(address->repo);
	g_free(address->number);
}

static void
check_free(gpointer data)
{
	AiWatchCheck *check = data;

	g_free(check->name);
	g_free(check);
}

static void
remark_free(gpointer data)
{
	AiWatchRemark *remark = data;

	g_free(remark->id);
	g_free(remark->author);
	g_free(remark->verdict);
	g_free(remark->body);
	g_free(remark);
}

AiWatchSnapshot *
ai_watch_snapshot_new(void)
{
	AiWatchSnapshot *snapshot = g_new0(AiWatchSnapshot, 1);

	snapshot->conflict = -1;
	snapshot->checks = g_ptr_array_new_with_free_func(check_free);
	snapshot->remarks = g_ptr_array_new_with_free_func(remark_free);
	return snapshot;
}

void
ai_watch_snapshot_free(AiWatchSnapshot *snapshot)
{
	if (snapshot == NULL)
		return;

	g_free(snapshot->title);
	g_free(snapshot->head);
	g_free(snapshot->comments_error);
	g_ptr_array_unref(snapshot->checks);
	g_ptr_array_unref(snapshot->remarks);
	g_free(snapshot);
}

/*
 * The linked-work registry's own rule decides what a valid link is, so a
 * URL that can be linked can be watched; an issue has nothing to watch.
 */
gboolean
ai_watch_forge_check_url(const gchar *url, gchar **canonical, GError **error)
{
	g_autoptr(AiWorkSession) checker = g_object_new(AI_TYPE_WORK_SESSION, NULL);
	g_auto(GStrv)            links = NULL;
	g_autoptr(GError)        local = NULL;

	if (url == NULL || !ai_work_session_add_link(checker, url, &local))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "Watch a full pull or merge request URL, without credentials, query or fragment.");
		return FALSE;
	}

	links = ai_work_session_dup_links(checker);

	if (strstr(links[0], "/issues/") != NULL && strstr(links[0], "/pull") == NULL &&
	    strstr(links[0], "/merge_requests/") == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		                    "An issue cannot be watched, only a pull or merge request.");
		return FALSE;
	}

	*canonical = g_strdup(links[0]);
	return TRUE;
}

static void
address_parse(const gchar *url, Address *address)
{
	g_autoptr(GUri)   uri = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
	g_autofree gchar *path = g_strdup(g_uri_get_path(uri));
	gchar            *number = strrchr(path, '/');
	gchar            *kind;

	*number++ = '\0';
	kind = strrchr(path, '/');
	*kind++ = '\0';

	if (g_str_has_suffix(path, "/-"))
		path[strlen(path) - 2] = '\0';

	/* GitHub says /pull/N, Forgejo and Gitea /pulls/N. */
	address->forge = g_str_equal(kind, "merge_requests") ? FORGE_GITLAB
		: g_str_equal(kind, "pull") ? FORGE_GITHUB : FORGE_GITEA;
	address->host = g_uri_get_port(uri) < 0 ? g_strdup(g_uri_get_host(uri))
		: g_strdup_printf("%s:%d", g_uri_get_host(uri), g_uri_get_port(uri));
	address->base = g_strdup_printf("%s://%s", g_uri_get_scheme(uri), address->host);
	address->repo = g_strdup(path + 1);
	address->number = g_strdup(number);
}

/*
 * One connector call: argv, never a shell, and never its stderr in an
 * error, which can hold a token. @out_ok is set instead of an error when
 * the caller wants the output of a call that exited non-zero.
 */
static gchar *
call(const gchar *const *argv, GCancellable *cancellable, gboolean *out_ok, GError **error)
{
	g_autoptr(GSubprocess) child = NULL;
	g_autofree gchar      *output = NULL;
	g_autofree gchar      *diagnostic = NULL;
	g_autofree gchar      *lower = NULL;
	g_autoptr(GError)      local = NULL;
	const gchar           *reason = "the connector failed";
	AiError                code = AI_ERROR_SERVICE_UNAVAILABLE;

	child = g_subprocess_newv(argv, G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE, &local);

	if (child == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CLI_NOT_FOUND, "%s is not installed", argv[0]);
		return NULL;
	}

	if (!ai_subprocess_communicate_utf8_bounded(child, NULL, CONNECTOR_TIMEOUT_MS, cancellable, &output,
	                                            &diagnostic, &local))
	{
		g_propagate_error(error, g_steal_pointer(&local));
		return NULL;
	}

	if (output != NULL && strlen(output) > RESPONSE_MAX)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "%s answered with more than 4 MiB", argv[0]);
		return NULL;
	}

	if (out_ok != NULL)
	{
		*out_ok = g_subprocess_get_successful(child);
		return output != NULL ? g_steal_pointer(&output) : g_strdup("");
	}

	if (g_subprocess_get_successful(child))
		return output != NULL ? g_steal_pointer(&output) : g_strdup("");

	lower = g_ascii_strdown(diagnostic != NULL ? diagnostic : "", -1);

	if (strstr(lower, "404") != NULL || strstr(lower, "not found") != NULL)
		reason = "not found, or not visible to this account";
	else if (strstr(lower, "401") != NULL || strstr(lower, "403") != NULL || strstr(lower, "auth") != NULL ||
	         strstr(lower, "login") != NULL)
	{
		reason = "sign in to it for this host";
		code = AI_ERROR_INVALID_API_KEY;
	}

	g_set_error(error, AI_ERROR, code, "%s: %s", argv[0], reason);
	return NULL;
}

static JsonParser *
parse(const gchar *text, GError **error, const gchar *who)
{
	g_autoptr(JsonParser) parser = json_parser_new();

	if (text != NULL && json_parser_load_from_data(parser, text, -1, NULL) && json_parser_get_root(parser) != NULL)
		return g_steal_pointer(&parser);

	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "%s did not answer with JSON", who);
	return NULL;
}

static JsonArray *
root_array(JsonParser *parser)
{
	JsonNode *root = parser != NULL ? json_parser_get_root(parser) : NULL;

	return root != NULL && JSON_NODE_HOLDS_ARRAY(root) ? json_node_get_array(root) : NULL;
}

static void
add_check(AiWatchSnapshot *snapshot, const gchar *name, const gchar *state)
{
	static const gchar *const PASSED[] = { "success", "neutral", "skipped", "manual", "warning", NULL };
	static const gchar *const FAILED[] = {
		"failure", "failed", "error", "cancelled", "canceled", "timed_out", "startup_failure", NULL
	};
	g_autofree gchar *lower = g_ascii_strdown(state != NULL ? state : "", -1);
	AiWatchCheck     *check = g_new0(AiWatchCheck, 1);

	check->name = ai_automation_clean_line(name, 100);
	check->state = g_strv_contains(PASSED, lower) ? AI_WATCH_CHECK_PASSED
		: g_strv_contains(FAILED, lower) ? AI_WATCH_CHECK_FAILED : AI_WATCH_CHECK_PENDING;
	g_ptr_array_add(snapshot->checks, check);
}

/* Takes @id. */
static void
add_remark(AiWatchSnapshot *snapshot, gchar *id, AiWatchKind kind, const gchar *author, const gchar *verdict,
           const gchar *body, gboolean own)
{
	AiWatchRemark *remark;

	if (id == NULL || id[0] == '\0')
	{
		g_free(id);
		return;
	}

	remark = g_new0(AiWatchRemark, 1);
	remark->id = id;
	remark->kind = kind;
	remark->author = ai_automation_clean_line(author != NULL ? author : "somebody", 60);
	remark->verdict = g_strdup(verdict);
	remark->own = own;
	remark->body = g_utf8_make_valid(body != NULL ? body : "", -1);

	if (strlen(remark->body) > BODY_MAX)
	{
		gchar *end = g_utf8_find_prev_char(remark->body, remark->body + BODY_MAX);

		*(end != NULL ? end : remark->body) = '\0';
	}

	g_ptr_array_add(snapshot->remarks, remark);
}

/* A review's verdict, whichever forge spelled it. */
static void
add_review(AiWatchSnapshot *snapshot, gchar *id, const gchar *author, const gchar *state, const gchar *body, gboolean own)
{
	g_autofree gchar *upper = g_ascii_strup(state != NULL ? state : "", -1);

	if (g_str_equal(upper, "APPROVED"))
		add_remark(snapshot, id, AI_WATCH_KIND_APPROVED, author, "approved", body, own);
	else if (g_str_equal(upper, "CHANGES_REQUESTED") || g_str_equal(upper, "REQUEST_CHANGES"))
		add_remark(snapshot, id, AI_WATCH_KIND_REVIEW, author, "requested changes", body, own);
	else if (g_str_equal(upper, "COMMENTED") || g_str_equal(upper, "COMMENT"))
		add_remark(snapshot, id, AI_WATCH_KIND_REVIEW, author, "reviewed", body, own);
	else
		g_free(id);    /* dismissed, pending, or a request for one */
}

static gchar *
number_id(const gchar *prefix, JsonObject *object)
{
	gint64 id = ai_json_get_int(object, "id", 0);

	return id > 0 ? g_strdup_printf("%s%" G_GINT64_FORMAT, prefix, id) : NULL;
}

/* ----------------------------------------------------------------
 * GitHub
 * ---------------------------------------------------------------- */

/*
 * One conditional request. Returns 1 when it changed (or cannot say), 0
 * for 304, and keeps the new ETag. @body receives the JSON of a 200.
 */
static gint
github_probe(const Address *address, const gchar *path, GHashTable *etags, GCancellable *cancellable, gchar **body)
{
	const gchar      *etag = g_hash_table_lookup(etags, path);
	g_autofree gchar *header = etag != NULL ? g_strdup_printf("If-None-Match: %s", etag) : NULL;
	const gchar      *argv[9];
	g_autofree gchar *output = NULL;
	g_auto(GStrv)     lines = NULL;
	const gchar      *split;
	gboolean          ok = FALSE;
	guint             n = 0;
	guint             i;
	gint              status;

	argv[n++] = "gh";
	argv[n++] = "api";
	argv[n++] = "-i";
	argv[n++] = "--hostname";
	argv[n++] = address->host;

	if (header != NULL)
	{
		argv[n++] = "-H";
		argv[n++] = header;
	}

	argv[n++] = path;
	argv[n] = NULL;

	/* gh exits 1 for a 304, so the status line decides, not the exit. */
	output = call(argv, cancellable, &ok, NULL);

	if (output == NULL || !g_str_has_prefix(output, "HTTP/"))
		return 1;

	split = strchr(output, ' ');
	status = split != NULL ? atoi(split + 1) : 0;

	if (status == 304)
		return 0;

	if (status != 200 || !ok)
	{
		g_hash_table_remove(etags, path);
		return 1;
	}

	lines = g_strsplit(output, "\n", -1);

	for (i = 1; lines[i] != NULL && g_strchomp(lines[i])[0] != '\0'; i++)
	{
		if (g_ascii_strncasecmp(lines[i], "etag:", 5) == 0)
			g_hash_table_replace(etags, g_strdup(path), g_strdup(g_strstrip(lines[i] + 5)));
	}

	if (body != NULL && lines[i] != NULL)
		*body = g_strjoinv("\n", lines + i + 1);

	return 1;
}

static gboolean
github_unchanged(const Address *address, const gchar *head, GHashTable *etags, GCancellable *cancellable)
{
	g_autofree gchar     *pull = g_strdup_printf("repos/%s/pulls/%s", address->repo, address->number);
	g_autofree gchar     *body = NULL;
	g_autofree gchar     *runs = NULL;
	g_autofree gchar     *statuses = NULL;
	g_autofree gchar     *sha = g_strdup(head);
	g_autoptr(JsonParser) parser = NULL;
	gint                  changed;

	changed = github_probe(address, pull, etags, cancellable, &body);

	if (body != NULL)
		parser = parse(body, NULL, "gh");

	if (parser != NULL)
	{
		const gchar *now = ai_json_get_string(ai_json_get_object(ai_json_root_object(parser), "head"), "sha", NULL);

		if (now != NULL && g_strcmp0(now, sha) != 0)
		{
			/* ETags of the old head's checks say nothing any more. */
			g_autofree gchar *kept = g_strdup(g_hash_table_lookup(etags, pull));

			g_hash_table_remove_all(etags);

			if (kept != NULL)
				g_hash_table_replace(etags, g_strdup(pull), g_steal_pointer(&kept));

			g_free(sha);
			sha = g_strdup(now);
		}
	}

	if (sha == NULL)
		return FALSE;

	runs = g_strdup_printf("repos/%s/commits/%s/check-runs?per_page=100", address->repo, sha);
	statuses = g_strdup_printf("repos/%s/commits/%s/status", address->repo, sha);

	/* All three every time: each keeps its own ETag fresh. */
	changed |= github_probe(address, runs, etags, cancellable, NULL);
	changed |= github_probe(address, statuses, etags, cancellable, NULL);
	return changed == 0;
}

static AiWatchSnapshot *
github_read(const gchar *url, const Address *address, const gchar *head, GHashTable *etags,
            GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWatchSnapshot) snapshot = ai_watch_snapshot_new();
	g_autoptr(JsonParser)      parser = NULL;
	g_autofree gchar          *output = NULL;
	JsonObject                *object;
	JsonArray                 *array;
	const gchar               *state;
	guint                      i;
	const gchar               *argv[] = {
		"gh", "pr", "view", url, "--json",
		"title,state,mergeable,headRefOid,statusCheckRollup,reviews,comments", NULL
	};

	if (github_unchanged(address, head, etags, cancellable))
	{
		snapshot->unchanged = TRUE;
		return g_steal_pointer(&snapshot);
	}

	output = call(argv, cancellable, NULL, error);

	if (output == NULL || (parser = parse(output, error, "gh")) == NULL)
		return NULL;

	object = ai_json_root_object(parser);
	state = ai_json_get_string(object, "state", NULL);

	if (state == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "gh gave no pull request state");
		return NULL;
	}

	snapshot->title = ai_automation_clean_line(ai_json_get_string(object, "title", ""), 200);
	snapshot->head = g_strdup(ai_json_get_string(object, "headRefOid", NULL));
	snapshot->merged = g_str_equal(state, "MERGED");
	snapshot->closed = g_str_equal(state, "CLOSED");
	state = ai_json_get_string(object, "mergeable", "");
	snapshot->conflict = g_str_equal(state, "CONFLICTING") ? 1 : g_str_equal(state, "MERGEABLE") ? 0 : -1;
	array = ai_json_get_array(object, "statusCheckRollup");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject  *check = ai_json_array_get_object(array, i);
		const gchar *conclusion = ai_json_get_string(check, "conclusion", "");

		/* A check run has a conclusion once done; a status has a state. */
		if (check != NULL)
			add_check(snapshot, ai_json_get_string(check, "name", ai_json_get_string(check, "context", "check")),
			          conclusion[0] != '\0' ? conclusion : ai_json_get_string(check, "state", ""));
	}

	array = ai_json_get_array(object, "reviews");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *review = ai_json_array_get_object(array, i);

		if (review != NULL)
			add_review(snapshot, g_strdup(ai_json_get_string(review, "id", NULL)),
			           ai_json_get_string(ai_json_get_object(review, "author"), "login", NULL),
			           ai_json_get_string(review, "state", NULL), ai_json_get_string(review, "body", NULL),
			           ai_json_get_boolean(review, "viewerDidAuthor", FALSE));
	}

	array = ai_json_get_array(object, "comments");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *comment = ai_json_array_get_object(array, i);

		if (comment != NULL)
			add_remark(snapshot, g_strdup(ai_json_get_string(comment, "id", NULL)), AI_WATCH_KIND_COMMENT,
			           ai_json_get_string(ai_json_get_object(comment, "author"), "login", NULL), NULL,
			           ai_json_get_string(comment, "body", NULL),
			           ai_json_get_boolean(comment, "viewerDidAuthor", FALSE));
	}

	return g_steal_pointer(&snapshot);
}

/* ----------------------------------------------------------------
 * GitLab
 * ---------------------------------------------------------------- */

static JsonParser *
gitlab_get(const Address *address, const gchar *path, GCancellable *cancellable, GError **error)
{
	const gchar      *argv[] = { "glab", "api", "--hostname", address->host, path, NULL };
	g_autofree gchar *output = call(argv, cancellable, NULL, error);

	return output != NULL ? parse(output, error, "glab") : NULL;
}

static AiWatchSnapshot *
gitlab_read(const Address *address, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWatchSnapshot) snapshot = ai_watch_snapshot_new();
	g_autofree gchar          *repo = g_uri_escape_string(address->repo, NULL, FALSE);
	g_autofree gchar          *root = g_strdup_printf("projects/%s/merge_requests/%s", repo, address->number);
	g_autofree gchar          *notes_path = g_strconcat(root, "/notes?per_page=100&sort=desc", NULL);
	g_autofree gchar          *approvals_path = g_strconcat(root, "/approvals", NULL);
	g_autoptr(JsonParser)      request = gitlab_get(address, root, cancellable, error);
	g_autoptr(JsonParser)      notes = NULL;
	g_autoptr(JsonParser)      approvals = NULL;
	g_autoptr(GError)          local = NULL;
	JsonObject                *object;
	JsonObject                *pipeline;
	JsonArray                 *array;
	const gchar               *state;
	guint                      i;

	if (request == NULL)
		return NULL;

	object = ai_json_root_object(request);
	state = ai_json_get_string(object, "state", NULL);

	if (state == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "glab gave no merge request state");
		return NULL;
	}

	snapshot->title = ai_automation_clean_line(ai_json_get_string(object, "title", ""), 200);
	snapshot->head = g_strdup(ai_json_get_string(object, "sha", NULL));
	snapshot->merged = g_str_equal(state, "merged");
	snapshot->closed = g_str_equal(state, "closed");
	state = ai_json_get_string(object, "merge_status", "");
	snapshot->conflict = ai_json_get_boolean(object, "has_conflicts", FALSE) ? 1
		: g_str_equal(state, "can_be_merged") ? 0 : -1;
	pipeline = ai_json_get_object(object, "head_pipeline");

	if (pipeline != NULL)
	{
		g_autofree gchar     *jobs_path = g_strdup_printf("projects/%s/pipelines/%" G_GINT64_FORMAT "/jobs?per_page=100",
			repo, ai_json_get_int(pipeline, "id", 0));
		g_autoptr(JsonParser) jobs = NULL;
		const gchar          *status = ai_json_get_string(pipeline, "status", "");

		/* The pipeline decides; its jobs say which one it was. */
		if (g_str_equal(status, "failed"))
			jobs = gitlab_get(address, jobs_path, cancellable, NULL);

		array = root_array(jobs);

		for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		{
			JsonObject *job = ai_json_array_get_object(array, i);

			if (g_strcmp0(ai_json_get_string(job, "status", NULL), "failed") == 0 &&
			    !ai_json_get_boolean(job, "allow_failure", FALSE))
				add_check(snapshot, ai_json_get_string(job, "name", "job"), "failed");
		}

		if (snapshot->checks->len == 0)
			add_check(snapshot, "pipeline", status);
	}

	notes = gitlab_get(address, notes_path, cancellable, &local);

	if (notes == NULL)
		snapshot->comments_error = g_strdup(local->message);

	array = root_array(notes);

	/* Newest first on the wire. */
	for (i = array != NULL ? json_array_get_length(array) : 0; i > 0; i--)
	{
		JsonObject *note = ai_json_array_get_object(array, i - 1);

		if (note != NULL && !ai_json_get_boolean(note, "system", FALSE))
			add_remark(snapshot, number_id("note-", note), AI_WATCH_KIND_COMMENT,
			           ai_json_get_string(ai_json_get_object(note, "author"), "username", NULL), NULL,
			           ai_json_get_string(note, "body", NULL), FALSE);
	}

	approvals = gitlab_get(address, approvals_path, cancellable, NULL);
	array = ai_json_get_array(approvals != NULL ? ai_json_root_object(approvals) : NULL, "approved_by");

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject  *user = ai_json_get_object(ai_json_array_get_object(array, i), "user");
		const gchar *name = ai_json_get_string(user, "username", NULL);

		if (name != NULL)
			add_remark(snapshot, g_strdup_printf("approval-%s-%s", name, snapshot->head != NULL ? snapshot->head : ""),
			           AI_WATCH_KIND_APPROVED, name, "approved", NULL, FALSE);
	}

	return g_steal_pointer(&snapshot);
}

/* ----------------------------------------------------------------
 * Forgejo and Gitea
 * ---------------------------------------------------------------- */

/* The one tea account for this host. Two would be a guess. */
static gchar *
gitea_login(const Address *address, GCancellable *cancellable, GError **error)
{
	const gchar          *argv[] = { "tea", "login", "list", "--output", "json", NULL };
	g_autofree gchar     *output = call(argv, cancellable, NULL, error);
	g_autoptr(JsonParser) parser = NULL;
	g_autofree gchar     *found = NULL;
	JsonArray            *accounts;
	guint                 n = 0;
	guint                 i;

	if (output == NULL || (parser = parse(output, error, "tea")) == NULL)
		return NULL;

	accounts = root_array(parser);

	for (i = 0; accounts != NULL && i < json_array_get_length(accounts); i++)
	{
		JsonObject       *account = ai_json_array_get_object(accounts, i);
		const gchar      *name = ai_json_get_string(account, "name", NULL);
		g_autofree gchar *url = g_ascii_strdown(ai_json_get_string(account, "url", ""), -1);

		if (g_str_has_suffix(url, "/"))
			url[strlen(url) - 1] = '\0';

		if (name != NULL && g_strcmp0(url, address->base) == 0)
		{
			g_free(found);
			found = g_strdup(name);
			n++;
		}
	}

	if (n == 1)
		return g_steal_pointer(&found);

	g_set_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY, "tea needs exactly one login for %s", address->base);
	return NULL;
}

static JsonParser *
gitea_get(const gchar *login, const gchar *path, GCancellable *cancellable, GError **error)
{
	const gchar      *argv[] = { "tea", "api", "--login", login, path, NULL };
	g_autofree gchar *output = call(argv, cancellable, NULL, error);

	return output != NULL ? parse(output, error, "tea") : NULL;
}

static AiWatchSnapshot *
gitea_read(const Address *address, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWatchSnapshot) snapshot = ai_watch_snapshot_new();
	g_autofree gchar          *login = gitea_login(address, cancellable, error);
	g_autofree gchar          *repo = g_uri_escape_string(address->repo, "/", FALSE);
	g_autofree gchar          *root = NULL;
	g_autoptr(JsonParser)      request = NULL;
	g_autoptr(JsonParser)      comments = NULL;
	g_autoptr(JsonParser)      reviews = NULL;
	g_autoptr(GError)          local = NULL;
	JsonObject                *object;
	JsonArray                 *array;
	const gchar               *state;
	guint                      i;

	if (login == NULL)
		return NULL;

	root = g_strdup_printf("repos/%s/pulls/%s", repo, address->number);
	request = gitea_get(login, root, cancellable, error);

	if (request == NULL)
		return NULL;

	object = ai_json_root_object(request);
	state = ai_json_get_string(object, "state", NULL);

	if (state == NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_RESPONSE, "tea gave no pull request state");
		return NULL;
	}

	snapshot->title = ai_automation_clean_line(ai_json_get_string(object, "title", ""), 200);
	snapshot->head = g_strdup(ai_json_get_string(ai_json_get_object(object, "head"), "sha", NULL));
	snapshot->merged = ai_json_get_boolean(object, "merged", FALSE);
	snapshot->closed = !snapshot->merged && g_str_equal(state, "closed");

	/* False also means "not worked out yet" here, so only a second look
	 * at the same head counts; ai-watch.c asks for that. */
	snapshot->conflict = ai_json_get_node(object, "mergeable") == NULL ? -1
		: ai_json_get_boolean(object, "mergeable", TRUE) ? 0 : 1;

	if (snapshot->head != NULL)
	{
		g_autofree gchar     *path = g_strdup_printf("repos/%s/commits/%s/status", repo, snapshot->head);
		g_autoptr(JsonParser) status = gitea_get(login, path, cancellable, NULL);

		array = ai_json_get_array(status != NULL ? ai_json_root_object(status) : NULL, "statuses");

		for (i = 0; array != NULL && i < json_array_get_length(array); i++)
		{
			JsonObject *check = ai_json_array_get_object(array, i);

			if (check != NULL)
				add_check(snapshot, ai_json_get_string(check, "context", "check"),
				          ai_json_get_string(check, "status", ai_json_get_string(check, "state", "")));
		}
	}

	{
		g_autofree gchar *path = g_strdup_printf("repos/%s/issues/%s/comments", repo, address->number);

		comments = gitea_get(login, path, cancellable, &local);
	}

	if (comments == NULL)
		snapshot->comments_error = g_strdup(local->message);

	array = root_array(comments);

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *comment = ai_json_array_get_object(array, i);

		if (comment != NULL)
			add_remark(snapshot, number_id("comment-", comment), AI_WATCH_KIND_COMMENT,
			           ai_json_get_string(ai_json_get_object(comment, "user"), "login", NULL), NULL,
			           ai_json_get_string(comment, "body", NULL), FALSE);
	}

	{
		g_autofree gchar *path = g_strconcat(root, "/reviews", NULL);

		reviews = gitea_get(login, path, cancellable, NULL);
	}

	array = root_array(reviews);

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *review = ai_json_array_get_object(array, i);

		if (review != NULL)
			add_review(snapshot, number_id("review-", review),
			           ai_json_get_string(ai_json_get_object(review, "user"), "login", NULL),
			           ai_json_get_string(review, "state", NULL), ai_json_get_string(review, "body", NULL), FALSE);
	}

	return g_steal_pointer(&snapshot);
}

/*
 * One read of @url, a canonical URL from ai_watch_forge_check_url().
 * @head is the last head seen and @etags what conditional requests need;
 * both may be empty, and @etags is updated.
 */
AiWatchSnapshot *
ai_watch_forge_read(const gchar *url, const gchar *head, GHashTable *etags, GCancellable *cancellable, GError **error)
{
	Address          address = { FORGE_GITHUB, NULL, NULL, NULL, NULL };
	AiWatchSnapshot *snapshot;

	address_parse(url, &address);

	switch (address.forge)
	{
	case FORGE_GITHUB:
		snapshot = github_read(url, &address, head, etags, cancellable, error);
		break;
	case FORGE_GITLAB:
		snapshot = gitlab_read(&address, cancellable, error);
		break;
	case FORGE_GITEA:
	default:
		snapshot = gitea_read(&address, cancellable, error);
		break;
	}

	address_clear(&address);
	return snapshot;
}
