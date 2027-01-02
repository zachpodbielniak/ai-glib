/*
 * ai-tui-page-changes.c - git status, and what one does from there
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Magit's status buffer is the model: sections for what is staged, changed
 * and untracked, a file's diff under it, and one letter for each act on
 * what the cursor is on -- a file or a whole section.  A project of several
 * repositories has one of these for each.
 */

#include "ai-tui-page-diff.h"
#include "ai-tui-pages-list.h"

#include "vcs/ai-vcs-private.h"

#include <string.h>

enum { ROW_FILE = 1, ROW_LINE, ROW_MESSAGE };

typedef struct
{
	gchar          *path;
	gchar          *name;
	gchar          *error;
	AiForgeStatus  *status;
	GPtrArray      *changes;     /* AiGitChange */
} Repo;

typedef struct
{
	AiTuiBase   base;
	gchar      *directory;
	GPtrArray  *repos;
	gboolean    found;
} ChangesPage;

typedef enum { PART_CONFLICT, PART_STAGED, PART_UNSTAGED, PART_UNTRACKED, N_PARTS } Part;

static const struct { const gchar *key; const gchar *title; } PARTS[N_PARTS] = {
	{ "conflict", "In conflict" },
	{ "staged", "Staged" },
	{ "unstaged", "Not staged" },
	{ "untracked", "Untracked" }
};

static void
repo_free(gpointer data)
{
	Repo *repo = data;

	g_free(repo->path);
	g_free(repo->name);
	g_free(repo->error);
	g_clear_object(&repo->status);
	g_clear_pointer(&repo->changes, g_ptr_array_unref);
	g_free(repo);
}

static Part
part_of(AiGitChange *change)
{
	const gchar *state = ai_git_change_get_state(change);

	if (strcmp(state, "conflict") == 0)
		return PART_CONFLICT;
	if (strcmp(state, "untracked") == 0)
		return PART_UNTRACKED;
	return ai_git_change_get_staged(change) ? PART_STAGED : PART_UNSTAGED;
}

/* ---- loading -------------------------------------------------------------------- */

static Repo *
read_repo(const gchar *path, const gchar *name, GCancellable *cancellable)
{
	g_autoptr(AiForge) forge = ai_forge_new(path);
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(path);
	g_autoptr(GError) error = NULL;
	Repo *repo = g_new0(Repo, 1);

	repo->path = g_strdup(path);
	/* the project's own folder calls itself "." */
	repo->name = strcmp(name, ".") == 0 ? g_path_get_basename(path) : g_strdup(name);
	repo->status = ai_forge_get_status(forge, cancellable, &error);
	if (repo->status != NULL)
		repo->changes = ai_tui_take_list(ai_git_changes_list(changes, cancellable, &error));
	if (repo->changes == NULL)
		repo->changes = ai_tui_take_list(NULL);
	if (error != NULL)
		repo->error = g_strdup(error->message);
	return repo;
}

static gpointer
load_repos(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(job->directory, NULL, NULL);
	g_autoptr(GPtrArray) repos = g_ptr_array_new_with_free_func(repo_free);
	GError *local = NULL;
	GList *list = ai_repository_set_list(set, cancellable, &local);
	GList *l;

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(repos, read_repo(ai_repository_get_path(l->data), ai_repository_get_name(l->data), cancellable));
	g_list_free_full(list, g_object_unref);
	if (repos->len == 0)
	{
		/* a directory inside a repository is that repository */
		g_autofree gchar *root = ai_vcs_find_root(job->directory);

		if (root != NULL)
		{
			g_autofree gchar *name = g_path_get_basename(root);

			g_ptr_array_add(repos, read_repo(root, name, cancellable));
		}
	}
	return g_steal_pointer(&repos);
}

static void
on_repos(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	ChangesPage *self = page;

	(void)job;
	if (error != NULL)
		return;
	g_clear_pointer(&self->repos, g_ptr_array_unref);
	self->repos = g_steal_pointer(result);
}

static void
changes_load(gpointer page)
{
	ChangesPage *self = page;
	AiTuiJob job = { 0 };

	job.directory = self->directory;
	ai_tui_load(self, "the state of the repository", &job, load_repos, (GDestroyNotify)g_ptr_array_unref, on_repos);
}

static gpointer
load_file_diff(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(job->directory);

	return ai_git_changes_diff(changes, job->object, cancellable, error);
}

static void
on_file_diff(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)page;
	g_object_set_data(job->object, "asked", error != NULL ? GINT_TO_POINTER(2) : GINT_TO_POINTER(1));
	if (error == NULL)
		g_object_set_data_full(job->object, "diff", g_steal_pointer(result), g_object_unref);
}

static void
changes_start(gpointer page, const gchar *argument)
{
	ChangesPage *self = page;

	self->directory = argument != NULL ? g_canonicalize_filename(argument, ai_tui_directory(self)) : g_strdup(ai_tui_directory(self));
}

static void
changes_clear(gpointer page)
{
	ChangesPage *self = page;

	g_clear_pointer(&self->repos, g_ptr_array_unref);
	g_free(self->directory);
}

/* ---- building --------------------------------------------------------------------- */

static void
build_diff(ChangesPage *self, Repo *repo, AiGitChange *change, const gchar *key)
{
	AiDiff *diff = g_object_get_data(G_OBJECT(change), "diff");
	g_autofree gchar *lines = g_strconcat(key, " line", NULL);
	guint i;

	if (diff == NULL)
	{
		gint asked = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(change), "asked"));
		AiTuiJob job = { 0 };

		ai_tui_note(self, AI_STYLE_DIM, asked == 2 ? "Its changes could not be read." : "Reading...");
		if (asked != 0)
			return;
		g_object_set_data(G_OBJECT(change), "asked", GINT_TO_POINTER(1));
		job.object = change;
		job.directory = repo->path;
		job.number = (gint64)GPOINTER_TO_SIZE(change);
		self->base.quiet = TRUE;
		ai_tui_load(self, "a file's changes", &job, load_file_diff, g_object_unref, on_file_diff);
		self->base.quiet = FALSE;
		return;
	}
	if (ai_diff_get_n_files(diff) == 0)
		ai_tui_note(self, AI_STYLE_DIM, "Nothing but its mode or its name.");
	for (i = 0; i < ai_diff_get_n_files(diff); i++)
		ai_tui_diff_lines(self, ai_diff_get_file(diff, i), AI_TUI_LAYOUT_AUTO, lines, ROW_LINE);
}

static void
build_part(ChangesPage *self, guint index, Part part)
{
	Repo *repo = g_ptr_array_index(self->repos, index);
	g_autofree gchar *section = g_strdup_printf("%u:%s", index, PARTS[part].key);
	guint i, n = 0;

	for (i = 0; i < repo->changes->len; i++)
		n += part_of(g_ptr_array_index(repo->changes, i)) == part;
	if (n == 0)
		return;
	ai_tui_section(self, section, part != PART_UNTRACKED || n <= 30, "%s (%u)", PARTS[part].title, n);
	for (i = 0; i < repo->changes->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(repo->changes, i);
		g_autofree gchar *name = NULL;
		g_autofree gchar *key = NULL;
		AiStyleTag tag;
		gboolean open;

		if (part_of(change) != part)
			continue;
		name = ai_git_change_dup_display_path(change);
		key = g_strdup_printf("%s:%s", section, name);
		tag = part == PART_CONFLICT ? AI_STYLE_ERROR : part == PART_STAGED ? AI_STYLE_TOOL_OK : AI_STYLE_TOOL_PENDING;
		open = ai_tui_row(self, key, ROW_FILE, g_object_ref(change), g_object_unref, TRUE);
		ai_tui_cell(self, AI_TUI_CELL_DROP_3, tag, ai_git_change_get_state(change));
		ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_PATH, AI_STYLE_TOOL_TARGET, name);
		if (open)
		{
			guint table = self->base.table;

			ai_tui_details(self);
			build_diff(self, repo, change, key);
			ai_tui_details_end(self);
			self->base.table = table;
		}
	}
	ai_tui_section_end(self);
}

static void
build_repo(ChangesPage *self, guint index)
{
	Repo *repo = g_ptr_array_index(self->repos, index);
	g_autoptr(GString) line = g_string_new(NULL);
	const gchar *branch;
	guint i;

	if (repo->error != NULL)
	{
		ai_tui_note(self, AI_STYLE_ERROR, "%s", repo->error);
		return;
	}
	branch = ai_forge_status_get_branch(repo->status);
	if (branch == NULL)
		g_string_append_printf(line, "No branch: the worktree is at %.12s", ai_forge_status_get_head(repo->status) != NULL
		                       ? ai_forge_status_get_head(repo->status) : "no commit");
	else
		g_string_append_printf(line, "On %s", branch);
	if (ai_forge_status_get_upstream(repo->status) != NULL)
	{
		guint ahead = ai_forge_status_get_ahead(repo->status);
		guint behind = ai_forge_status_get_behind(repo->status);

		if (ahead > 0 && behind > 0)
			g_string_append_printf(line, ", %u ahead of %s and %u behind", ahead, ai_forge_status_get_upstream(repo->status), behind);
		else if (ahead > 0)
			g_string_append_printf(line, ", %u ahead of %s", ahead, ai_forge_status_get_upstream(repo->status));
		else if (behind > 0)
			g_string_append_printf(line, ", %u behind %s", behind, ai_forge_status_get_upstream(repo->status));
		else
			g_string_append_printf(line, ", level with %s", ai_forge_status_get_upstream(repo->status));
	}
	else if (branch != NULL)
		g_string_append(line, ", not pushed yet");
	ai_tui_note(self, AI_STYLE_STATUS, "%s", line->str);
	if (repo->changes->len == 0)
		ai_tui_note(self, AI_STYLE_DEFAULT, "Nothing to commit.");
	for (i = 0; i < N_PARTS; i++)
		build_part(self, index, (Part)i);
	if (ai_forge_status_get_n_conflicts(repo->status) > 0)
		ai_tui_note(self, AI_STYLE_DIM, "Resolve a conflict in the file (e opens it), then s marks it as resolved.");
}

static void
changes_build(gpointer page)
{
	ChangesPage *self = page;
	guint i;

	if (self->repos == NULL)
		return;
	if (self->repos->len == 0)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "There is no git repository here.");
		ai_tui_note(self, AI_STYLE_DIM, "`git init` makes one; g looks again.");
		return;
	}
	for (i = 0; i < self->repos->len; i++)
	{
		Repo *repo = g_ptr_array_index(self->repos, i);

		if (self->repos->len > 1)
		{
			g_autofree gchar *key = g_strdup_printf("%u:", i);

			ai_tui_section(self, key, repo->changes->len > 0 || repo->error != NULL || self->repos->len < 4, "%s", repo->name);
			build_repo(self, i);
			ai_tui_section_end(self);
		}
		else
			build_repo(self, i);
	}
}

/* ---- what the cursor means ------------------------------------------------------------ */

/* Every key begins with its repository's number. */
static Repo *
current_repo(ChangesPage *self)
{
	AiTuiRow *row = ai_tui_current(self);
	guint64 index = 0;

	if (self->repos == NULL || self->repos->len == 0)
	{
		ai_tui_say(self, "There is no repository here");
		return NULL;
	}
	if (row != NULL && g_ascii_isdigit(row->key[0]))
		index = g_ascii_strtoull(row->key, NULL, 10);
	else if (self->repos->len > 1)
	{
		ai_tui_say(self, "Put the cursor into one of the repositories first");
		return NULL;
	}
	return index < self->repos->len ? g_ptr_array_index(self->repos, index) : NULL;
}

/* The file under the cursor, or every file of the section it is on. */
static GPtrArray *
current_files(ChangesPage *self, Repo *repo, gboolean staged)
{
	AiTuiRow *row = ai_tui_current(self);
	GPtrArray *files = g_ptr_array_new();
	const gchar *part;
	guint i;

	if (row == NULL)
		return files;
	if (row->kind == ROW_FILE)
	{
		if (ai_git_change_get_staged(row->item) == staged)
			g_ptr_array_add(files, row->item);
		return files;
	}
	part = strchr(row->key, ':');
	if (row->kind != 0 || part == NULL || part[1] == '\0')
		return files;
	for (i = 0; i < repo->changes->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(repo->changes, i);

		if (strcmp(PARTS[part_of(change)].key, part + 1) == 0 && ai_git_change_get_staged(change) == staged)
			g_ptr_array_add(files, change);
	}
	return files;
}

/* ---- staging ---------------------------------------------------------------------------- */

static gpointer
stage(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(job->directory);

	return GINT_TO_POINTER(ai_git_changes_stage(changes, job->list, job->flag, cancellable, error));
}

static void
reload(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	(void)job;
	(void)result;
	(void)error;
	((AiTuiBase *)page)->quiet = TRUE;
	changes_load(page);
	((AiTuiBase *)page)->quiet = FALSE;
}

static void
stage_files(ChangesPage *self, Repo *repo, GPtrArray *files, gboolean on)
{
	g_autoptr(GPtrArray) paths = g_ptr_array_new();
	g_autofree gchar *count = NULL;
	g_autofree gchar *doing = NULL;
	AiTuiJob job = { 0 };
	guint i;

	for (i = 0; i < files->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(files, i);

		g_ptr_array_add(paths, (gpointer)ai_git_change_get_path(change));
		/* a rename is two paths to the index */
		if (ai_git_change_get_old_path(change) != NULL && strcmp(ai_git_change_get_state(change), "renamed") == 0)
			g_ptr_array_add(paths, (gpointer)ai_git_change_get_old_path(change));
	}
	g_ptr_array_add(paths, NULL);
	count = ai_tui_count(files->len, "file", "files");
	doing = g_strdup_printf("%s %s", on ? "Staging" : "Unstaging", count);
	job.directory = repo->path;
	job.list = (const gchar *const *)paths->pdata;
	job.flag = on;
	ai_tui_act(self, doing, "", &job, stage, NULL, reload);
}

static void
stage_current(ChangesPage *self, gboolean on)
{
	Repo *repo = current_repo(self);
	g_autoptr(GPtrArray) files = NULL;

	if (repo == NULL)
		return;
	files = current_files(self, repo, !on);
	if (files->len == 0)
	{
		ai_tui_say(self, on ? "Put the cursor on a file, or on a section, that is not staged" : "Put the cursor on a staged file, or on that section");
		return;
	}
	stage_files(self, repo, files, on);
}

static void do_stage(gpointer page) { stage_current(page, TRUE); }
static void do_unstage(gpointer page) { stage_current(page, FALSE); }

static void
stage_all(ChangesPage *self, gboolean on)
{
	Repo *repo = current_repo(self);
	g_autoptr(GPtrArray) files = g_ptr_array_new();
	guint i;

	for (i = 0; repo != NULL && i < repo->changes->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(repo->changes, i);

		/* a conflict is resolved file by file */
		if (ai_git_change_get_staged(change) != on && part_of(change) != PART_CONFLICT)
			g_ptr_array_add(files, change);
	}
	if (files->len > 0)
		stage_files(self, repo, files, on);
	else if (repo != NULL)
		ai_tui_say(self, on ? "Everything is staged" : "Nothing is staged");
}

static void do_stage_all(gpointer page) { stage_all(page, TRUE); }
static void do_unstage_all(gpointer page) { stage_all(page, FALSE); }

/* ---- committing --------------------------------------------------------------------------- */

static gpointer
commit(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);

	return ai_forge_commit(forge, job->text, NULL, job->flag, cancellable, error);
}

static void
on_commit_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Committing", "Committed", job, commit, g_free, reload);
}

static gchar *
hooks_note(const gchar * const *hooks)
{
	g_autofree gchar *names = hooks != NULL && hooks[0] != NULL ? g_strjoinv(", ", (gchar **)hooks) : NULL;

	return names != NULL ? g_strdup_printf("It runs this repository's %s.", names) : g_strdup("No hooks run.");
}

/* @job has the repository, how many files and the branch; the message is new. */
static void
on_message(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *message = g_strdup(value);
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *count = ai_tui_count(job->number, "file", "files");
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob next = *job;

	g_strstrip(message);
	if (*message == '\0')
	{
		ai_tui_say(page, "No message, no commit");
		return;
	}
	lines = g_strsplit(message, "\n", 2);
	next.text = message;
	question = g_strdup_printf("Commit %s%s to %s?\n\"%s\"%s %s", job->flag ? "all " : "", count, job->text2, lines[0],
	                           lines[1] != NULL ? " and more." : ".", job->text3);
	yes = g_strdup_printf("Yes, commit to %s", job->text2);
	ai_tui_confirm(page, question, yes, &next, on_commit_confirmed);
}

static gpointer
read_patch(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(job->directory);
	g_autofree gchar *patch = NULL;

	if (!job->flag)
		return ai_git_changes_dup_staged_patch(changes, 0, cancellable, error);
	{
		/* everything will be staged: the same text from the worktree */
		g_autoptr(AiDiffSource) source = ai_diff_source_new(job->directory, NULL);
		g_autoptr(AiDiff) diff = ai_diff_source_load(source, AI_DIFF_KIND_UNCOMMITTED, NULL, cancellable, error);
		GString *text = g_string_new(NULL);
		guint i, k;

		if (diff == NULL || !ai_diff_load_all(diff, 4000, cancellable, error))
		{
			g_string_free(text, TRUE);
			return NULL;
		}
		for (i = 0; i < ai_diff_get_n_files(diff) && text->len < 64 * 1024; i++)
		{
			AiDiffFile *file = ai_diff_get_file(diff, i);
			g_autofree gchar *name = ai_diff_file_dup_display_path(file);

			g_string_append_printf(text, "diff --git a/%s b/%s\n--- a/%s\n+++ b/%s\n", name, name, name, name);
			for (k = 0; k < ai_diff_file_get_n_lines(file) && text->len < 64 * 1024; k++)
			{
				AiDiffLineKind kind;
				const gchar *line = NULL;

				ai_diff_file_get_line(file, k, &kind, NULL, NULL, &line, NULL);
				g_string_append_printf(text, "%c%s\n", kind == AI_DIFF_LINE_ADDED ? '+' : kind == AI_DIFF_LINE_REMOVED ? '-' : ' ', line);
			}
		}
		return g_string_free(text, FALSE);
	}
}

static void
on_patch(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (error == NULL)
		ai_tui_generate(page, "Writing a message", AI_TEXT_COMMIT, *result, job, on_message);
}

static void
on_how(gpointer page, const gchar *value, AiTuiJob *job)
{
	if (strcmp(value, "line") == 0)
		ai_tui_ask(page, "commit-message", "Message:", NULL, job, on_message);
	else if (strcmp(value, "generate") == 0)
		ai_tui_act(page, "Reading the changes", "", job, read_patch, g_free, on_patch);
	else
		ai_tui_ask_editor(page, "commit", "", "The commit's message: a first line of its own, an empty one, then the rest.", job, on_message);
}

static void
do_commit(gpointer page)
{
	ChangesPage *self = page;
	Repo *repo = current_repo(self);
	g_autofree gchar *hooks = NULL;
	g_autofree gchar *count = NULL;
	g_autofree gchar *prompt = NULL;
	const gchar *branch;
	AiTuiJob job = { 0 };
	GList *list = NULL;
	guint i, staged = 0;

	if (repo == NULL || repo->status == NULL)
		return;
	if (ai_forge_status_get_n_conflicts(repo->status) > 0)
	{
		ai_tui_say(self, "There are files in conflict; resolve and stage them first");
		return;
	}
	if (repo->changes->len == 0)
	{
		ai_tui_say(self, "There is nothing to commit");
		return;
	}
	for (i = 0; i < repo->changes->len; i++)
		staged += ai_git_change_get_staged(g_ptr_array_index(repo->changes, i));
	branch = ai_forge_status_get_branch(repo->status);
	hooks = hooks_note(ai_forge_status_get_commit_hooks(repo->status));
	job.directory = repo->path;
	job.text2 = branch != NULL ? branch : "no branch";
	job.text3 = hooks;
	job.flag = staged == 0;
	job.number = staged > 0 ? staged : repo->changes->len;
	count = ai_tui_count(job.number, "file", "files");
	prompt = job.flag ? g_strdup_printf("Nothing is staged: commit all %s, untracked ones too. The message:", count)
	                  : g_strdup_printf("Commit %s. The message:", count);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Type one line", NULL, "line"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Write it in $EDITOR", NULL, "editor"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Have it written", "asks the model set up for texts", "generate"));
	ai_tui_choose(self, "commit-how", prompt, list, &job, on_how);
}

/* ---- pushing -------------------------------------------------------------------------------- */

static gpointer
push(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);

	return ai_forge_push(forge, job->text, (AiForgePushFlags)job->number, cancellable, error);
}

static void
on_pushed(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (error == NULL)
		ai_tui_say(page, "Pushed to %s", (const gchar *)*result);
	reload(page, job, result, error);
}

static void
on_push_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *doing = g_strdup_printf("Pushing %s", job->text);

	(void)value;
	ai_tui_act(page, doing, "", job, push, g_free, on_pushed);
}

static void
push_current(ChangesPage *self, gboolean force)
{
	Repo *repo = current_repo(self);
	const gchar *target;
	const gchar *branch;
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *hooks = NULL;
	g_autofree gchar *what = NULL;
	g_autofree gchar *question = NULL;
	g_autofree gchar *yes = NULL;
	AiTuiJob job = { 0 };

	if (repo == NULL || repo->status == NULL)
		return;
	branch = ai_forge_status_get_branch(repo->status);
	target = ai_forge_status_get_push_target(repo->status);
	if (branch == NULL || target == NULL)
	{
		ai_tui_say(self, branch == NULL ? "There is no branch to push" : "This repository has no remote");
		return;
	}
	if (!force && ai_forge_status_get_behind(repo->status) > 0)
	{
		ai_tui_say(self, "%s has %u commits that are not here. Pull first, or F replaces that branch.",
		           ai_forge_status_get_upstream(repo->status), ai_forge_status_get_behind(repo->status));
		return;
	}
	if (!force && ai_forge_status_get_upstream(repo->status) != NULL && ai_forge_status_get_ahead(repo->status) == 0)
	{
		ai_tui_say(self, "%s is at the same commit already", ai_forge_status_get_upstream(repo->status));
		return;
	}
	parts = g_strsplit(target, " ", 2);
	hooks = hooks_note(ai_forge_status_get_push_hooks(repo->status));
	what = ai_forge_status_get_upstream(repo->status) != NULL
		? ai_tui_count(ai_forge_status_get_ahead(repo->status), "commit", "commits") : g_strdup("a new branch");
	question = force
		? g_strdup_printf("Replace refs/heads/%s on %s with what is here?\nCommits that are only there are lost, unless somebody pushed since the last fetch. %s",
		                  branch, parts[0], hooks)
		: g_strdup_printf("Push %s: refs/heads/%s to %s?\n%s", what, branch, parts[0], hooks);
	yes = force ? g_strdup_printf("Yes, replace %s on %s", branch, parts[0]) : g_strdup_printf("Yes, push %s to %s", branch, parts[0]);
	job.directory = repo->path;
	job.text = branch;
	job.number = (force ? AI_FORGE_PUSH_FORCE_WITH_LEASE : AI_FORGE_PUSH_NONE)
		| (ai_forge_status_get_upstream(repo->status) == NULL ? AI_FORGE_PUSH_SET_UPSTREAM : 0);
	ai_tui_confirm(self, question, yes, &job, on_push_confirmed);
}

static void do_push(gpointer page) { push_current(page, FALSE); }
static void do_force_push(gpointer page) { push_current(page, TRUE); }

/* ---- a pull request --------------------------------------------------------------------------- */

/* The branch's commits, newest first as git has them, after its base. */
static gpointer
read_commits(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiDiffSource) source = ai_diff_source_new(job->directory, NULL);
	g_autofree gchar *base = ai_diff_source_dup_default_base(source, cancellable, error);
	g_autofree gchar *range = NULL;
	g_autofree gchar *log = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	const gchar *args[] = { "log", "--reverse", "--max-count=100", "--format=%s%n%n%b", NULL, "--", NULL };

	if (base == NULL)
		return NULL;
	range = g_strdup_printf("%s..HEAD", base);
	args[4] = range;
	run.cwd = job->directory;
	run.max_output = 64 * 1024;
	run.flags = AI_VCS_RUN_TRUNCATE;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	log = ai_vcs_bytes_text(out.data);
	g_strstrip(log);
	if (*log == '\0')
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "This branch has no commits that %s does not have", base);
		return NULL;
	}
	return g_strdup_printf("%s\n%s", strrchr(base, '/') != NULL && g_str_has_prefix(base, "origin/") ? base + 7 : base, log);
}

static gpointer
create_request(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForge) forge = ai_forge_new(job->directory);

	return ai_forge_create_request(forge, job->text, job->text2, job->text3, NULL, job->flag, cancellable, error);
}

static void
on_created(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	AiTuiBase *b = page;
	AiWorkSession *work = b->host->get_work(b->host->data);
	AiForgeRequest *request = *result;
	g_autofree gchar *argument = NULL;

	(void)job;
	if (error != NULL)
		return;
	if (work != NULL)
		ai_work_session_add_link(work, ai_forge_request_get_url(request), NULL);
	ai_tui_say(page, "Opened #%u: %s", ai_forge_request_get_number(request), ai_forge_request_get_url(request));
	argument = g_strdup_printf("%u", ai_forge_request_get_number(request));
	b->host->open_page(b->host->data, "pr", argument);
}

static void
on_create_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	if (strcmp(value, "no") == 0)
		return;
	job->flag = strcmp(value, "draft") == 0;
	ai_tui_act(page, "Opening the pull request", "", job, create_request, g_object_unref, on_created);
}

/* @job: the repository and, in text3, the branch; the text's first line is the title. */
static void
on_request_text(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_auto(GStrv) parts = g_strsplit(value, "\n", 2);
	g_autofree gchar *question = NULL;
	AiTuiJob next = *job;
	GList *list = NULL;

	if (parts[0] == NULL || *g_strstrip(parts[0]) == '\0')
	{
		ai_tui_say(page, "No title, no pull request");
		return;
	}
	next.text = parts[0];
	next.text2 = parts[1] != NULL ? g_strstrip(parts[1]) : "";
	question = g_strdup_printf("Publicly ask to merge %s into %s?\n\"%s\"", job->text3, job->list[0], parts[0]);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "No", NULL, "no"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, open the pull request", NULL, "yes"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Yes, as a draft", NULL, "draft"));
	ai_tui_choose(page, NULL, question, list, &next, on_create_confirmed);
}

static void
on_request_how(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autofree gchar *local = NULL;

	if (strcmp(value, "generate") == 0)
	{
		ai_tui_generate(page, "Writing a title and a description", AI_TEXT_PULL_REQUEST, job->text, job, on_request_text);
		return;
	}
	local = ai_text_generator_local(AI_TEXT_PULL_REQUEST, job->text);
	if (strcmp(value, "commits") == 0)
		on_request_text(page, local != NULL ? local : "", job);
	else
		ai_tui_ask_editor(page, "pull-request", local, "The first line is the title, the rest the description.", job, on_request_text);
}

static void
on_commits(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	AiTuiJob next = *job;
	g_autofree gchar *base = NULL;
	const gchar *names[2] = { NULL, NULL };
	const gchar *log;
	GList *list = NULL;
	g_autofree gchar *prompt = NULL;

	if (error != NULL)
		return;
	/* the first line is what the branch is compared with */
	log = strchr(*result, '\n');
	names[0] = base = g_strndup(*result, log != NULL ? (gsize)(log - (gchar *)*result) : strlen(*result));
	next.list = names;
	next.text = log != NULL ? log + 1 : "";
	prompt = g_strdup_printf("Title and description for %s:", job->text3);
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "From its commits", NULL, "commits"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Write them in $EDITOR", "begins with the commits", "editor"));
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Have them written", "asks the model set up for texts", "generate"));
	ai_tui_choose(page, "request-how", prompt, list, &next, on_request_how);
}

static void
do_request(gpointer page)
{
	ChangesPage *self = page;
	Repo *repo = current_repo(self);
	AiTuiJob job = { 0 };

	if (repo == NULL || repo->status == NULL)
		return;
	if (ai_forge_status_get_branch(repo->status) == NULL)
	{
		ai_tui_say(self, "There is no branch to ask for");
		return;
	}
	if (ai_forge_status_get_upstream(repo->status) == NULL || ai_forge_status_get_ahead(repo->status) > 0)
	{
		ai_tui_say(self, "Push %s first (P); a pull request shows what was pushed", ai_forge_status_get_branch(repo->status));
		return;
	}
	job.directory = repo->path;
	job.text3 = ai_forge_status_get_branch(repo->status);
	ai_tui_act(self, "Reading the branch's commits", "", &job, read_commits, g_free, on_commits);
}

/* ---- the rest ---------------------------------------------------------------------------------- */

/* ---- throwing one file's changes away ------------------------------------------------------ */

static gpointer
discard(AiTuiJob *job, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(job->directory);
	g_autoptr(GList) one = g_list_prepend(NULL, job->object);

	return ai_git_changes_discard(changes, one, job->text, cancellable, error);
}

static void
on_discarded(gpointer page, AiTuiJob *job, gpointer *result, const GError *error)
{
	if (error == NULL)
		ai_tui_say(page, "Discarded. Checkpoint %u has what it was; the checkpoints page brings it back", ai_checkpoint_get_number(*result));
	reload(page, job, result, error);
}

static void
on_discard_confirmed(gpointer page, const gchar *value, AiTuiJob *job)
{
	(void)value;
	ai_tui_act(page, "Discarding", "", job, discard, g_object_unref, on_discarded);
}

static void
do_discard(gpointer page)
{
	ChangesPage *self = page;
	Repo *repo = current_repo(self);
	AiGitChange *change = repo != NULL ? ai_tui_current_item(self, ROW_FILE, "a file") : NULL;
	const gchar *session = ai_tui_session(self);
	g_autofree gchar *path = NULL;
	g_autofree gchar *question = NULL;
	AiTuiJob job = { 0 };
	Part part;

	if (change == NULL)
		return;
	part = part_of(change);
	if (part == PART_CONFLICT)
	{
		ai_tui_say(self, "It is in conflict: settle that first");
		return;
	}
	if (session == NULL)
	{
		ai_tui_say(self, "There is no session to keep a checkpoint of it in");
		return;
	}
	path = ai_vcs_display_path(ai_git_change_get_path(change));
	question = g_strdup_printf(part == PART_UNTRACKED ? "Delete %s?\nGit does not have it." : part == PART_STAGED
		? "Discard the changes of %s?\nIt goes back to the last commit, with what was changed since it was staged."
		: "Discard the changes of %s?\nIt goes back to what is staged, or to the last commit.", path);
	{
		gchar *whole = g_strconcat(question, " A checkpoint keeps it first.", NULL);

		g_free(question);
		question = whole;
	}
	job.object = change;
	job.directory = repo->path;
	job.text = session;
	ai_tui_confirm(self, question, part == PART_UNTRACKED ? "Yes, delete it" : "Yes, discard them", &job, on_discard_confirmed);
}

static void
do_diff(gpointer page)
{
	AiTuiBase *b = page;

	b->host->open_page(b->host->data, "diff", "uncommitted");
}

static void
do_edit(gpointer page)
{
	ChangesPage *self = page;
	Repo *repo = current_repo(self);
	AiGitChange *change = repo != NULL ? ai_tui_current_item(self, ROW_FILE, "a file") : NULL;
	g_autofree gchar *path = NULL;

	if (change == NULL)
		return;
	if (strcmp(ai_git_change_get_state(change), "deleted") == 0)
	{
		ai_tui_say(self, "This file is gone");
		return;
	}
	path = g_build_filename(repo->path, ai_git_change_get_path(change), NULL);
	ai_tui_edit_file(self, path, 0);
	changes_load(self);
}

static void
changes_open(gpointer page, AiTuiRow *row)
{
	g_autofree gchar *key = g_strdup(row->key);

	if (row->kind == ROW_FILE)
		ai_tui_set_open(page, key, !ai_tui_get_open(page, key, FALSE));
}

static const AiTuiCommand COMMANDS[] = {
	{ "s", "stage the file, or the whole section", do_stage },
	{ "u", "take it out of the next commit again", do_unstage },
	{ "x", "discard the changes of the file, keeping a checkpoint", do_discard },
	{ "S", "stage everything", do_stage_all },
	{ "U", "unstage everything", do_unstage_all },
	{ "c", "commit what is staged", do_commit },
	{ "P", "push this branch", do_push },
	{ "F", "replace the remote branch with this one, if nobody else pushed", do_force_push },
	{ "r", "open a pull request for this branch", do_request },
	{ "d", "all uncommitted changes on the diff page", do_diff },
	{ "e|o", "open the file in $EDITOR", do_edit },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(ChangesPage), COMMANDS, changes_start, changes_load, changes_build, changes_open, changes_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_changes, "changes", "Repository", "git-commit", KIND,
                   "TAB diff  s stage  u unstage  c commit  P push  r pull request  ? keys")
