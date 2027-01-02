/*
 * ai-tui-page-answer.c - Showing and answering what an agent asks
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "ai-tui-page-answer.h"

#include <string.h>

/* What goes on once there is an answer travels with the interaction. */
#define ANSWERED_KEY "ai-tui-answered"

void
ai_tui_build_question(gpointer page, AiInteraction *question)
{
	guint i, k;

	ai_tui_note(page, AI_STYLE_STRONG, "%s", ai_interaction_get_title(question));
	ai_tui_field(page, "Asked by", AI_STYLE_MENTION, ai_interaction_get_agent(question));
	ai_tui_field(page, "Command", AI_STYLE_CODE, ai_interaction_get_command(question));
	ai_tui_field(page, "On", AI_STYLE_TOOL_TARGET, ai_interaction_get_target(question));
	ai_tui_field(page, "In", AI_STYLE_DIM, ai_interaction_get_cwd(question));
	ai_tui_field(page, "Note", AI_STYLE_STATUS, ai_interaction_get_detail(question));
	ai_tui_field(page, "Address", AI_STYLE_LINK, ai_interaction_get_url(question));
	if (ai_interaction_get_plan(question) != NULL)
	{
		g_autofree gchar *plan = ai_plan_to_markdown(ai_interaction_get_plan(question));

		ai_tui_markdown(page, plan, 0);
	}
	ai_tui_text(page, AI_STYLE_DEFAULT, ai_interaction_get_diff(question), 0);
	for (i = 0; i < ai_interaction_get_n_questions(question); i++)
	{
		const gchar *header = NULL, *text = NULL;

		ai_interaction_get_question(question, i, &header, &text, NULL, NULL, NULL);
		ai_tui_note(page, AI_STYLE_DEFAULT, "%u. %s", i + 1, text != NULL ? text : header);
		for (k = 0; k < ai_interaction_get_n_question_choices(question, i); k++)
		{
			const gchar *label = NULL, *description = NULL;

			ai_interaction_get_question_choice(question, i, k, &label, &description);
			ai_tui_note(page, AI_STYLE_DIM, "   - %s%s%s", label, description != NULL ? ": " : "", description != NULL ? description : "");
		}
	}
	if (ai_interaction_get_kind(question) == AI_INTERACTION_ELICITATION)
	{
		g_autofree gchar *schema = ai_interaction_dup_schema(question);

		ai_tui_note(page, AI_STYLE_SUBHEADING, "The form");
		ai_tui_text(page, AI_STYLE_CODE, schema, 0);
	}
}

/* ---- answering -------------------------------------------------------------------- */

static void
finish(gpointer page, AiTuiJob *job)
{
	AiTuiAnswer answered = (AiTuiAnswer)(guintptr)g_object_get_data(job->object, ANSWERED_KEY);

	answered(page, "", job);
}

static void
say_error(gpointer page, GError *error)
{
	ai_tui_say(page, "%s", error != NULL ? error->message : "That is no answer");
}

static void
on_reason(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_autoptr(GError) error = NULL;

	if (ai_interaction_deny(job->object, *value != '\0' ? value : NULL, &error))
		finish(page, job);
	else
		say_error(page, error);
}

static void
on_choice(gpointer page, const gchar *value, AiTuiJob *job)
{
	AiInteractionChoice choice = (AiInteractionChoice)g_ascii_strtoll(value, NULL, 10);
	g_autoptr(GError) error = NULL;
	gboolean ok;

	if (choice == AI_INTERACTION_CHOICE_NONE)
		return;
	if (choice == AI_INTERACTION_CHOICE_DENY_FEEDBACK)
	{
		ai_tui_ask(page, "deny-reason", "No, and tell it why:", NULL, job, on_reason);
		return;
	}
	ok = choice == AI_INTERACTION_CHOICE_DENY ? ai_interaction_deny(job->object, NULL, &error)
	                                          : ai_interaction_allow(job->object, choice, &error);
	if (ok)
		finish(page, job);
	else
		say_error(page, error);
}

static void ask_next(gpointer page, AiTuiJob *job);

static void
on_answer(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_auto(GStrv) values = g_strsplit(value, "\n", -1);
	g_autoptr(GError) error = NULL;
	AiTuiJob next = *job;

	if (!ai_interaction_set_answer(job->object, (guint)job->number, (const gchar *const *)values, &error))
	{
		say_error(page, error);
		return;
	}
	next.number++;
	ask_next(page, &next);
}

static void
ask_next(gpointer page, AiTuiJob *job)
{
	AiInteraction *question = job->object;
	const gchar *header = NULL, *text = NULL;
	gboolean multiple = FALSE, free_text = FALSE;
	g_autofree gchar *prompt = NULL;
	g_autoptr(GError) error = NULL;
	GList *list = NULL;
	guint k;

	if ((guint)job->number >= ai_interaction_get_n_questions(question))
	{
		if (ai_interaction_submit(question, &error))
			finish(page, job);
		else
			say_error(page, error);
		return;
	}
	ai_interaction_get_question(question, (guint)job->number, &header, &text, &multiple, &free_text, NULL);
	for (k = 0; k < ai_interaction_get_n_question_choices(question, (guint)job->number); k++)
	{
		const gchar *label = NULL, *description = NULL;

		ai_interaction_get_question_choice(question, (guint)job->number, k, &label, &description);
		list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, label, description, label));
	}
	prompt = g_strdup_printf("%s\n%s", header != NULL ? header : "Answer:", text != NULL ? text : "");
	if (multiple && list != NULL)
		ai_tui_choose_many(page, NULL, prompt, list, job, on_answer);
	else if (list != NULL && !free_text)
		ai_tui_choose(page, NULL, prompt, list, job, on_answer);
	else
		ai_tui_choose_or_type(page, NULL, prompt, list, job, on_answer);
}

static void
on_form(gpointer page, const gchar *value, AiTuiJob *job)
{
	g_auto(GStrv) words = NULL;
	g_autoptr(GError) error = NULL;

	if (!g_shell_parse_argv(value, NULL, &words, &error) || !ai_thread_answer_words(job->object, (const gchar *const *)words, NULL, &error))
		say_error(page, error);
	else
		finish(page, job);
}

void
ai_tui_answer(gpointer page, AiInteraction *question, const gchar *id, AiTuiAnswer answered)
{
	AiTuiJob job = { 0 };
	GList *list = NULL;
	g_autofree gchar *prompt = NULL;
	guint i;

	job.object = question;
	job.text = id;
	g_object_set_data(G_OBJECT(question), ANSWERED_KEY, (gpointer)(guintptr)answered);
	switch (ai_interaction_get_kind(question))
	{
		case AI_INTERACTION_SECRET:
			/* what is typed here is drawn on the screen */
			ai_tui_say(page, "It asks for a secret, which would be readable here. `ai thread answer` takes it without showing it.");
			return;
		case AI_INTERACTION_QUESTION:
			ask_next(page, &job);
			return;
		case AI_INTERACTION_ELICITATION:
			ai_tui_ask(page, NULL, "NAME=VALUE for each field, or deny:\nThe form is on the page.", NULL, &job, on_form);
			return;
		default:
			break;
	}
	list = g_list_append(list, ai_candidate_new(AI_CANDIDATE_PLAIN, "Leave it open", NULL, "0"));
	for (i = 0; i < ai_interaction_get_n_options(question); i++)
	{
		AiInteractionChoice choice;
		const gchar *label = NULL;
		g_autofree gchar *value = NULL;

		ai_interaction_get_option(question, i, &choice, &label);
		value = g_strdup_printf("%d", (gint)choice);
		list = g_list_append(list, ai_tui_candidate(AI_CANDIDATE_PLAIN, label, NULL, value));
	}
	prompt = g_strdup_printf("%s\n%s", ai_interaction_get_title(question),
	                         ai_interaction_get_command(question) != NULL ? ai_interaction_get_command(question) :
	                         ai_interaction_get_target(question) != NULL ? ai_interaction_get_target(question) : "");
	ai_tui_choose(page, NULL, prompt, list, &job, on_choice);
}
