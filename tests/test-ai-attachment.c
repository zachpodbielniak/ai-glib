/*
 * test-ai-attachment.c - Files and pastes that go with a message
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>
#include <sys/stat.h>
#include <utime.h>

#include <glib/gstdio.h>

#include <ai-glib.h>

#include "test-server.h"

static gchar *sandbox;

static const gchar PNG[] = "\211PNG\r\n\032\n0000IHDR";
static const gchar PDF[] = "%PDF-1.7\n\0\1\2";

static gchar *
put_file(const gchar *name, gconstpointer data, gssize size)
{
	gchar *path = g_build_filename(sandbox, name, NULL);

	g_assert_true(g_file_set_contents(path, data, size, NULL));
	return path;
}

static AiAttachment *
from_data(gconstpointer data, gsize size, const gchar *name)
{
	g_autoptr(GBytes) bytes = g_bytes_new(data, size);

	return ai_attachment_new_from_bytes(bytes, name);
}

static void
test_sniff(void)
{
	static const struct
	{
		const gchar      *data;
		gsize             size;
		const gchar      *name;
		AiAttachmentKind  kind;
		const gchar      *type;
		const gchar      *called;
	} CASES[] = {
		{ PNG, sizeof(PNG) - 1, NULL, AI_ATTACHMENT_IMAGE, "image/png", "image.png" },
		{ PNG, sizeof(PNG) - 1, "notes.txt", AI_ATTACHMENT_IMAGE, "image/png", "notes.txt" },
		{ "GIF89a..", 8, NULL, AI_ATTACHMENT_IMAGE, "image/gif", "image.gif" },
		{ PDF, sizeof(PDF) - 1, "/a/b/report.pdf", AI_ATTACHMENT_PDF, "application/pdf", "report.pdf" },
		{ "<html></html>", 13, "fake.png", AI_ATTACHMENT_TEXT, "text/", "fake.png" },
		{ "int x;\n", 7, "x.zzz", AI_ATTACHMENT_TEXT, "text/plain", "x.zzz" },
		{ "", 0, "empty", AI_ATTACHMENT_TEXT, "text/plain", "empty" },
		{ "\0\1\2\3\377", 5, "data.bin", AI_ATTACHMENT_OTHER, "application/", "data.bin" },
		{ "\377\376a\0", 4, "utf16.txt", AI_ATTACHMENT_OTHER, "application/octet-stream", "utf16.txt" },
		{ "x", 1, "../..", AI_ATTACHMENT_TEXT, "text/plain", "attachment" },
		{ "x", 1, "a\nb\x01.txt", AI_ATTACHMENT_TEXT, "text/plain", "a_b_.txt" }
	};
	g_autofree gchar *endless = g_strnfill(400, 'n');
	g_autofree gchar *endless_c = g_strconcat(endless, ".c", NULL);
	g_autoptr(AiAttachment) named = from_data("x", 1, endless_c);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(CASES); i++)
	{
		g_autoptr(AiAttachment) attachment = from_data(CASES[i].data, CASES[i].size, CASES[i].name);

		g_assert_cmpint(ai_attachment_get_kind(attachment), ==, CASES[i].kind);
		if (!g_str_has_prefix(ai_attachment_get_media_type(attachment), CASES[i].type))
			g_error("case %u: %s", i, ai_attachment_get_media_type(attachment));
		g_assert_cmpstr(ai_attachment_get_name(attachment), ==, CASES[i].called);
		g_assert_cmpuint(ai_attachment_get_size(attachment), ==, CASES[i].size);
		g_assert_null(ai_attachment_get_path(attachment));
	}
	g_assert_cmpuint(strlen(ai_attachment_get_name(named)), <=, 120);
	g_assert_true(g_str_has_suffix(ai_attachment_get_name(named), "n.c"));
}

static void
on_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiAttachment **out = user_data;

	(void)source;
	*out = ai_attachment_load_finish(result, NULL);
}

static void
test_load(void)
{
	g_autofree gchar *path = put_file("notes.md", "# hi\n", -1);
	g_autofree gchar *pipe = g_build_filename(sandbox, "pipe", NULL);
	g_autoptr(AiAttachment) attachment = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;

	ai_attachment_load_async(path, NULL, on_loaded, &attachment);
	while (attachment == NULL)
		g_main_context_iteration(NULL, TRUE);
	g_assert_cmpstr(ai_attachment_get_path(attachment), ==, path);
	g_assert_cmpint(ai_attachment_get_kind(attachment), ==, AI_ATTACHMENT_TEXT);
	text = ai_attachment_dup_description(attachment);
	g_assert_true(g_str_has_prefix(text, "notes.md, 5"));

	g_assert_null(ai_attachment_load(sandbox, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_IS_DIRECTORY);
	g_clear_error(&error);
	g_assert_null(ai_attachment_load("/nonexistent/file", &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND);
	g_clear_error(&error);
	/* Nobody writes to it, and this does not wait for somebody to. */
	g_assert_cmpint(mkfifo(pipe, 0600), ==, 0);
	g_assert_null(ai_attachment_load(pipe, &error));
	g_assert_error(error, G_IO_ERROR, G_IO_ERROR_NOT_REGULAR_FILE);
	g_unlink(pipe);
}

/* A file nobody should read into memory can still be pointed at. */
static void
test_large(void)
{
	g_autofree gchar *path = put_file("huge.log", "line\n", -1);
	g_autoptr(AiAttachment) attachment = NULL;
	g_autoptr(AiAttachmentStore) store = ai_attachment_store_new(NULL);
	g_autoptr(AiClaudeClient) claude = ai_claude_client_new();
	g_autofree gchar *saved = NULL;
	g_autoptr(GError) error = NULL;

	g_assert_cmpint(truncate(path, (off_t)60 * 1024 * 1024), ==, 0);
	attachment = ai_attachment_load(path, &error);
	g_assert_no_error(error);
	g_assert_null(ai_attachment_get_bytes(attachment));
	g_assert_cmpuint(ai_attachment_get_size(attachment), ==, 60 * 1024 * 1024);
	g_assert_cmpint(ai_attachment_choose(attachment, AI_PROVIDER(claude)), ==, AI_ATTACHMENT_AS_FILE);
	g_assert_null(ai_attachment_to_content(attachment, AI_ATTACHMENT_AS_TEXT));
	saved = ai_attachment_store_save(store, attachment, NULL, &error);
	g_assert_cmpstr(saved, ==, path);
	g_unlink(path);
}

static void
test_choose(void)
{
	g_autoptr(AiProvider) claude = AI_PROVIDER(ai_claude_client_new());
	g_autoptr(AiProvider) openai = AI_PROVIDER(ai_openai_client_new());
	g_autoptr(AiProvider) grok_build = AI_PROVIDER(ai_grok_build_client_new());
	g_autoptr(AiProvider) claude_code = AI_PROVIDER(ai_claude_code_client_new());
	g_autoptr(AiAttachment) image = from_data(PNG, sizeof(PNG) - 1, NULL);
	g_autoptr(AiAttachment) pdf = from_data(PDF, sizeof(PDF) - 1, "a.pdf");
	g_autoptr(AiAttachment) other = from_data("\0\1", 2, "a.bin");
	g_autoptr(AiAttachment) text = ai_attachment_new_from_text("words", NULL);
	g_autofree gchar *much = g_strnfill(300 * 1024, 'x');
	g_autoptr(AiAttachment) long_text = ai_attachment_new_from_text(much, NULL);

	g_assert_cmpstr(ai_attachment_get_name(text), ==, "pasted text.txt");
	g_assert_cmpint(ai_attachment_choose(image, claude), ==, AI_ATTACHMENT_AS_IMAGE);
	g_assert_cmpint(ai_attachment_choose(image, openai), ==, AI_ATTACHMENT_AS_IMAGE);
	g_assert_cmpint(ai_attachment_choose(image, claude_code), ==,
		ai_cli_client_takes_images(AI_CLI_CLIENT(claude_code)) ? AI_ATTACHMENT_AS_IMAGE : AI_ATTACHMENT_AS_FILE);
	g_assert_cmpint(ai_attachment_choose(pdf, claude), ==, AI_ATTACHMENT_AS_DOCUMENT);
	g_assert_cmpint(ai_attachment_choose(pdf, claude_code), ==, AI_ATTACHMENT_AS_FILE);
	g_assert_cmpint(ai_attachment_choose(text, claude), ==, AI_ATTACHMENT_AS_DOCUMENT);
	g_assert_cmpint(ai_attachment_choose(text, grok_build), ==, AI_ATTACHMENT_AS_FILE);
	g_assert_cmpint(ai_attachment_choose(long_text, claude), ==, AI_ATTACHMENT_AS_FILE);
	g_assert_cmpint(ai_attachment_choose(other, claude), ==, AI_ATTACHMENT_AS_FILE);
	g_assert_cmpint(ai_attachment_choose(pdf, openai), ==, AI_ATTACHMENT_AS_DOCUMENT);
	/* Never a document to somebody who would lose it. */
	g_assert_cmpint(ai_attachment_choose(text, openai), !=, AI_ATTACHMENT_AS_FILE);
}

static gchar *
to_string(JsonNode *node)
{
	gchar *text = json_to_string(node, FALSE);

	json_node_unref(node);
	return text;
}

static void
test_document_shapes(void)
{
	g_autoptr(GBytes) pdf_bytes = g_bytes_new_static("%PDF", 4);
	g_autoptr(GBytes) text_bytes = g_bytes_new_static("a \"b\"", 5);
	g_autoptr(AiDocumentContent) pdf = ai_document_content_new(pdf_bytes, "application/pdf", "r.pdf");
	g_autoptr(AiDocumentContent) text = ai_document_content_new(text_bytes, "text/x-csrc", "<x>.c");
	g_autoptr(AiDocumentContent) odd = ai_document_content_new(pdf_bytes, "application/pdf", NULL);
	g_autofree gchar *claude_pdf = to_string(ai_content_block_to_json(AI_CONTENT_BLOCK(pdf)));
	g_autofree gchar *claude_text = to_string(ai_content_block_to_json(AI_CONTENT_BLOCK(text)));
	g_autofree gchar *openai_pdf = to_string(ai_document_content_to_openai_part(pdf));
	g_autofree gchar *openai_odd = to_string(ai_document_content_to_openai_part(odd));
	g_autofree gchar *openai_text = to_string(ai_document_content_to_openai_part(text));
	g_autofree gchar *gemini_pdf = to_string(ai_document_content_to_gemini_part(pdf));
	g_autofree gchar *gemini_text = to_string(ai_document_content_to_gemini_part(text));

	g_assert_cmpstr(claude_pdf, ==, "{\"type\":\"document\",\"source\":{\"type\":\"base64\",\"media_type\":\"application/pdf\","
		"\"data\":\"JVBERg==\"},\"title\":\"r.pdf\"}");
	g_assert_cmpstr(claude_text, ==, "{\"type\":\"document\",\"source\":{\"type\":\"text\",\"media_type\":\"text/plain\","
		"\"data\":\"a \\\"b\\\"\"},\"title\":\"<x>.c\"}");
	g_assert_cmpstr(openai_pdf, ==, "{\"type\":\"file\",\"file\":{\"filename\":\"r.pdf\","
		"\"file_data\":\"data:application/pdf;base64,JVBERg==\"}}");
	g_assert_nonnull(strstr(openai_odd, "\"filename\":\"document.pdf\""));
	g_assert_cmpstr(openai_text, ==, "{\"type\":\"text\",\"text\":\"<document name=\\\"&lt;x&gt;.c\\\">\\na \\\"b\\\"\\n</document>\"}");
	g_assert_cmpstr(gemini_pdf, ==, "{\"inlineData\":{\"mimeType\":\"application/pdf\",\"data\":\"JVBERg==\"}}");
	g_assert_true(g_str_has_prefix(gemini_text, "{\"text\":\"<document"));
}

static void
on_chat(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiResponse) response = ai_provider_chat_finish(AI_PROVIDER(source), result, NULL);

	g_assert_nonnull(response);
	*(gboolean *)user_data = TRUE;
}

/* The bytes that go to Claude, off a real socket. */
static void
test_document_sent(void)
{
	TServer *server = tserver_new();
	g_autoptr(AiConfig) config = ai_config_new();
	g_autoptr(AiClaudeClient) client = NULL;
	g_autoptr(AiMessage) message = ai_message_new_user("Read it.");
	g_autoptr(AiAttachment) pdf = from_data(PDF, sizeof(PDF) - 1, "a.pdf");
	AiContentBlock *block = NULL;
	g_autoptr(JsonParser) parser = NULL;
	JsonObject *root;
	JsonArray *content;
	JsonObject *part;
	GList *messages;
	gboolean done = FALSE;

	tserver_set_response(server, 200, "{\"id\":\"m\",\"type\":\"message\",\"role\":\"assistant\",\"model\":\"x\","
		"\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"stop_reason\":\"end_turn\"}");
	ai_config_set_api_key(config, AI_PROVIDER_CLAUDE, "test");
	ai_config_set_base_url(config, AI_PROVIDER_CLAUDE, server->base_url);
	client = ai_claude_client_new_with_config(config);
	block = ai_attachment_to_content(pdf, ai_attachment_choose(pdf, AI_PROVIDER(client)));
	g_assert_true(AI_IS_DOCUMENT_CONTENT(block));
	ai_message_add_content_block(message, block);
	messages = g_list_append(NULL, message);
	ai_provider_chat_async(AI_PROVIDER(client), messages, NULL, 64, NULL, NULL, on_chat, &done);
	while (!done)
		g_main_context_iteration(NULL, TRUE);
	root = tserver_last_json(server, &parser);
	content = json_object_get_array_member(json_array_get_object_element(json_object_get_array_member(root, "messages"), 0), "content");
	part = json_array_get_object_element(content, json_array_get_length(content) - 1);
	g_assert_cmpstr(json_object_get_string_member(part, "type"), ==, "document");
	g_assert_cmpstr(json_object_get_string_member(json_object_get_object_member(part, "source"), "media_type"), ==, "application/pdf");
	g_list_free(messages);
	tserver_free(server);
}

/* ================================================================
 * Copies
 * ================================================================ */

typedef struct
{
	GMainLoop *loop;
	GList     *blocks;
	gchar     *text;
	GError    *error;
} Prepared;

static void
on_prepared(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Prepared *prepared = user_data;

	ai_attachment_store_prepare_finish(AI_ATTACHMENT_STORE(source), result, &prepared->blocks, &prepared->text, &prepared->error);
	g_main_loop_quit(prepared->loop);
}

static void
prepare(AiAttachmentStore *store, GList *list, AiProvider *provider, const gchar *folder, Prepared *prepared)
{
	memset(prepared, 0, sizeof(*prepared));
	prepared->loop = g_main_loop_new(NULL, FALSE);
	ai_attachment_store_prepare_async(store, list, provider, folder, NULL, on_prepared, prepared);
	g_main_loop_run(prepared->loop);
	g_main_loop_unref(prepared->loop);
}

static void
prepared_clear(Prepared *prepared)
{
	g_list_free_full(prepared->blocks, g_object_unref);
	g_free(prepared->text);
	g_clear_error(&prepared->error);
}

static void
test_prepare(void)
{
	g_autoptr(AiAttachmentStore) store = ai_attachment_store_new(NULL);
	g_autoptr(AiProvider) claude = AI_PROVIDER(ai_claude_client_new());
	g_autoptr(AiProvider) cli = AI_PROVIDER(ai_grok_build_client_new());
	g_autofree gchar *path = put_file("in place.txt", "original\n", -1);
	g_autoptr(AiAttachment) present = ai_attachment_load(path, NULL);
	g_autoptr(AiAttachment) text = ai_attachment_new_from_text("pasted", NULL);
	g_autoptr(AiAttachment) other = from_data("\0\1\2", 3, "a b.bin");
	g_autoptr(GList) list = NULL;
	g_auto(GStrv) lines = NULL;
	g_autofree gchar *content = NULL;
	Prepared prepared;
	struct stat info;
	const gchar *copy;

	list = g_list_append(list, present);
	list = g_list_append(list, text);
	list = g_list_append(list, other);
	g_assert_true(g_str_has_prefix(ai_attachment_store_get_directory(store), sandbox));

	prepare(store, list, claude, sandbox, &prepared);
	g_assert_no_error(prepared.error);
	g_assert_cmpuint(g_list_length(prepared.blocks), ==, 2);
	g_assert_true(g_str_has_prefix(prepared.text, "Attached file \"a b.bin\" (application/"));
	prepared_clear(&prepared);

	prepare(store, list, cli, sandbox, &prepared);
	g_assert_no_error(prepared.error);
	g_assert_null(prepared.blocks);
	lines = g_strsplit(prepared.text, "\n", -1);
	g_assert_cmpuint(g_strv_length(lines), ==, 3);
	/* The file in the working folder is the file; the paste is a copy. */
	g_assert_true(g_str_has_suffix(lines[0], path));
	copy = strstr(lines[1], ": ") + 2;
	g_assert_true(g_str_has_prefix(copy, ai_attachment_store_get_directory(store)));
	g_assert_true(g_str_has_suffix(copy, "/pasted text.txt"));
	g_assert_true(g_file_get_contents(copy, &content, NULL, NULL));
	g_assert_cmpstr(content, ==, "pasted");
	g_assert_cmpint(stat(copy, &info), ==, 0);
	g_assert_cmpint(info.st_mode & 0777, ==, 0600);
	prepared_clear(&prepared);

	/* From elsewhere it is copied, and the original is as it was. */
	prepare(store, list, cli, "/usr", &prepared);
	g_assert_null(strstr(prepared.text, path));
	g_free(content);
	content = NULL;
	g_assert_true(g_file_get_contents(path, &content, NULL, NULL));
	g_assert_cmpstr(content, ==, "original\n");
	prepared_clear(&prepared);
}

static void
test_prepare_fails(void)
{
	g_autofree gchar *blocked = put_file("a-file", "x", 1);
	g_autofree gchar *inside = g_build_filename(blocked, "store", NULL);
	g_autoptr(AiAttachmentStore) store = ai_attachment_store_new(inside);
	g_autoptr(AiProvider) cli = AI_PROVIDER(ai_grok_build_client_new());
	g_autoptr(AiAttachment) text = ai_attachment_new_from_text("pasted", NULL);
	g_autoptr(GList) list = g_list_append(NULL, text);
	Prepared prepared;

	prepare(store, list, cli, NULL, &prepared);
	g_assert_nonnull(prepared.error);
	g_assert_null(prepared.text);
	prepared_clear(&prepared);
}

static gchar *
aged_copy(AiAttachmentStore *store, guint hours)
{
	g_autofree gchar *data = g_strnfill(1000, 'x');
	g_autoptr(AiAttachment) text = ai_attachment_new_from_text(data, NULL);
	g_autofree gchar *path = ai_attachment_store_save(store, text, NULL, NULL);
	gchar *folder = g_path_get_dirname(path);
	struct utimbuf then;

	then.actime = then.modtime = time(NULL) - (time_t)hours * 3600;
	g_assert_cmpint(utime(folder, &then), ==, 0);
	return folder;
}

static void
test_clean(void)
{
	g_autofree gchar *directory = g_build_filename(sandbox, "copies", NULL);
	g_autoptr(AiAttachmentStore) store = ai_attachment_store_new(directory);
	g_autofree gchar *now = aged_copy(store, 0);
	g_autofree gchar *day = aged_copy(store, 24);
	g_autofree gchar *two = aged_copy(store, 48);
	g_autofree gchar *old = aged_copy(store, 24 * 30);
	g_autofree gchar *theirs = g_build_filename(directory, "something-else", NULL);

	g_assert_cmpint(g_mkdir(theirs, 0700), ==, 0);
	g_assert_cmpuint(ai_attachment_store_clean(store, 0, 0), ==, 1);
	g_assert_false(g_file_test(old, G_FILE_TEST_EXISTS));
	/* Room for two. */
	g_assert_cmpuint(ai_attachment_store_clean(store, 7, 2500), ==, 1);
	g_assert_false(g_file_test(two, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(day, G_FILE_TEST_EXISTS));
	/* Today's stays however little room there is. */
	g_assert_cmpuint(ai_attachment_store_clean(store, 7, 1), ==, 1);
	g_assert_true(g_file_test(now, G_FILE_TEST_EXISTS));
	g_assert_true(g_file_test(theirs, G_FILE_TEST_EXISTS));
}

static void
remove_tree(const gchar *path)
{
	g_autoptr(GDir) dir = g_dir_open(path, 0, NULL);
	const gchar *name;

	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *child = g_build_filename(path, name, NULL);

		remove_tree(child);
	}
	g_remove(path);
}

int
main(int argc, char **argv)
{
	g_autofree gchar *state = NULL;
	gint status;

	g_test_init(&argc, &argv, NULL);
	sandbox = g_dir_make_tmp("ai-attach-XXXXXX", NULL);
	g_assert_nonnull(sandbox);
	state = g_build_filename(sandbox, "state", NULL);
	g_setenv("HOME", sandbox, TRUE);
	g_setenv("XDG_STATE_HOME", state, TRUE);
	g_setenv("XDG_CONFIG_HOME", state, TRUE);
	g_unsetenv("ANTHROPIC_API_KEY");
	g_unsetenv("CLAUDE_API_KEY");
	g_unsetenv("OPENAI_API_KEY");
	g_test_add_func("/ai-glib/attachment/sniff", test_sniff);
	g_test_add_func("/ai-glib/attachment/load", test_load);
	g_test_add_func("/ai-glib/attachment/large", test_large);
	g_test_add_func("/ai-glib/attachment/choose", test_choose);
	g_test_add_func("/ai-glib/attachment/document-shapes", test_document_shapes);
	g_test_add_func("/ai-glib/attachment/document-sent", test_document_sent);
	g_test_add_func("/ai-glib/attachment/prepare", test_prepare);
	g_test_add_func("/ai-glib/attachment/prepare-fails", test_prepare_fails);
	g_test_add_func("/ai-glib/attachment/clean", test_clean);
	status = g_test_run();
	remove_tree(sandbox);
	g_free(sandbox);
	return status;
}
