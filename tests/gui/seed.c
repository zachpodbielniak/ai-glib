/*
 * seed.c - Conversations for a headless ai-gui to show
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Writes invented conversations of invented projects into the thread
 * store of a sandboxed home, for the smoke run and the screenshots. Only
 * under tools/ai-gui-headless.sh.
 */

#include <string.h>

#include <ai-glib.h>

#define MINUTE (G_GINT64_CONSTANT(60) * G_USEC_PER_SEC)

typedef struct
{
	const gchar *title;
	const gchar *project;
	const gchar *branch;
	const gchar *provider;
	const gchar *model;
	const gchar *status;
	const gchar *preview;
	gint         minutes;      /* ago */
	gboolean     unread;
	AiThreadLifecycle lifecycle;
} Seed;

static const Seed SEEDS[] = {
	{ "Tide tables from the harbour office", "harbor", "main", "claude-code", "claude-opus-5-6", "DONE",
		"Read the tables from the new feed and drop the scraper", 4, FALSE, AI_THREAD_PINNED },
	{ "Berth planner overlaps by one hour", "harbor", "fix/berth-overlap", "claude-code", "claude-sonnet-5-6", "ERROR",
		"Two ships have the same berth when daylight saving ends", 26, TRUE, AI_THREAD_ACTIVE },
	{ "Notices to mariners, in Dutch", "harbor", "main", "gemini", "gemini-3-pro-preview", "DONE",
		"Translate the notice templates and keep the placeholders", 190, TRUE, AI_THREAD_ACTIVE },
	{ "Shader for the evening sky", "lumen", "feat/sky", "codex-cli", "gpt-5.5", "DONE",
		"The gradient bands on eight-bit displays", 65, FALSE, AI_THREAD_ACTIVE },
	{ "Export at 2x loses the border", "lumen", "main", "claude-code", "claude-sonnet-5-6", "DONE",
		"Rounding in the crop, or in the canvas?", 1500, FALSE, AI_THREAD_ACTIVE },
	{ "Index the 1911 city directory", "atlas", "feat/ocr", "ollama", "llama3.2", "DONE",
		"Names with a long s come out as f", 2900, FALSE, AI_THREAD_ACTIVE },
	{ "Street names that changed twice", "atlas", "main", "grok-build", "grok-4.7", "DONE",
		"Which of the two dates is the one in the gazette", 4400, FALSE, AI_THREAD_SETTLED },
	{ "First sketch of the legend", "atlas", "main", "claude-code", "claude-opus-5-6", "DONE",
		"Symbols for wells, mills and ferries", 9000, FALSE, AI_THREAD_ARCHIVED }
};

static void
add_text(AiThread *thread, AiRole role, const gchar *text, gint64 when)
{
	g_autoptr(AiMessage) message = role == AI_ROLE_USER ? ai_message_new_user(text) : ai_message_new_assistant(text);

	ai_thread_append_message(thread, message, when);
	if (role == AI_ROLE_USER)
	{
		g_autoptr(AiViewBlock) turn = ai_view_turn_block_new(text);

		ai_thread_append_block(thread, turn, when);
	}
	else
	{
		g_autoptr(AiViewBlock) answer = ai_view_text_block_new();

		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(answer), text);
		ai_view_block_set_complete(answer, TRUE);
		ai_thread_append_block(thread, answer, when);
	}
}

static void
add_tools(AiThread *thread, gint64 when)
{
	static const gchar *calls[][4] = {
		{ "t1", "Read", "{\"file_path\":\"src/tides/feed.c\"}", "212 lines" },
		{ "t2", "Edit", "{\"file_path\":\"src/tides/feed.c\",\"old_string\":\"return parse_page(body);\","
			"\"new_string\":\"/* the office publishes a table now */\\nreturn parse_table(body, error);\"}", "done" },
		{ "t3", "Bash", "{\"command\":\"make test\"}", "ok 41 tests" }
	};
	g_autoptr(AiViewBlock) group = ai_view_tool_block_new();
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(calls); i++)
	{
		g_autoptr(AiToolUse) use = ai_tool_use_new_from_json_string(calls[i][0], calls[i][1], calls[i][2]);
		AiToolCall *call = ai_view_tool_block_add_call(AI_VIEW_TOOL_BLOCK(group), use);
		g_autoptr(AiToolResult) result = ai_tool_result_new(calls[i][0], calls[i][3], FALSE);

		ai_tool_call_finish(call, result);
	}
	ai_view_block_set_complete(group, TRUE);
	ai_thread_append_block(thread, group, when);
}

gint
main(gint argc, gchar **argv)
{
	g_autoptr(AiThreadStore) store = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *scratch = g_getenv("AI_GUI_SCRATCH");
	gint64 now = g_get_real_time();
	gsize i;

	if (g_strcmp0(g_getenv("AI_GUI_HEADLESS"), "1") != 0 || scratch == NULL)
	{
		g_printerr("ai-gui-seed: only under tools/ai-gui-headless.sh\n");
		return 1;
	}
	store = ai_thread_store_new(NULL);
	for (i = 0; i < G_N_ELEMENTS(SEEDS); i++)
	{
		const Seed *seed = &SEEDS[i];
		g_autofree gchar *directory = g_build_filename(scratch, "src", seed->project, NULL);
		gint64 when = now - seed->minutes * MINUTE;
		/* with a beginning of its own, where a new thread's is now */
		g_autoptr(AiThreadRecord) record = ai_thread_record_new(directory, when - 4 * MINUTE);
		AiThread *thread = ai_thread_record_get_thread(record);

		g_mkdir_with_parents(directory, 0700);
		ai_thread_set_title(thread, seed->title, AI_THREAD_TITLE_PERSON);
		ai_thread_set_field(thread, "directory", directory);
		ai_thread_set_field(thread, "project", directory);
		ai_thread_set_field(thread, "branch", seed->branch);
		ai_thread_set_field(thread, "provider", seed->provider);
		ai_thread_set_field(thread, "model", seed->model);
		ai_thread_set_field(thread, "preview", seed->preview);
		ai_thread_set_field(thread, "status", seed->status);
		add_text(thread, AI_ROLE_USER, seed->preview, when - 3 * MINUTE);
		if (i == 0)
		{
			add_tools(thread, when - 2 * MINUTE);
			add_text(thread, AI_ROLE_ASSISTANT,
				"The feed is read as a table now, and the scraper is gone.\n\n"
				"- `parse_table()` takes one row a tide: time, height, and whether it is high or low.\n"
				"- A row that cannot be read is skipped and **counted**, so that a half-broken table is seen.\n\n"
				"```c\nif (!parse_row(line, &tide))\n{\n\tskipped++;\n\tcontinue;\n}\n```\n\n"
				"| Port | High | Low |\n|---|---|---|\n| North quay | 04:12 | 10:31 |\n| Ferry steps | 04:20 | 10:44 |\n", when);
		}
		else
			add_text(thread, AI_ROLE_ASSISTANT, "Done. The change is small, and the tests cover both sides of it.", when);
		ai_thread_record_activity(thread, when);
		if (!seed->unread)
			ai_thread_mark_seen(thread, when + MINUTE);
		if (seed->lifecycle != AI_THREAD_ACTIVE)
			ai_thread_set_lifecycle(thread, seed->lifecycle, 0, "person", when);
		if (!ai_thread_store_save(store, thread, NULL, &error))
			g_error("%s", error->message);
		g_print("%s\t%s\n", ai_thread_get_id(thread), seed->title);
	}

	/* One without a window, which somebody else's words started. */
	{
		g_autofree gchar *directory = g_build_filename(scratch, "src", "harbor", NULL);
		g_autoptr(AiThreadRecord) record = ai_thread_record_new(directory, now - 12 * MINUTE);
		AiThread *thread = ai_thread_record_get_thread(record);

		ai_thread_set_title(thread, "Review of pull request 118", AI_THREAD_TITLE_PERSON);
		ai_thread_set_field(thread, "project", directory);
		g_object_set(record, "provider", "claude-code", "external-input", TRUE, NULL);
		add_text(thread, AI_ROLE_USER, "Review pull request 118 and say whether the migration can be undone.",
			now - 12 * MINUTE);
		ai_thread_record_set_waiting(record, "approval", "Run this command? make migrate-check", "Bash",
			"{\"command\":\"make migrate-check\"}", now - 9 * MINUTE);
		if (!ai_thread_record_save(record, NULL, &error))
			g_error("%s", error->message);
		g_print("%s\t%s\n", ai_thread_record_get_id(record), "Review of pull request 118");
	}
	return 0;
}
