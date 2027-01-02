/*
 * test-cli-context.c - Canonical message projection for CLI providers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */

#include <ai-glib.h>

#include "core/ai-cli-client-private.h"
#include "providers/ai-claude-tmux-client-internal.h"
#include "providers/ai-opencode-client-internal.h"

#include <string.h>

static GList *
structured_messages(void)
{
	GList *messages = NULL;
	g_autoptr(AiMessage) user = ai_message_new_user("Inspect the file.");
	g_autoptr(AiMessage) assistant = ai_message_new(AI_ROLE_ASSISTANT);
	g_autoptr(AiTextContent) text = ai_text_content_new("I will inspect it.");
	g_autoptr(AiToolUse) use =
		ai_tool_use_new_from_json_string("call-7", "read",
		                                 "{\"path\":\"résumé.txt\"}");
	g_autoptr(AiMessage) result =
		ai_message_new_tool_result_with_name(
			"call-7", "read", "line one\nline two", FALSE);
	g_autoptr(AiMessage) follow_up = ai_message_new_user("Summarize it.");

	ai_message_add_content_block(
		assistant, (AiContentBlock *)g_steal_pointer(&text));
	ai_message_add_content_block(
		assistant, (AiContentBlock *)g_steal_pointer(&use));

	messages = g_list_append(messages, g_steal_pointer(&user));
	messages = g_list_append(messages, g_steal_pointer(&assistant));
	messages = g_list_append(messages, g_steal_pointer(&result));
	messages = g_list_append(messages, g_steal_pointer(&follow_up));

	return messages;
}

static void
assert_projection(const gchar *prompt)
{
	g_assert_nonnull(prompt);
	g_assert_nonnull(strstr(prompt, "Inspect the file."));
	g_assert_nonnull(strstr(prompt, "Previous assistant response:"));
	g_assert_nonnull(strstr(prompt, "Tool call: read; id=call-7"));
	g_assert_nonnull(strstr(prompt, "Tool result: read; id=call-7; error=false"));
	g_assert_nonnull(strstr(prompt, "line one"));
	g_assert_nonnull(strstr(prompt, "Summarize it."));
	g_assert_nonnull(strstr(prompt, "résumé.txt"));
}

static void
test_text_only_projection_is_stable(void)
{
	g_autoptr(AiMessage) user = ai_message_new_user("hello");
	g_autoptr(AiMessage) assistant = ai_message_new_assistant("world");
	g_autofree gchar *user_text = ai_cli_client_project_message(user);
	g_autofree gchar *assistant_text =
		ai_cli_client_project_message(assistant);

	g_assert_cmpstr(user_text, ==, "hello");
	g_assert_cmpstr(assistant_text, ==,
	                "Previous assistant response: world");
}

static void
test_image_projection_is_explicit(void)
{
	static const guint8 data[] = { 0x89, 0x50, 0x4e, 0x47 };
	g_autoptr(GBytes) bytes = g_bytes_new_static(data, sizeof data);
	g_autoptr(AiImageContent) image =
		ai_image_content_new_from_bytes(bytes, "image/png");
	g_autoptr(AiMessage) message = ai_message_new(AI_ROLE_USER);
	g_autofree gchar *projected = NULL;

	ai_message_add_content_block(
		message, (AiContentBlock *)g_steal_pointer(&image));
	projected = ai_cli_client_project_message(message);

	g_assert_nonnull(strstr(projected, "mime=image/png"));
	g_assert_nonnull(strstr(projected, "bytes=4"));
	g_assert_nonnull(strstr(projected, "not representable"));
}

/* A CLI gets the words of a text file, and is told of a PDF. */
static void
test_document_projection(void)
{
	g_autoptr(GBytes) bytes = g_bytes_new_static("%PDF", 4);
	g_autoptr(GBytes) words = g_bytes_new_static("plain words", 11);
	g_autoptr(AiDocumentContent) pdf =
		ai_document_content_new(bytes, "application/pdf", "a \"b\".pdf");
	g_autoptr(AiDocumentContent) text =
		ai_document_content_new(words, "text/plain", "notes.txt");
	g_autoptr(AiMessage) message = ai_message_new(AI_ROLE_USER);
	g_autofree gchar *projected = NULL;

	ai_message_add_content_block(message, (AiContentBlock *)g_steal_pointer(&pdf));
	ai_message_add_content_block(message, (AiContentBlock *)g_steal_pointer(&text));
	projected = ai_cli_client_project_message(message);

	g_assert_nonnull(strstr(projected, "name=\"a &quot;b&quot;.pdf\""));
	g_assert_nonnull(strstr(projected, "bytes=\"4\""));
	g_assert_nonnull(strstr(projected, "plain words"));
}

/* What a class says of itself against what it builds for a picture. */
static void
test_takes_images(void)
{
	static const guint8 data[] = { 0x89, 0x50, 0x4e, 0x47 };
	g_autoptr(GBytes) bytes = g_bytes_new_static(data, sizeof data);
	g_autoptr(AiMessage) message = ai_message_new_user("Look.");
	g_autoptr(GList) messages = g_list_append(NULL, message);
	g_autoptr(AiClaudeTmuxClient) tmux = ai_claude_tmux_client_new();
	g_autoptr(AiAcpClient) acp = ai_acp_client_new();
	struct {
		AiCliClient *client;
		gboolean     takes;
	} cases[] = {
		{ AI_CLI_CLIENT(ai_claude_code_client_new()), TRUE },
		{ AI_CLI_CLIENT(ai_codex_cli_client_new()), TRUE },
		{ AI_CLI_CLIENT(ai_antigravity_client_new()), TRUE },
		{ AI_CLI_CLIENT(ai_grok_build_client_new()), FALSE },
		{ AI_CLI_CLIENT(ai_opencode_client_new()), FALSE },
		{ AI_CLI_CLIENT(ai_cursor_client_new()), FALSE },
		{ AI_CLI_CLIENT(ai_pi_client_new()), FALSE },
	};
	guint i;

	ai_message_add_content_block(message,
		AI_CONTENT_BLOCK(ai_image_content_new_from_bytes(bytes, "image/png")));

	for (i = 0; i < G_N_ELEMENTS(cases); i++)
	{
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(cases[i].client);
		g_auto(GStrv) argv = klass->build_argv(cases[i].client, messages,
		                                       NULL, 0, TRUE);
		g_autofree gchar *words = argv != NULL ? g_strjoinv(" ", argv) : NULL;
		g_autofree gchar *input = klass->build_stdin(cases[i].client,
		                                             messages);
		gboolean sent = (input != NULL && strstr(input, "iVBORw") != NULL) ||
			(words != NULL && strstr(words, "--image") != NULL);

		g_assert_cmpint(sent, ==, cases[i].takes);
		g_assert_cmpint(ai_cli_client_takes_images(cases[i].client), ==,
		                cases[i].takes);
		g_object_unref(cases[i].client);
	}

	/* No builder to compare with: a tmux pane, and a protocol. */
	g_assert_false(ai_cli_client_takes_images(AI_CLI_CLIENT(tmux)));
	g_assert_true(ai_cli_client_takes_images(AI_CLI_CLIENT(acp)));
}

static void
test_all_subprocess_cli_builders_use_projection(void)
{
	g_autoptr(AiClaudeCodeClient) claude = ai_claude_code_client_new();
	g_autoptr(AiOpenCodeClient) opencode = ai_opencode_client_new();
	g_autoptr(AiGrokBuildClient) grok = ai_grok_build_client_new();
	g_autoptr(AiAntigravityClient) agy = ai_antigravity_client_new();
	g_autoptr(AiCursorClient) cursor = ai_cursor_client_new();
	AiCliClient *clients[5];
	GList *messages = structured_messages();
	guint i;

	clients[0] = AI_CLI_CLIENT(claude);
	clients[1] = AI_CLI_CLIENT(opencode);
	clients[2] = AI_CLI_CLIENT(grok);
	clients[3] = AI_CLI_CLIENT(agy);
	clients[4] = AI_CLI_CLIENT(cursor);

	for (i = 0; i < G_N_ELEMENTS(clients); i++)
	{
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(clients[i]);
		g_autofree gchar *prompt = NULL;

		g_assert_nonnull(klass->build_stdin);
		prompt = klass->build_stdin(clients[i], messages);
		assert_projection(prompt);
	}

	g_list_free_full(messages, g_object_unref);
}

static void
test_claude_tmux_uses_projection(void)
{
	GList *messages = structured_messages();
	g_autofree gchar *prompt =
		ai_claude_tmux_client_build_prompt(messages);

	assert_projection(prompt);
	g_list_free_full(messages, g_object_unref);
}

static void
test_switched_cli_seeds_once_then_sends_delta(void)
{
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	GList *messages = structured_messages();
	g_autoptr(AiMessage) newest = ai_message_new_user("Only this is new.");
	g_autofree gchar *seed = NULL;
	g_autofree gchar *delta = NULL;

	ai_cli_client_mark_portable_context(AI_CLI_CLIENT(client));
	seed = klass->build_stdin(AI_CLI_CLIENT(client), messages);
	g_assert_nonnull(strstr(seed, "Inspect the file."));
	g_assert_nonnull(strstr(seed, "Tool result: read"));

	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "new-native-session");
	messages = g_list_append(messages, g_object_ref(newest));
	delta = klass->build_stdin(AI_CLI_CLIENT(client), messages);
	g_assert_nonnull(strstr(delta, "Only this is new."));
	g_assert_null(strstr(delta, "Inspect the file."));
	g_assert_null(strstr(delta, "Tool result: read"));

	g_list_free_full(messages, g_object_unref);
}

static void
test_opencode_uses_per_turn_system_prompt_once(void)
{
	g_autoptr(AiOpenCodeClient) client = ai_opencode_client_new();
	AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList *messages = g_list_append(NULL, message);
	g_auto(GStrv) argv = NULL;
	g_autofree gchar *fresh = NULL;
	g_autofree gchar *resumed = NULL;

	argv = ai_opencode_client_build_argv(
		AI_CLI_CLIENT(client), messages, "portable system", 4096, FALSE);
	fresh = klass->build_stdin(AI_CLI_CLIENT(client), messages);
	g_assert_nonnull(strstr(fresh, "<system>\nportable system\n</system>"));

	ai_cli_client_set_session_id(AI_CLI_CLIENT(client), "session-1");
	g_clear_pointer(&argv, g_strfreev);
	argv = ai_opencode_client_build_argv(
		AI_CLI_CLIENT(client), messages, "portable system", 4096, FALSE);
	resumed = klass->build_stdin(AI_CLI_CLIENT(client), messages);
	g_assert_null(strstr(resumed, "portable system"));

	g_list_free(messages);
}

/*
 * The suffix every CLI provider sent before 0.17.1, frozen here byte for
 * byte.  It is deliberately a copy, not AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX:
 * if the shared definition ever drifts, these tests fail.
 */
#define FROZEN_TURN_SUFFIX \
	"\n\nIMPORTANT: Always include a plain text response. " \
	"Tool use is fine, but you MUST provide a text summary of " \
	"your work when finished. Never end your turn on tool calls alone."

/*
 * The prompt text inside a provider's stdin.  Text providers send the
 * prompt as is; claude-code (stdin_json) and antigravity wrap it in a
 * JSON event, so the string member that starts with the turn's text
 * ("hello" in these tests) is taken to be the prompt.
 */
static void
collect_prompt_string(
	JsonNode  *node,
	gchar    **found
){
	if (JSON_NODE_HOLDS_VALUE(node) &&
	    json_node_get_value_type(node) == G_TYPE_STRING)
	{
		const gchar *str = json_node_get_string(node);

		if (*found == NULL && g_str_has_prefix(str, "hello"))
		{
			g_free(*found);
			*found = g_strdup(str);
		}
	}
	else if (JSON_NODE_HOLDS_OBJECT(node))
	{
		JsonObject *obj = json_node_get_object(node);
		GList *members = json_object_get_values(obj);
		GList *l;

		for (l = members; l != NULL; l = l->next)
			collect_prompt_string(l->data, found);
		g_list_free(members);
	}
	else if (JSON_NODE_HOLDS_ARRAY(node))
	{
		JsonArray *arr = json_node_get_array(node);
		guint i;

		for (i = 0; i < json_array_get_length(arr); i++)
			collect_prompt_string(
				json_array_get_element(arr, i), found);
	}
}

static gchar *
prompt_text_of(const gchar *stdin_text)
{
	g_autoptr(JsonParser) parser = NULL;
	gchar *found = NULL;
	gchar *line;
	const gchar *nl;

	if (stdin_text[0] != '{')
		return g_strdup(stdin_text);

	/* One JSON event per line: the prompt is in the first. */
	nl = strchr(stdin_text, '\n');
	line = nl != NULL ? g_strndup(stdin_text, (gsize)(nl - stdin_text))
	                  : g_strdup(stdin_text);
	parser = json_parser_new();
	g_assert_true(json_parser_load_from_data(parser, line, -1, NULL));
	g_free(line);
	collect_prompt_string(json_parser_get_root(parser), &found);
	g_assert_nonnull(found);
	return found;
}

/* One of each subprocess CLI client, claude-code also in stdin-json form. */
static void
all_cli_clients(GPtrArray *clients)
{
	AiClaudeCodeClient *json_claude = ai_claude_code_client_new();

	/* A streamed turn of a steerable client sends stream-json stdin. */
	g_object_set(json_claude, "steerable", TRUE, NULL);
	g_object_set_data(G_OBJECT(json_claude), "streamed-turn",
	                  GINT_TO_POINTER(1));

	g_ptr_array_add(clients, ai_claude_code_client_new());
	g_ptr_array_add(clients, json_claude);
	g_ptr_array_add(clients, ai_opencode_client_new());
	g_ptr_array_add(clients, ai_grok_build_client_new());
	g_ptr_array_add(clients, ai_antigravity_client_new());
	g_ptr_array_add(clients, ai_cursor_client_new());
	g_ptr_array_add(clients, ai_claude_tmux_client_new());
}

/* A client's prompt text for one "hello" turn, tmux through its builder. */
static gchar *
hello_prompt(AiCliClient *client)
{
	g_autoptr(AiMessage) message = ai_message_new_user("hello");
	GList *messages = g_list_append(NULL, message);
	g_autofree gchar *raw = NULL;

	if (AI_IS_CLAUDE_TMUX_CLIENT(client))
		raw = ai_claude_tmux_client_build_prompt_for(client, messages);
	else
	{
		AiCliClientClass *klass = AI_CLI_CLIENT_GET_CLASS(client);

		/* build_argv decides the stdin form (claude-code's stream-json). */
		if (g_object_get_data(G_OBJECT(client), "streamed-turn") != NULL)
		{
			g_auto(GStrv) argv =
				klass->build_argv(client, messages, NULL, 4096, TRUE);

			g_assert_nonnull(argv);
		}
		raw = klass->build_stdin(client, messages);
	}
	g_list_free(messages);
	return prompt_text_of(raw);
}

static void
test_turn_suffix_default_is_unchanged(void)
{
	g_autoptr(GPtrArray) clients = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	/* The shared definition is today's text, byte for byte. */
	g_assert_cmpstr(AI_CLI_CLIENT_DEFAULT_TURN_SUFFIX, ==, FROZEN_TURN_SUFFIX);

	all_cli_clients(clients);
	for (i = 0; i < clients->len; i++)
	{
		AiCliClient *client = g_ptr_array_index(clients, i);
		g_autofree gchar *prompt = hello_prompt(client);

		/* Nothing set: the property reads NULL, the prompt is unchanged. */
		g_assert_null(ai_cli_client_get_turn_suffix(client));
		g_assert_cmpstr(ai_cli_client_get_effective_turn_suffix(client), ==,
		                FROZEN_TURN_SUFFIX);
		g_assert_cmpstr(prompt, ==, "hello" FROZEN_TURN_SUFFIX);
	}

	/* The static builder (no client) keeps the default too. */
	{
		g_autoptr(AiMessage) message = ai_message_new_user("hello");
		GList *messages = g_list_append(NULL, message);
		g_autofree gchar *prompt =
			ai_claude_tmux_client_build_prompt(messages);

		g_assert_cmpstr(prompt, ==, "hello" FROZEN_TURN_SUFFIX);
		g_list_free(messages);
	}
}

static void
test_turn_suffix_override_and_empty(void)
{
	g_autoptr(GPtrArray) clients = g_ptr_array_new_with_free_func(g_object_unref);
	guint i;

	all_cli_clients(clients);
	for (i = 0; i < clients->len; i++)
	{
		AiCliClient *client = g_ptr_array_index(clients, i);
		g_autofree gchar *replaced = NULL;
		g_autofree gchar *bare = NULL;
		g_autofree gchar *restored = NULL;
		g_autofree gchar *by_property = NULL;

		/* Any other string replaces the default, verbatim. */
		ai_cli_client_set_turn_suffix(client, "\n\nA reaction is fine.");
		replaced = hello_prompt(client);
		g_assert_cmpstr(replaced, ==, "hello\n\nA reaction is fine.");

		/* Empty: no suffix at all. */
		ai_cli_client_set_turn_suffix(client, "");
		bare = hello_prompt(client);
		g_assert_cmpstr(bare, ==, "hello");

		/* NULL: back to the default. */
		ai_cli_client_set_turn_suffix(client, NULL);
		restored = hello_prompt(client);
		g_assert_cmpstr(restored, ==, "hello" FROZEN_TURN_SUFFIX);

		/* The GObject property is the same setting. */
		g_object_set(client, "turn-suffix", "!", NULL);
		by_property = hello_prompt(client);
		g_assert_cmpstr(by_property, ==, "hello!");
		g_assert_cmpstr(ai_cli_client_get_turn_suffix(client), ==, "!");
	}
}

/* Setting the same value twice notifies once (G_PARAM_EXPLICIT_NOTIFY). */
static void
count_notify(GObject *obj, GParamSpec *pspec, gpointer data)
{
	(*(guint *)data)++;
}

static void
test_turn_suffix_notifies_on_change_only(void)
{
	g_autoptr(AiGrokBuildClient) client = ai_grok_build_client_new();
	guint notified = 0;

	g_signal_connect(client, "notify::turn-suffix",
	                 G_CALLBACK(count_notify), &notified);
	ai_cli_client_set_turn_suffix(AI_CLI_CLIENT(client), "x");
	ai_cli_client_set_turn_suffix(AI_CLI_CLIENT(client), "x");
	g_assert_cmpuint(notified, ==, 1);
	ai_cli_client_set_turn_suffix(AI_CLI_CLIENT(client), NULL);
	g_assert_cmpuint(notified, ==, 2);
}

int
main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);

	g_test_add_func("/ai-glib/cli-context/text-stable",
	                test_text_only_projection_is_stable);
	g_test_add_func("/ai-glib/cli-context/documents", test_document_projection);
	g_test_add_func("/ai-glib/cli-context/takes-images", test_takes_images);
	g_test_add_func("/ai-glib/cli-context/image-explicit",
	                test_image_projection_is_explicit);
	g_test_add_func("/ai-glib/cli-context/builders",
	                test_all_subprocess_cli_builders_use_projection);
	g_test_add_func("/ai-glib/cli-context/claude-tmux",
	                test_claude_tmux_uses_projection);
	g_test_add_func("/ai-glib/cli-context/seed-once",
	                test_switched_cli_seeds_once_then_sends_delta);
	g_test_add_func("/ai-glib/cli-context/turn-suffix-default",
	                test_turn_suffix_default_is_unchanged);
	g_test_add_func("/ai-glib/cli-context/turn-suffix-override",
	                test_turn_suffix_override_and_empty);
	g_test_add_func("/ai-glib/cli-context/turn-suffix-notify",
	                test_turn_suffix_notifies_on_change_only);
	g_test_add_func("/ai-glib/cli-context/opencode-system",
	                test_opencode_uses_per_turn_system_prompt_once);

	return g_test_run();
}
