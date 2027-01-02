/*
 * ai-tui-page-import.c - Sessions other programs have, to go on with here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Claude Code, Codex, Grok Build, OpenCode, Cursor and Antigravity keep
 * their own sessions.  This lists those of this directory, or of all,
 * shows the end of what was said, and opens one as a session of ai-tui's.
 * Their files are read and never written.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

#define LIST_MAX (200)        /* of each program */
#define PREVIEW_LAST (8)      /* what was said last */
#define PREVIEW_LINES (12)    /* of each */

enum { ROW_SESSION = 1 };

typedef struct
{
	GPtrArray  *infos;        /* AiNativeSessionInfo, newest first */
	GHashTable *here;         /* "provider\nid" -> the thread that has it */
	GString    *problems;
} Found;

typedef struct
{
	AiTuiBase   base;
	gboolean    all;          /* every directory */
	Found      *found;
	GHashTable *read;         /* row key -> AiNativeSession */
	GHashTable *failed;       /* row key -> text */
	GHashTable *reading;      /* row keys */
} ImportPage;

static void
found_free(gpointer data)
{
	Found *found = data;

	g_ptr_array_unref(found->infos);
	g_hash_table_unref(found->here);
	g_string_free(found->problems, TRUE);
	g_free(found);
}

/* claude-tmux writes what claude-code writes. */
static gchar *
name_of(const gchar *provider, const gchar *id)
{
	return g_strdup_printf("%s\n%s", g_strcmp0(provider, "claude-tmux") == 0 ? "claude-code" : provider, id != NULL ? id : "");
}

static gint
newest_first(gconstpointer a, gconstpointer b)
{
	gint64 left = ai_native_session_info_get_updated(*(AiNativeSessionInfo *const *)a);
	gint64 right = ai_native_session_info_get_updated(*(AiNativeSessionInfo *const *)b);

	return left < right ? 1 : left > right ? -1 : 0;
}

/* ---- the list ---------------------------------------------------------------------------- */

static gpointer
list_sessions(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	Found *found = g_new0(Found, 1);
	GList *names = ai_provider_factory_list_names();
	g_autolist(AiThread) threads = ai_thread_store_list(job->object, cancellable, NULL);
	GList *l;

	found->infos = g_ptr_array_new_with_free_func(g_object_unref);
	found->here = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	found->problems = g_string_new(NULL);
	for (l = threads; l != NULL; l = l->next)
	{
		const gchar *native = ai_thread_get_field(l->data, "native-session-id");
		const gchar *provider = ai_thread_get_field(l->data, "provider");

		if (native != NULL && provider != NULL)
			g_hash_table_insert(found->here, name_of(provider, native), g_strdup(ai_thread_get_id(l->data)));
	}
	for (l = names; l != NULL && !g_cancellable_is_cancelled(cancellable); l = l->next)
	{
		g_autoptr(GObject) client = NULL;
		g_autoptr(GError) problem = NULL;
		g_autofree gchar *root = NULL;
		GList *list, *i;

		if (ai_native_session_kind_for_provider(l->data) == AI_NATIVE_SESSION_UNSUPPORTED || g_str_equal(l->data, "claude-tmux"))
			continue;
		/* A client knows where its program keeps them. */
		client = ai_provider_factory_new_from_string(l->data, NULL, NULL);
		root = client != NULL && AI_IS_CLI_CLIENT(client) ? ai_cli_client_dup_native_session_root(AI_CLI_CLIENT(client)) : NULL;
		if (root == NULL)
			continue;
		list = ai_native_session_list(l->data, root, job->flag ? NULL : job->directory, LIST_MAX, cancellable, &problem);
		for (i = list; i != NULL; i = i->next)
			g_ptr_array_add(found->infos, i->data);
		g_list_free(list);
		if (problem != NULL)
			g_string_append_printf(found->problems, "%s%s: %s", found->problems->len > 0 ? "\n" : "", (const gchar *)l->data, problem->message);
	}
	g_list_free_full(names, g_free);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
	{
		found_free(found);
		return NULL;
	}
	g_ptr_array_sort(found->infos, newest_first);
	return found;
}

static void
on_listed(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ImportPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->found, found_free);
	self->found = g_steal_pointer(result);
}

static void
import_load(gpointer page)
{
	ImportPage *self = page;
	AiThreadStore *shared = ai_tui_shared(self, "thread-store");
	g_autoptr(AiThreadStore) store = shared != NULL ? g_object_ref(shared) : ai_thread_store_new(NULL);
	AiTuiJob job = { 0 };

	g_hash_table_remove_all(self->read);
	g_hash_table_remove_all(self->failed);
	job.object = store;
	job.directory = ai_tui_directory(self);
	job.flag = self->all;
	ai_tui_load(self, "what other programs have", &job, list_sessions, found_free, on_listed);
}

static void
import_start(gpointer page, const gchar *argument)
{
	ImportPage *self = page;

	self->all = g_strcmp0(argument, "all") == 0;
	self->read = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
	self->failed = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->reading = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

static void
import_clear(gpointer page)
{
	ImportPage *self = page;

	g_clear_pointer(&self->found, found_free);
	g_hash_table_unref(self->read);
	g_hash_table_unref(self->failed);
	g_hash_table_unref(self->reading);
}

/* ---- the preview ---------------------------------------------------------------------------- */

static gpointer
read_session(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	(void)cancellable;
	return ai_native_session_info_read(job->object, error);
}

static void
on_read(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ImportPage *self = page;

	g_hash_table_remove(self->reading, job->text);
	if (error == NULL)
		g_hash_table_insert(self->read, g_strdup(job->text), g_steal_pointer(result));
	else
	{
		g_hash_table_insert(self->failed, g_strdup(job->text), g_strdup(error->message));
		ai_tui_set_error(self, NULL);
	}
}

static void
build_preview(ImportPage *self, AiNativeSessionInfo *info, const gchar *key)
{
	AiNativeSession *session = g_hash_table_lookup(self->read, key);
	const gchar *failure = g_hash_table_lookup(self->failed, key);
	guint n, from, said = 0, i;

	if (failure != NULL)
	{
		ai_tui_note(self, AI_STYLE_ERROR, "%s", failure);
		return;
	}
	if (session == NULL)
	{
		AiTuiJob job = { 0 };

		ai_tui_note(self, AI_STYLE_DIM, "Reading...");
		/* once: this is built again while it is read */
		if (!g_hash_table_add(self->reading, g_strdup(key)))
			return;
		job.object = info;
		job.text = key;
		job.number = (gint64)g_str_hash(key);
		self->base.quiet = TRUE;
		ai_tui_load(self, "a session", &job, read_session, g_object_unref, on_read);
		self->base.quiet = FALSE;
		return;
	}
	if (ai_native_session_get_compacted(session))
		ai_tui_note(self, AI_STYLE_DIM, "It was compacted: what was said before that is a summary.");
	/* From the end: that is what one goes on with. */
	n = ai_native_session_get_n_items(session);
	for (from = n; from > 0 && said < PREVIEW_LAST; from--)
	{
		AiNativeItemKind kind = AI_NATIVE_ITEM_USER;

		ai_native_session_get_item(session, from - 1, &kind, NULL, NULL, NULL, NULL, NULL);
		said += kind <= AI_NATIVE_ITEM_ASSISTANT;
	}
	if (from > 0)
		ai_tui_note(self, AI_STYLE_DIM, "(only the end is here; all of it comes along)");
	for (i = from; i < n; i++)
	{
		AiNativeItemKind kind = AI_NATIVE_ITEM_USER;
		const gchar *text = NULL;

		ai_native_session_get_item(session, i, &kind, &text, NULL, NULL, NULL, NULL);
		if (kind > AI_NATIVE_ITEM_ASSISTANT || text == NULL || *text == '\0')
			continue;
		if (kind == AI_NATIVE_ITEM_USER)
			ai_tui_text(self, AI_STYLE_USER_PROMPT, text, PREVIEW_LINES);
		else
			ai_tui_markdown(self, text, PREVIEW_LINES);
		ai_tui_blank(self);
	}
}

static void
import_build(gpointer page)
{
	ImportPage *self = page;
	guint i;

	if (self->found == NULL)
		return;
	if (self->found->problems->len > 0)
		ai_tui_note(self, AI_STYLE_STATUS, "%s", self->found->problems->str);
	if (self->found->infos->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, self->all ? "No program that is known here has a session."
		            : "No other program has a session of this directory. A shows those of every directory.");
		return;
	}
	ai_tui_section(self, "sessions", TRUE, self->all ? "Of every directory (%u)" : "Of this directory (%u)", self->found->infos->len);
	for (i = 0; i < self->found->infos->len; i++)
	{
		AiNativeSessionInfo *info = g_ptr_array_index(self->found->infos, i);
		const gchar *provider = ai_native_session_info_get_provider(info);
		const gchar *title = ai_native_session_info_get_title(info);
		const gchar *directory = ai_native_session_info_get_directory(info);
		g_autofree gchar *name = name_of(provider, ai_native_session_info_get_session_id(info));
		g_autofree gchar *key = g_strdelimit(g_strconcat("session ", name, NULL), "\n", ' ');
		g_autofree gchar *when = ai_tui_ago(ai_native_session_info_get_updated(info));
		guint table = self->base.table;
		gboolean open = ai_tui_row(self, key, ROW_SESSION, g_object_ref(info), g_object_unref, TRUE);

		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_STRONG, provider);
		ai_tui_cell(self, AI_TUI_CELL_LEFT | AI_TUI_CELL_DROP_1, AI_STYLE_DIM, when);
		ai_tui_cell(self, AI_TUI_CELL_LEFT, AI_STYLE_MENTION, g_hash_table_contains(self->found->here, name) ? "here" : "");
		ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, title != NULL && *title != '\0' ? title : "(nothing was asked)");
		if (self->all)
			ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH | AI_TUI_CELL_DROP_2, AI_STYLE_TOOL_TARGET, directory);
		if (!open)
			continue;
		ai_tui_details(self);
		build_preview(self, info, key);
		ai_tui_details_end(self);
		self->base.table = table;
	}
	ai_tui_section_end(self);
}

/* ---- opening one ------------------------------------------------------------------------------- */

static gpointer
import_session(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	AiNativeSessionInfo *info = job->object;
	const gchar *directory = ai_native_session_info_get_directory(info);
	g_autoptr(AiNativeSession) session = ai_native_session_info_read(info, error);
	g_autoptr(AiThread) thread = NULL;

	if (session == NULL)
		return NULL;
	thread = ai_thread_new_from_native_session(session, directory != NULL ? directory : job->directory,
		ai_native_session_info_get_title(info));
	if (directory != NULL && !g_file_test(directory, G_FILE_TEST_IS_DIR))
	{
		/* The program finds its session by the directory: without that, the
		 * new one goes on with the words. */
		ai_thread_set_field(thread, "directory", job->directory);
		ai_thread_set_field(thread, "native-session-id", NULL);
		job->flag = TRUE;
	}
	if (!ai_thread_store_save(job->other, thread, cancellable, error))
		return NULL;
	return g_strdup(ai_thread_get_id(thread));
}

static void
go_to(gpointer page, const gchar *id)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);
	g_autofree gchar *line = g_strdup_printf("switch-session %s", id);

	if (!ai_actions_has(actions, "switch-session") || !ai_actions_run(actions, line))
		ai_tui_say(page, "It is saved as a session; switch-session opens it");
	else
		b->host->close_page(b->host->data, page);
}

static void
on_imported(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	g_autofree gchar *id = NULL;

	if (error != NULL)
		return;
	id = g_strdup(*result);
	if (job->flag)
		ai_tui_say(page, "Its directory has gone, so it goes on in this one, with what was said and not what was done");
	go_to(page, id);
}

static void
do_open(gpointer page)
{

	ImportPage *self = page;
	AiNativeSessionInfo *info = ai_tui_current_item(page, ROW_SESSION, "a session");
	AiThreadStore *shared = ai_tui_shared(self, "thread-store");
	g_autoptr(AiThreadStore) store = NULL;
	g_autofree gchar *name = NULL;
	const gchar *here;
	AiTuiJob job = { 0 };

	if (info == NULL)
		return;
	name = name_of(ai_native_session_info_get_provider(info), ai_native_session_info_get_session_id(info));
	here = g_hash_table_lookup(self->found->here, name);
	if (here != NULL)
	{
		go_to(page, here);
		return;
	}
	store = shared != NULL ? g_object_ref(shared) : ai_thread_store_new(NULL);
	job.object = info;
	job.other = store;
	job.directory = ai_tui_directory(self);
	ai_tui_act(self, "Reading the whole of it", "", &job, import_session, g_free, on_imported);
}

static void
import_open(gpointer page, AiTuiRow *row)
{
	(void)row;
	do_open(page);
}

static void
do_all(gpointer page)
{
	ImportPage *self = page;

	self->all = !self->all;
	import_load(self);
}

static const AiTuiCommand COMMANDS[] = {
	{ "o", "go on with it, as a session here", do_open },
	{ "A", "those of every directory, or of this one only", do_all },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ImportPage), COMMANDS, import_start, import_load, import_build, import_open, import_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_import, "import", "Sessions of other programs", "import-sessions", KIND,
                   "RET go on with it  TAB the end of it  A every directory  ? keys")
