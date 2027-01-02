/*
 * ai-gui-panel-worktrees.c - Other checkouts of this repository
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Argument: "clean" begins with what can be cleaned up.
 */

#include "ai-gui-panel-kit.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-panels.h"

#include <string.h>

typedef struct
{
	gboolean         clean_soon;
	AiWorktreeCheck *check;       /* of the row that is selected */
	gchar           *checking;    /* its path, while it is being looked at */
} State;

typedef struct
{
	gchar            *directory;
	gchar            *session;
	gchar            *path;
	gchar            *branch;
	gboolean          force;
	gboolean          dry_run;
} Ask;

static void
state_free(gpointer data)
{
	State *self = data;

	g_clear_object(&self->check);
	g_free(self->checking);
	g_free(self);
}

static void
ask_free(gpointer data)
{
	Ask *ask = data;

	g_free(ask->directory);
	g_free(ask->session);
	g_free(ask->path);
	g_free(ask->branch);
	g_free(ask);
}

static Ask *
ask_new(AiGuiKit *kit, const gchar *path)
{
	Ask *ask = g_new0(Ask, 1);

	ask->directory = g_strdup(ai_gui_kit_directory(kit));
	ask->session = g_strdup(ai_gui_kit_session_id(kit));
	ask->path = g_strdup(path);
	return ask;
}

/* A list that may be empty, as something that is not NULL. */
static GPtrArray *
as_array(GList *list)
{
	GPtrArray *array = g_ptr_array_new_with_free_func(g_object_unref);
	GList *l;

	for (l = list; l != NULL; l = l->next)
		g_ptr_array_add(array, l->data);
	g_list_free(list);
	return array;
}

static gpointer
do_list(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(((Ask *)input)->directory);
	g_autoptr(GError) problem = NULL;
	GPtrArray *all = as_array(ai_worktrees_list(worktrees, cancellable, &problem));

	if (problem == NULL)
		return all;
	g_ptr_array_unref(all);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static gpointer
do_check(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(ask->directory);

	return ai_worktrees_check(worktrees, ask->path, cancellable, error);
}

static void
on_check(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);

	g_clear_pointer(&self->checking, g_free);
	g_set_object(&self->check, result);
	if (error == NULL)
		ai_gui_kit_update_detail(kit);
}

static GtkWidget *
on_detail(AiGuiKit *kit, AiGuiRow *row)
{
	State *self = ai_gui_kit_state(kit);
	AiWorktree *worktree = row->data;
	GtkWidget *page = ai_gui_card_page();
	GtkWidget *card = ai_gui_card_new(page, NULL);
	g_autofree gchar *created = ai_gui_kit_dup_time(ai_worktree_get_created(worktree));
	g_autofree gchar *used = ai_gui_kit_dup_time(ai_worktree_get_last_used(worktree));
	gboolean known;

	gtk_widget_add_css_class(ai_gui_card_text(card, row->title, FALSE, FALSE), "heading");
	ai_gui_card_fact(card, _("Folder"), ai_worktree_get_path(worktree), AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Began at"), ai_worktree_get_base(worktree), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Made"), created, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Last used"), used, AI_GUI_TONE_NONE);
	ai_gui_card_fact(card, _("Conversation"), ai_worktree_get_session(worktree), AI_GUI_TONE_DIM);
	ai_gui_card_fact(card, _("Made by"), ai_worktree_get_is_main(worktree) ? NULL : ai_worktree_get_is_managed(worktree) ? "ai-glib"
	                 : _("somebody else; never cleaned up"), AI_GUI_TONE_NONE);
	if (ai_worktree_get_warning(worktree) != NULL)
		ai_gui_card_text(card, ai_worktree_get_warning(worktree), FALSE, FALSE);
	if (ai_worktree_get_is_main(worktree) || ai_worktree_get_is_missing(worktree))
		return page;
	card = ai_gui_card_new(page, _("Removing it"));
	known = self->check != NULL && g_strcmp0(ai_worktree_get_path(ai_worktree_check_get_worktree(self->check)), ai_worktree_get_path(worktree)) == 0;
	if (known)
	{
		g_autofree gchar *ignored = ai_worktree_check_get_n_ignored(self->check) > 0
			? g_strdup_printf("%u", ai_worktree_check_get_n_ignored(self->check)) : NULL;
		g_autofree gchar *unpushed = ai_worktree_check_get_n_unpushed(self->check) > 0
			? g_strdup_printf("%u", ai_worktree_check_get_n_unpushed(self->check)) : NULL;

		ai_gui_card_fact(card, _("Safe"), ai_worktree_check_get_can_remove(self->check) ? _("yes, nothing would be lost") : _("no"),
		                 ai_worktree_check_get_can_remove(self->check) ? AI_GUI_TONE_OK : AI_GUI_TONE_WARN);
		ai_gui_card_fact(card, _("Merged"), ai_worktree_check_get_is_merged(self->check) ? _("yes") : _("no"), AI_GUI_TONE_NONE);
		ai_gui_card_fact(card, _("Commits nowhere else"), unpushed, AI_GUI_TONE_WARN);
		ai_gui_card_fact(card, _("Ignored files that would go"), ignored, AI_GUI_TONE_NONE);
		if (ai_worktree_check_get_reason(self->check) != NULL && *ai_worktree_check_get_reason(self->check) != '\0')
			ai_gui_card_text(card, ai_worktree_check_get_reason(self->check), FALSE, TRUE);
		return page;
	}
	ai_gui_card_text(card, _("Looking for work that would be lost…"), FALSE, TRUE);
	if (g_strcmp0(self->checking, ai_worktree_get_path(worktree)) != 0)
	{
		g_free(self->checking);
		self->checking = g_strdup(ai_worktree_get_path(worktree));
		ai_gui_kit_load_detail(kit, do_check, ask_new(kit, self->checking), ask_free, on_check, g_object_unref);
	}
	return page;
}

static void act_clean(AiGuiKit *kit, AiGuiRow *row);

static void
on_listed(AiGuiKit *kit, gpointer result, const GError *error)
{
	State *self = ai_gui_kit_state(kit);
	GPtrArray *all = result;
	GPtrArray *rows;
	g_autofree gchar *caption = NULL;
	guint i;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	g_clear_object(&self->check);
	rows = g_ptr_array_new_with_free_func(g_object_unref);
	for (i = 0; i < all->len; i++)
	{
		AiWorktree *worktree = g_ptr_array_index(all, i);
		const gchar *branch = ai_worktree_get_branch(worktree);
		gboolean here = g_strcmp0(ai_worktree_get_path(worktree), ai_gui_kit_directory(kit)) == 0;
		g_autofree gchar *name = branch != NULL ? g_strdup(branch) : g_strdup_printf(_("at %.9s"), ai_worktree_get_head(worktree));
		AiGuiRow *row = ai_gui_row_new(ai_worktree_get_path(worktree), name, ai_worktree_get_path(worktree));

		row->icon = ai_worktree_get_is_main(worktree) ? "go-home-symbolic" : "folder-symbolic";
		if (here)
			ai_gui_row_set_badge(row, _("here"), AI_GUI_TONE_WORK);
		else if (ai_worktree_get_is_missing(worktree))
			ai_gui_row_set_badge(row, _("folder is gone"), AI_GUI_TONE_BAD);
		else if (ai_worktree_get_is_locked(worktree))
			ai_gui_row_set_badge(row, _("locked"), AI_GUI_TONE_WARN);
		else if (ai_worktree_get_is_settled(worktree))
			ai_gui_row_set_badge(row, _("settled"), AI_GUI_TONE_DIM);
		if (ai_worktree_get_last_used(worktree) > 0)
			row->meta = ai_gui_kit_dup_time(ai_worktree_get_last_used(worktree));
		ai_gui_row_set_data(row, g_object_ref(worktree), g_object_unref);
		g_ptr_array_add(rows, row);
	}
	caption = g_strdup_printf(ngettext_gui("%u checkout", "%u checkouts", all->len), all->len);
	ai_gui_kit_set_caption(kit, caption);
	ai_gui_kit_take_rows(kit, rows);
	ai_gui_kit_update_detail(kit);
	if (self->clean_soon)
		act_clean(kit, NULL);
	self->clean_soon = FALSE;
}

static void
on_refresh(AiGuiKit *kit)
{
	if (!ai_gui_kit_need_session(kit))
		return;
	ai_gui_kit_show_loading(kit, _("Reading the worktrees…"));
	ai_gui_kit_load(kit, do_list, ask_new(kit, NULL), ask_free, on_listed, (GDestroyNotify)g_ptr_array_unref);
}

/* ---- making and opening --------------------------------------------------------------- */

static gpointer
do_create(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	/* Where and under which name, as everywhere a worktree is made. */
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar *location = ai_config_dup_worktree_location(config);
	g_autoptr(AiWorktrees) worktrees = g_object_new(AI_TYPE_WORKTREES, "directory", ask->directory, "root", location,
		"branch-prefix", ai_config_get_worktree_branch_prefix(config), NULL);
	g_autoptr(AiWorktreeOptions) options = ai_worktree_options_new();
	g_autoptr(AiProjectFile) file = ai_project_file_load(ask->directory, cancellable, NULL);

	if (ask->branch != NULL && *ask->branch != '\0')
		g_object_set(options, "branch", ask->branch, NULL);
	if (file != NULL)
		ai_project_file_apply_worktree_defaults(file, options);
	return ai_worktrees_create(worktrees, options, cancellable, error);
}

static void
on_created(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	if (ai_worktree_get_warning(result) != NULL)
		ai_gui_kit_say(kit, "%s", ai_worktree_get_warning(result));
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_project(ai_gui_kit_window(kit), ai_worktree_get_path(result));
	ai_gui_kit_refresh(kit);
}

static void
on_branch(AiGuiKit *kit, const gchar *value, gpointer data)
{
	Ask *ask = ask_new(kit, NULL);

	ask->branch = g_strstrip(g_strdup(value));
	ai_gui_kit_act(kit, _("Making a worktree"), do_create, ask, ask_free, on_created, g_object_unref);
}

static void
act_new(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_need_session(kit))
		ai_gui_kit_ask(kit, "panel-worktree", _("Branch for the new worktree"), NULL, NULL, FALSE,
		               _("Empty: a name is made up. What is not committed stays where it is."), on_branch, NULL, NULL);
}

static void
act_open(AiGuiKit *kit, AiGuiRow *row)
{
	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_project(ai_gui_kit_window(kit), ai_worktree_get_path(row->data));
}

static void
act_diff(AiGuiKit *kit, AiGuiRow *row)
{
	g_autofree gchar *argument = g_strdup_printf("at %s", ai_worktree_get_path(row->data));

	if (ai_gui_kit_window(kit) != NULL)
		ai_gui_window_open_panel(ai_gui_kit_window(kit), "diff", argument);
}

/* ---- removing ---------------------------------------------------------------------------- */

static gpointer
do_remove(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(ask->directory);

	return ai_worktrees_remove(worktrees, ask->path, ask->force, cancellable, error);
}

static void
on_removed(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else if (!ai_worktree_check_get_was_removed(result))
		ai_gui_kit_show_error(kit, ai_worktree_check_get_reason(result));
	else
		ai_gui_kit_say(kit, _("Removed. %s"), ai_worktree_check_get_reason(result) != NULL ? ai_worktree_check_get_reason(result) : "");
	ai_gui_kit_refresh(kit);
}

static void
on_remove(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	Ask *from = data;
	Ask *ask = ask_new(kit, from->path);
	g_autofree gchar *doing = g_strdup_printf(_("Removing %s"), from->path);

	ask->force = from->force;
	ai_gui_kit_act(kit, doing, do_remove, ask, ask_free, on_removed, g_object_unref);
}

static void
on_checked_for_removal(AiGuiKit *kit, gpointer result, const GError *error)
{
	AiWorktreeCheck *check = result;
	const gchar *path, *branch, *reason;
	gboolean safe;
	g_autofree gchar *title = NULL;
	g_autoptr(GString) text = g_string_new(NULL);
	Ask *ask;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	path = ai_worktree_get_path(ai_worktree_check_get_worktree(check));
	branch = ai_worktree_get_branch(ai_worktree_check_get_worktree(check));
	reason = ai_worktree_check_get_reason(check);
	safe = ai_worktree_check_get_can_remove(check);
	title = g_strdup_printf(safe ? _("Remove the worktree %s?") : _("Remove %s although it has work in it?"), branch != NULL ? branch : path);
	g_string_append_printf(text, "%s\n", path);
	if (reason != NULL && *reason != '\0')
		g_string_append_printf(text, "\n%s\n", reason);
	if (ai_worktree_check_get_n_ignored(check) > 0)
		g_string_append_printf(text, ngettext_gui("\n%u ignored file goes with it.", "\n%u ignored files go with it.",
		                       ai_worktree_check_get_n_ignored(check)), ai_worktree_check_get_n_ignored(check));
	g_string_append(text, safe ? _("\nNothing would be lost: what is in it is on another branch or on the remote.")
	                : _("\nFiles that are not committed are saved as a checkpoint first. A branch with commits of its own stays."));
	ask = ask_new(kit, path);
	ask->force = !safe;
	ai_gui_kit_confirm(kit, title, text->str, safe ? _("Remove it") : _("Save what is not committed, and remove it"), TRUE,
	                   on_remove, ask, ask_free);
}

static void
act_remove(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_act(kit, _("Looking for work that would be lost"), do_check, ask_new(kit, ai_worktree_get_path(row->data)), ask_free,
	               on_checked_for_removal, g_object_unref);
}

static gchar *
why_other(AiGuiKit *kit, AiGuiRow *row)
{
	if (row == NULL || ai_worktree_get_is_main(row->data))
		return g_strdup("");
	return ai_worktree_get_is_missing(row->data) ? g_strdup(_("its folder is gone; p forgets it")) : NULL;
}

/* ---- cleaning up --------------------------------------------------------------------------- */

static gpointer
do_clean(gpointer input, GCancellable *cancellable, GError **error)
{
	Ask *ask = input;
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(ask->directory);
	g_autoptr(GError) problem = NULL;
	GPtrArray *all = as_array(ai_worktrees_cleanup(worktrees, AI_WORKTREE_POLICY_MERGED | AI_WORKTREE_POLICY_IDLE | AI_WORKTREE_POLICY_SETTLED,
	                                               ask->dry_run, cancellable, &problem));

	if (!ask->dry_run && problem == NULL)
		ai_worktrees_prune(worktrees, cancellable, NULL);
	if (problem == NULL)
		return all;
	g_ptr_array_unref(all);
	g_propagate_error(error, g_steal_pointer(&problem));
	return NULL;
}

static void
on_cleaned(AiGuiKit *kit, gpointer result, const GError *error)
{
	GPtrArray *all = result;
	guint i, gone = 0;

	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	for (i = 0; all != NULL && i < all->len; i++)
		gone += ai_worktree_check_get_was_removed(g_ptr_array_index(all, i));
	if (error == NULL)
		ai_gui_kit_say(kit, ngettext_gui("%u worktree removed", "%u worktrees removed", gone), gone);
	ai_gui_kit_refresh(kit);
}

static void
on_clean(AiGuiKit *kit, const gchar *verb, gpointer data)
{
	ai_gui_kit_act(kit, _("Removing worktrees"), do_clean, ask_new(kit, NULL), ask_free, on_cleaned, (GDestroyNotify)g_ptr_array_unref);
}

static void
on_dry(AiGuiKit *kit, gpointer result, const GError *error)
{
	GPtrArray *all = result;
	g_autoptr(GString) go = g_string_new(NULL);
	g_autoptr(GString) stay = g_string_new(NULL);
	g_autofree gchar *verb = NULL;
	guint i, n = 0;

	if (error != NULL)
	{
		ai_gui_kit_show_error(kit, error->message);
		return;
	}
	for (i = 0; i < all->len; i++)
	{
		AiWorktreeCheck *check = g_ptr_array_index(all, i);
		gboolean can = ai_worktree_check_get_can_remove(check);

		n += can;
		g_string_append_printf(can ? go : stay, "%s\n", ai_worktree_get_path(ai_worktree_check_get_worktree(check)));
		if (!can)
			g_string_append_printf(stay, "    %s\n", ai_worktree_check_get_reason(check));
	}
	if (n == 0)
	{
		ai_gui_kit_say(kit, all->len == 0 ? _("No worktree of ai-glib's is merged, settled or unused for two weeks")
		               : _("Each of the worktrees that are done with has work in it that is nowhere else. Look at them one by one."));
		return;
	}
	g_string_prepend(go, _("Merged, settled, or unused for two weeks:\n"));
	if (stay->len > 0)
		g_string_append_printf(go, _("\nThese stay:\n%s"), stay->str);
	verb = g_strdup_printf(ngettext_gui("Remove %u worktree", "Remove %u worktrees", n), n);
	ai_gui_kit_confirm(kit, _("Clean up worktrees?"), go->str, verb, TRUE, on_clean, NULL, NULL);
}

static void
act_clean(AiGuiKit *kit, AiGuiRow *row)
{
	Ask *ask;

	if (!ai_gui_kit_need_session(kit))
		return;
	ask = ask_new(kit, NULL);
	ask->dry_run = TRUE;
	ai_gui_kit_act(kit, _("Looking at every worktree"), do_clean, ask, ask_free, on_dry, (GDestroyNotify)g_ptr_array_unref);
}

static gpointer
do_prune(gpointer input, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiWorktrees) worktrees = ai_worktrees_new(((Ask *)input)->directory);

	return GINT_TO_POINTER(ai_worktrees_prune(worktrees, cancellable, error) + 1);
}

static void
on_pruned(AiGuiKit *kit, gpointer result, const GError *error)
{
	if (error != NULL)
		ai_gui_kit_show_error(kit, error->message);
	else
		ai_gui_kit_say(kit, _("%d forgotten"), GPOINTER_TO_INT(result) - 1);
	ai_gui_kit_refresh(kit);
}

static void
act_prune(AiGuiKit *kit, AiGuiRow *row)
{
	ai_gui_kit_act(kit, _("Forgetting worktrees whose folder is gone"), do_prune, ask_new(kit, NULL), ask_free, on_pruned, NULL);
}

static const AiGuiAct ACTS[] = {
	{ "RET", N_("Work in it"), NULL, AI_GUI_ACT_PRIMARY, act_open, NULL },
	{ "d", N_("What is different there"), NULL, AI_GUI_ACT_PRIMARY, act_diff, why_other },
	{ "x", N_("Remove"), NULL, AI_GUI_ACT_DANGER, act_remove, why_other },
	{ "n", N_("New worktree"), "list-add-symbolic", AI_GUI_ACT_PANEL | AI_GUI_ACT_PRIMARY, act_new, NULL },
	{ "C", N_("Clean up"), NULL, AI_GUI_ACT_PANEL, act_clean, NULL },
	{ "p", N_("Forget those whose folder is gone"), NULL, AI_GUI_ACT_PANEL, act_prune, NULL },
	{ NULL, NULL, NULL, 0, NULL, NULL }
};

static void
on_go(AiGuiKit *kit, const gchar *argument)
{
	((State *)ai_gui_kit_state(kit))->clean_soon = g_strcmp0(argument, "clean") == 0;
	ai_gui_kit_refresh(kit);
}

static GtkWidget *
worktrees_create(AiGuiWindow *window, const gchar *argument)
{
	State *self = g_new0(State, 1);
	GtkWidget *panel = ai_gui_kit_new(window, ACTS, self, state_free);
	AiGuiKit *kit = AI_GUI_KIT(panel);

	self->clean_soon = g_strcmp0(argument, "clean") == 0;
	ai_gui_kit_set_filter(kit, TRUE);
	ai_gui_kit_set_detail(kit, on_detail);
	ai_gui_kit_set_refresh(kit, on_refresh);
	ai_gui_kit_set_go(kit, "worktrees", on_go);
	ai_gui_kit_refresh(kit);
	return panel;
}

const AiGuiPanelClass ai_gui_panel_worktrees = {
	"worktrees", N_("Worktrees"), "folder-symbolic", "worktrees", FALSE,
	worktrees_create, ai_gui_kit_set_session, ai_gui_kit_key
};
