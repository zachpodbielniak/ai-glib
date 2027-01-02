/*
 * ai-tui-commands.h - What the slash commands print
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Listings and reports that become a line of the transcript.  Which name
 * runs which of them is ai-tui-actions.h.
 */

#pragma once

#include "ai-tui-app.h"

/* A description in a listing: a line, not the paragraph its file has. */
#define SUMMARY_MAX (72)

static gchar *
summarise(const gchar *description)
{
	if (description == NULL)
	{
		return g_strdup("");
	}

	if (g_utf8_strlen(description, -1) <= SUMMARY_MAX)
	{
		return g_strdup(description);
	}

	{
		const gchar      *cut = g_utf8_offset_to_pointer(description,
														 SUMMARY_MAX - 1);
		g_autofree gchar *head =
			g_strndup(description, (gsize)(cut - description));

		return g_strdup_printf("%s…", head);
	}
}

/* /help, /commands, /skills, /agents --- one listing, filtered. */
static void
list_resources(Session *s, AiResourceKind kind, const gchar *heading)
{
	g_autoptr(GString) out = g_string_new(heading);
	GList             *items;
	GList             *iter;

	g_string_append_c(out, '\n');

	if (s->registry == NULL)
	{
		g_string_append(out, "  (no resource registry)");
		say(s, "%s", out->str);
		return;
	}

	items = ai_resource_registry_list(s->registry, kind);

	if (items == NULL)
	{
		g_auto(GStrv) paths =
			ai_resource_registry_get_search_paths(s->registry, kind);
		guint         i;

		/*
		 * An empty listing is the moment somebody asks "why isn't my file
		 * showing up", so answer it here rather than leaving them to
		 * guess which of a dozen directories was meant.
		 */
		g_string_append(out, "  none found. Searched:\n");

		for (i = 0; paths != NULL && paths[i] != NULL; i++)
		{
			g_string_append_printf(out, "    %s\n", paths[i]);
		}
	}

	for (iter = items; iter != NULL; iter = iter->next)
	{
		AiResource       *resource = iter->data;
		g_autofree gchar *summary =
			summarise(ai_resource_get_description(resource));

		g_string_append_printf(out, "  /%-28s %s  [%s]\n",
							   ai_resource_get_name(resource), summary,
							   ai_resource_get_origin(resource));
	}

	g_list_free(items);

	/* And what lost a name collision, with the path, so the answer to
	 * "why is the wrong one running" is on screen. */
	{
		GList *shadowed = ai_resource_registry_list_shadowed(s->registry);

		for (iter = shadowed; iter != NULL; iter = iter->next)
		{
			if (ai_resource_get_kind(iter->data) != kind)
			{
				continue;
			}

			g_string_append_printf(out, "  (shadowed) %s -> %s\n",
								   ai_resource_get_name(iter->data),
								   ai_resource_get_path(iter->data));
		}

		g_list_free(shadowed);
	}

	say(s, "%s", out->str);
}

static void
show_tools(Session *s)
{
	g_autoptr(GString) out = g_string_new("Tools\n");
	AiToolExecutor    *executor =
		ai_conversation_get_executor(s->conversation);
	GList             *iter;

	if (!ai_conversation_get_local_tools(s->conversation))
	{
		g_string_append(out,
						"  (local tools are off; the provider runs its own)\n");
	}

	for (iter = ai_tool_executor_get_tools(executor); iter != NULL;
		 iter = iter->next)
	{
		g_string_append_printf(out, "  %-14s %s\n",
							   ai_tool_get_name(iter->data),
							   ai_tool_get_description(iter->data));
	}

	say(s, "%s", out->str);
}

static void
show_todos(Session *s)
{
	AiToolExecutor    *executor =
		ai_conversation_get_executor(s->conversation);
	g_autoptr(GString) out = g_string_new("Todos\n");
	guint              n = ai_tool_executor_get_n_todos(executor);
	guint              i;

	if (n == 0)
	{
		say(s, "No todos.");
		return;
	}

	for (i = 0; i < n; i++)
	{
		const gchar *label = NULL;
		AiTodoState  state = AI_TODO_PENDING;

		ai_tool_executor_get_todo_fields(executor, i, &label, &state);
		g_string_append_printf(out, "  [%s] %s\n",
							   ai_todo_state_to_string(state), label);
	}

	say(s, "%s", out->str);
}

/*
 * What the background agents are doing.
 *
 * Distinct from /agents, which lists the agent *definitions* found on
 * disk. This is the running ones -- the answer to "is that review
 * finished yet?".
 */
static void
show_running(Session *s)
{
	AiBrigade         *brigade =
		ai_conversation_get_brigade(s->conversation);
	g_autoptr(GString) out = g_string_new("Background agents\n");
	g_autoptr(GList)   agents = NULL;
	GList             *iter;

	if (brigade == NULL)
	{
		say(s, "Background agents are not enabled.");
		return;
	}

	agents = ai_brigade_list(brigade);

	if (agents == NULL)
	{
		say(s, "No background agents.");
		return;
	}

	for (iter = agents; iter != NULL; iter = iter->next)
	{
		AiAgent     *agent = iter->data;
		const gchar *what  = ai_agent_get_description(agent);

		g_string_append_printf(out, "  %-16s %-10s %3" G_GINT64_FORMAT "s  %s\n",
							   ai_agent_get_id(agent),
							   ai_agent_state_to_string(
								   ai_agent_get_state(agent)),
							   ai_agent_get_elapsed_ms(agent) / 1000,
							   what != NULL ? what : "");
	}

	say(s, "%s", out->str);
}

static void
kill_agent(Session *s, const gchar *arguments)
{
	AiBrigade *brigade = ai_conversation_get_brigade(s->conversation);
	AiAgent   *agent;

	if (brigade == NULL)
	{
		say(s, "Background agents are not enabled.");
		return;
	}

	if (arguments == NULL || arguments[0] == '\0')
	{
		say(s, "/kill needs an agent id, or \"all\".");
		return;
	}

	if (g_strcmp0(arguments, "all") == 0)
	{
		guint n = ai_brigade_cancel_all(brigade);

		say(s, "Stopped %u agent%s.", n, n == 1 ? "" : "s");
		return;
	}

	agent = ai_brigade_get(brigade, arguments);

	if (agent == NULL)
	{
		say(s, "No agent '%s'. /running lists them.", arguments);
		return;
	}

	ai_agent_cancel(agent);
	say(s, "Stopped '%s'.", arguments);
}

/**
 * resolve_command_path:
 * @s: the session
 * @path: a literal command path
 *
 * Resolve paths without changing the process directory, which may be in
 * use by background work. Only a leading ~/ is expanded; no shell syntax
 * is evaluated and spaces remain part of the filename.
 *
 * Returns: (transfer full): the canonical absolute path
 */
static gchar *
resolve_command_path(Session *s, const gchar *path)
{
	g_autofree gchar *expanded = NULL;

	if (g_str_equal(path, "~"))
		expanded = g_strdup(g_get_home_dir());
	else if (g_str_has_prefix(path, "~/"))
		expanded = g_build_filename(g_get_home_dir(), path + 2, NULL);
	return g_canonicalize_filename(expanded != NULL ? expanded : path,
		ai_conversation_get_working_directory(s->conversation));
}

static void
save_transcript(Session *s, const gchar *path)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *resolved = NULL;
	g_autoptr(GError) error = NULL;

	if (path == NULL || path[0] == '\0')
	{
		say(s, "/save needs a path.");
		return;
	}

	text = ai_transcript_to_text(
		ai_conversation_get_transcript(s->conversation), 0);

	resolved = resolve_command_path(s, path);
	if (!g_file_set_contents(resolved, text, -1, &error))
	{
		say(s, "Could not write %s: %s", path, error->message);
		return;
	}

	say(s, "Wrote %s", resolved);
}

/*
 * /export <format> [path]
 *
 * The path is optional because the format already implies an extension,
 * and a session worth exporting is usually one you want to file rather
 * than name. Omitting it writes ai-session-<pid>.<ext> in the working
 * directory, which is somewhere the user can find it.
 */
static void
export_transcript(Session *s, const gchar *arguments)
{
	g_auto(GStrv) parts = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *chosen = NULL;
	g_autofree gchar *resolved = NULL;
	g_autoptr(GError) error = NULL;
	AiExportFormat format;
	const gchar *path;

	if (arguments == NULL || arguments[0] == '\0')
	{
		say(s, "/export needs a format: text, markdown or org.");
		return;
	}

	parts = g_strsplit_set(arguments, " \t\r\n", 2);

	if (!ai_export_format_from_string(parts[0], &format))
	{
		say(s, "Unknown format '%s'. Use text, markdown or org.",
			parts[0]);
		return;
	}

	path = parts[1] != NULL ? g_strchug(parts[1]) : NULL;
	if (path != NULL && path[0] == '\0')
		path = NULL;

	if (path == NULL)
	{
		g_autofree gchar *name =
			g_strdup_printf("ai-session-%d.%s", (int) getpid(),
							ai_export_format_extension(format));

		chosen = g_build_filename(
			ai_conversation_get_working_directory(s->conversation),
			name, NULL);
		path = chosen;
	}

	text = ai_transcript_export(
		ai_conversation_get_transcript(s->conversation), format);

	resolved = resolve_command_path(s, path);
	if (!g_file_set_contents(resolved, text, -1, &error))
	{
		say(s, "Could not write %s: %s", path, error->message);
		return;
	}

	say(s, "Wrote %s", resolved);
}

static void
show_expansion(Session *s, const gchar *line)
{
	g_autoptr(AiCommandResult) resolved = NULL;
	g_autoptr(GError)          error = NULL;
	g_autofree gchar          *expanded = NULL;
	const gchar               *source = line;

	if (line == NULL || line[0] == '\0')
	{
		say(s, "/expand needs something to expand.");
		return;
	}

	resolved = ai_conversation_resolve_input(s->conversation, line, NULL,
											 &error);

	if (error != NULL)
	{
		say(s, "%s", error->message);
		return;
	}

	if (resolved != NULL &&
		ai_command_result_get_outcome(resolved) != AI_COMMAND_OUTCOME_NOT_A_COMMAND)
	{
		if (ai_command_result_get_outcome(resolved) ==
			AI_COMMAND_OUTCOME_BUILTIN)
		{
			say(s, "/%s is a built-in; nothing would be sent.",
				ai_command_result_get_name(resolved));
			return;
		}

		source = ai_command_result_get_prompt(resolved);
	}

	expanded = ai_mention_expand(
		source != NULL ? source : "",
		ai_conversation_get_working_directory(s->conversation), 0, NULL);

	say(s, "Would send:\n%s", expanded);
}

static const gchar *
current_model_id(GObject *provider)
{
	if (AI_IS_CLIENT(provider))
		return ai_client_get_model(AI_CLIENT(provider));
	if (AI_IS_CLI_CLIENT(provider))
		return ai_cli_client_get_model(AI_CLI_CLIENT(provider));
	return NULL;
}

/* --dump "/model": the list as text, before the run ends. */
static void
models_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GString) out = g_string_new(NULL);
	GList *models = ai_provider_list_models_finish(AI_PROVIDER(source), result, &error);
	GList *item;

	g_string_append_printf(out, "Available models for %s:\n", ai_provider_get_name(AI_PROVIDER(source)));
	if (error != NULL)
		g_string_append_printf(out, "  Could not list models: %s\n", error->message);
	else if (models == NULL)
		g_string_append(out, "  No models reported by this provider.\n");
	for (item = models; item != NULL; item = item->next)
		g_string_append_printf(out, "  %s\n", (const gchar *)item->data);
	g_string_append(out, "To switch, type /model MODEL_ID (manual IDs are accepted).");
	say(s, "%s", out->str);
	g_list_free_full(models, g_free);
	s->app->dump_waiting_models = FALSE;
	g_main_loop_quit(s->app->dump_loop);
}

static void
show_models(Session *s)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);
	const gchar *current = current_model_id(provider);

	say(s, "Model: %s", current != NULL ? current : "(default)");
	if (AI_PROVIDER_GET_IFACE(provider)->list_models_async == NULL)
	{
		say(s, "This provider has no list of models. Type /model MODEL_ID.");
		return;
	}
	s->app->dump_waiting_models = TRUE;
	ai_provider_list_models_async(AI_PROVIDER(provider), s->app->cancel, models_listed, s);
}

/* The names the factory and the setup take, presets included. */
static void
show_providers(Session *s, GObject *provider)
{
	GList *names = ai_provider_factory_list_names();
	g_autoptr(GString) out = g_string_new(NULL);
	GList *l;

	g_string_append_printf(out, "Provider: %s\nAvailable providers:\n",
	                       ai_provider_get_name(AI_PROVIDER(provider)));
	for (l = names; l != NULL; l = l->next)
		g_string_append_printf(out, "  %s\n", (const gchar *)l->data);
	g_string_append(out, "To switch, type /provider NAME (for example, /provider grok-build).");
	say(s, "%s", out->str);
	g_list_free_full(names, g_free);
}

/* Enumerate the same effort nicks accepted by AiEffortLevel. */
static void
show_effort(Session *s, GObject *provider)
{
	g_autoptr(GEnumClass) levels = g_type_class_ref(AI_TYPE_EFFORT_LEVEL);
	g_autoptr(GString) out = g_string_new(NULL);
	guint i;

	if (!AI_IS_CLI_CLIENT(provider))
	{
		say(s, "Effort: this provider has no effort-level.\n"
				 "Switch to a CLI provider, then type /effort LEVEL.");
		return;
	}

	{
		const gchar *current =
			ai_cli_client_get_effort_level(AI_CLI_CLIENT(provider));

		g_string_append_printf(out, "Effort: %s\nAvailable levels:\n",
							   current != NULL && current[0] != '\0'
								   ? current : "(default)");
	}

	for (i = 0; i < levels->n_values; i++)
		g_string_append_printf(out, "  %s\n", levels->values[i].value_nick);
	g_string_append(out, "To switch, type /effort LEVEL (for example, /effort high).");
	say(s, "%s", out->str);
}

typedef struct
{
	Session  *session;
	guint     generation;
	gboolean  json;
} DecisionJob;

/* The generation keeps an answer out of a transcript that was cleared. */
static void
on_decision_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autofree DecisionJob *job = user_data;
	Session *s = job->session;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiDecisionResponse) response = ai_decider_decide_finish(AI_DECIDER(source), result, &error);
	g_autofree gchar *text = NULL;
	s->decision_pending = FALSE;
	g_clear_object(&s->decision_cancel);
	if (!s->closing && job->generation == s->decision_generation)
	{
		if (response != NULL)
		{
			text = job->json ? ai_decision_response_dup_json(response) : ai_decision_response_format(response);
			say(s, "Decision result:\n%s", text);
		}
		else say(s, "Decision failed: %s", error->message);
	}
	app_schedule_redraw(s->app);
	if (s->app->dump_loop != NULL && !s->sending && !s->app->dump_waiting_models && !s->decision_pending)
		g_main_loop_quit(s->app->dump_loop);
	session_unref(s);
}

static void
start_decision(Session *s, const gchar *arguments)
{
	DecideOptions options = { NULL, NULL, NULL, NULL, FALSE };
	g_auto(GStrv) argv = NULL;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *line = g_strconcat("decide ", arguments != NULL ? arguments : "", NULL);
	DecisionJob *job;
	gint argc;
	if (s->decision_pending) { say(s, "A decision is running; stop cancels it."); return; }
	if (!g_shell_parse_argv(line, &argc, &argv, &error) ||
		!decide_options_parse(&options, argv, FALSE, ai_conversation_get_working_directory(s->conversation), &error))
	{
		say(s, "Decision: %s", error->message);
		decide_options_clear(&options);
		return;
	}
	if (options.help != NULL)
	{
		say(s, "%s", options.help);
		decide_options_clear(&options);
		return;
	}
	job = g_new0(DecisionJob, 1);
	job->session = session_ref(s); job->generation = ++s->decision_generation; job->json = options.json;
	s->decision_cancel = g_cancellable_new();
	s->decision_pending = TRUE;
	say(s, "Requesting decision from %s...", options.provider_label);
	ai_decider_decide_async(AI_DECIDER(options.client), options.request,
		s->decision_cancel, on_decision_done, job);
	decide_options_clear(&options);
}

typedef struct
{
	Session        *session;
	AiConversation *origin;
	gchar          *question;
} SideQuestion;

static void
on_side_question(GObject *source, GAsyncResult *result, gpointer user_data)
{
	SideQuestion *side = user_data;
	Session *s = side->session;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *answer = NULL;
	GList *messages;

	ai_conversation_send_finish(AI_CONVERSATION(source), result, &error);
	if (s->app->running && !s->closing && s->conversation == side->origin) {
		messages = ai_conversation_get_messages(AI_CONVERSATION(source));
		if (error == NULL && messages != NULL)
			answer = ai_message_get_text(g_list_last(messages)->data);
		say(s, "BTW — %s\n%s", side->question,
			error != NULL ? error->message : (answer != NULL ? answer : "No answer"));
	}
	g_ptr_array_remove(s->side_questions, source);
	g_object_unref(side->origin);
	g_free(side->question);
	g_free(side);
	session_unref(s);
}

/* Client properties are the configuration contract. Never share request state
 * or resume a native session, nor hand a child the parent's live MCP endpoint. */
static GObject *
side_provider_new(GObject *parent, GError **error)
{
	GParamSpec **specs;
	const gchar **names;
	GValue *values;
	guint n, i, used = 0;
	GObject *provider;

	if (!AI_IS_CLIENT(parent) && !AI_IS_CLI_CLIENT(parent)) {
		g_set_error_literal(error, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
			"This provider needs an application-supplied independent client for /btw");
		return NULL;
	}
	specs = g_object_class_list_properties(G_OBJECT_GET_CLASS(parent), &n);
	names = g_new0(const gchar *, n);
	values = g_new0(GValue, n);
	for (i = 0; i < n; i++) {
		GParamSpec *spec = specs[i];
		GType type = G_PARAM_SPEC_VALUE_TYPE(spec);
		if (!(spec->flags & G_PARAM_READABLE) || !(spec->flags & G_PARAM_WRITABLE) ||
			g_str_equal(spec->name, "session-id") ||
			g_str_equal(spec->name, "continue-session") ||
			g_str_equal(spec->name, "fork-session") ||
			strstr(spec->name, "mcp") != NULL ||
			(g_type_is_a(type, G_TYPE_OBJECT) && type != AI_TYPE_CONFIG))
			continue;
		names[used] = spec->name;
		g_value_init(&values[used], type);
		g_object_get_property(parent, spec->name, &values[used]);
		used++;
	}
	provider = g_object_new_with_properties(G_OBJECT_TYPE(parent), used, names, values);
	for (i = 0; i < used; i++) g_value_unset(&values[i]);
	g_free(values);
	g_free(names);
	g_free(specs);
	return provider;
}

static gboolean
app_side_question(Session *s, const gchar *question)
{
	g_autoptr(GObject) provider = NULL;
	g_autoptr(AiConversation) branch = NULL;
	g_autoptr(GError) error = NULL;
	SideQuestion *side;

	if (*question == '\0') {
		say(s, "Usage: /btw <question> or /btw --cancel");
		return TRUE;
	}
	if (g_str_equal(question, "--cancel")) {
		guint i;
		for (i = 0; i < s->side_questions->len; i++)
			ai_conversation_cancel(g_ptr_array_index(s->side_questions, i));
		say(s, "Cancelling side questions; main turn unchanged");
		return TRUE;
	}
	if (s->attachments != NULL) {
		ui_feedback(s->app, "/btw accepts text; attachments remain in your draft", AI_STYLE_ERROR);
		return FALSE;
	}
	if (s->side_questions->len >= 4) {
		ui_feedback(s->app, "Four side questions are already running", AI_STYLE_ERROR);
		return FALSE;
	}
	provider = side_provider_new(ai_conversation_get_provider(s->conversation), &error);
	if (provider != NULL) branch = ai_conversation_fork(s->conversation, provider, &error);
	if (branch == NULL) {
		ui_feedback(s->app, error->message, AI_STYLE_ERROR);
		return FALSE;
	}
	side = g_new0(SideQuestion, 1);
	side->session = session_ref(s);
	side->origin = g_object_ref(s->conversation);
	side->question = g_strdup(question);
	g_ptr_array_add(s->side_questions, g_object_ref(branch));
	say(s, "BTW started: %s", question);
	ai_conversation_send_async(branch, question, NULL, on_side_question, side);
	return TRUE;
}

/* ================================================================
 * Help
 * ================================================================ */

/*
 * The commands, then every key in force.  The keys come from the keymap,
 * so they are right in every profile and with the person's own bindings.
 */
static void
show_help(Session *s)
{
	App *app = s->app;
	g_autoptr(GString) out = g_string_new("Commands\n");
	GList *commands = ai_command_set_list(s->commands);
	g_auto(GStrv) names = ai_action_list_names();
	const gchar *group = NULL;
	gboolean plain = ai_keymap_get_profile(app->keymap) == AI_KEYMAP_PROFILE_NONE;
	GList *l;
	guint i;

	for (l = commands; l != NULL; l = l->next)
	{
		AiCommand *command = l->data;
		const gchar *hint = ai_command_get_argument_hint(command);
		g_autofree gchar *name = g_strdup_printf("/%s%s%s", ai_command_get_name(command),
			hint != NULL ? " " : "", hint != NULL ? hint : "");
		g_autofree gchar *summary = summarise(ai_command_get_description(command));

		g_string_append_printf(out, "  %-30s %s  [%s]\n", name, summary, ai_command_get_origin(command));
	}
	g_list_free_full(commands, g_object_unref);

	g_string_append_printf(out, "\n%s\n", ai_loop_help_text());
	g_string_append_printf(out, "\nKeys (profile %s; ui.keymap in config.yaml changes it)\n",
		ai_keymap_profile_to_string(ai_keymap_get_profile(app->keymap)));
	g_string_append(out,
		"  Enter            send; during a turn, queue it (Tab puts it into the turn)\n"
		"  Alt+Enter        a new line (Shift+Enter where the terminal tells them apart)\n"
		"  Tab              complete /command or @path; take a suggested prompt\n"
		"  Up, Down         lines of the draft, then earlier prompts\n"
		"  Ctrl+A E K U W Y edit the line, as in a shell\n"
		"  Page Up, Down    scroll; the wheel does too, over anything\n"
		"  Mouse            click a block, a path, a link, a session; drag to copy\n");
	g_string_append(out, plain || ai_keymap_get_profile(app->keymap) == AI_KEYMAP_PROFILE_VIM
		? "  Ctrl+C           stop the turn, clear the draft, drop the queue, then quit\n"
		: "  C-g, C-c C-k     stop the running turn; C-x C-c leaves\n");
	g_string_append(out, "  Ctrl+D           quit, on an empty draft\n  Ctrl+Z           suspend\n");
	for (i = 0; names[i] != NULL; i++)
	{
		g_autofree gchar *where = ai_keymap_where_is(app->keymap, names[i]);
		g_autofree gchar *key = where != NULL && plain ? ai_key_sequence_describe(where) : g_strdup(where);

		if (key == NULL || !ai_actions_has(app->actions, names[i]))
			continue;
		if (g_strcmp0(group, ai_action_get_group(names[i])) != 0)
		{
			group = ai_action_get_group(names[i]);
			g_string_append_printf(out, "\n%s\n", group);
		}
		g_string_append_printf(out, "  %-16s %s\n", key, ai_action_get_description(names[i]));
	}
	say(s, "%s", out->str);
}

/* ================================================================
 * Model, provider, effort, access, directory
 * ================================================================ */

static void
apply_model(Session *s, const gchar *requested)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);
	g_autofree gchar *previous = g_strdup(current_model_id(provider));

	if (requested == NULL || requested[0] == '\0')
		return;
	if (ai_conversation_get_busy(s->conversation))
	{
		say(s, "Model unchanged: a turn is in flight.");
		return;
	}
	if (g_strcmp0(previous, requested) == 0)
	{
		say(s, "Model: %s", requested);
		return;
	}
	if (AI_IS_ACP_CLIENT(provider))
	{
		/* An ACP agent is told its model when it is started. */
		g_autofree gchar *name = ai_provider_factory_dup_name(provider);
		g_autoptr(GError) error = NULL;
		g_autoptr(GObject) fresh = build_provider_named(name, requested, FALSE, &error);

		if (fresh == NULL || !ai_conversation_set_provider(s->conversation, fresh, &error))
		{
			say(s, "Model unchanged: %s", error->message);
			return;
		}
	}
	else if (AI_IS_CLIENT(provider))
		ai_client_set_model(AI_CLIENT(provider), requested);
	else
		ai_cli_client_set_model(AI_CLI_CLIENT(provider), requested);
	session_sync_settings(s);
	/* An id the provider will reject is not detectable here; the report is
	 * what makes the next turn's failure explicable. */
	say(s, "Model switched from %s to %s. Context preserved.",
	    previous != NULL ? previous : "the default", requested);
}

static void
apply_effort(Session *s, const gchar *requested)
{
	GObject *provider = ai_conversation_get_provider(s->conversation);
	g_autofree gchar *previous = NULL;

	if (!AI_IS_CLI_CLIENT(provider))
	{
		say(s, "Effort unchanged: this provider has no effort-level.");
		return;
	}
	if (ai_conversation_get_busy(s->conversation))
	{
		say(s, "Effort unchanged: a turn is in flight.");
		return;
	}
	previous = g_strdup(ai_cli_client_get_effort_level(AI_CLI_CLIENT(provider)));
	if (g_strcmp0(previous, requested) == 0)
	{
		say(s, "Effort: %s", requested);
		return;
	}
	ai_cli_client_set_effort_level(AI_CLI_CLIENT(provider), requested);
	session_sync_settings(s);
	say(s, "Effort switched from %s to %s. Context preserved.",
	    previous != NULL && previous[0] != '\0' ? previous : "the default", requested);
}

static void
apply_provider(Session *s, const gchar *requested)
{
	App *app = s->app;
	g_autoptr(GObject) replacement = NULL;
	g_autoptr(GError) error = NULL;
	gboolean had_local_tools = ai_conversation_get_local_tools(s->conversation);
	/* Snapshotted before the switch: the harvest appends to it, so the
	 * difference is what this switch actually carried. */
	g_autofree gchar *had_context = g_strdup(ai_conversation_get_carried_context(s->conversation));
	const gchar *carried;
	gboolean ok;

	replacement = build_provider_named(requested, NULL, FALSE, &error);
	if (AI_IS_CLI_CLIENT(replacement) && app->interactive)
		ai_cli_client_set_env(AI_CLI_CLIENT(replacement), "AI_GLIB_SESSION", s->id);
	ok = replacement != NULL && (app->mcp_host != NULL && s == g_ptr_array_index(app->sessions, 0)
		? ai_mcp_host_set_provider(app->mcp_host, replacement, mcp_executable, !opt_mcp_no_inject, &error)
		: ai_conversation_set_provider(s->conversation, replacement, &error));
	if (!ok)
	{
		say(s, "Provider unchanged: %s", error != NULL ? error->message : "switch failed");
		return;
	}
	session_sync_settings(s);
	say(s, "Provider switched to %s. Context preserved.", ai_provider_get_name(AI_PROVIDER(replacement)));

	/*
	 * Say when the wrapped program's own history came along. That import
	 * is the difference between the new provider knowing what the last one
	 * did and guessing, and it is invisible otherwise.
	 */
	carried = ai_conversation_get_carried_context(s->conversation);
	if (carried != NULL && g_strcmp0(carried, had_context) != 0)
	{
		gsize grew = strlen(carried) - (had_context != NULL ? strlen(had_context) : 0);

		say(s, "Carried %.1f KiB of that session's own history, including its tool calls.", grew / 1024.0);
	}
	if (had_local_tools && !ai_conversation_get_local_tools(s->conversation))
		say(s, "Local tools disabled: CLI providers run their own tools.");
	else if (!had_local_tools && AI_IS_CLIENT(replacement) && opt_local_tools)
		ai_conversation_set_local_tools(s->conversation, TRUE);
	if (ai_interactive_get_refusal(AI_INTERACTIVE(s->conversation)) != NULL)
		app_message(app, "%s", ai_interactive_get_refusal(AI_INTERACTIVE(s->conversation)));
}

/* The mode, what it means when it allows more, and why not when it is not
 * the one asked for. */
static void
apply_mode(Session *s, AiPermissionMode mode)
{
	AiPermissionMode before = ai_conversation_get_access_mode(s->conversation);
	g_autofree gchar *reason = NULL;
	AiPermissionMode now = session_set_mode(s, mode, &reason);

	session_sync_settings(s);
	if (reason != NULL)
		app_message(s->app, "%s: %s", ai_permission_mode_get_label(now), reason);
	else if (now != before)
		app_message(s->app, "%s: %s", ai_permission_mode_get_label(now), ai_permission_mode_get_description(now));
	else
		app_message(s->app, "%s already", ai_permission_mode_get_label(now));
	app_schedule_redraw(s->app);
}

static void
show_context(Session *s, const gchar *what)
{
	AiContextMeter *meter = ai_conversation_get_context_meter(s->conversation);
	const gchar *carried = ai_conversation_get_carried_context(s->conversation);
	g_autofree gchar *details = NULL;

	if (what != NULL && g_str_equal(what, "clear"))
	{
		if (carried == NULL)
			say(s, "No carried context to drop.");
		else
		{
			ai_conversation_clear_carried_context(s->conversation);
			say(s, "Carried context dropped. Later turns send only this session's own history.");
		}
		return;
	}
	if (what != NULL && what[0] != '\0')
	{
		say(s, "/context takes no argument, or `clear`.");
		return;
	}
	if (meter != NULL)
		details = ai_context_meter_dup_details(meter);
	/* The size, not the text: tens of kilobytes of carried transcript in
	 * the transcript that carried it is how a reader loses the thread. */
	if (carried == NULL)
		say(s, "%s%sNo context carried from another provider.", details != NULL ? details : "",
			details != NULL ? "\n" : "");
	else
		say(s, "%s%sCarrying %.1f KiB of history from a previous provider, sent with every turn. "
			"/context clear drops it.", details != NULL ? details : "", details != NULL ? "\n" : "",
			strlen(carried) / 1024.0);
}

/* ---- the working directory ---- */

static void work_launch(App *app, AiWorkSession *row, gboolean resume);

static void
move_to(Session *s, AiWorkSession *location)
{
	const gchar *directory = ai_work_session_get_field(location, "directory");
	const gchar *project = ai_work_session_get_field(location, "project");

	/* In tmux another project has a tmux session of its own. */
	if (s->app->tmux_socket != NULL && g_strcmp0(project, ai_work_session_get_field(s->work, "project")) != 0)
	{
		work_launch(s->app, location, FALSE);
		say(s, "Opening this directory in its own project session.");
		return;
	}
	ai_conversation_set_working_directory(s->conversation, directory);
	session_bind_harness(s, directory);
	if (s->loops != NULL)
		ai_loop_runner_set_working_directory(s->loops, directory);
	/* A directory change moves the record, it never makes another. */
	g_object_set(s->work, "directory", directory, "project", project,
		"branch", ai_work_session_get_field(location, "branch"), NULL);
	ai_conversation_set_approval_store(s->conversation, s->app->approvals, project);
	session_bind_checkpoints(s);
	session_start_mcp(s);
	session_sync_settings(s);
	work_publish(s);
	app_list_changed(s->app);
	say(s, "Working directory: %s", directory);
}

static void
locate_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	/* Two git processes: not for the loop. */
	g_task_return_pointer(task, ai_work_session_new(data), g_object_unref);
}

static void
on_moved(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Session *s = user_data;
	g_autoptr(AiWorkSession) location = g_task_propagate_pointer(G_TASK(result), NULL);

	s->moving = FALSE;
	if (location != NULL && !s->closing)
	{
		if (app_is_busy(s))
			say(s, "Working directory unchanged: a turn is in flight.");
		else
			move_to(s, location);
	}
	/* What was entered meanwhile was written for the new directory. */
	if (!s->closing)
		session_flush_queue(s);
	session_unref(s);
}

static void
change_directory(Session *s, const gchar *path)
{
	g_autofree gchar *resolved = NULL;

	if (path == NULL || path[0] == '\0')
	{
		say(s, "%s", ai_conversation_get_working_directory(s->conversation));
		return;
	}
	resolved = resolve_command_path(s, path);
	if (!g_file_test(resolved, G_FILE_TEST_IS_DIR))
	{
		say(s, "No such directory: %s", path);
		return;
	}
	if (s->app->dump_loop != NULL)
	{
		g_autoptr(AiWorkSession) location = ai_work_session_new(resolved);

		move_to(s, location);
		return;
	}
	{
		g_autoptr(GTask) task = g_task_new(NULL, NULL, on_moved, session_ref(s));

		g_task_set_task_data(task, g_strdup(resolved), g_free);
		s->moving = TRUE;
		g_task_run_in_thread(task, locate_thread);
	}
}
