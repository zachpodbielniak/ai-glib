/*
 * ai-interaction-desk.c - Where a conversation's interactions wait
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "core/ai-interaction-private.h"
#include "view/ai-interaction-desk.h"

struct _AiInteractionDesk
{
	gint             ref_count;    /* atomic: an answer may come anywhere */

	AiInteractive   *front;        /* borrowed; NULL once freed */
	AiDeskWatch      watch;
	AiDeskSay        say;
	gpointer         user_data;

	AiApprovalStore *session;      /* "for this session", in memory */
	AiApprovalStore *store;        /* "always", or NULL */
	gchar           *project;
	GPtrArray       *open;         /* AiInteraction, asked and unanswered */
};

/* One interaction on its way across the desk. */
typedef struct
{
	AiInteractionDesk *desk;          /* ref'd */
	AiInteraction     *interaction;   /* ref'd */
	AiApprovalRule    *rule;          /* what may be remembered, or NULL */
	GMainContext      *context;
	gboolean           own_session;   /* ours to remember, not the engine's */
	gboolean           own_always;
	gboolean           asked_store;
} DeskItem;

static void
desk_unref(AiInteractionDesk *desk)
{
	if (!g_atomic_int_dec_and_test(&desk->ref_count))
		return;
	g_object_unref(desk->session);
	g_clear_object(&desk->store);
	g_free(desk->project);
	g_ptr_array_unref(desk->open);
	g_free(desk);
}

static void
desk_item_free(gpointer data)
{
	DeskItem *item = data;

	desk_unref(item->desk);
	g_object_unref(item->interaction);
	g_clear_object(&item->rule);
	g_main_context_unref(item->context);
	g_free(item);
}

AiInteractionDesk *
ai_interaction_desk_new(
	AiInteractive *front,
	AiDeskWatch    watch,
	AiDeskSay      say,
	gpointer       user_data
){
	AiInteractionDesk *desk = g_new0(AiInteractionDesk, 1);

	desk->ref_count = 1;
	desk->front = front;
	desk->watch = watch;
	desk->say = say;
	desk->user_data = user_data;
	desk->session = ai_approval_store_new_in_memory();
	desk->open = g_ptr_array_new_with_free_func(g_object_unref);
	return desk;
}

void
ai_interaction_desk_free(AiInteractionDesk *desk)
{
	if (desk == NULL)
		return;
	desk->front = NULL;
	desk_unref(desk);
}

void
ai_interaction_desk_set_store(
	AiInteractionDesk *desk,
	AiApprovalStore   *store,
	const gchar       *project
){
	g_set_object(&desk->store, store);
	g_free(desk->project);
	desk->project = g_strdup(project);
}

void
ai_interaction_desk_copy_store(
	AiInteractionDesk *desk,
	AiInteractionDesk *from
){
	ai_interaction_desk_set_store(desk, from->store, from->project);
}

AiApprovalStore *
ai_interaction_desk_get_store(AiInteractionDesk *desk)
{
	return desk->store;
}

GList *
ai_interaction_desk_list(AiInteractionDesk *desk)
{
	GList *list = NULL;
	guint i;

	for (i = desk->open->len; i > 0; i--)
		list = g_list_prepend(list,
			g_object_ref(g_ptr_array_index(desk->open, i - 1)));
	return list;
}

static void
on_rule_kept(GObject *source, GAsyncResult *result, gpointer user_data)
{
	DeskItem *item = user_data;
	g_autoptr(GError) error = NULL;

	/* It was allowed this once either way; what failed is the lasting part. */
	if (!ai_approval_store_add_finish(AI_APPROVAL_STORE(source), result, &error) &&
	    item->desk->front != NULL)
	{
		g_autofree gchar *text = g_strdup_printf(
			"The approval was not remembered: %s", error->message);

		item->desk->say(text, item->desk->user_data);
	}
	desk_item_free(item);
}

/* On the desk's own context: the interaction is settled. */
static gboolean
desk_settled(gpointer user_data)
{
	DeskItem *item = user_data;
	AiInteractionDesk *desk = item->desk;
	AiInteractionChoice choice = ai_interaction_get_choice(item->interaction);
	AiApprovalStore *into = NULL;

	g_ptr_array_remove(desk->open, item->interaction);
	if (desk->front != NULL)
		desk->watch(item->interaction, FALSE, desk->user_data);

	if (item->rule != NULL &&
	    ai_interaction_get_state(item->interaction) == AI_INTERACTION_ANSWERED)
	{
		if (choice == AI_INTERACTION_CHOICE_ALLOW_SESSION && item->own_session)
			into = desk->session;
		else if (choice == AI_INTERACTION_CHOICE_ALLOW_ALWAYS && item->own_always)
			into = desk->store;
	}
	if (into != NULL)
		ai_approval_store_add_async(into, item->rule, NULL, on_rule_kept, item);
	else
		desk_item_free(item);
	return G_SOURCE_REMOVE;
}

/* Answered, cancelled or withdrawn, on whatever thread that happened. */
static void
on_desk_resolved(AiInteraction *interaction, gpointer user_data)
{
	DeskItem *item = user_data;

	g_signal_handlers_disconnect_by_func(interaction, on_desk_resolved, item);
	ai_interaction_invoke_internal(item->context, desk_settled, item, NULL);
}

/*
 * The look-up found where the file, or the directory, really is.  The rule
 * is made again with that in it, and a file that is a link to another
 * place says so: the name alone would be read as the file it looks like.
 */
static void
desk_say_where(DeskItem *item)
{
	AiInteraction *interaction = item->interaction;
	const gchar *real = ai_interaction_real_internal(interaction);
	const gchar *target = ai_interaction_get_target(interaction);
	const gchar *cwd = ai_interaction_get_cwd(interaction);
	g_autofree gchar *text = NULL;
	const gchar *rest;

	if (item->rule == NULL || real == NULL)
		return;
	g_object_unref(item->rule);
	item->rule = ai_approval_rule_new_for_interaction(interaction, item->desk->project);
	if (target == NULL || ai_interaction_get_command(interaction) != NULL)
		return;

	/* A link above the project, /home for one, is the same file. */
	rest = cwd != NULL && g_str_has_prefix(target, cwd) && target[strlen(cwd)] == '/'
		? target + strlen(cwd) : strrchr(target, '/');
	if (rest == NULL || g_str_has_suffix(real, rest))
		return;
	text = g_strdup_printf("%s%sIt is a link to %s.",
		ai_interaction_get_detail(interaction) != NULL
			? ai_interaction_get_detail(interaction) : "",
		ai_interaction_get_detail(interaction) != NULL ? "\n\n" : "",
		*real != '\0' ? real : "nowhere");
	ai_interaction_set_text_internal(interaction, AI_INTERACTION_TEXT_DETAIL, text);
}

/* Nobody allowed it before: ask. */
static void
desk_present(DeskItem *item)
{
	AiInteractionDesk *desk = item->desk;
	g_autoptr(AiInteraction) interaction = g_object_ref(item->interaction);

	desk_say_where(item);

	if (desk->front == NULL)
	{
		ai_interaction_dismiss(interaction);
		desk_item_free(item);
		return;
	}
	g_signal_connect(interaction, "resolved", G_CALLBACK(on_desk_resolved), item);

	/* Settled while it was being looked up: nothing to show. */
	if (ai_interaction_get_state(interaction) != AI_INTERACTION_PENDING)
	{
		if (g_signal_handlers_disconnect_by_func(interaction, on_desk_resolved, item) > 0)
			desk_item_free(item);
		return;
	}
	g_ptr_array_add(desk->open, g_object_ref(interaction));
	desk->watch(interaction, TRUE, desk->user_data);
	if (!ai_interactive_offer(desk->front, interaction))
		ai_interaction_dismiss(interaction);
}

static void
on_rule_looked_up(GObject *source, GAsyncResult *result, gpointer user_data)
{
	DeskItem *item = user_data;
	AiInteractionDesk *desk = item->desk;
	g_autoptr(AiApprovalRule) rule = NULL;
	g_autoptr(GError) error = NULL;

	rule = ai_approval_store_match_finish(AI_APPROVAL_STORE(source), result, &error);
	if (error != NULL)
		/* Not read is not allowed: they are asked. */
		g_debug("approvals: %s", error->message);

	/* Only as an answer it takes: an agent may offer no "once", and then
	 * the person is asked rather than nobody. */
	if (rule != NULL && desk->front != NULL &&
	    ai_interaction_has_option(item->interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE))
	{
		g_autofree gchar *what = ai_approval_rule_dup_description(rule);
		g_autofree gchar *text = g_strdup_printf("Allowed before: %s", what);

		if (ai_interaction_allow(item->interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL))
			desk->say(text, desk->user_data);
		desk_item_free(item);
		return;
	}
	if (!item->asked_store && desk->store != NULL && desk->front != NULL)
	{
		item->asked_store = TRUE;
		ai_approval_store_match_async(desk->store, item->interaction, desk->project,
		                              NULL, on_rule_looked_up, item);
		return;
	}
	desk_present(item);
}

void
ai_interaction_desk_take(
	AiInteractionDesk *desk,
	AiInteraction     *interaction,
	gboolean           remembered
){
	DeskItem *item = g_new0(DeskItem, 1);

	g_atomic_int_inc(&desk->ref_count);
	item->desk = desk;
	item->interaction = g_object_ref(interaction);
	item->context = g_main_context_ref_thread_default();
	if (remembered)
		item->rule = ai_approval_rule_new_for_interaction(interaction, desk->project);

	if (item->rule == NULL)
	{
		desk_present(item);
		return;
	}

	/*
	 * The lasting answers, each saying exactly what it will remember.
	 * Where the engine has one of its own, that is the one on offer and
	 * the engine is what remembers.
	 */
	{
		g_autofree gchar *what = ai_approval_rule_dup_description(item->rule);
		g_autofree gchar *session = g_strdup_printf("Allow for this session: %s", what);
		g_autofree gchar *always = g_strdup_printf("Always allow: %s", what);

		item->own_session = !ai_interaction_has_option(interaction,
			AI_INTERACTION_CHOICE_ALLOW_SESSION);
		item->own_always = desk->store != NULL &&
			!ai_interaction_has_option(interaction, AI_INTERACTION_CHOICE_ALLOW_ALWAYS);
		if (item->own_session)
			ai_interaction_add_option_internal(interaction,
				AI_INTERACTION_CHOICE_ALLOW_SESSION, session, NULL);
		if (item->own_always)
			ai_interaction_add_option_internal(interaction,
				AI_INTERACTION_CHOICE_ALLOW_ALWAYS, always, NULL);
	}
	ai_approval_store_match_async(desk->session, interaction, desk->project, NULL,
	                              on_rule_looked_up, item);
}
