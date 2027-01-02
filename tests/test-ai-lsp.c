/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include <ai-glib.h>

#include "view/ai-lsp.h"
#include <glib/gstdio.h>
#include <signal.h>
#include <string.h>
#include <unistd.h>

static const gchar *STUB =
	"#!/usr/bin/env python3\n"
	"import json, sys\n"
	"def read_msg():\n"
	"    headers = {}\n"
	"    while True:\n"
	"        line = sys.stdin.buffer.readline()\n"
	"        if line in (b'\\r\\n', b'\\n', b''):\n"
	"            break\n"
	"        k, v = line.decode().split(':', 1)\n"
	"        headers[k.strip().lower()] = v.strip()\n"
	"    n = int(headers.get('content-length', '0'))\n"
	"    return json.loads(sys.stdin.buffer.read(n) or b'null')\n"
	"def write_msg(obj):\n"
	"    data = json.dumps(obj).encode()\n"
	"    sys.stdout.buffer.write(('Content-Length: %d\\r\\n\\r\\n' % len(data)).encode() + data)\n"
	"    sys.stdout.buffer.flush()\n"
	"while True:\n"
	"    msg = read_msg()\n"
	"    if not msg: break\n"
	"    method = msg.get('method')\n"
	"    if method == 'initialize':\n"
	"        write_msg({'jsonrpc':'2.0','id':msg['id'],'result':{'capabilities':{'semanticTokensProvider':{'legend':{'tokenTypes':['keyword','string','comment','number','type','function'],'tokenModifiers':[]},'full':True}}}})\n"
	"    elif method == 'textDocument/semanticTokens/full':\n"
	"        write_msg({'jsonrpc':'2.0','id':msg['id'],'result':{'data':[0,0,4,0,0]}})\n"
	"    elif method == 'shutdown':\n"
	"        write_msg({'jsonrpc':'2.0','id':msg['id'],'result':None})\n"
	"    elif method == 'exit':\n"
	"        break\n";

static void
test_lsp_retags_a_fence(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-lsp-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "stub", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	g_autoptr(AiViewBlock) block = ai_view_text_block_new();
	g_autoptr(AiRenderedText) first = NULL;
	const gchar *source = "```c\nzzzz x;\n```\n";
	gint64 deadline;
	gboolean highlighted = FALSE;

	g_assert_true(g_file_set_contents(path, STUB, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	ai_view_text_block_set_semantic_highlight(TRUE);

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), source);
	ai_view_block_set_complete(block, TRUE);
	first = ai_view_block_render(block, 0);
	g_assert_nonnull(strstr(ai_rendered_text_get_text(first), "zzzz"));
	g_assert_cmpint(ai_rendered_text_get_tag_at(first,
		(guint)(strstr(ai_rendered_text_get_text(first), "zzzz") - ai_rendered_text_get_text(first))),
		==, AI_STYLE_DEFAULT);

	deadline = g_get_monotonic_time() + 3 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline)
	{
		g_autoptr(AiRenderedText) rendered = ai_view_block_render(block, 0);
		const gchar *text = ai_rendered_text_get_text(rendered);
		const gchar *word = strstr(text, "zzzz");

		g_main_context_iteration(NULL, FALSE);
		if (word != NULL && ai_rendered_text_get_tag_at(rendered, (guint)(word - text)) == AI_STYLE_SYNTAX_KEYWORD)
		{
			highlighted = TRUE;
			break;
		}
		g_usleep(20 * 1000);
	}
	g_unsetenv("AI_LSP");
	ai_view_text_block_set_semantic_highlight(FALSE);
	g_assert_true(highlighted);
	g_unlink(path);
	g_rmdir(dir);
}

static AiStyleTag
tag_of(AiRenderedText *rendered, const gchar *word)
{
	const gchar *text = ai_rendered_text_get_text(rendered);

	g_assert_nonnull(strstr(text, word));
	return ai_rendered_text_get_tag_at(rendered, (guint)(strstr(text, word) - text));
}

/* A part of an answer, for a frontend with widgets: nothing is asked before
 * the answer is complete, what the server does not name keeps the lexer's
 * colour, and the switch takes the colours away again. */
static void
test_part(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-lsp-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "stub", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	g_autoptr(AiViewBlock) block = ai_view_text_block_new();
	g_autoptr(AiMarkupDoc) doc = ai_markup_doc_new("Look:\n\n```c\nzzzz = \"text\";\nreturn 1;\n```\n");
	g_autoptr(AiMarkupDoc) other = ai_markup_doc_new("Loop:\n\n```c\nzzzz = \"text\";\nreturn 1;\n```\n");
	g_autoptr(AiRenderedText) rendered = NULL;
	gint64 deadline = g_get_monotonic_time() + 20 * G_USEC_PER_SEC;

	g_assert_true(g_file_set_contents(path, STUB, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	g_assert_true(ai_lsp_language_is_configured("c"));
	g_assert_false(ai_lsp_language_is_configured("python"));
	ai_view_text_block_set_semantic_highlight(TRUE);
	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), ai_markup_doc_get_source(doc));

	rendered = ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), doc, 1);
	g_assert_cmpint(tag_of(rendered, "zzzz"), ==, AI_STYLE_DEFAULT);
	g_usleep(50 * 1000);
	while (g_main_context_iteration(NULL, FALSE));
	g_assert_cmpuint(ai_view_text_block_get_colours(AI_VIEW_TEXT_BLOCK(block)), ==, 0);

	ai_view_block_set_complete(block, TRUE);
	while (ai_view_text_block_get_colours(AI_VIEW_TEXT_BLOCK(block)) == 0 && g_get_monotonic_time() < deadline)
	{
		g_clear_pointer(&rendered, ai_rendered_text_unref);
		rendered = ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), doc, 1);
		g_main_context_iteration(NULL, FALSE);
	}
	g_clear_pointer(&rendered, ai_rendered_text_unref);
	rendered = ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), doc, 1);
	g_assert_cmpint(tag_of(rendered, "zzzz"), ==, AI_STYLE_SYNTAX_KEYWORD);
	g_assert_cmpint(tag_of(rendered, "\"text"), ==, AI_STYLE_SYNTAX_STRING);
	g_assert_cmpint(tag_of(rendered, "return"), ==, AI_STYLE_SYNTAX_KEYWORD);
	g_assert_cmpint(tag_of(rendered, "1;"), ==, AI_STYLE_SYNTAX_NUMBER);

	/* not the places of another text */
	g_clear_pointer(&rendered, ai_rendered_text_unref);
	rendered = ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), other, 1);
	g_assert_cmpint(tag_of(rendered, "zzzz"), ==, AI_STYLE_DEFAULT);
	g_assert_null(ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), doc, 7));

	ai_view_text_block_set_semantic_highlight(FALSE);
	g_clear_pointer(&rendered, ai_rendered_text_unref);
	rendered = ai_view_text_block_render_part(AI_VIEW_TEXT_BLOCK(block), doc, 1);
	g_assert_cmpint(tag_of(rendered, "zzzz"), ==, AI_STYLE_DEFAULT);
	g_assert_cmpuint(ai_view_text_block_get_colours(AI_VIEW_TEXT_BLOCK(block)), ==, 0);
	g_unsetenv("AI_LSP");
	g_unlink(path);
	g_rmdir(dir);
}

static void
on_other_work(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_task_return_boolean(task, TRUE);
}

static void
on_other_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	(*(guint *)user_data)++;
}

static gboolean
on_beat(gpointer user_data)
{
	(*(guint *)user_data)++;
	return G_SOURCE_CONTINUE;
}

/* A conversation with many answers, and a server that never says a word:
 * neither the loop nor the threads of everything else wait for it. */
static void
test_silent_server(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-lsp-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "silent", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	AiViewBlock *blocks[24];
	guint done = 0;
	guint beats = 0;
	guint beat;
	guint i;
	gint64 start;

	g_assert_true(g_file_set_contents(path, "#!/bin/bash\nsleep 30\n", -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	ai_view_text_block_set_semantic_highlight(TRUE);
	beat = g_timeout_add(5, on_beat, &beats);
	for (i = 0; i < G_N_ELEMENTS(blocks); i++)
	{
		blocks[i] = ai_view_text_block_new();
		ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(blocks[i]), "```c\nint x;\n```\n");
		ai_view_block_set_complete(blocks[i], TRUE);
		ai_rendered_text_unref(ai_view_block_render(blocks[i], 0));
	}
	start = g_get_monotonic_time();
	for (i = 0; i < 12; i++)
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_other_done, &done);

		g_task_run_in_thread(task, on_other_work);
	}
	while (done < 12 || beats < 20)
		g_main_context_iteration(NULL, TRUE);
	/* one server is waited for three seconds */
	g_assert_cmpint(g_get_monotonic_time() - start, <, 2 * G_USEC_PER_SEC);
	g_source_remove(beat);
	for (i = 0; i < G_N_ELEMENTS(blocks); i++)
		g_object_unref(blocks[i]);
	/* the two that run see that nobody waits any more */
	g_usleep(300 * 1000);
	while (g_main_context_iteration(NULL, FALSE));
	ai_view_text_block_set_semantic_highlight(FALSE);
	g_unsetenv("AI_LSP");
	g_unlink(path);
	g_rmdir(dir);
}

/* A server that has exited, and been reaped, before its output ends: a job
 * it left holds the pipe a little longer. */
static void
test_server_already_gone(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-lsp-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "gone", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	g_autoptr(GArray) tokens = NULL;

	g_assert_true(g_file_set_contents(path, "#!/bin/bash\nsleep 0.5 &\n", -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	tokens = ai_lsp_semantic_tokens("```c\nint x;\n```\n", NULL, NULL);
	g_unsetenv("AI_LSP");
	g_assert_nonnull(tokens);
	g_assert_cmpuint(tokens->len, ==, 0);
	g_unlink(path);
	g_rmdir(dir);
}

/* A server that never answers must be reaped when the block goes away.
 * Waiting out the deadline would hide a process left behind. */
static const gchar *HANG =
	"#!/bin/bash\n"
	"echo $$ > \"$AI_LSP_PID\"\n"
	"sleep 30\n";

static void
test_cancelled_server_is_reaped(void)
{
	g_autofree gchar *dir = g_dir_make_tmp("ai-glib-lsp-XXXXXX", NULL);
	g_autofree gchar *path = g_build_filename(dir, "hang", NULL);
	g_autofree gchar *pid_path = g_build_filename(dir, "pid", NULL);
	g_autofree gchar *spec = g_strdup_printf("c=%s", path);
	AiViewBlock *block = ai_view_text_block_new();
	gchar *pid_text = NULL;
	gint64 deadline;
	gboolean gone = FALSE;

	g_assert_true(g_file_set_contents(path, HANG, -1, NULL));
	g_assert_cmpint(g_chmod(path, 0700), ==, 0);
	g_setenv("AI_LSP", spec, TRUE);
	g_setenv("AI_LSP_PID", pid_path, TRUE);
	ai_view_text_block_set_semantic_highlight(TRUE);

	ai_view_text_block_append(AI_VIEW_TEXT_BLOCK(block), "```c\nint x;\n```\n");
	ai_view_block_set_complete(block, TRUE);
	ai_rendered_text_unref(ai_view_block_render(block, 0));

	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline && !g_file_get_contents(pid_path, &pid_text, NULL, NULL))
		g_usleep(5 * 1000);
	g_assert_nonnull(pid_text);
	g_object_unref(block);
	/* The worker still holds the block. Keep the context moving until
	 * the process group is gone and the callback has dropped it. */
	deadline = g_get_monotonic_time() + 2 * G_USEC_PER_SEC;
	while (g_get_monotonic_time() < deadline)
	{
		g_main_context_iteration(NULL, FALSE);
		if (kill((pid_t)g_ascii_strtoll(pid_text, NULL, 10), 0) != 0)
		{
			gone = TRUE;
			break;
		}
		g_usleep(5 * 1000);
	}
	g_free(pid_text);
	g_unsetenv("AI_LSP");
	g_unsetenv("AI_LSP_PID");
	ai_view_text_block_set_semantic_highlight(FALSE);
	g_assert_true(gone);
	g_unlink(path);
	g_unlink(pid_path);
	g_rmdir(dir);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/ai-glib/lsp/fence", test_lsp_retags_a_fence);
	g_test_add_func("/ai-glib/lsp/part", test_part);
	g_test_add_func("/ai-glib/lsp/silent", test_silent_server);
	g_test_add_func("/ai-glib/lsp/already-gone", test_server_already_gone);
	g_test_add_func("/ai-glib/lsp/reap", test_cancelled_server_is_reaped);
	return g_test_run();
}
