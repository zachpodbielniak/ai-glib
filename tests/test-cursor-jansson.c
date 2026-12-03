/*
 * test-cursor-jansson.c - Cursor tool-call walks in a program that links jansson
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * jansson also exports a global json_object_iter_next. When ai-glib's
 * objects are linked into a program with libjansson ahead of json-glib, the
 * linker binds the call to jansson's, which returns NULL at once: the walk
 * runs zero times. The Makefile links this test that way (the static
 * library, then -ljansson, then json-glib), so the clash is real here. The
 * shared library is not exposed, since json-glib versions its symbols. The
 * Cursor parser must walk its tool_call object with names jansson does not
 * define.
 */

#include <glib.h>

#include "providers/ai-cursor-client.h"
#include "core/ai-cli-client.h"
#include "core/ai-event.h"
#include "model/ai-response.h"
#include "model/ai-tool-use.h"
#include "model/ai-tool-result.h"

static GPtrArray *
parse_line(AiCliClient *client, const gchar *line)
{
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiResponse) response = ai_response_new("", "test-model");
	g_autoptr(GError) error = NULL;
	GPtrArray *events;

	events = g_ptr_array_new_with_free_func((GDestroyNotify)ai_event_unref);
	g_assert_nonnull(klass->parse_stream_events);
	g_assert_true(klass->parse_stream_events(client, line, response,
	                                         events, &error));
	g_assert_no_error(error);

	return events;
}

static AiEvent *
first_of(GPtrArray *events, AiEventKind kind)
{
	guint i;

	for (i = 0; i < events->len; i++)
	{
		AiEvent *e = g_ptr_array_index(events, i);

		if (ai_event_get_kind(e) == kind)
			return e;
	}

	return NULL;
}

static void
test_tool_started_walks(void)
{
	g_autoptr(AiCursorClient) client = ai_cursor_client_new();
	g_autoptr(GPtrArray) events = parse_line(AI_CLI_CLIENT(client),
		"{\"type\":\"tool_call\",\"subtype\":\"started\",\"call_id\":\"t1\","
		"\"tool_call\":{\"shellToolCall\":{\"args\":{\"command\":\"ls\"}}}}");
	AiEvent *e = first_of(events, AI_EVENT_TOOL_STARTED);

	/* Zero keys walked means no name, and so no event at all. */
	g_assert_nonnull(e);
	g_assert_cmpstr(ai_tool_use_get_name(ai_event_get_tool_use(e)), ==,
	                "shell");
}

static void
test_tool_finished_walks(void)
{
	g_autoptr(AiCursorClient) client = ai_cursor_client_new();
	g_autoptr(GPtrArray) events = parse_line(AI_CLI_CLIENT(client),
		"{\"type\":\"tool_call\",\"subtype\":\"completed\",\"call_id\":\"t1\","
		"\"tool_call\":{\"shellToolCall\":{\"args\":{\"command\":\"ls\"},"
		"\"result\":{\"success\":{\"content\":\"a.txt\"}}}}}");
	AiEvent *e = first_of(events, AI_EVENT_TOOL_FINISHED);

	/* Zero keys walked means an empty result text. */
	g_assert_nonnull(e);
	g_assert_cmpstr(ai_tool_result_get_content(ai_event_get_tool_result(e)),
	                ==, "a.txt");
}

int
main(int argc, char *argv[])
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/cursor-jansson/tool-started-walks",
	                test_tool_started_walks);
	g_test_add_func("/ai-glib/cursor-jansson/tool-finished-walks",
	                test_tool_finished_walks);

	return g_test_run();
}
