/*
 * test-media-request.c - Reading AiMediaRequest parameters back
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * ai_media_request_get_param_string(), _get_param_int() and
 * _dup_param_names(): what a caller needs to read a plan a service
 * returned (AiAcestepClient's compose) without going through JSON text.
 */

#include <string.h>
#include <json-glib/json-glib.h>

#include "ai-glib.h"

static void
test_param_string(void)
{
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "a prompt");

	ai_media_request_set_param_string(request, "keyscale", "C minor");
	ai_media_request_set_param_string(request, "empty", "");
	ai_media_request_set_param_int(request, "bpm", 88);
	ai_media_request_set_param_boolean(request, "flag", TRUE);

	g_assert_cmpstr(ai_media_request_get_param_string(request, "keyscale"), ==, "C minor");
	g_assert_cmpstr(ai_media_request_get_param_string(request, "empty"), ==, "");
	/* Not a string, absent, or the prompt (which is not a parameter). */
	g_assert_null(ai_media_request_get_param_string(request, "bpm"));
	g_assert_null(ai_media_request_get_param_string(request, "flag"));
	g_assert_null(ai_media_request_get_param_string(request, "missing"));
	g_assert_null(ai_media_request_get_param_string(request, "prompt"));
}

static void
test_param_int(void)
{
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, NULL);
	g_autoptr(JsonNode) null_node = json_node_new(JSON_NODE_NULL);
	g_autoptr(JsonNode) array = NULL;
	g_autoptr(JsonParser) parser = json_parser_new();

	ai_media_request_set_param_int(request, "bpm", 88);
	ai_media_request_set_param_int(request, "big", G_GINT64_CONSTANT(9007199254740993));
	ai_media_request_set_param_int(request, "negative", -4);
	ai_media_request_set_param_double(request, "duration", 180.0);
	ai_media_request_set_param_double(request, "fraction", 92.5);
	ai_media_request_set_param_double(request, "huge", 1e30);
	ai_media_request_set_param_string(request, "text", "120");
	ai_media_request_set_param_boolean(request, "flag", TRUE);
	ai_media_request_set_param_json(request, "nothing", null_node);
	g_assert_true(json_parser_load_from_data(parser, "[1,2]", -1, NULL));
	ai_media_request_set_param_json(request, "list", json_parser_get_root(parser));

	g_assert_cmpint(ai_media_request_get_param_int(request, "bpm", -1), ==, 88);
	g_assert_cmpint(ai_media_request_get_param_int(request, "big", -1), ==,
	                G_GINT64_CONSTANT(9007199254740993));
	g_assert_cmpint(ai_media_request_get_param_int(request, "negative", 0), ==, -4);
	/* An integral double is an integer; a fraction or out of range is not. */
	g_assert_cmpint(ai_media_request_get_param_int(request, "duration", -1), ==, 180);
	g_assert_cmpint(ai_media_request_get_param_int(request, "fraction", -1), ==, -1);
	g_assert_cmpint(ai_media_request_get_param_int(request, "huge", -1), ==, -1);
	/* Other types and absence give the default. */
	g_assert_cmpint(ai_media_request_get_param_int(request, "text", -1), ==, -1);
	g_assert_cmpint(ai_media_request_get_param_int(request, "flag", -1), ==, -1);
	g_assert_cmpint(ai_media_request_get_param_int(request, "nothing", 7), ==, 7);
	g_assert_cmpint(ai_media_request_get_param_int(request, "list", 7), ==, 7);
	g_assert_cmpint(ai_media_request_get_param_int(request, "missing", 42), ==, 42);
}

static void
test_param_names(void)
{
	g_autoptr(AiMediaRequest) request = ai_media_request_new("model", "prompt");
	g_auto(GStrv) empty = NULL;
	g_auto(GStrv) names = NULL;

	empty = ai_media_request_dup_param_names(request);
	g_assert_nonnull(empty);
	g_assert_null(empty[0]);

	ai_media_request_set_param_string(request, "caption", "c");
	ai_media_request_set_param_int(request, "bpm", 1);
	ai_media_request_set_param_string(request, "lyrics", "l");
	ai_media_request_remove_param(request, "bpm");

	names = ai_media_request_dup_param_names(request);
	g_assert_cmpuint(g_strv_length(names), ==, 2);
	g_assert_cmpstr(names[0], ==, "caption");
	g_assert_cmpstr(names[1], ==, "lyrics");
	g_assert_null(names[2]);
}

int
main(
	int    argc,
	char **argv
){
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/media-request/param-string", test_param_string);
	g_test_add_func("/media-request/param-int", test_param_int);
	g_test_add_func("/media-request/param-names", test_param_names);

	return g_test_run();
}
