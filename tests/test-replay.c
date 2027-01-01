/*
 * test-replay.c - Recorded exchanges, played through the real providers
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Every tests/replay/fixtures/NAME.jsonl is played twice over:
 *
 *   /replay/golden/NAME      the events, the response, what was sent and
 *                            the transcript are those of golden/NAME.txt
 *   /replay/round-trip/NAME  recording that replay and replaying the
 *                            recording gives the same again, and this
 *                            time every line sent is held to the one
 *                            recorded
 *
 * A fixture is added by putting its file there and running
 * `make replay-update`.  See docs/testing.org.
 */

#include "ai-glib.h"
#include "../bin/ai-trace-replay.h"

#define FIXTURES "tests/replay/fixtures"
#define GOLDEN   "tests/replay/golden"

/* From the "##" the recordings have in common on; the first line names
 * the source, which a round trip changes. */
static const gchar *
body_of(const gchar *text)
{
	const gchar *body = strstr(text, "\n## ");

	g_assert_nonnull(body);
	return body;
}

/* Fails naming the first line that differs, not with two pages of text. */
static void
assert_same_text(const gchar *want, const gchar *got)
{
	g_auto(GStrv) a = g_strsplit(want, "\n", -1);
	g_auto(GStrv) b = g_strsplit(got, "\n", -1);
	guint i;

	for (i = 0; a[i] != NULL || b[i] != NULL; i++)
	{
		if (g_strcmp0(a[i], b[i]) != 0)
		{
			g_test_message("line %u", i + 1);
			g_assert_cmpstr(b[i], ==, a[i]);
		}
		if (a[i] == NULL || b[i] == NULL)
			break;
	}
}

static void
test_golden(gconstpointer data)
{
	const gchar *name = data;
	g_autofree gchar *fixture = g_strdup_printf(FIXTURES "/%s.jsonl", name);
	g_autofree gchar *golden = g_strdup_printf(GOLDEN "/%s.txt", name);
	g_autofree gchar *text = NULL;
	g_autofree gchar *want = NULL;
	g_autoptr(GError) error = NULL;
	guint differs = 0;

	text = replay_run(fixture, NULL, &differs, &error);
	g_assert_no_error(error);

	if (g_getenv("AI_REPLAY_UPDATE") != NULL)
	{
		g_assert_true(g_file_set_contents(golden, text, -1, &error));
		return;
	}

	g_assert_true(g_file_get_contents(golden, &want, NULL, &error));
	assert_same_text(want, text);
	g_assert_cmpuint(differs, ==, 0);
}

static void
test_round_trip(gconstpointer data)
{
	const gchar *name = data;
	g_autofree gchar *fixture = g_strdup_printf(FIXTURES "/%s.jsonl", name);
	g_autofree gchar *again = NULL;
	g_autofree gchar *first = NULL;
	g_autofree gchar *second = NULL;
	g_autofree gchar *file = g_strconcat(name, ".jsonl", NULL);
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(GError) error = NULL;
	guint differs = 0;
	guint i;

	again = g_build_filename(g_get_home_dir(), file, NULL);
	first = replay_run(fixture, again, &differs, &error);
	g_assert_no_error(error);

	recording = ai_wire_recording_new_from_file(again, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(ai_wire_recording_get_header(recording, "source"), ==, "captured");
	for (i = 0; i < ai_wire_recording_get_n_records(recording); i++)
	{
		AiWireKind kind;

		ai_wire_recording_get_record(recording, i, &kind, NULL, NULL, NULL);
		g_assert_cmpint(kind, !=, AI_WIRE_DROPPED);
	}

	second = replay_run(again, NULL, &differs, &error);
	g_assert_no_error(error);
	assert_same_text(body_of(first), body_of(second));
	g_assert_cmpuint(differs, ==, 0);
	g_unlink(again);
}

/* A peer that is sent something else says so: the check can fail. */
static void
test_a_difference_is_seen(void)
{
	g_autofree gchar *data = NULL;
	g_autofree gchar *path = g_build_filename(g_get_home_dir(), "changed.jsonl", NULL);
	g_autofree gchar *text = NULL;
	g_autoptr(GString) changed = NULL;
	g_autoptr(GError) error = NULL;
	guint differs = 0;

	g_assert_true(g_file_get_contents(FIXTURES "/acp-tools.jsonl", &data, NULL, &error));
	changed = g_string_new(data);
	/* The recording now says the client allowed what it refuses. */
	g_assert_cmpuint(g_string_replace(changed, "\\\"optionId\\\":\\\"no\\\"}}}",
	                                  "\\\"optionId\\\":\\\"yes\\\"}}}", 0), ==, 1);
	g_assert_true(g_file_set_contents(path, changed->str, -1, &error));

	text = replay_run(path, NULL, &differs, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(differs, ==, 1);
	g_assert_nonnull(strstr(text, "## differs from the recording"));
	g_unlink(path);
}

/* What is not a recording is refused by name and line. */
static void
test_not_a_recording(void)
{
	static const struct { const gchar *data; const gchar *says; } cases[] = {
		{ "", "it is empty" },
		{ "{}\n", "line 1 is not a header" },
		{ "null\n", "line 1 is not a header" },
		{ "{\"wire\":\"1\",\"provider\":7}\n", "not a header" },
		{ "{\"wire\":99,\"provider\":\"claude\"}\n", "newer ai-glib" },
		{ "{\"wire\":1,\"provider\":\"claude\"}\n{\"kind\":4}\n", "line 2 is not a record" },
		{ "{\"wire\":1,\"provider\":\"claude\"}\n[]\n", "line 2 is not a record" },
		{ "{\"wire\":1,\"provider\":\"claude\"}\n{\"kind\":\"stdout\"", "line 2 is not a record" },
		{ "\xff\xfe\n", "not UTF-8" }
	};
	g_autofree gchar *path = g_build_filename(g_get_home_dir(), "bad.jsonl", NULL);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		g_autoptr(AiWireRecording) recording = NULL;
		g_autoptr(GError) error = NULL;

		g_assert_true(g_file_set_contents(path, cases[i].data, -1, NULL));
		recording = ai_wire_recording_new_from_file(path, &error);
		g_assert_null(recording);
		g_assert_nonnull(error);
		if (strstr(error->message, cases[i].says) == NULL)
			g_error("case %u: %s", i, error->message);
	}
	g_unlink(path);
	{
		g_autoptr(GError) error = NULL;

		/* A directory, and a file that is not there. */
		g_assert_null(ai_wire_recording_new_from_file(g_get_home_dir(), &error));
		g_assert_nonnull(error);
		g_clear_error(&error);
		g_assert_null(ai_wire_recording_new_from_file(path, &error));
		g_assert_nonnull(error);
	}
}

/* Members of the wrong type read as absent, never as a critical. */
static void
test_wrong_types(void)
{
	g_autofree gchar *path = g_build_filename(g_get_home_dir(), "odd.jsonl", NULL);
	g_autoptr(AiWireRecording) recording = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	guint exchange = 7;
	gint64 offset = 7;

	g_assert_true(g_file_set_contents(path,
		"{\"wire\":1,\"provider\":\"claude\",\"settings\":[1]}\n"
		"{\"kind\":\"spawn\",\"n\":\"x\",\"t\":null,\"argv\":[1,null,\"a b\"]}\n"
		"{\"kind\":\"stdout\",\"n\":-4,\"text\":{\"a\":1}}\n"
		"{\"kind\":\"exit\",\"n\":1,\"status\":\"no\"}\n", -1, NULL));
	recording = ai_wire_recording_new_from_file(path, &error);
	g_assert_no_error(error);
	g_assert_null(ai_wire_recording_dup_settings(recording));
	g_assert_true(ai_wire_recording_get_record(recording, 0, NULL, &exchange, &offset, NULL));
	g_assert_cmpuint(exchange, ==, 0);
	g_assert_cmpint(offset, ==, 0);
	g_assert_true(ai_wire_recording_get_record(recording, 1, NULL, &exchange, NULL, NULL));
	g_assert_cmpuint(exchange, ==, 0);
	g_assert_cmpint(ai_wire_recording_get_record_number(recording, 2, "status", 5), ==, 5);
	g_assert_false(ai_wire_recording_get_record(recording, 3, NULL, NULL, NULL, NULL));
	text = ai_wire_recording_dup_description(recording);
	g_assert_nonnull(strstr(text, "'a b'"));
	g_unlink(path);
}

static gint
compare_names(gconstpointer a, gconstpointer b)
{
	return g_strcmp0(*(const gchar * const *)a, *(const gchar * const *)b);
}

int
main(int argc, char *argv[])
{
	g_autoptr(GPtrArray) names = NULL;
	g_autoptr(GDir) dir = NULL;
	g_autofree gchar *home = NULL;
	const gchar *name;
	guint i;
	gint status;

	/* Started again as the recorded CLI: see ai-trace-replay.h. */
	if (argc > 2 && g_str_equal(argv[1], "trace") &&
	    g_str_equal(argv[2], REPLAY_PLAYER_FLAG))
		return replay_player_main(argc - 2, argv + 2);

	home = replay_enter_sandbox();
	g_assert_nonnull(home);
	g_test_init(&argc, &argv, NULL);

	names = g_ptr_array_new_with_free_func(g_free);
	dir = g_dir_open(FIXTURES, 0, NULL);
	g_assert_nonnull(dir);
	while ((name = g_dir_read_name(dir)) != NULL)
		if (g_str_has_suffix(name, ".jsonl"))
			g_ptr_array_add(names, g_strndup(name, strlen(name) - strlen(".jsonl")));
	g_ptr_array_sort(names, compare_names);
	g_assert_cmpuint(names->len, >, 0);

	for (i = 0; i < names->len; i++)
	{
		const gchar *fixture = g_ptr_array_index(names, i);
		g_autofree gchar *golden = g_strconcat("/replay/golden/", fixture, NULL);
		g_autofree gchar *again = g_strconcat("/replay/round-trip/", fixture, NULL);

		g_test_add_data_func(golden, fixture, test_golden);
		g_test_add_data_func(again, fixture, test_round_trip);
	}
	g_test_add_func("/replay/a-difference-is-seen", test_a_difference_is_seen);
	g_test_add_func("/replay/not-a-recording", test_not_a_recording);
	g_test_add_func("/replay/wrong-types", test_wrong_types);

	status = g_test_run();
	replay_remove_tree(home);

	return status;
}
