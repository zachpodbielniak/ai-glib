/*
 * ai-transcript-folder.c - Events into transcript blocks
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "agent/ai-transcript-folder-private.h"

#include "model/ai-text-content.h"
#include "view/ai-tool-call.h"
#include "view/ai-view-blocks.h"
#include "view/ai-view-plan-block.h"
#include "view/ai-view-tool-block.h"

AiTranscriptFolder *
ai_transcript_folder_new(void)
{
	AiTranscriptFolder *self = g_new0(AiTranscriptFolder, 1);

	self->transcript = ai_transcript_new();
	return self;
}

void
ai_transcript_folder_free(AiTranscriptFolder *self)
{
	if (self == NULL) return;

	g_clear_object(&self->transcript);
	g_free(self);
}

/* Prose and reasoning end; a tool group stays open. */
static void
close_prose(AiTranscriptFolder *self)
{
	if (self->open_text != NULL)
	{
		ai_view_block_set_complete(self->open_text, TRUE);
		self->open_text = NULL;
	}

	if (self->open_thinking != NULL)
	{
		ai_view_block_set_complete(self->open_thinking, TRUE);
		self->open_thinking = NULL;
	}
}

void
ai_transcript_folder_close(AiTranscriptFolder *self)
{
	close_prose(self);
	self->open_tools = NULL;
}

/* A block that is finished as it is added, and ends whatever was open. */
static void
append_closed(AiTranscriptFolder *self, AiViewBlock *block)
{
	ai_transcript_folder_close(self);
	ai_transcript_append(self->transcript, block);
}

void
ai_transcript_folder_add_turn(AiTranscriptFolder *self, const gchar *text)
{
	g_autoptr(AiViewBlock) block = ai_view_turn_block_new(text);

	append_closed(self, block);
}

static AiViewTextBlock *
ensure_text(AiTranscriptFolder *self)
{
	if (self->open_text == NULL)
	{
		g_autoptr(AiViewBlock) block = ai_view_text_block_new();

		self->open_text = block;
		ai_transcript_append(self->transcript, block);
		self->open_tools = NULL;
		self->open_thinking = NULL;
	}

	return AI_VIEW_TEXT_BLOCK(self->open_text);
}

static AiViewThinkingBlock *
ensure_thinking(AiTranscriptFolder *self)
{
	if (self->open_thinking == NULL)
	{
		g_autoptr(AiViewBlock) block = ai_view_thinking_block_new();

		self->open_thinking = block;
		ai_transcript_append(self->transcript, block);
		self->open_text = NULL;
		self->open_tools = NULL;
	}

	return AI_VIEW_THINKING_BLOCK(self->open_thinking);
}

static AiViewToolBlock *
ensure_tools(AiTranscriptFolder *self)
{
	if (self->open_tools == NULL)
	{
		g_autoptr(AiViewBlock) block = ai_view_tool_block_new();

		self->open_tools = block;
		ai_transcript_append(self->transcript, block);
		close_prose(self);
	}

	return AI_VIEW_TOOL_BLOCK(self->open_tools);
}

/*
 * The call a result answers: in the open group, or in an earlier one of
 * this turn when prose arrived between the two.  Not past the turn, since
 * a CLI may use the same ids again in the next.
 */
static AiToolCall *
find_call(
	AiTranscriptFolder  *self,
	const gchar         *tool_use_id,
	AiViewToolBlock    **owner
){
	guint i;

	*owner = NULL;
	if (tool_use_id == NULL || tool_use_id[0] == '\0') return NULL;

	for (i = ai_transcript_get_n_blocks(self->transcript); i > 0; i--)
	{
		AiViewBlock *block = ai_transcript_get_block(self->transcript, i - 1);
		AiToolCall  *call;

		if (AI_IS_VIEW_TURN_BLOCK(block)) break;
		if (!AI_IS_VIEW_TOOL_BLOCK(block)) continue;

		call = ai_view_tool_block_find_call(AI_VIEW_TOOL_BLOCK(block),
		                                    tool_use_id);
		if (call != NULL)
		{
			*owner = AI_VIEW_TOOL_BLOCK(block);
			return call;
		}
	}

	return NULL;
}

static void
finish_call(
	AiTranscriptFolder *self,
	const gchar        *tool_use_id,
	AiToolUse          *tool_use,
	AiToolResult       *result
){
	AiViewToolBlock *owner = NULL;
	AiToolCall      *call = find_call(self, tool_use_id, &owner);

	if (call == NULL)
	{
		/* A result nobody announced is still work that was done. */
		if (tool_use == NULL) return;
		owner = ensure_tools(self);
		call = ai_view_tool_block_add_call(owner, tool_use);
	}

	/* A file change is a snapshot, and its last one has the text. */
	if (tool_use != NULL &&
	    g_strcmp0(ai_tool_use_get_name(tool_use), "file_change") == 0)
		ai_tool_call_set_tool_use(call, tool_use);

	ai_tool_call_finish(call, result);
	ai_view_tool_block_call_changed(owner);
}

/*
 * A call is announced twice when its provider streams: by the provider as
 * the model writes it, and by the executor as it runs.  The stream ends
 * between the two, which closes the group, so the call is looked for
 * before one is made.  One that has its result is a different call, from
 * an engine that counts from one again every round.
 */
static void
start_call(AiTranscriptFolder *self, AiToolUse *tool_use)
{
	AiViewToolBlock *owner = NULL;
	AiToolCall      *call = NULL;

	if (tool_use != NULL)
		call = find_call(self, ai_tool_use_get_id(tool_use), &owner);

	if (call != NULL && ai_tool_call_get_state(call) <= AI_TOOL_CALL_RUNNING)
	{
		ai_tool_call_set_tool_use(call, tool_use);
		ai_view_tool_block_call_changed(owner);
		return;
	}

	if (call != NULL && AI_VIEW_BLOCK(owner) == self->open_tools)
		self->open_tools = NULL;

	ai_view_tool_block_add_call(ensure_tools(self), tool_use);
}

/* A plan with the id of one shown since the last turn takes its place. */
static void
show_plan(AiTranscriptFolder *self, AiPlan *plan)
{
	g_autoptr(AiViewBlock) block = NULL;
	guint i;

	for (i = ai_transcript_get_n_blocks(self->transcript); i > 0; i--)
	{
		AiViewBlock *old = ai_transcript_get_block(self->transcript, i - 1);

		if (AI_IS_VIEW_TURN_BLOCK(old)) break;
		if (AI_IS_VIEW_PLAN_BLOCK(old) &&
		    g_strcmp0(ai_plan_get_id(ai_view_plan_block_get_plan(
				AI_VIEW_PLAN_BLOCK(old))), ai_plan_get_id(plan)) == 0)
		{
			ai_view_plan_block_set_plan(AI_VIEW_PLAN_BLOCK(old), plan);
			return;
		}
	}
	block = AI_VIEW_BLOCK(ai_view_plan_block_new(plan));
	append_closed(self, block);
}

void
ai_transcript_folder_add_event(AiTranscriptFolder *self, AiEvent *event)
{
	switch (ai_event_get_kind(event))
	{
		case AI_EVENT_TEXT_DELTA:
			ai_view_text_block_append(ensure_text(self),
			                          ai_event_get_text(event));
			break;

		case AI_EVENT_THINKING_DELTA:
			ai_view_thinking_block_append(ensure_thinking(self),
			                              ai_event_get_text(event));
			break;

		case AI_EVENT_TOOL_STARTED:
			start_call(self, ai_event_get_tool_use(event));
			break;

		case AI_EVENT_TOOL_FINISHED:
			finish_call(self, ai_event_get_tool_use_id(event),
			            ai_event_get_tool_use(event),
			            ai_event_get_tool_result(event));
			break;

		case AI_EVENT_TOOL_OUTPUT_DELTA:
		{
			AiViewToolBlock *owner = NULL;
			AiToolCall      *call =
				find_call(self, ai_event_get_tool_use_id(event), &owner);

			if (call != NULL)
			{
				ai_tool_call_append_output(call, ai_event_get_text(event));
				ai_view_tool_block_call_changed(owner);
			}
			break;
		}

		case AI_EVENT_PLAN_PROPOSED:
			show_plan(self, ai_event_get_plan(event));
			break;

		case AI_EVENT_USAGE:
		{
			g_autoptr(AiViewBlock) block = ai_view_status_block_new_usage(
				ai_event_get_usage(event), ai_event_get_cost_micros(event));

			append_closed(self, block);
			break;
		}

		case AI_EVENT_STATUS:
		{
			g_autoptr(AiViewBlock) block = ai_view_status_block_new(
				AI_VIEW_STATUS_INFO, ai_event_get_text(event));

			ai_transcript_append(self->transcript, block);
			break;
		}

		case AI_EVENT_ERROR:
		{
			g_autoptr(AiViewBlock) block = ai_view_status_block_new(
				AI_VIEW_STATUS_ERROR, ai_event_get_text(event));

			append_closed(self, block);
			break;
		}

		case AI_EVENT_STREAM_END:
			ai_transcript_folder_close(self);
			break;

		default:
			break;
	}
}

void
ai_transcript_folder_add_response(
	AiTranscriptFolder *self,
	AiResponse         *response,
	gboolean            with_tools
){
	g_autofree gchar *text = ai_response_get_text(response);

	if (with_tools)
	{
		g_autoptr(GList) uses = ai_response_get_tool_uses(response);
		GList           *iter;

		for (iter = uses; iter != NULL; iter = iter->next)
			start_call(self, iter->data);
	}

	if (text != NULL && text[0] != '\0')
		ai_view_text_block_append(ensure_text(self), text);
}

void
ai_transcript_folder_add_message(AiTranscriptFolder *self, AiMessage *message)
{
	GList *iter;

	for (iter = ai_message_get_content_blocks(message); iter != NULL;
	     iter = iter->next)
	{
		if (AI_IS_TEXT_CONTENT(iter->data))
		{
			const gchar *text =
				ai_text_content_get_text(AI_TEXT_CONTENT(iter->data));

			if (text == NULL || text[0] == '\0') continue;

			if (ai_message_get_role(message) == AI_ROLE_USER)
				ai_transcript_folder_add_turn(self, text);
			else
				ai_view_text_block_append(ensure_text(self), text);
		}
		else if (AI_IS_TOOL_USE(iter->data))
		{
			start_call(self, iter->data);
		}
		else if (AI_IS_TOOL_RESULT(iter->data))
		{
			AiToolResult *result = iter->data;

			finish_call(self, ai_tool_result_get_tool_use_id(result), NULL,
			            result);
		}
	}
}
