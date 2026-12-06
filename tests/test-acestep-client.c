/*
 * test-acestep-client.c - AiAcestepClient
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Hermetic: every request goes to the media-mock.h loopback SoupServer on
 * its own thread, here imitating acestep.cpp's ace-server -- POST /lm and
 * /synth answering {"id": "N"}, GET /job?id=N with a status, GET
 * /job?id=N&result=1 with a plan (JSON array) or the audio (multipart),
 * POST /job?id=N&cancel=1 and GET /props -- as flowtunes' fake server
 * (tests/flowtunes_tests.cpp) does.  The caption picks the job's fate:
 * FAIL fails, HOLD keeps running, CANCELLED is cancelled on the server,
 * NOHEADER answers its multipart result without a multipart Content-Type.
 * Under /locked an authenticating proxy echoes the refused Authorization
 * header back in its 401.  Nothing leaves the machine.
 */

#include <string.h>
#include <libsoup/soup.h>
#include <json-glib/json-glib.h>

#include "ai-glib.h"
#include "media-mock.h"

#define TEST_KEY "ace-key-SHOULD-NEVER-APPEAR-27182818"

#define BOUNDARY "ace-batch-boundary"

/*
 * Not a real MP3, but binary the way one is: NULs, high bytes, and a CRLF
 * followed by "--ace" that is not the full boundary, so a parser that
 * stops at the first "\r\n--" cuts the song short.
 */
static const guint8 MP3[] = {
	0xff, 0xfb, 0x90, 0x64, 'I', 'D', '3', 0x04, 0x00, '\r', '\n', '-', '-', 'a', 'c', 'e',
	0x00, '\r', '\n', '\r', '\n', 0x7f, 0x80, 0xfe, 0xff, '-', '-', 0x00, 0x01, 0x02
};

/* ---------------------------------------------------------------------- */
/* The fake ace-server                                                    */
/* ---------------------------------------------------------------------- */

/* The job a caption leads to, and its kind. */
static const gchar *
fake_job_for(
	const gchar *path,
	const gchar *body
){
	g_autoptr(JsonParser) parser = json_parser_new();
	const gchar *caption = "";

	if (json_parser_load_from_data(parser, body, -1, NULL) &&
	    JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser)))
	{
		JsonObject *object = json_node_get_object(json_parser_get_root(parser));

		if (json_object_has_member(object, "caption"))
		{
			caption = json_object_get_string_member(object, "caption");
		}
	}

	if (g_strcmp0(caption, "FAIL") == 0)
	{
		return "40";
	}
	if (g_strcmp0(caption, "HOLD") == 0)
	{
		return "50";
	}
	if (g_strcmp0(caption, "CANCELLED") == 0)
	{
		return "60";
	}
	if (g_strcmp0(caption, "NOHEADER") == 0)
	{
		return "30";
	}
	return (strcmp(path, "/lm") == 0) ? "10" : "20";
}

/* The multipart body ace-server answers a /synth result with. */
static void
fake_reply_audio(
	SoupServerMessage *msg,
	const gchar       *content_type
){
	static const gchar head[] = "--" BOUNDARY "\r\nContent-Type: audio/mpeg\r\n\r\n";
	static const gchar tail[] = "\r\n--" BOUNDARY "--\r\n";
	GByteArray *body = g_byte_array_new();

	g_byte_array_append(body, (const guint8 *)head, (guint)strlen(head));
	g_byte_array_append(body, MP3, (guint)sizeof MP3);
	g_byte_array_append(body, (const guint8 *)tail, (guint)strlen(tail));

	soup_server_message_set_status(msg, 200, NULL);
	soup_server_message_set_response(msg, content_type, SOUP_MEMORY_COPY,
	                                  (const char *)body->data, body->len);
	g_byte_array_unref(body);
}

static void
fake_route(
	SoupServerMessage *msg,
	const gchar       *method,
	const gchar       *path,
	const gchar       *body,
	guint              hit
){
	GUri *uri = soup_server_message_get_uri(msg);
	g_autoptr(GHashTable) query = NULL;
	const gchar *id;

	(void)hit;

	/* A proxy that quotes the header it refused. */
	if (g_str_has_prefix(path, "/locked"))
	{
		const gchar *auth = soup_message_headers_get_one(soup_server_message_get_request_headers(msg),
		                                                 "Authorization");
		g_autofree gchar *reply = g_strdup_printf("{\"error\":\"refused %s\"}",
		                                          (auth != NULL) ? auth : "nothing");

		media_mock_reply(msg, 401, reply);
		return;
	}

	if (strcmp(method, "GET") == 0 && strcmp(path, "/props") == 0)
	{
		media_mock_reply(msg, 200, "{\"models\":[\"acestep-v15-turbo\"],\"default\":{\"duration\":180}}");
		return;
	}

	if (strcmp(method, "POST") == 0 && (strcmp(path, "/lm") == 0 || strcmp(path, "/synth") == 0))
	{
		g_autofree gchar *reply = g_strdup_printf("{\"id\":\"%s\"}", fake_job_for(path, body));

		media_mock_reply(msg, 200, reply);
		return;
	}

	if (strcmp(path, "/job") != 0)
	{
		media_mock_reply(msg, 404, "{\"error\":\"not found\"}");
		return;
	}

	query = (g_uri_get_query(uri) != NULL)
	        ? g_uri_parse_params(g_uri_get_query(uri), -1, "&", G_URI_PARAMS_NONE, NULL)
	        : NULL;
	id = (query != NULL) ? g_hash_table_lookup(query, "id") : NULL;
	if (id == NULL)
	{
		media_mock_reply(msg, 400, "{\"error\":\"no id\"}");
		return;
	}

	if (strcmp(method, "POST") == 0 && g_hash_table_contains(query, "cancel"))
	{
		media_mock_reply(msg, 200, "{}");
		return;
	}

	if (!g_hash_table_contains(query, "result"))
	{
		if (strcmp(id, "40") == 0)
		{
			media_mock_reply(msg, 200, "{\"status\":\"failed\",\"error\":\"out of VRAM\"}");
		}
		else if (strcmp(id, "50") == 0)
		{
			media_mock_reply(msg, 200, "{\"status\":\"running\"}");
		}
		else if (strcmp(id, "60") == 0)
		{
			media_mock_reply(msg, 200, "{\"status\":\"cancelled\"}");
		}
		else
		{
			media_mock_reply(msg, 200, "{\"status\":\"done\"}");
		}
		return;
	}

	if (strcmp(id, "10") == 0)
	{
		media_mock_reply(msg, 200,
		                 "[{\"caption\":\"written out\",\"lyrics\":\"[Verse]\\nLa la la\","
		                 "\"bpm\":88,\"keyscale\":\"C minor\",\"duration\":180.0,"
		                 "\"audio_codes\":\"1,2,3\",\"mystery\":{\"x\":[1,2]}}]");
	}
	else if (strcmp(id, "30") == 0)
	{
		fake_reply_audio(msg, "application/octet-stream");
	}
	else
	{
		fake_reply_audio(msg, "multipart/mixed; boundary=" BOUNDARY);
	}
}

/* ---------------------------------------------------------------------- */
/* Driving the convenience calls                                          */
/* ---------------------------------------------------------------------- */

static AiMediaRequest *
run_compose(
	AiAcestepClient  *client,
	AiMediaRequest   *request,
	GCancellable     *cancellable,
	GError          **error
){
	g_autoptr(GAsyncResult) result = NULL;

	ai_acestep_client_compose_async(client, request, cancellable, media_store_result, &result);
	media_run_until(&result);
	return ai_acestep_client_compose_finish(client, result, error);
}

static GBytes *
run_render(
	AiAcestepClient  *client,
	AiMediaRequest   *request,
	GCancellable     *cancellable,
	gchar           **content_type,
	GError          **error
){
	g_autoptr(GAsyncResult) result = NULL;

	ai_acestep_client_render_async(client, request, cancellable, media_store_result, &result);
	media_run_until(&result);
	return ai_acestep_client_render_finish(client, result, content_type, error);
}

static gboolean
run_probe(
	AiAcestepClient  *client,
	GError          **error
){
	g_autoptr(GAsyncResult) result = NULL;

	ai_acestep_client_probe_async(client, NULL, media_store_result, &result);
	media_run_until(&result);
	return ai_acestep_client_probe_finish(client, result, error);
}

static AiAcestepClient *
mock_client(void)
{
	return ai_acestep_client_new_with_url(media_mock->base_url);
}

/* ---------------------------------------------------------------------- */
/* Tests                                                                  */
/* ---------------------------------------------------------------------- */

static void
test_defaults(void)
{
	g_autoptr(AiAcestepClient) client = ai_acestep_client_new();
	g_autoptr(AiAcestepClient) v1 = ai_acestep_client_new_with_url("http://gpu.local:9000/v1/");
	g_autoptr(AiAcestepClient) slash = ai_acestep_client_new_with_url("http://gpu.local:9000/ace/");
	g_autoptr(AiAcestepClient) null_url = ai_acestep_client_new_with_url(NULL);
	GParamSpec *pspec;

	g_assert_cmpstr(ai_acestep_client_get_base_url(client), ==, AI_ACESTEP_DEFAULT_BASE_URL);
	g_assert_cmpstr(ai_acestep_client_get_base_url(null_url), ==, "http://127.0.0.1:8080");
	g_assert_cmpstr(ai_acestep_client_get_base_url(v1), ==, "http://gpu.local:9000");
	g_assert_cmpstr(ai_acestep_client_get_base_url(slash), ==, "http://gpu.local:9000/ace");
	g_assert_cmpuint(ai_acestep_client_get_timeout_seconds(client), ==, 900);
	g_assert_false(ai_acestep_client_has_api_key(client));
	g_assert_true(ai_media_generator_can_cancel(AI_MEDIA_GENERATOR(client)));
	g_assert_true(ai_media_generator_can_estimate(AI_MEDIA_GENERATOR(client)));

	/* The key is settable as a property and cannot be read back. */
	g_object_set(client, "api-key", TEST_KEY, "timeout-seconds", 30u, NULL);
	g_assert_true(ai_acestep_client_has_api_key(client));
	g_assert_cmpuint(ai_acestep_client_get_timeout_seconds(client), ==, 30);
	pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(client), "api-key");
	g_assert_nonnull(pspec);
	g_assert_false(pspec->flags & G_PARAM_READABLE);
	ai_acestep_client_set_api_key(client, NULL);
	g_assert_false(ai_acestep_client_has_api_key(client));

	g_object_set(client, "base-url", "http://x:1/v1", NULL);
	g_assert_cmpstr(ai_acestep_client_get_base_url(client), ==, "http://x:1");
}

static void
test_compose(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "lofi beat, rainy night");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *auth = NULL;
	g_auto(GStrv) names = NULL;
	g_autofree gchar *plan_json = NULL;

	ai_media_request_set_param_string(request, "lyrics", "");
	ai_media_request_set_param_int(request, "duration", 180);
	ai_media_request_set_param_string(request, "vocal_language", "en");
	/* compose goes to /lm whatever the request says. */
	ai_media_request_set_param_string(request, "operation", "synth");

	plan = run_compose(client, request, NULL, &error);
	g_assert_no_error(error);
	g_assert_nonnull(plan);

	/* What went on the wire: the prompt as caption, no operation, no prompt. */
	sent = media_mock_body_object("POST /lm");
	g_assert_cmpstr(json_object_get_string_member(sent, "caption"), ==, "lofi beat, rainy night");
	g_assert_cmpstr(json_object_get_string_member(sent, "lyrics"), ==, "");
	g_assert_cmpint(json_object_get_int_member(sent, "duration"), ==, 180);
	g_assert_cmpstr(json_object_get_string_member(sent, "vocal_language"), ==, "en");
	g_assert_false(json_object_has_member(sent, "operation"));
	g_assert_false(json_object_has_member(sent, "prompt"));
	auth = media_mock_header("POST /lm", "authorization");
	g_assert_null(auth);

	/* The caller's request is untouched. */
	g_assert_cmpstr(ai_media_request_get_param_string(request, "operation"), ==, "synth");

	/* The plan, every field, unknown ones too. */
	g_assert_cmpint(ai_media_request_get_param_int(plan, "bpm", -1), ==, 88);
	g_assert_cmpint(ai_media_request_get_param_int(plan, "duration", -1), ==, 180);
	g_assert_cmpstr(ai_media_request_get_param_string(plan, "keyscale"), ==, "C minor");
	g_assert_cmpstr(ai_media_request_get_param_string(plan, "lyrics"), ==, "[Verse]\nLa la la");
	g_assert_cmpstr(ai_media_request_get_param_string(plan, "caption"), ==, "written out");
	g_assert_cmpstr(ai_media_request_get_param_string(plan, "audio_codes"), ==, "1,2,3");
	g_assert_cmpstr(ai_media_request_get_param_string(plan, "operation"), ==, "synth");
	g_assert_null(ai_media_request_get_prompt(plan));
	names = ai_media_request_dup_param_names(plan);
	g_assert_true(g_strv_contains((const gchar * const *)names, "mystery"));
	plan_json = ai_media_request_to_json(plan);
	g_assert_nonnull(strstr(plan_json, "\"mystery\":{\"x\":[1,2]}"));
}

static void
test_render(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "dub techno");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(GBytes) audio = NULL;
	g_autoptr(JsonObject) sent = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *content_type = NULL;
	JsonObject *mystery;

	plan = run_compose(client, request, NULL, &error);
	g_assert_no_error(error);

	audio = run_render(client, plan, NULL, &content_type, &error);
	g_assert_no_error(error);
	g_assert_nonnull(audio);
	g_assert_cmpmem(g_bytes_get_data(audio, NULL), g_bytes_get_size(audio), MP3, sizeof MP3);
	g_assert_cmpstr(content_type, ==, "audio/mpeg");

	/* The plan went back as it came, minus the operation. */
	sent = media_mock_body_object("POST /synth");
	g_assert_cmpstr(json_object_get_string_member(sent, "audio_codes"), ==, "1,2,3");
	g_assert_cmpstr(json_object_get_string_member(sent, "keyscale"), ==, "C minor");
	g_assert_cmpint(json_object_get_int_member(sent, "bpm"), ==, 88);
	g_assert_false(json_object_has_member(sent, "operation"));
	mystery = json_object_get_object_member(sent, "mystery");
	g_assert_nonnull(mystery);
	g_assert_cmpuint(json_array_get_length(json_object_get_array_member(mystery, "x")), ==, 2);
}

static void
test_render_boundary_from_body(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, NULL);
	g_autoptr(GBytes) audio = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *content_type = NULL;

	/* A plain caption and duration: an instrumental-only model's /synth. */
	ai_media_request_set_param_string(request, "caption", "NOHEADER");
	ai_media_request_set_param_int(request, "duration", 30);

	audio = run_render(client, request, NULL, &content_type, &error);
	g_assert_no_error(error);
	g_assert_cmpmem(g_bytes_get_data(audio, NULL), g_bytes_get_size(audio), MP3, sizeof MP3);
	g_assert_cmpstr(content_type, ==, "audio/mpeg");

	/* content_type is optional. */
	g_clear_pointer(&audio, g_bytes_unref);
	audio = run_render(client, request, NULL, NULL, &error);
	g_assert_no_error(error);
	g_assert_cmpuint(g_bytes_get_size(audio), ==, sizeof MP3);
}

static void
test_failed_jobs(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) failing = ai_media_request_new(NULL, "FAIL");
	g_autoptr(AiMediaRequest) stopped = ai_media_request_new(NULL, "CANCELLED");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(GBytes) audio = NULL;
	g_autoptr(GError) error = NULL;

	audio = run_render(client, failing, NULL, NULL, &error);
	g_assert_null(audio);
	g_assert_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR);
	g_assert_nonnull(strstr(error->message, "out of VRAM"));
	g_clear_error(&error);

	plan = run_compose(client, failing, NULL, &error);
	g_assert_null(plan);
	g_assert_error(error, AI_ERROR, AI_ERROR_SERVER_ERROR);
	g_clear_error(&error);

	audio = run_render(client, stopped, NULL, NULL, &error);
	g_assert_null(audio);
	g_assert_error(error, AI_ERROR, AI_ERROR_CANCELLED);
}

static gboolean
cancel_later_cb(gpointer user_data)
{
	g_cancellable_cancel(G_CANCELLABLE(user_data));
	return G_SOURCE_REMOVE;
}

static void
test_cancel(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "HOLD");
	g_autoptr(GCancellable) cancellable = g_cancellable_new();
	g_autoptr(GBytes) audio = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *query = NULL;
	guint before = media_mock_hits("POST /job");

	g_timeout_add(200, cancel_later_cb, cancellable);
	audio = run_render(client, request, cancellable, NULL, &error);
	g_assert_null(audio);
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	/* The job was cancelled on the server before the error came back. */
	g_assert_cmpuint(media_mock_hits("POST /job"), ==, before + 1);
	query = media_mock_query("POST /job");
	g_assert_nonnull(strstr(query, "id=50"));
	g_assert_nonnull(strstr(query, "cancel=1"));
	g_clear_error(&error);

	/* And through the interface. */
	g_assert_true(media_cancel(AI_MEDIA_GENERATOR(client), "synth:50", &error));
	g_assert_no_error(error);
	g_assert_cmpuint(media_mock_hits("POST /job"), ==, before + 2);
	g_assert_false(media_cancel(AI_MEDIA_GENERATOR(client), "synth:5 0", &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

static void
test_timeout_cancels(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "HOLD");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(GError) error = NULL;
	guint before = media_mock_hits("POST /job");

	/* A one-second deadline on a job that never finishes. */
	ai_acestep_client_set_timeout_seconds(client, 1);
	plan = run_compose(client, request, NULL, &error);
	g_assert_null(plan);
	g_assert_error(error, AI_ERROR, AI_ERROR_TIMEOUT);
	g_assert_cmpuint(media_mock_hits("POST /job"), ==, before + 1);
}

static void
test_interface(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	AiMediaGenerator *generator = AI_MEDIA_GENERATOR(client);
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "ambient");
	g_autoptr(AiMediaRequest) bad = ai_media_request_new(NULL, "x");
	g_autoptr(AiMediaJob) job = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *job_id = NULL;
	g_autofree gchar *expected = NULL;
	g_autofree gchar *outside = NULL;
	g_autofree gchar *dotted = NULL;
	g_autofree gchar *encoded = NULL;
	g_autofree gchar *prefix = g_strdup_printf("%s/ace", media_mock->base_url);
	g_autoptr(AiAcestepClient) prefixed = ai_acestep_client_new_with_url(prefix);
	const gchar * const *urls;

	ai_media_request_set_param_string(request, "operation", "lm");
	job_id = media_submit(generator, request, &error);
	g_assert_no_error(error);
	g_assert_cmpstr(job_id, ==, "lm:10");

	job = media_poll(generator, job_id, &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_DONE);
	g_assert_cmpstr(ai_media_job_get_provider_status(job), ==, "done");
	g_assert_cmpint(ai_media_job_get_cost_micro_usd(job), ==, 0);
	expected = g_strdup_printf("%s/job?id=10&result=1", media_mock->base_url);
	g_assert_cmpstr(ai_media_job_get_result_url(job, AI_ACESTEP_RESULT_PLAN), ==, expected);
	g_assert_null(ai_media_job_get_result_url(job, AI_ACESTEP_RESULT_AUDIO));
	g_assert_cmpuint(ai_media_job_get_n_result_urls(job), ==, 1);
	urls = ai_media_job_get_result_urls(job);
	g_assert_cmpstr(urls[0], ==, expected);

	/* The plan downloads as the JSON it is. */
	bytes = media_download(generator, expected, &error);
	g_assert_no_error(error);
	g_assert_cmpint(((const gchar *)g_bytes_get_data(bytes, NULL))[0], ==, '[');
	g_clear_pointer(&bytes, g_bytes_unref);

	/* A running job, and an id that is not one. */
	g_clear_object(&job);
	job = media_poll(generator, "synth:50", &error);
	g_assert_no_error(error);
	g_assert_cmpint(ai_media_job_get_state(job), ==, AI_MEDIA_JOB_STATE_RUNNING);
	g_clear_object(&job);
	job = media_poll(generator, "50", &error);
	g_assert_null(job);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	job = media_poll(generator, "render:50", &error);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* Downloads only under the base URL. */
	outside = g_strdup("http://127.0.0.1:1/job?id=10&result=1");
	/* Out of a path prefix: GUri drops the dot segments, leaving /job. */
	dotted = g_strdup_printf("%s/ace/../job?id=10&result=1", media_mock->base_url);
	encoded = g_strdup_printf("%s/ace/%%2e%%2e/job?id=10&result=1", media_mock->base_url);
	bytes = media_download(generator, outside, &error);
	g_assert_null(bytes);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	bytes = media_download(AI_MEDIA_GENERATOR(prefixed), dotted, &error);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	bytes = media_download(AI_MEDIA_GENERATOR(prefixed), encoded, &error);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);
	bytes = media_download(generator, "file:///etc/passwd", &error);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
	g_clear_error(&error);

	/* An unknown operation is refused before anything is sent. */
	ai_media_request_set_param_string(bad, "operation", "remix");
	g_clear_pointer(&job_id, g_free);
	job_id = media_submit(generator, bad, &error);
	g_assert_null(job_id);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST);
}

static void
test_estimate(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "x");
	g_autoptr(GAsyncResult) result = NULL;
	g_autoptr(GError) error = NULL;
	gint64 micro_usd = -1;

	ai_media_generator_estimate_async(AI_MEDIA_GENERATOR(client), request, NULL,
	                                  media_store_result, &result);
	media_run_until(&result);
	g_assert_true(ai_media_generator_estimate_finish(AI_MEDIA_GENERATOR(client), result,
	                                                 &micro_usd, &error));
	g_assert_no_error(error);
	g_assert_cmpint(micro_usd, ==, 0);
}

static void
test_probe(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(GError) error = NULL;
	guint before = media_mock_hits("GET /props");

	g_assert_true(run_probe(client, &error));
	g_assert_no_error(error);
	g_assert_cmpuint(media_mock_hits("GET /props"), ==, before + 1);
}

static void
test_unreachable(void)
{
	g_autoptr(AiAcestepClient) client = ai_acestep_client_new_with_url("http://127.0.0.1:1");
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "x");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_false(run_probe(client, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_NETWORK_ERROR);
	g_assert_nonnull(strstr(error->message, "http://127.0.0.1:1"));
	g_clear_error(&error);

	plan = run_compose(client, request, NULL, &error);
	g_assert_null(plan);
	g_assert_error(error, AI_ERROR, AI_ERROR_NETWORK_ERROR);
	g_assert_nonnull(strstr(error->message, "http://127.0.0.1:1"));
}

static void
test_api_key(void)
{
	g_autoptr(AiAcestepClient) client = mock_client();
	g_autoptr(AiAcestepClient) locked = NULL;
	g_autoptr(AiMediaRequest) request = ai_media_request_new(NULL, "x");
	g_autoptr(AiMediaRequest) plan = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *auth = NULL;
	g_autofree gchar *locked_url = NULL;

	/* Sent as a bearer token on every request to the base URL. */
	ai_acestep_client_set_api_key(client, TEST_KEY);
	g_assert_true(run_probe(client, &error));
	g_assert_no_error(error);
	auth = media_mock_header("GET /props", "authorization");
	g_assert_cmpstr(auth, ==, "Bearer " TEST_KEY);
	g_clear_pointer(&auth, g_free);

	plan = run_compose(client, request, NULL, &error);
	g_assert_no_error(error);
	auth = media_mock_header("GET /job", "authorization");
	g_assert_cmpstr(auth, ==, "Bearer " TEST_KEY);

	/* A proxy echoes it back in a 401; the error never repeats it. */
	locked_url = g_strdup_printf("%s/locked", media_mock->base_url);
	locked = ai_acestep_client_new_with_url(locked_url);
	g_object_set(locked, "api-key", TEST_KEY, NULL);
	g_assert_false(run_probe(locked, &error));
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	g_assert_null(strstr(error->message, TEST_KEY));
	g_assert_nonnull(strstr(error->message, "[REDACTED]"));
	g_clear_error(&error);

	g_clear_object(&plan);
	plan = run_compose(locked, request, NULL, &error);
	g_assert_null(plan);
	g_assert_error(error, AI_ERROR, AI_ERROR_INVALID_API_KEY);
	g_assert_null(strstr(error->message, TEST_KEY));

	/* A key with a line break is refused, and the old one cleared. */
	g_test_expect_message(NULL, G_LOG_LEVEL_MESSAGE, "*line break*");
	ai_acestep_client_set_api_key(client, "a\r\nX-Evil: 1");
	g_test_assert_expected_messages();
	g_assert_false(ai_acestep_client_has_api_key(client));
}

/* Runs last: nothing the process logged holds the key. */
static void
test_logs_clean(void)
{
	g_assert_cmpuint(media_log_length(), >, 0);
	g_assert_false(media_log_contains(TEST_KEY));
}

int
main(
	int    argc,
	char **argv
){
	int status;

	media_log_capture_begin();
	g_test_init(&argc, &argv, NULL);
	media_log_capture_handler();
	media_mock_start(fake_route);

	g_test_add_func("/acestep/defaults", test_defaults);
	g_test_add_func("/acestep/compose", test_compose);
	g_test_add_func("/acestep/render", test_render);
	g_test_add_func("/acestep/render-boundary-from-body", test_render_boundary_from_body);
	g_test_add_func("/acestep/failed-jobs", test_failed_jobs);
	g_test_add_func("/acestep/cancel", test_cancel);
	g_test_add_func("/acestep/timeout-cancels", test_timeout_cancels);
	g_test_add_func("/acestep/interface", test_interface);
	g_test_add_func("/acestep/estimate", test_estimate);
	g_test_add_func("/acestep/probe", test_probe);
	g_test_add_func("/acestep/unreachable", test_unreachable);
	g_test_add_func("/acestep/api-key", test_api_key);
	g_test_add_func("/acestep/logs-clean", test_logs_clean);

	status = g_test_run();

	media_mock_stop();
	return status;
}
