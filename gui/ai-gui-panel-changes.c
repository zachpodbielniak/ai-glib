/*
 * ai-gui-panel-changes.c - Stage, commit, push, open a pull request
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Arguments: "commit", "push", "pr": what to begin with.
 *
 * Every repository of the project has its own branch, its own list and its
 * own commit.  What a commit takes, which hooks run and which ref a push
 * writes is said before it is done.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include "vcs/ai-vcs-private.h"

#include <string.h>

enum
{
	ROW_REPOSITORY = 1,
	ROW_STAGED,
	ROW_CHANGED,
	ROW_NEW,
	ROW_CONFLICT
};

/* One repository as it was when it was read.  Not changed afterwards. */
typedef struct
{
	gint           refs;
	gchar         *path;
	gchar         *name;
	gchar         *error;       /* instead of all below */
	AiForgeStatus *status;
	gchar         *base;        /* the default branch, or NULL */
	gchar         *outgoing;    /* subjects that are not on the remote */
	guint          n_outgoing;
	gchar         *branch_log;  /* what a pull request would have */
	GPtrArray     *files;       /* AiGitChange */
} Repo;

typedef struct
{
	Repo        *repo;
	AiGitChange *change;
} File;

typedef struct
{
	gchar           *soon;      /* an argument that waits for the rows */
	AiTextGenerator *generator;
	gchar           *model;     /* who would write, or NULL for nobody */
	gboolean         asked_generator;
} Changes;

static void repo_unref(gpointer data);

static void
changes_free(gpointer data)
{
	Changes *self = data;

	g_free(self->soon);
	g_free(self->model);
	g_clear_object(&self->generator);
	g_free(self);
}

static Repo *
repo_ref(Repo *repo)
{
	g_atomic_int_inc(&repo->refs);
	return repo;
}

static void
repo_unref(gpointer data)
{
	Repo *repo = data;

	if (!g_atomic_int_dec_and_test(&repo->refs))
		return;
	g_free(repo->path);
	g_free(repo->name);
	g_free(repo->error);
	g_clear_object(&repo->status);
	g_free(repo->base);
	g_free(repo->outgoing);
	g_free(repo->branch_log);
	g_clear_pointer(&repo->files, g_ptr_array_unref);
	g_free(repo);
}

static void
file_free(gpointer data)
{
	File *file = data;

	repo_unref(file->repo);
	g_object_unref(file->change);
	g_free(file);
}

/* ---- reading -------------------------------------------------------------------- */

static gchar *
git_text(const gchar *cwd, GCancellable *cancellable, const gchar *const *args)
{
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	run.cwd = cwd;
	run.max_output = 64 * 1024;
	run.flags = AI_VCS_RUN_TRUNCATE;
	return ai_vcs_git(&run, args, cancellable, &out, NULL) ? g_strchomp(ai_vcs_bytes_text(out.data)) : NULL;
}

static guint
count_lines(const gchar *text)
{
	guint n = text != NULL && *text != '\0' ? 1 : 0;

	for (; text != NULL && *text != '\0'; text++)
		n += *text == '\n';
	return n;
}

static Repo *
repo_read(const gchar *path, const gchar *name, GCancellable *cancellable)
{
	static const gchar *const outgoing_args[] = { "log", "--format=%s", "-n", "30", "@{upstream}..HEAD", NULL };
	g_autoptr(AiForge) forge = ai_forge_new(path);
	g_autoptr(AiVcsRepo) opened = NULL;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(path);
	GList *list, *l;
	Repo *repo = g_new0(Repo, 1);

	repo->refs = 1;
	repo->path = g_strdup(path);
	repo->name = g_strdup(name);
	repo->status = ai_forge_get_status(forge, cancellable, &error);
	opened = repo->status != NULL ? ai_vcs_repo_open(path, cancellable, &error) : NULL;
	repo->files = g_ptr_array_new_with_free_func(g_object_unref);
	list = opened != NULL ? ai_git_changes_list(changes, cancellable, &error) : NULL;
	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(repo->files, l->data);
	g_list_free(list);
	if (error != NULL)
	{
		repo->error = g_strdup(error->message);
		return repo;
	}
	repo->base = ai_vcs_default_base(opened, cancellable, NULL);
	repo->outgoing = git_text(path, cancellable, outgoing_args);
	repo->n_outgoing = count_lines(repo->outgoing);
	if (repo->base != NULL)
	{
		g_autofree gchar *range = g_strdup_printf("%s..HEAD", repo->base);
		const gchar *log_args[] = { "log", "--reverse", "--format=%s%n%n%b", "-n", "50", range, NULL };

		repo->branch_log = git_text(path, cancellable, log_args);
	}
	return repo;
}

static gpointer
do_read(gpointer input, GCancellable *cancellable, GError **error)
{
	gchar **names = input;
	g_autoptr(AiProjectFile) file = ai_project_file_load(names[0], cancellable, NULL);
	g_autoptr(AiRepositorySet) set = ai_repository_set_new(names[0], names[1],
		file != NULL ? ai_project_file_get_ignored_repositories(file) : NULL);
	g_autoptr(GError) problem = NULL;
	GPtrArray *repos = g_ptr_array_new_with_free_func(repo_unref);
	GList *list = ai_repository_set_list(set, cancellable, &problem);
	GList *l;

	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(repos, repo_read(ai_repository_get_path(l->data), ai_repository_get_name(l->data), cancellable));
	g_list_free_full(list, g_object_unref);
	if (problem != NULL)
	{
		g_ptr_array_unref(repos);
		g_propagate_error(error, g_steal_pointer(&problem));
		return NULL;
	}
	return repos;
}

static gint
part_of(AiGitChange *change)
{
	const gchar *state = ai_git_change_get_state(change);

	return strcmp(state, "conflict") == 0 ? ROW_CONFLICT : strcmp(state, "untracked") == 0 ? ROW_NEW
		: ai_git_change_get_staged(change) ? ROW_STAGED : ROW_CHANGED;
}

static void
add_files(GPtrArray *rows, Repo *repo, gint which, const gchar *title)
{
	gboolean first = TRUE;
	guint i;

	for (i = 0; i < repo->files->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(repo->files, i);
		const gchar *state = ai_git_change_get_state(change), *path = ai_git_change_get_path(change), *old = ai_git_change_get_old_path(change);
		g_autofree gchar *name = NULL;
		g_autofree gchar *folder = NULL;
		g_autofree gchar *about = NULL;
		g_autofree gchar *id = NULL;
		AiGuiRow *row;
		File *file;

		if (part_of(change) != which)
			continue;
		if (first)
			g_ptr_array_add(rows, ai_gui_row_new_heading(title));
		first = FALSE;
		name = g_path_get_basename(path);
		folder = g_path_get_dirname(path);
		about = old != NULL ? g_strdup_printf(_("%s, from %s"), folder, old) : strcmp(folder, ".") == 0 ? NULL : g_strdup(folder);
		id = g_strdup_printf("%s\n%d\n%s", repo->path, which, path);
		row = ai_gui_row_new(id, name, about);
		row->tag = which;
		ai_gui_row_set_badge(row, state, which == ROW_CONFLICT || strcmp(state, "deleted") == 0 ? AI_GUI_TONE_BAD
		                     : which == ROW_NEW || strcmp(state, "new") == 0 ? AI_GUI_TONE_OK : AI_GUI_TONE_WARN);
		file = g_new0(File, 1);
		file->repo = repo_ref(repo);
		file->change = g_object_ref(change);
		ai_gui_row_set_data(row, file, file_free);
		g_ptr_array_add(rows, row);
	}
}

static void act_commit(AiGuiKit *kit, AiGuiRow *row);
static void act_push(AiGuiKit *kit, AiGuiRow *row);
static void act_request(AiGuiKit *kit, AiGuiRow *row);

static void
begin(AiGuiKit *kit, const gchar *what)
{
	if (g_strcmp0(what, "commit") == 0)
		act_commit(kit, ai_gui_kit_get_selected(kit));
	else if (g_strcmp0(what, "push") == 0)
		act_push(kit, ai_gui_kit_get_selected(kit));
	else if (g_strcmp0(what, "pr") == 0)
		act_request(kit, ai_gui_kit_get_selected(kit));
}

static void
on_read(AiGuiKit *kit, gpointer result, const GError *error)
{
	Changes *self = ai_gui_kit_state(kit);
	GPtrArray *repos = result;
	GPtrArray *rows;
	guint i, changed = 0;
	g_autofree gchar *caption = NULL;
	g_autofree gchar *soon = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (repos->len == 0)
	{
		ai_gui_kit_set_caption(kit, "");
		ai_gui_kit_show_empty(kit, "folder-symbolic", _("No repository here"),
		                      _("The conversation's folder is not in a git repository. `git init` makes it one."));
		return;
	}
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < repos->len; i++)
	{
		Repo *repo = g_ptr_array_index(repos, i);
		const gchar *branch = repo->status != NULL ? ai_forge_status_get_branch(repo->status) : NULL;
		g_autoptr(GString) about = g_string_new(NULL);
		AiGuiRow *row;

		if (repo->error != NULL)
			g_string_append(about, repo->error);
		else
		{
			const gchar *upstream = ai_forge_status_get_upstream(repo->status);

			g_string_append(about, upstream != NULL ? upstream : _("not on the remote yet"));
			if (ai_forge_status_get_ahead(repo->status) > 0)
				g_string_append_printf(about, _(" \xc2\xb7 %u to push"), ai_forge_status_get_ahead(repo->status));
			if (ai_forge_status_get_behind(repo->status) > 0)
				g_string_append_printf(about, _(" \xc2\xb7 %u behind"), ai_forge_status_get_behind(repo->status));
		}
		row = ai_gui_row_new(repo->path, repos->len > 1 || branch == NULL ? repo->name : branch, about->str);
		if (repos->len > 1 && branch != NULL)
			ai_gui_row_set_badge(row, branch, AI_GUI_TONE_WORK);
		else if (repo->error != NULL)
			ai_gui_row_set_badge(row, _("unreadable"), AI_GUI_TONE_BAD);
		row->icon = repos->len > 1 ? "folder-symbolic" : "media-playlist-consecutive-symbolic";
		row->tag = ROW_REPOSITORY;
		ai_gui_row_set_data(row, repo_ref(repo), repo_unref);
		g_ptr_array_add(rows, row);
		if (repo->error != NULL)
			continue;
		changed += repo->files->len;
		add_files(rows, repo, ROW_CONFLICT, _("In conflict"));
		add_files(rows, repo, ROW_STAGED, _("Staged"));
		add_files(rows, repo, ROW_CHANGED, _("Not staged"));
		add_files(rows, repo, ROW_NEW, _("Untracked"));
	}
	caption = changed == 0 ? g_strdup(_("Everything is committed"))
		: g_strdup_printf(ngettext_gui("%u file changed", "%u files changed", changed), changed);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	soon = g_steal_pointer(&self->soon);
	if (soon != NULL)
		begin(kit, soon);
}

static gpointer
do_generator(gpointer input, GCancellable *cancellable, GError **error)
{
	return ai_text_generator_new_from_config(NULL, error);
}

static void
on_generator(AiGuiKit *kit, gpointer result, const GError *error)
{
	Changes *self = ai_gui_kit_state(kit);
	AiProvider *provider;

	/* A section that is wrong is said where it would have been used. */
	g_set_object(&self->generator, result);
	provider = self->generator != NULL ? ai_text_generator_get_provider(self->generator) : NULL;
	g_free(self->model);
	self->model = provider != NULL ? g_strdup(ai_provider_get_name(provider)) : NULL;
}

static void
on_refresh(AiGuiKit *kit)
{
	Changes *self = ai_gui_kit_state(kit);
	gchar **names;

	if (!ai_gui_kit_need_session(kit))
		return;
	names = g_new0(gchar *, 3);
	names[0] = g_strdup(ai_gui_kit_directory(kit));
	names[1] = g_strdup(ai_gui_kit_session_id(kit));
	ai_gui_kit_show_loading(kit, _("Reading the repository…"));
	ai_gui_kit_load(kit, do_read, names, (GDestroyNotify)g_strfreev, on_read, (GDestroyNotify)g_ptr_array_unref);
	if (!self->asked_generator)
		ai_gui_kit_load_detail(kit, do_generator, NULL, NULL, on_generator, g_object_unref);
	self->asked_generator = TRUE;
}

/* ---- staging --------------------------------------------------------------------- */

static Repo *
row_repo(AiGuiKit *kit, AiGuiRow *row)
{
	if (row == NULL)
		row = ai_gui_kit_get_selected(kit);
	if (row == NULL || row->data == NULL)
		return NULL;
	return row->tag == ROW_REPOSITORY ? row->data : ((File *)row->data)->repo;
}

/* What is done in one repository, and to which of its files. */
typedef struct
{
	gchar    *directory;
	GList    *changes;      /* AiGitChange */
	gchar    *session;      /* whose checkpoint: to discard */
	gboolean  stage;
} Stage;

static void
stage_free(gpointer data)
{
	Stage *stage = data;

	g_free(stage->directory);
	g_free(stage->session);
	g_list_free_full(stage->changes, g_object_unref);
	g_free(stage);
}

static GPtrArray *
stages_new(void)
{
	return g_ptr_array_new_with_free_func(stage_free);
}

static Stage *
stage_for(GPtrArray *stages, Repo *repo, gboolean on)
{
	Stage *stage;
	guint i;

	for (i = 0; i < stages->len; i++)
		if (strcmp(((Stage *)g_ptr_array_index(stages, i))->directory, repo->path) == 0)
			return g_ptr_array_index(stages, i);
	stage = g_new0(Stage, 1);
	stage->directory = g_strdup(repo->path);
	stage->stage = on;
	g_ptr_array_add(stages, stage);
	return stage;
}

static gpointer
do_stage(gpointer input, GCancellable *cancellable, GError **error)
{
	GPtrArray *stages = input;
	guint i;

	for (i = 0; i < stages->len; i++)
	{
		Stage *stage = g_ptr_array_index(stages, i);
		g_autoptr(AiGitChanges) changes = ai_git_changes_new(stage->directory);
		g_autoptr(GPtrArray) paths = g_ptr_array_new();
		GList *l;

		for (l = stage->changes; l != NULL; l = l->next)
		{
			g_ptr_array_add(paths, (gpointer)ai_git_change_get_path(l->data));
			/* Of a rename both names, or half of it stays behind. */
			if (ai_git_change_get_old_path(l->data) != NULL && strcmp(ai_git_change_get_state(l->data), "renamed") == 0)
				g_ptr_array_add(paths, (gpointer)ai_git_change_get_old_path(l->data));
		}
		g_ptr_array_add(paths, NULL);
		if (!ai_git_changes_stage(changes, (const gchar *const *)paths->pdata, stage->stage, cancellable, error))
			return NULL;
	}
	return NULL;
}

static void
on_changed(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	ai_gui_kit_refresh(kit);
}

/* Everything of @repo that is (not) staged. */
static void
stage_all(AiGuiKit *kit, Repo *repo, gboolean on)
{
	GPtrArray *stages = stages_new();
	guint i;

	for (i = 0; i < repo->files->len; i++)
	{
		AiGitChange *change = g_ptr_array_index(repo->files, i);
		Stage *stage;

		if (ai_git_change_get_staged(change) == on || part_of(change) == ROW_CONFLICT)
			continue;
		stage = stage_for(stages, repo, on);
		stage->changes = g_list_append(stage->changes, g_object_ref(change));
	}
	if (stages->len == 0)
	{
		ai_gui_kit_say(kit, "%s", on ? _("Everything is staged") : _("Nothing is staged"));
		g_ptr_array_unref(stages);
		return;
	}
	ai_gui_kit_act(kit, on ? _("Staging everything") : _("Unstaging everything"), do_stage, stages,
	               (GDestroyNotify)g_ptr_array_unref, on_changed, NULL);
}

/* The files that are marked, or the one under the cursor. */
static GPtrArray *
chosen_files(AiGuiKit *kit)
{
	GPtrArray *rows = ai_gui_kit_dup_marked(kit);
	guint i;

	for (i = rows->len; i > 0; i--)
		if (((AiGuiRow *)g_ptr_array_index(rows, i - 1))->tag == ROW_REPOSITORY)
			g_ptr_array_remove_index(rows, i - 1);
	return rows;
}

static void
act_stage(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GPtrArray) rows = NULL;
	g_autofree gchar *doing = NULL;
	GPtrArray *stages;
	gboolean on = FALSE;
	guint i, n = 0;

	if (ai_gui_kit_get_n_marked(kit) == 0 && row->tag == ROW_REPOSITORY)
	{
		stage_all(kit, row->data, TRUE);
		return;
	}
	/* Of several, all go in as long as one of them is not in yet. */
	rows = chosen_files(kit);
	for (i = 0; i < rows->len; i++)
		on = on || ((AiGuiRow *)g_ptr_array_index(rows, i))->tag != ROW_STAGED;
	stages = stages_new();
	for (i = 0; i < rows->len; i++)
	{
		AiGuiRow *each = g_ptr_array_index(rows, i);
		File *file = each->data;
		Stage *stage;

		if (on && each->tag == ROW_STAGED)
			continue;
		stage = stage_for(stages, file->repo, on);
		stage->changes = g_list_append(stage->changes, g_object_ref(file->change));
		n++;
	}
	if (n == 1)
		doing = g_strdup_printf(on ? _("Staging %s") : _("Unstaging %s"),
			ai_git_change_get_path(((Stage *)g_ptr_array_index(stages, 0))->changes->data));
	else
		doing = g_strdup_printf(on ? _("Staging %u files") : _("Unstaging %u files"), n);
	if (n == 0)
	{
		g_ptr_array_unref(stages);
		return;
	}
	ai_gui_kit_unmark_all(kit);
	ai_gui_kit_act(kit, doing, do_stage, stages, (GDestroyNotify)g_ptr_array_unref, on_changed, NULL);
}

static void
act_unstage_all(AiGuiKit *kit, AiGuiRow *row)
{
	Repo *repo = row_repo(kit, row);

	if (repo != NULL && repo->files != NULL)
		stage_all(kit, repo, FALSE);
}

/* ---- discarding ------------------------------------------------------------------- */

/* Gives the number of the last checkpoint, for the word about it. */
static gpointer
do_discard(gpointer input, GCancellable *cancellable, GError **error)
{
	GPtrArray *stages = input;
	guint number = 0;
	guint i;

	for (i = 0; i < stages->len; i++)
	{
		Stage *stage = g_ptr_array_index(stages, i);
		g_autoptr(AiGitChanges) changes = ai_git_changes_new(stage->directory);
		g_autoptr(AiCheckpoint) kept = ai_git_changes_discard(changes, stage->changes, stage->session, cancellable, error);

		if (kept == NULL)
			return NULL;
		number = ai_checkpoint_get_number(kept);
	}
	return GUINT_TO_POINTER(number);
}

static void
on_discarded(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Discarded. Checkpoint %u has what it was: rewind-files %u brings it back."),
		               GPOINTER_TO_UINT(result), GPOINTER_TO_UINT(result));
	ai_gui_kit_refresh(kit);
}

static void
on_discard(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	GPtrArray *stages = data;

	ai_gui_kit_unmark_all(kit);
	ai_gui_kit_act(kit, _("Discarding"), do_discard, g_ptr_array_ref(stages), (GDestroyNotify)g_ptr_array_unref, on_discarded, NULL);
}

static void
act_discard(AiGuiKit *kit, AiGuiRow *row)
{
	g_autoptr(GPtrArray) rows = chosen_files(kit);
	g_autoptr(GString) text = g_string_new(NULL);
	g_autofree gchar *title = NULL;
	g_autofree gchar *verb = NULL;
	GPtrArray *stages;
	guint i;

	if (rows->len == 0)
		return;
	stages = stages_new();
	for (i = 0; i < rows->len; i++)
	{
		AiGuiRow *each = g_ptr_array_index(rows, i);
		File *file = each->data;
		const gchar *path = ai_git_change_get_path(file->change);
		const gchar *old = ai_git_change_get_old_path(file->change);
		Stage *stage = stage_for(stages, file->repo, FALSE);

		if (each->tag == ROW_CONFLICT)
		{
			ai_gui_kit_say(kit, _("%s is in conflict: settle that first"), path);
			g_ptr_array_unref(stages);
			return;
		}
		if (stage->session == NULL)
			stage->session = g_strdup(ai_gui_kit_session_id(kit));
		stage->changes = g_list_append(stage->changes, g_object_ref(file->change));
		g_string_append_printf(text, "%s/%s\n", file->repo->path, path);
		if (each->tag == ROW_NEW || strcmp(ai_git_change_get_state(file->change), "new") == 0)
			g_string_append(text, _("    is deleted\n"));
		else if (each->tag == ROW_STAGED && old != NULL)
			g_string_append_printf(text, _("    is %s again, as in the last commit\n"), old);
		else if (each->tag == ROW_STAGED)
			g_string_append(text, _("    goes back to the last commit, with what was changed since it was staged\n"));
		else
			g_string_append(text, _("    goes back to what is staged, or to the last commit\n"));
	}
	g_string_append(text, _("\nAll of it is kept as a checkpoint first, so this can be undone."));
	if (rows->len == 1)
	{
		const gchar *path = ai_git_change_get_path(((File *)((AiGuiRow *)g_ptr_array_index(rows, 0))->data)->change);

		title = g_strdup_printf(_("Discard the changes of %s?"), path);
		verb = g_strdup(_("Discard them"));
	}
	else
	{
		title = g_strdup_printf(_("Discard the changes of %u files?"), rows->len);
		verb = g_strdup_printf(_("Discard %u files"), rows->len);
	}
	ai_gui_kit_confirm(kit, title, text->str, verb, TRUE, on_discard, stages, (GDestroyNotify)g_ptr_array_unref);
}

static gchar *
why_discard(AiGuiKit *kit, AiGuiRow *row)
{
	return ai_gui_kit_get_n_marked(kit) > 0 || (row != NULL && row->tag != ROW_REPOSITORY) ? NULL : g_strdup("");
}

static void
act_diff(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "diff", "uncommitted");
}

static void
act_open(AiGuiKit *kit, AiGuiRow *row)
{
	File *file = row->data;
	g_autofree gchar *path = g_build_filename(file->repo->path, ai_git_change_get_path(file->change), NULL);

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "files", path);
}

static gchar *
why_stage(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_get_n_marked(kit) > 0)
		return NULL;
	return row != NULL && row->tag != ROW_STAGED && row->tag != ROW_REPOSITORY ? NULL : g_strdup("");
}

static gchar *
why_unstage(AiGuiKit *kit, AiGuiRow *row)
{
	return ai_gui_kit_get_n_marked(kit) == 0 && row != NULL && row->tag == ROW_STAGED ? NULL : g_strdup("");
}

static gchar *
why_repository(AiGuiKit *kit, AiGuiRow *row)
{
	return ai_gui_kit_get_n_marked(kit) == 0 && row != NULL && row->tag == ROW_REPOSITORY && ((Repo *)row->data)->error == NULL ? NULL : g_strdup("");
}

static gchar *
why_file(AiGuiKit *kit, AiGuiRow *row)
{
	return g_strdup(row != NULL && row->tag == ROW_REPOSITORY ? "" : NULL);
}

/* ---- committing ------------------------------------------------------------------- */

typedef struct
{
	Repo     *repo;
	gchar    *text;
	gboolean  all;
	gchar    *base;
	gboolean  draft;
	gint      flags;
} Order;

static Order *
order_new(Repo *repo)
{
	Order *order = g_new0(Order, 1);

	order->repo = repo_ref(repo);
	return order;
}

static void
order_free(gpointer data)
{
	Order *order = data;

	repo_unref(order->repo);
	g_free(order->text);
	g_free(order->base);
	g_free(order);
}

static Order *
order_copy(const Order *from)
{
	Order *order = order_new(from->repo);

	order->text = g_strdup(from->text);
	order->all = from->all;
	order->base = g_strdup(from->base);
	order->draft = from->draft;
	order->flags = from->flags;
	return order;
}

static gpointer
do_commit(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;
	g_autoptr(AiForge) forge = ai_forge_new(order->repo->path);

	return ai_forge_commit(forge, order->text, NULL, order->all, cancellable, error);
}

static void
on_committed(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Committed %.9s"), (const gchar *)result);
	ai_gui_kit_refresh(kit);
}

static void
on_commit_text(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = order_copy(data);
	g_autofree gchar *doing = g_strdup_printf(_("Committing to %s"), ai_forge_status_get_branch(order->repo->status));

	g_free(order->text);
	order->text = g_strstrip(g_strdup(value));
	if (*order->text == '\0')
	{
		order_free(order);
		ai_gui_kit_say(kit, _("A commit needs a message"));
		return;
	}
	ai_gui_kit_act(kit, doing, do_commit, order, order_free, on_committed, g_free);
}

static void
join_names(GString *out, const gchar *const *names)
{
	guint i;

	for (i = 0; names != NULL && names[i] != NULL; i++)
		g_string_append_printf(out, "%s%s", i == 0 ? "" : ", ", names[i]);
}

static void
write_commit(AiGuiKit *kit, const Order *order, const gchar *message)
{
	AiForgeStatus *status = order->repo->status;
	const gchar *const *hooks = ai_forge_status_get_commit_hooks(status);
	guint n = order->all ? order->repo->files->len : ai_forge_status_get_n_staged(status);
	g_autofree gchar *title = g_strdup_printf(ngettext_gui("Commit %u file to %s", "Commit %u files to %s", n), n,
	                                          ai_forge_status_get_branch(status));
	g_autoptr(GString) hint = g_string_new(NULL);

	g_string_append(hint, order->all ? _("Nothing is staged, so every changed and new file goes in.") : _("What is staged goes in."));
	if (hooks != NULL && hooks[0] != NULL)
	{
		g_string_append(hint, _(" These hooks of the repository run: "));
		join_names(hint, hooks);
		g_string_append_c(hint, '.');
	}
	g_string_append(hint, _(" Ctrl+Enter commits."));
	ai_gui_kit_write(kit, title, hint->str, message, _("Commit"), on_commit_text, order_copy(order), order_free);
}

static gpointer
do_diff_text(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;
	static const gchar *const args[] = { "diff", "HEAD", "--no-color", "--no-ext-diff", NULL };
	g_autoptr(AiGitChanges) changes = ai_git_changes_new(order->repo->path);
	gchar *text;

	if (!order->all)
		return ai_git_changes_dup_staged_patch(changes, 0, cancellable, error);
	text = git_text(order->repo->path, cancellable, args);
	if (text == NULL)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, _("The changes could not be read"));
	return text;
}

static void
on_generated(GObject *source, GAsyncResult *result, gpointer user_data)
{
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiKit) kit = g_weak_ref_get(ref);
	g_autoptr(GError) error = NULL;
	gboolean from_model = FALSE;
	g_autofree gchar *text = ai_text_generator_generate_finish(AI_TEXT_GENERATOR(source), result, &from_model, &error);
	const Order *order = kit != NULL ? g_object_get_data(G_OBJECT(kit), "order") : NULL;

	g_weak_ref_clear(ref);
	g_free(ref);
	if (order == NULL || g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		return;
	if (error != NULL)
		ai_gui_kit_say(kit, "%s", error->message);
	else if (!from_model)
		ai_gui_kit_say(kit, _("No usable answer came; this one was made here"));
	write_commit(kit, order, text);
}

static void
on_diff_text(AiGuiKit *kit, gpointer result, const GError *error)
{
	Changes *self = ai_gui_kit_state(kit);
	const Order *order = g_object_get_data(G_OBJECT(kit), "order");
	g_autofree gchar *local = NULL;

	if (error != NULL || order == NULL)
	{
		ai_gui_kit_say(kit, "%s", error != NULL ? error->message : "");
		return;
	}
	if (order->flags == 1 && self->generator != NULL)
	{
		GWeakRef *ref = g_new0(GWeakRef, 1);

		g_weak_ref_init(ref, kit);
		ai_gui_kit_say(kit, _("%s is writing the message"), self->model);
		ai_text_generator_generate_async(self->generator, AI_TEXT_COMMIT, result, ai_gui_kit_get_cancellable(kit),
		                                 on_generated, ref);
		return;
	}
	local = ai_text_generator_local(AI_TEXT_COMMIT, result);
	write_commit(kit, order, local);
}

static void
on_how_to_write(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = order_copy(data);

	if (strcmp(value, "self") == 0)
	{
		write_commit(kit, order, NULL);
		order_free(order);
		return;
	}
	order->flags = strcmp(value, "model") == 0;
	g_object_set_data_full(G_OBJECT(kit), "order", order, order_free);
	ai_gui_kit_act(kit, _("Reading what would be committed"), do_diff_text, order_copy(order), order_free, on_diff_text, g_free);
}

static void
act_commit(AiGuiKit *kit, AiGuiRow *row)
{
	Changes *self = ai_gui_kit_state(kit);
	Repo *repo = row_repo(kit, row);
	GList *candidates = NULL;
	Order *order;

	if (repo == NULL || repo->status == NULL)
		return;
	if (ai_forge_status_get_n_conflicts(repo->status) > 0)
	{
		ai_gui_kit_say(kit, _("Files are in conflict. Settle them and stage them first."));
		return;
	}
	if (repo->files->len == 0)
	{
		ai_gui_kit_say(kit, _("There is nothing to commit"));
		return;
	}
	order = order_new(repo);
	order->all = ai_forge_status_get_n_staged(repo->status) == 0;
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Suggest a message"), _("worked out on this machine"), "local"));
	candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, _("Write it myself"), NULL, "self"));
	if (self->model != NULL)
	{
		g_autofree gchar *label = g_strdup_printf(_("Ask %s to write it"), self->model);

		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_ACTION, label,
		                           _("sends it the changes, without secrets; may cost"), "model"));
	}
	ai_gui_kit_ask(kit, "panel-commit-how", _("Commit message"), NULL, candidates, TRUE, NULL, on_how_to_write, order, order_free);
}

/* ---- pushing ------------------------------------------------------------------------- */

static gpointer
do_push(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;
	g_autoptr(AiForge) forge = ai_forge_new(order->repo->path);

	return ai_forge_push(forge, ai_forge_status_get_branch(order->repo->status), (AiForgePushFlags)order->flags, cancellable, error);
}

static void
on_pushed(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("Pushed: %s"), (const gchar *)result);
	ai_gui_kit_refresh(kit);
}

static void
on_push(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Order *order = order_copy(data);
	g_autofree gchar *doing = g_strdup_printf(_("Pushing to %s"), ai_forge_status_get_push_target(order->repo->status));

	ai_gui_kit_act(kit, doing, do_push, order, order_free, on_pushed, g_free);
}

static void
act_push(AiGuiKit *kit, AiGuiRow *row)
{
	Repo *repo = row_repo(kit, row);
	const gchar *target;
	g_autofree gchar *title = NULL;
	g_autofree gchar *verb = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	Order *order;
	gboolean diverged;

	if (repo == NULL || repo->status == NULL)
		return;
	target = ai_forge_status_get_push_target(repo->status);
	if (target == NULL)
	{
		ai_gui_kit_say(kit, _("There is no remote to push to, or no branch is checked out"));
		return;
	}
	if (ai_forge_status_get_upstream(repo->status) != NULL && ai_forge_status_get_ahead(repo->status) == 0)
	{
		ai_gui_kit_say(kit, _("Everything is on %s already"), ai_forge_status_get_upstream(repo->status));
		return;
	}
	diverged = ai_forge_status_get_ahead(repo->status) > 0 && ai_forge_status_get_behind(repo->status) > 0;
	order = order_new(repo);
	if (ai_forge_status_get_upstream(repo->status) == NULL)
		order->flags |= AI_FORGE_PUSH_SET_UPSTREAM;
	title = g_strdup_printf(diverged ? _("Replace %s?") : _("Push to %s?"), target);
	if (diverged)
	{
		order->flags |= AI_FORGE_PUSH_FORCE_WITH_LEASE;
		g_string_append_printf(text, ngettext_gui("The remote has %u commit that is not here. It would be dropped there.\n\n",
		                                          "The remote has %u commits that are not here. They would be dropped there.\n\n",
		                                          ai_forge_status_get_behind(repo->status)),
		                       ai_forge_status_get_behind(repo->status));
	}
	if (repo->n_outgoing > 0)
		g_string_append_printf(text, "%s\n%s", _("These commits go:"), repo->outgoing);
	else
		g_string_append(text, _("The branch is new there and goes with all its commits."));
	if (ai_forge_status_get_push_hooks(repo->status) != NULL && ai_forge_status_get_push_hooks(repo->status)[0] != NULL)
	{
		g_string_append(text, _("\n\nThese hooks of the repository run: "));
		join_names(text, ai_forge_status_get_push_hooks(repo->status));
	}
	if (repo->files->len > 0)
		g_string_append_printf(text, ngettext_gui("\n\n%u file is not committed and stays here.", "\n\n%u files are not committed and stay here.",
		                                          repo->files->len), repo->files->len);
	verb = g_strdup(diverged ? _("Replace it, if nobody pushed since") : _("Push"));
	ai_gui_kit_confirm(kit, title, text->str, verb, diverged, on_push, order, order_free);
}

/* ---- a pull request --------------------------------------------------------------------- */

static gpointer
do_request(gpointer input, GCancellable *cancellable, GError **error)
{
	Order *order = input;
	g_autoptr(AiForge) forge = ai_forge_new(order->repo->path);
	g_auto(GStrv) parts = g_strsplit(order->text, "\n", 2);

	return ai_forge_create_request(forge, g_strstrip(parts[0]), parts[1] != NULL ? g_strstrip(parts[1]) : NULL,
	                               ai_forge_status_get_branch(order->repo->status), order->base, order->draft, cancellable, error);
}

static void
on_requested(AiGuiKit *kit, gpointer result, const GError *error)
{
	g_autofree gchar *argument = NULL;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	ai_gui_kit_say(kit, _("Opened #%u"), ai_forge_request_get_number(result));
	argument = g_strdup_printf("%u", ai_forge_request_get_number(result));
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "pr", argument);
}

static void
on_request(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Order *order = order_copy(data);

	order->draft = strcmp(verb, _("Open it as a draft")) == 0;
	ai_gui_kit_act(kit, _("Opening the pull request"), do_request, order, order_free, on_requested, g_object_unref);
}

static void
on_request_text(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Order *order = order_copy(data);
	g_autofree gchar *title = NULL;
	AiForgeStatus *status = order->repo->status;

	g_free(order->text);
	order->text = g_strstrip(g_strdup(value));
	if (*order->text == '\0')
	{
		order_free(order);
		ai_gui_kit_say(kit, _("A pull request needs a title"));
		return;
	}
	title = g_strdup_printf(_("Ask to merge %s into %s?"), ai_forge_status_get_branch(status),
	                        order->base != NULL ? order->base : _("the default branch"));
	ai_gui_kit_confirm_either(kit, title, order->text, _("Open it"), _("Open it as a draft"), FALSE, on_request, order, order_free);
}

static void
act_request(AiGuiKit *kit, AiGuiRow *row)
{
	Repo *repo = row_repo(kit, row);
	g_autofree gchar *text = NULL;
	const gchar *slash;
	Order *order;

	if (repo == NULL || repo->status == NULL)
		return;
	if (ai_forge_status_get_upstream(repo->status) == NULL || ai_forge_status_get_ahead(repo->status) > 0)
	{
		ai_gui_kit_say(kit, _("Push the branch first: a pull request is about what the remote has"));
		return;
	}
	if (repo->branch_log == NULL || *repo->branch_log == '\0')
	{
		ai_gui_kit_say(kit, _("This branch has nothing that %s does not have"), repo->base != NULL ? repo->base : _("its base"));
		return;
	}
	order = order_new(repo);
	slash = repo->base != NULL ? strchr(repo->base, '/') : NULL;
	order->base = g_strdup(slash != NULL ? slash + 1 : repo->base);
	text = ai_text_generator_local(AI_TEXT_PULL_REQUEST, repo->branch_log);
	ai_gui_kit_write(kit, _("Title and description of the pull request"),
	                 _("The first line is the title. Next you see where it goes, and nothing is sent before that."), text, _("Go on"),
	                 on_request_text, order, order_free);
}

/* ---- the panel ---------------------------------------------------------------------------- */

static const AiGuiAct ACTS[] = {
	{ "SPC", N_("Stage"), NULL, AI_GUI_ACT_PRIMARY, act_stage, why_stage },
	{ "SPC", N_("Unstage"), NULL, AI_GUI_ACT_PRIMARY, act_stage, why_unstage },
	{ "SPC", N_("Stage everything"), NULL, AI_GUI_ACT_PRIMARY, act_stage, why_repository },
	{ "c", N_("Commit"), "object-select-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_commit, NULL },
	{ "p", N_("Push"), "go-up-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_push, NULL },
	{ "R", N_("Open a pull request"), "media-playlist-shuffle-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_request, NULL },
	{ "d", N_("See the changes"), NULL, AI_GUI_ACT_PRIMARY, act_diff, NULL },
	{ "RET", N_("Open the file"), NULL, 0, act_open, why_file },
	{ "u", N_("Unstage everything"), NULL, 0, act_unstage_all, NULL },
	{ "x", N_("Discard"), NULL, AI_GUI_ACT_DANGER, act_discard, why_discard },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	Changes *self = ai_gui_kit_state(kit);

	/* What is there may be old: read, and then begin. */
	g_free(self->soon);
	self->soon = g_strdup(argument);
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
changes_create(AiGuiWindow *window, const gchar *argument)
{
	Changes *self = g_new0(Changes, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, changes_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->soon = g_strdup(argument);
	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_marks(kit, TRUE);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "changes", on_go);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_changes = {
	"changes", N_("Repository"), "media-playlist-consecutive-symbolic", "git-commit", FALSE,
	changes_create, ai_gui_kit_set_session, ai_gui_kit_key
};
