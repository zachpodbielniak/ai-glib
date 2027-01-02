/*
 * ai-tui-page-skills.c - Skills, commands and agents from files
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The argument is "skills", "commands" or "agents": that section is open
 * and the others are folded.  What lost to another of its name is listed
 * with what it lost to.
 */

#include "ai-tui-page-util.h"
#include "ai-tui-pages-list.h"

#include <string.h>

enum { ROW_RESOURCE = 1 };

typedef struct
{
	AiTuiBase  base;
	gchar     *which;
} SkillsPage;

static AiResourceRegistry *
registry_of(gpointer page)
{
	AiTuiBase *b = page;
	AiConversation *conversation = b->host->get_conversation(b->host->data);
	AiCommandSet *commands = ai_conversation_get_command_set(conversation);
	AiToolExecutor *executor = ai_conversation_get_executor(conversation);

	if (commands != NULL && ai_command_set_get_registry(commands) != NULL)
		return ai_command_set_get_registry(commands);
	return executor != NULL ? ai_tool_executor_get_resource_registry(executor) : NULL;
}

static void
skills_start(gpointer page, const gchar *argument)
{
	((SkillsPage *)page)->which = g_strdup(argument != NULL ? argument : "skills");
}

static void
skills_clear(gpointer page)
{
	g_free(((SkillsPage *)page)->which);
}

static void
build_resource(SkillsPage *self, AiResource *resource, const gchar *prefix, AiResource *winner)
{
	const gchar *path = ai_resource_get_path(resource);
	const gchar *description = ai_resource_get_description(resource);
	g_autofree gchar *key = g_strdup_printf("%s %s %s", prefix, ai_resource_get_name(resource), path != NULL ? path : "");
	g_auto(GStrv) keys = NULL;
	guint table = self->base.table;
	guint i;
	gboolean open = ai_tui_row(self, key, ROW_RESOURCE, g_object_ref(resource), g_object_unref, TRUE);

	ai_tui_cellf(self, AI_TUI_CELL_LEFT, winner != NULL ? AI_STYLE_STRIKE : AI_STYLE_COMMAND, "%s%s",
	             ai_resource_get_kind(resource) == AI_RESOURCE_AGENT ? "" : "/", ai_resource_get_name(resource));
	ai_tui_cell(self, AI_TUI_CELL_DROP_2, AI_STYLE_DIM, ai_resource_scope_to_string(ai_resource_get_scope(resource)));
	ai_tui_cell(self, AI_TUI_CELL_DROP_1, AI_STYLE_DIM, ai_resource_get_origin(resource));
	ai_tui_cell(self, AI_TUI_CELL_FLEX, AI_STYLE_DEFAULT, open ? "" : description);
	if (!open)
		return;
	ai_tui_details(self);
	ai_tui_note(self, AI_STYLE_DEFAULT, "%s", description != NULL ? description : "It has no description.");
	ai_tui_field(self, "File", AI_STYLE_TOOL_TARGET, path);
	if (winner != NULL)
		ai_tui_field(self, "Hidden by", AI_STYLE_STATUS, ai_resource_get_path(winner) != NULL ? ai_resource_get_path(winner) : "a built-in");
	keys = ai_resource_get_meta_keys(resource);
	for (i = 0; keys != NULL && keys[i] != NULL; i++)
		if (strcmp(keys[i], "description") != 0 && strcmp(keys[i], "name") != 0)
			ai_tui_field(self, keys[i], AI_STYLE_DEFAULT, ai_resource_get_meta(resource, keys[i]));
	ai_tui_markdown(self, ai_resource_get_body(resource), 0);
	ai_tui_details_end(self);
	self->base.table = table;
}

static gint
by_name(gconstpointer a, gconstpointer b)
{
	return strcmp(ai_resource_get_name((AiResource *)a), ai_resource_get_name((AiResource *)b));
}

static void
skills_build(gpointer page)
{
	static const struct { AiResourceKind kind; const gchar *key; const gchar *title; const gchar *none; } kinds[] = {
		{ AI_RESOURCE_SKILL, "skills", "Skills", "None. A skill is a SKILL.md in a directory of its own, in .claude/skills for example." },
		{ AI_RESOURCE_COMMAND, "commands", "Commands", "None. A command is a Markdown file in .claude/commands, for example." },
		{ AI_RESOURCE_AGENT, "agents", "Agents", "None. An agent is a Markdown file in .claude/agents, for example." }
	};
	SkillsPage *self = page;
	AiResourceRegistry *registry = registry_of(self);
	GList *shadowed, *l;
	gsize i;

	if (registry == NULL)
	{
		ai_tui_note(self, AI_STYLE_DEFAULT, "This conversation reads no skills, commands or agents.");
		return;
	}
	ai_tui_connect(self, registry, "changed", NULL);
	for (i = 0; i < G_N_ELEMENTS(kinds); i++)
	{
		g_autoptr(GList) list = g_list_sort(ai_resource_registry_list(registry, kinds[i].kind), by_name);

		ai_tui_section(self, kinds[i].key, strcmp(self->which, kinds[i].key) == 0, "%s (%u)", kinds[i].title, g_list_length(list));
		if (list == NULL)
			ai_tui_note(self, AI_STYLE_DIM, "%s", kinds[i].none);
		for (l = list; l != NULL; l = l->next)
			build_resource(self, l->data, kinds[i].key, NULL);
		ai_tui_section_end(self);
	}
	shadowed = ai_resource_registry_list_shadowed(registry);
	if (shadowed != NULL)
	{
		ai_tui_section(self, "hidden", FALSE, "Hidden by another of the same name (%u)", g_list_length(shadowed));
		for (l = shadowed; l != NULL; l = l->next)
			build_resource(self, l->data, "hidden", ai_resource_registry_lookup(registry, ai_resource_get_kind(l->data), ai_resource_get_name(l->data)));
		ai_tui_section_end(self);
	}
	g_list_free(shadowed);
}

static void
skills_load(gpointer page)
{
	AiTuiBase *b = page;
	AiActions *actions = b->host->get_actions(b->host->data);

	/* the program owns the registry and when it is read */
	if (b->arrived && ai_actions_has(actions, "reload"))
		ai_actions_run(actions, "reload");
	b->arrived = TRUE;
	ai_tui_changed(page);
}

static void
do_edit(gpointer page)
{
	AiResource *resource = ai_tui_current_item(page, ROW_RESOURCE, "one of them");

	if (resource == NULL)
		return;
	if (ai_resource_get_path(resource) == NULL)
	{
		ai_tui_say(page, "This one is not a file");
		return;
	}
	ai_tui_edit_file(page, ai_resource_get_path(resource), 0);
	skills_load(page);
}

static void
do_use(gpointer page)
{
	AiTuiBase *b = page;
	AiResource *resource = ai_tui_current_item(page, ROW_RESOURCE, "one of them");
	g_autofree gchar *text = NULL;

	if (resource == NULL)
		return;
	text = ai_resource_get_kind(resource) == AI_RESOURCE_AGENT
		? g_strdup_printf("Use the %s agent to ", ai_resource_get_name(resource)) : g_strdup_printf("/%s ", ai_resource_get_name(resource));
	b->host->compose(b->host->data, text);
}

static const AiTuiCommand COMMANDS[] = {
	{ "i", "put it into the composer", do_use },
	{ "e|o", "open its file in $EDITOR", do_edit },
	{ NULL, NULL, NULL }
};

static const AiTuiKind KIND = {
	sizeof(SkillsPage), COMMANDS, skills_start, skills_load, skills_build, NULL, skills_clear, NULL, NULL, 0
};

AI_TUI_DEFINE_PAGE(ai_tui_page_skills, "skills", "Skills, commands and agents", "skills", KIND,
                   "TAB read  i use  e edit  / filter  g read the files again  ? keys")
