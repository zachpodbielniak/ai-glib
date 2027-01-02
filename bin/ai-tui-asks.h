/*
 * ai-tui-asks.h - The one queue of everything that waits for an answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Permissions, questions, plans and forms of every session, oldest first.
 * The one on screen is the oldest of the session on screen; another
 * session's says "needs you" in the list and the status line, and
 * next-waiting goes to it.  A card is a card, not a minibuffer prompt: the
 * next prompt would cancel it.
 */

#pragma once

#include "ai-tui-app.h"
#include "core/ai-visible-text-private.h"

static Ask *
asks_front(App *app, Session *s)
{
	guint i;

	for (i = 0; i < app->asks->len; i++)
		if (((Ask *)g_ptr_array_index(app->asks, i))->session == s)
			return g_ptr_array_index(app->asks, i);
	return NULL;
}

static guint
asks_count(App *app, Session *s)
{
	guint i, n = 0;

	for (i = 0; i < app->asks->len; i++)
		n += s == NULL || ((Ask *)g_ptr_array_index(app->asks, i))->session == s;
	return n;
}

static void
ask_free(Ask *ask)
{
	AiInteraction *interaction = ai_tui_ask_get_interaction(ask->ask);

	if (interaction != NULL && ask->resolved_id != 0)
		g_signal_handler_disconnect(interaction, ask->resolved_id);
	ai_tui_ask_free(ask->ask);
	g_free(ask);
}

/*
 * The card that is in front has changed.  It gets the keyboard by itself
 * only when nobody is writing: a draft in progress keeps its keys, and the
 * card says how to answer from there.
 */
static void
asks_show(App *app)
{
	Ask *ask = asks_front(app, app->s);

	app->ask_focus = ask != NULL && ai_tui_composer_is_blank(&app->s->draft) && !app->page_focus &&
		ai_minibuffer_get_state(app->minibuffer) != AI_MINIBUFFER_PROMPT;
	if (ask != NULL)
		completion_close(app->s);
	app_schedule_redraw(app);
}

static void
ask_remove(App *app, Ask *ask)
{
	Session *s = ask->session;
	gboolean front = ask == asks_front(app, s);

	g_ptr_array_remove(app->asks, ask);
	ask_free(ask);
	if (app->notifier != NULL && asks_count(app, s) == 0)
		ai_notifier_withdraw(app->notifier, s->id);
	app_sync_herdr(s);
	app_list_changed(app);
	if (front && s == app->s)
		asks_show(app);
}

/* Answered, or taken back: by whoever it was. */
static void
on_ask_resolved(AiInteraction *interaction, gpointer user_data)
{
	App *app = user_data;
	guint i;

	for (i = 0; i < app->asks->len; i++)
	{
		Ask *ask = g_ptr_array_index(app->asks, i);

		if (ai_tui_ask_get_interaction(ask->ask) != interaction)
			continue;
		if (ai_interaction_get_state(interaction) == AI_INTERACTION_WITHDRAWN && ask->session == app->s)
			app_message(app, "\"%s\" no longer needs an answer", ai_tui_ask_get_title(ask->ask));
		ask_remove(app, ask);
		return;
	}
}

static void
ask_add(App *app, Session *s, AiTuiAsk *card)
{
	Ask *ask = g_new0(Ask, 1);
	AiInteraction *interaction = ai_tui_ask_get_interaction(card);

	ask->ask = card;
	ask->session = s;
	if (interaction != NULL)
		ask->resolved_id = g_signal_connect(interaction, "resolved", G_CALLBACK(on_ask_resolved), app);
	g_ptr_array_add(app->asks, ask);
	if (ask == asks_front(app, s) && s == app->s)
		asks_show(app);
	session_notify(s, AI_NOTIFY_KIND_NEEDS_YOU, ai_tui_ask_get_title(card));
	app_sync_herdr(s);
	app_list_changed(app);
}

static gboolean
on_interaction(AiConversation *conversation, AiInteraction *interaction, gpointer user_data)
{
	Session *s = user_data;
	App *app = s->app;

	if (!app->running || s->closing)
		return FALSE;
	/* --yes is for the tools this program runs itself. */
	if (app->approve_all && !thread_is_exposed(s->thread) && ai_interaction_get_kind(interaction) == AI_INTERACTION_PERMISSION &&
	    g_strcmp0(ai_interaction_get_source(interaction), "local") == 0 &&
	    ai_interaction_allow(interaction, AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL))
		return TRUE;
	ask_add(app, s, ai_tui_ask_new(interaction, NULL));
	return TRUE;
}

/* Questions nobody will answer any more are refused, not forgotten. */
static void
asks_drop_session(App *app, Session *s)
{
	guint i = 0;

	while (i < app->asks->len)
	{
		Ask *ask = g_ptr_array_index(app->asks, i);
		AiInteraction *interaction = ai_tui_ask_get_interaction(ask->ask);

		if (ask->session != s)
		{
			i++;
			continue;
		}
		if (interaction != NULL)
			g_object_ref(interaction);
		g_ptr_array_remove_index(app->asks, i);
		ask_free(ask);
		if (interaction != NULL)
		{
			/* Refusing it would be an answer; the turn it belongs to is
			 * somebody else's and goes on waiting. */
			if (s->watching)
				ai_interaction_cancel(interaction, NULL);
			else
				ai_interaction_dismiss(interaction);
			g_object_unref(interaction);
		}
	}
	if (app->s == s)
		app->ask_focus = FALSE;
}

/* ---- words for an answer ---- */

static void ask_result(App *app, Ask *ask, AiTuiAskResult result);

static void
on_ask_words(const gchar *value, const AiCandidate *candidate, gpointer user_data)
{
	App *app = user_data;
	Ask *ask = asks_front(app, app->s);

	app->mini_secret = FALSE;
	if (ask == NULL)
		return;
	ask_result(app, ask, ai_tui_ask_give_text(ask->ask, value));
}

static void
ask_result(App *app, Ask *ask, AiTuiAskResult result)
{
	gboolean secret = FALSE;

	switch (result)
	{
		case AI_TUI_ASK_EARLY:
			app_message(app, "Not yet: the question had only just appeared");
			break;
		case AI_TUI_ASK_PROMPT:
		{
			const gchar *prompt = ai_tui_ask_get_prompt(ask->ask, &secret);

			/* No name: what is said here is in no history. */
			ai_minibuffer_read(app->minibuffer, NULL, prompt, NULL, NULL, FALSE, on_ask_words, app, NULL);
			app->mini_secret = secret;
			break;
		}
		case AI_TUI_ASK_DONE:
			/* An interaction goes with its signal, which has fired by now;
			 * one of our own has none. */
			if (g_ptr_array_find(app->asks, ask, NULL) && ai_tui_ask_get_interaction(ask->ask) == NULL)
				ask_remove(app, ask);
			break;
		case AI_TUI_ASK_TAKEN:
			if (ai_tui_ask_get_problem(ask->ask) != NULL)
				app_message(app, "%s", ai_tui_ask_get_problem(ask->ask));
			break;
		case AI_TUI_ASK_PASS:
		default:
			break;
	}
	app_schedule_redraw(app);
}

/* For the actions (M-y, M-x deny ...): the card in front, whoever has the
 * keyboard. */
static void
asks_choose(App *app, gchar choice, const gchar *words)
{
	Ask *ask = asks_front(app, app->s);
	AiTuiAskResult result;

	if (ask == NULL)
	{
		app_message(app, asks_count(app, NULL) > 0 ? "Another session is waiting: next-waiting goes to it"
			: "Nothing is waiting for an answer");
		return;
	}
	if (words != NULL && choice == 'n' && ai_tui_ask_get_interaction(ask->ask) != NULL &&
	    ai_interaction_has_option(ai_tui_ask_get_interaction(ask->ask), AI_INTERACTION_CHOICE_DENY_FEEDBACK))
	{
		result = ai_tui_ask_choose(ask->ask, 'r', g_get_monotonic_time());
		if (result == AI_TUI_ASK_PROMPT)
			result = ai_tui_ask_give_text(ask->ask, words);
	}
	else
		result = ai_tui_ask_choose(ask->ask, choice, g_get_monotonic_time());
	ask_result(app, ask, result);
}

/* ================================================================
 * MCP servers a project wants to start
 * ================================================================ */

typedef struct
{
	Session     *session;
	AiMcpServer *server;
} McpAsk;

static void
mcp_ask_free(gpointer data)
{
	McpAsk *ask = data;

	ai_mcp_server_unref(ask->server);
	g_free(ask);
}

static void
on_mcp_answer(gchar choice, gpointer data)
{
	McpAsk *ask = data;
	Session *s = ask->session;
	g_autoptr(GError) error = NULL;

	if (s->mcp != NULL && !s->closing &&
	    !(choice == 'y' ? ai_mcp_tools_approve(s->mcp, ask->server, &error)
	                    : ai_mcp_tools_deny(s->mcp, ask->server, &error)))
		say(s, "MCP server: %s", error->message);
}

/* Once for each definition; what nobody answers stays stopped. */
static void
mcp_ask_pending(Session *s)
{
	GList *pending = s->mcp != NULL ? ai_mcp_tools_list_pending(s->mcp) : NULL;
	GList *l;

	for (l = pending; l != NULL; l = l->next)
	{
		AiMcpServer *server = l->data;
		g_autofree gchar *key = g_strdup_printf("ai-tui-asked-%s", ai_mcp_server_get_fingerprint(server));
		g_autofree gchar *title = NULL;
		g_autofree gchar *what = NULL;
		g_autofree gchar *whole = NULL;
		AiRenderedText *body;
		McpAsk *ask;
		AiTuiAsk *card;

		if (g_object_get_data(G_OBJECT(s->mcp), key) != NULL)
			continue;
		g_object_set_data(G_OBJECT(s->mcp), key, GINT_TO_POINTER(TRUE));
		title = g_strdup_printf("Start the MCP server \"%s\" of this project?", ai_mcp_server_get_name(server));
		what = ai_visible_text(ai_mcp_server_get_summary(server), AI_VISIBLE_COMMAND, NULL);
		whole = ai_visible_text(ai_mcp_server_get_definition(server) != NULL ? ai_mcp_server_get_definition(server) : "", AI_VISIBLE_COMMAND, NULL);
		body = ai_rendered_text_new();
		ai_rendered_text_append_printf(body, AI_STYLE_STRONG, "%s\n", title);
		ai_rendered_text_append_printf(body, AI_STYLE_CODE, "%s\n", what);
		ai_rendered_text_append_printf(body, AI_STYLE_DIM, "from %s. It runs with your rights, and its tools go to the model.\n",
			ai_mcp_server_get_source(server));
		if (g_strcmp0(whole, what) != 0)
			ai_rendered_text_append_printf(body, AI_STYLE_DIM, "%s\n", whole);
		ask = g_new0(McpAsk, 1);
		ask->session = s;
		ask->server = ai_mcp_server_ref(server);
		card = ai_tui_ask_new_own(title, body, "y=Start it, and remember|n=Never for this definition",
			on_mcp_answer, ask, mcp_ask_free);
		ask_add(s->app, s, card);
	}
	g_list_free_full(pending, (GDestroyNotify)ai_mcp_server_unref);
}
