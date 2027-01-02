/*
 * ai-tui-page-help.c - Every action, by group, with its keys here
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The one table of actions says what there is; the keymap says which keys
 * run it in this profile, the person's own bindings included.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_ACTION = 1 };

typedef struct
{
	AiTuiBase  base;
} HelpPage;

static void
help_start(gpointer page, const gchar *argument)
{
	((AiTuiBase *)page)->filter = g_strdup(argument);
}

static void
build_action(HelpPage *self, AiActions *actions, const gchar *name)
{
	g_auto(GStrv) keys = ai_keymap_dup_keys(ai_actions_get_keymap(actions), name);
	g_auto(GStrv) slashes = ai_action_dup_slash_names(name);
	g_autofree gchar *reason = NULL;
	g_autofree gchar *shown = keys != NULL ? g_strjoinv(", ", keys) : NULL;
	g_autofree gchar *row = g_strconcat("action ", name, NULL);
	gboolean enabled = ai_actions_is_enabled(actions, name, &reason);

	ai_tui_row(self, row, ROW_ACTION, g_strdup(name), g_free, FALSE);
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_COMMAND, shown);
	ai_tui_cell(self, AI_TUI_CELL_LEFT, enabled ? AI_STYLE_DEFAULT : AI_STYLE_DIM, name);
	ai_tui_cellf(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, "%s%s", slashes != NULL && slashes[0] != NULL ? "/" : "",
	             slashes != NULL && slashes[0] != NULL ? slashes[0] : "");
	ai_tui_cell(self, AI_TUI_CELL_FLEX | AI_TUI_CELL_DROP_1, enabled ? AI_STYLE_DEFAULT : AI_STYLE_DIM,
	            !enabled && reason != NULL ? reason : ai_actions_get_description(actions, name));
}

static void
help_build(gpointer page)
{
	HelpPage *self = page;
	AiActions *actions = self->base.host->get_actions(self->base.host->data);
	AiKeymap *keymap = ai_actions_get_keymap(actions);
	g_auto(GStrv) names = ai_action_list_names();
	GList *all = ai_actions_list(actions);
	const gchar *group = NULL;
	gboolean others = FALSE;
	GList *l;
	guint i;

	ai_tui_connect(self, keymap, "changed", NULL);
	ai_tui_note(self, AI_STYLE_DIM, "Keys of the %s profile. RET runs the action under the cursor.",
	            ai_keymap_profile_to_string(ai_keymap_get_profile(keymap)));
	if (all == NULL)
		ai_tui_note(self, AI_STYLE_DEFAULT, "No actions.");
	/* the table is in the order of its groups */
	for (i = 0; names[i] != NULL; i++)
	{
		if (!ai_actions_has(actions, names[i]))
			continue;
		if (g_strcmp0(ai_action_get_group(names[i]), group) != 0)
		{
			if (group != NULL)
				ai_tui_section_end(self);
			group = ai_action_get_group(names[i]);
			ai_tui_section(self, group, TRUE, "%s", group);
		}
		build_action(self, actions, names[i]);
	}
	if (group != NULL)
		ai_tui_section_end(self);
	/* what the program has that the table does not know */
	for (l = all; l != NULL; l = l->next)
	{
		if (ai_action_is_known(ai_candidate_get_value(l->data)))
			continue;
		if (!others)
			ai_tui_section(self, "others", TRUE, "Others");
		others = TRUE;
		build_action(self, actions, ai_candidate_get_value(l->data));
	}
	if (others)
		ai_tui_section_end(self);
	g_list_free_full(all, (GDestroyNotify)ai_candidate_free);
}

static void
help_open(gpointer page, AiTuiRow *row)
{
	AiTuiBase *b = page;
	g_autofree gchar *name = g_strdup(row->item);

	ai_actions_run(b->host->get_actions(b->host->data), name);
}

static const AiTuiKind KIND = {
	sizeof(HelpPage), NULL, help_start, NULL, help_build, help_open, NULL, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_help, "help", "Keys and actions", "help", KIND,
                   "/ search  RET run it  TAB fold  ? keys of a page")
