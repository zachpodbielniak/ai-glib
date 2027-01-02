/*
 * ai-gui-session.c - One conversation, plus everything the window shows about it
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include <glib/gstdio.h>

#include "ai-gui-claim.h"
#include "ai-gui-content.h"
#include "ai-gui-i18n.h"
#include "ai-gui-session.h"
#include "ai-gui-work.h"

/*
 * Nothing in this file touches GTK, on purpose.
 *
 * Everything it does -- building a provider, queueing a follow-up, keeping
 * the record -- is testable without a display, and
 * tests/test-ai-gui-session.c links it directly for exactly that reason.
 *
 * A session is one of two things. *Closed* it is an AiThread and a few
 * answers about it: a list of a thousand costs a thousand small objects.
 * *Open* it has a provider, a conversation, loops, checkpoints and a
 * heartbeat in the dashboard. Everything that is remembered is in the
 * thread; what is here is what runs.
 */

/* A checkpoint that takes longer than this is given up and the turn runs
 * without one: a person waiting for an answer is worth more. */
/* Somebody who only asks who has it holds the claim for a moment. */
#define SESSION_CLAIM_WAIT_MS (250)

/* How often a conversation that is only read is tried again. */
#define SESSION_CLAIM_RETRY_MS (3000)

/* How long one that was told to stop may take for it. */
#define SESSION_TAKE_OVER_MS (20000)

#define SESSION_CHECKPOINT_TIMEOUT_MS (10000)

struct _AiGuiSession
{
	GObject parent_instance;

	AiThread            *thread;
	AiGuiOptions        *options;
	gboolean             open;
	GList               *opening;       /* GTask, waiting for one answer */
	GCancellable        *open_cancellable;

	AiConversation      *conversation;
	AiResourceRegistry  *registry;
	AiCommandSet        *commands;
	AiCompletionContext *completion;
	AiPromptQueue       *queue;
	GCancellable        *cancellable;
	AiMcpTools          *mcp;
	AiApprovalStore     *approvals;
	AiModelCatalog      *catalog;
	AiUsageLedger       *ledger;
	AiTextGenerator     *generator;

	gchar   *working_directory;
	gchar   *base_system;
	gboolean sending;
	gboolean approve_all;
	gboolean loading;          /* putting things back: nothing to save */
	gboolean fork_native;      /* the engine's own session is forked too */
	guint    blocks_done;      /* transcript blocks looked at for the record */
	guint    messages_done;    /* of the conversation's messages */

	gulong busy_id;
	gulong activity_id;
	gulong approval_id;
	gulong agent_id;
	gulong interaction_id;
	gulong mode_id;
	gulong history_id;
	gulong noting_id;

	AiWorkSession *work;
	gchar         *project;
	gchar         *work_directory;
	gchar         *work_outcome;
	GSource       *heartbeat;
	GCancellable  *work_cancellable;
	gint           work_lock;
	guint          awaiting_approval;   /* questions open; agents ask too */
	AiGuiSessionState shown_state;

	/* /loop and /goal: the same runner ai-tui drives, owning its timer. */
	AiLoopRunner  *loops;
	gchar         *loop_summary;
	gboolean       scheduled;

	/* Around every turn, in a git worktree. */
	AiCheckpointStore *checkpoints;
	gboolean           no_checkpoints;
	GSource           *capture_timer;

	AiLimitRecovery   *limits;    /* going on when a usage limit resets */

	/* What this turn has used: input, output, cache read, cache write. */
	gint64   used[4];
	gint64   used_cost;       /* -1: nobody said */
	gboolean used_any;
	GObject *used_source;     /* weak */
	gulong   used_id;

	/* One program at a time runs the turns: ai_thread_claim(). */
	AiThreadStore *threads;       /* NULL: nobody else knows of it */
	gint           claim;         /* ours while it is >= 0 */
	gchar         *read_only;     /* why it can only be read */
	gchar         *access_note;   /* why the mode is not the one that was asked for */
	gboolean       background;    /* run by a process that can be stopped */
	gboolean       following;     /* it is being read again */
	gboolean       follow_again;
	gboolean       claiming;
	gboolean       reload;        /* the record on disk is newer */
	GSource       *claim_timer;
	AiInteraction *asked;         /* what the other one waits for */
	gulong         asked_id;
};

G_DEFINE_FINAL_TYPE(AiGuiSession, ai_gui_session, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_TITLE,
	PROP_PROVIDER_NAME,
	PROP_MODEL,
	PROP_WORKING_DIRECTORY,
	PROP_PROJECT,
	PROP_BUSY,
	PROP_ACTIVITY,
	PROP_QUEUED,
	PROP_UPDATED_AT,
	PROP_PINNED,
	PROP_LOOPS,
	PROP_STATE,
	PROP_UNREAD,
	PROP_LIFECYCLE,
	PROP_OPEN,
	PROP_PREVIEW,
	PROP_ACCESS_MODE,
	PROP_READ_ONLY,
	PROP_EXTERNAL,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

enum
{
	SIGNAL_APPROVAL_REQUESTED,
	SIGNAL_TURN_STARTED,
	SIGNAL_TURN_FINISHED,
	SIGNAL_AGENT_FINISHED,
	SIGNAL_BUILTIN,
	SIGNAL_INTERACTION,
	SIGNAL_NOTICE,
	SIGNAL_SAVE,
	SIGNAL_CHECKPOINT,
	SIGNAL_LIMITS,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void session_pump_queue(AiGuiSession *self);
static void on_loops_changed(AiLoopRunner *runner, gpointer user_data);
static void session_dispatch(AiGuiSession *self, const gchar *text, GList *images, gboolean expand);
static void session_touch(AiGuiSession *self);
static void session_drop_live(AiGuiSession *self);
static void session_ask_title(AiGuiSession *self, const gchar *text);
static void session_check_state(AiGuiSession *self);
static void session_record_links(AiGuiSession *self);
static void session_connect_context(AiGuiSession *self);
static void session_turn_done(AiGuiSession *self, gboolean ok, AiCommandResult *command, GError *error);
static void session_follow_begin(AiGuiSession *self);
static void session_follow_end(AiGuiSession *self);
void ai_gui_html_watch_servers(AiMcpTools *tools) __attribute__((weak));
static void session_release_claim(AiGuiSession *self);
static void session_offer_asked(AiGuiSession *self);
static void session_count_end(AiGuiSession *self);
static gboolean mode_too_loose(AiPermissionMode mode);

/* ================================================================
 * The record
 * ================================================================ */

static void
session_save(AiGuiSession *self)
{
	if (!self->loading)
		g_signal_emit(self, signals[SIGNAL_SAVE], 0);
}

static void
session_set_field(AiGuiSession *self, const gchar *field, const gchar *value)
{
	if (ai_thread_set_field(self->thread, field, value))
		session_save(self);
}

/* A name for people. Asked of the provider once and kept: a row of the
 * list needs it and has no provider. */
const gchar *
ai_gui_provider_label(const gchar *provider)
{
	static GHashTable *labels = NULL;
	g_autoptr(AiConfig) config = NULL;
	g_autoptr(GObject) object = NULL;
	const gchar *label;

	if (provider == NULL || *provider == '\0')
		return "";
	if (labels == NULL)
		labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	label = g_hash_table_lookup(labels, provider);
	if (label != NULL)
		return label;
	config = ai_config_new_empty();
	object = ai_provider_factory_new_from_string(provider, config, NULL);
	label = object != NULL && AI_IS_PROVIDER(object) ? ai_provider_get_name(AI_PROVIDER(object)) : NULL;
	g_hash_table_insert(labels, g_strdup(provider), g_strdup(label != NULL ? label : provider));
	return g_hash_table_lookup(labels, provider);
}

/* A line the window wrote that is no part of the conversation. */
static void
session_note(AiGuiSession *self, AiViewStatusKind level, const gchar *text, gboolean keep)
{
	g_autoptr(AiViewBlock) block = NULL;

	if (self->conversation == NULL || text == NULL || text[0] == '\0')
		return;
	block = ai_view_status_block_new(level, text);
	ai_view_block_set_complete(block, TRUE);
	if (!keep)
		g_object_set_data(G_OBJECT(block), "ai-gui-note", GINT_TO_POINTER(TRUE));
	ai_transcript_append(ai_conversation_get_transcript(self->conversation), block);
}

/*
 * What was said since the last time goes into the record.
 *
 * @final: the turn is over, and a block that never said it was complete
 * (a group of tool calls does not) is as complete as it will be. Before
 * that only the finished ones at the front are taken, in order, so that a
 * crash in the middle of a long turn costs the unfinished part.
 */
static void
session_record(AiGuiSession *self, gboolean final)
{
	AiTranscript *transcript;
	GList *messages;
	gint64 now = g_get_real_time();
	guint n;

	if (self->conversation == NULL || self->loading)
		return;
	transcript = ai_conversation_get_transcript(self->conversation);
	n = ai_transcript_get_n_blocks(transcript);
	self->blocks_done = MIN(self->blocks_done, n);
	for (; self->blocks_done < n; self->blocks_done++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, self->blocks_done);

		if (!final && !ai_view_block_get_complete(block))
			break;
		if (g_object_get_data(G_OBJECT(block), "ai-gui-note") == NULL)
			ai_thread_append_block(self->thread, block,
				ai_view_block_get_created_at(block) > 0 ? ai_view_block_get_created_at(block) : now);
	}
	messages = ai_conversation_get_messages(self->conversation);
	self->messages_done = MIN(self->messages_done, g_list_length(messages));
	for (messages = g_list_nth(messages, self->messages_done); messages != NULL; messages = messages->next)
	{
		ai_thread_append_message(self->thread, messages->data, now);
		self->messages_done++;
	}
}

void
ai_gui_session_sync_thread(AiGuiSession *self)
{
	GObject *provider;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	/* somebody else's: what is here is a copy of theirs */
	if (self->conversation == NULL || self->read_only != NULL)
		return;
	session_record(self, !ai_gui_session_get_busy(self));
	ai_thread_set_queue(self->thread, self->queue);
	session_record_links(self);
	provider = ai_conversation_get_provider(self->conversation);
	if (provider != NULL && AI_IS_PROVIDER(provider))
	{
		g_autofree gchar *name = ai_provider_factory_dup_name(provider);

		ai_thread_set_provider(self->thread, AI_PROVIDER(provider));
		/* a preset has no type of its own, and the type is what that wrote */
		ai_thread_set_field(self->thread, "provider", name);
	}
}

/* ================================================================
 * Provider construction
 * ================================================================ */

/*
 * Apply every `--set` to @provider.
 *
 * A name the provider does not have is an error rather than a silent
 * no-op, for the reason `ai --set` gives: a misspelled knob that is
 * quietly ignored looks exactly like one that had no effect.
 */
static gboolean
session_apply_overrides(
	GObject      *provider,
	gchar       **sets,
	GError      **error
){
	gsize i;

	if (sets == NULL)
		return TRUE;

	for (i = 0; sets[i] != NULL; i++)
	{
		GValue value = G_VALUE_INIT;
		g_autofree gchar *name = NULL;
		const gchar *text;
		const gchar *eq;
		GParamSpec *pspec;

		eq = strchr(sets[i], '=');

		if (eq != NULL)
		{
			name = g_strndup(sets[i], (gsize)(eq - sets[i]));
			text = eq + 1;
		}
		else
		{
			/* A bare `--set NAME` is a boolean switch, as in `ai`. */
			name = g_strdup(sets[i]);
			text = "true";
		}

		g_strstrip(name);

		pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(provider),
		                                     name);

		if (pspec == NULL)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            _("no property '%s' on this provider"), name);
			return FALSE;
		}

		if ((pspec->flags & G_PARAM_WRITABLE) == 0)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            _("property '%s' is read-only"), name);
			return FALSE;
		}

		if (!ai_gui_value_from_string(&value, pspec, text))
		{
			g_value_unset(&value);
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
			            _("cannot parse '%s' for property '%s'"), text, name);
			return FALSE;
		}

		g_object_set_property(provider, name, &value);
		g_value_unset(&value);
	}

	return TRUE;
}

/* Set @name on @provider when it has such a property. */
static void
provider_set(GObject *provider, const gchar *name, gboolean value)
{
	GParamSpec *pspec = g_object_class_find_property(G_OBJECT_GET_CLASS(provider), name);

	if (pspec != NULL && G_IS_PARAM_SPEC_BOOLEAN(pspec))
		g_object_set(provider, name, value, NULL);
}

/* For the sessions that are opened from now on. */
static gboolean keep_processes = TRUE;

/* Whether the command line has a word on @name. */
static gboolean
session_is_overridden(AiGuiSession *self, const gchar *name)
{
	gsize length = strlen(name);
	guint i;

	for (i = 0; self->options->sets != NULL && self->options->sets[i] != NULL; i++)
		if (strncmp(self->options->sets[i], name, length) == 0 &&
		    (self->options->sets[i][length] == '\0' || self->options->sets[i][length] == '='))
			return TRUE;
	return FALSE;
}

void
ai_gui_session_set_keep_process(AiGuiSession *self, gboolean keep)
{
	g_return_if_fail(self == NULL || AI_GUI_IS_SESSION(self));

	if (self == NULL)
		keep_processes = keep;
	else if (self->conversation != NULL && self->options->stream && !session_is_overridden(self, "keep-process"))
		/* off ends the one that waits */
		provider_set(ai_conversation_get_provider(self->conversation), "keep-process", keep);
}

/*
 * Build a provider the way ai-tui does.
 *
 * @initial says whether this is the session's first provider. Only then
 * do the saved application defaults, --continue and the system prompt
 * apply: a mid-session switch starts the new provider native, because
 * ai_conversation_set_provider() is what carries the context across and
 * a resumed native session on the far side would be a second, conflicting
 * history.
 */
static GObject *
session_build_provider(
	AiGuiSession        *self,
	const gchar         *provider_name,
	const gchar         *model,
	const gchar         *effort,
	gboolean             initial,
	GError             **error
){
	const AiGuiOptions *options = self->options;
	g_autoptr(AiConfig) config = ai_config_new();
	g_autofree gchar *name = NULL;
	g_autofree gchar *resolved_model = NULL;
	GObject *provider;

	if (initial)
	{
		if (!ai_provider_factory_resolve_name(config, "ai-gui",
			provider_name != NULL ? provider_name : "default",
			model != NULL ? model : "default",
			&name, &resolved_model, error))
		{
			return NULL;
		}
	}
	else
	{
		name = g_strdup(provider_name);
		resolved_model = g_strdup(model);
	}

	/* A preset takes model and effort on its command line, so they are
	 * part of making it. */
	provider = ai_provider_factory_new_with_model(name, resolved_model, effort, config, error);

	if (provider == NULL)
		return NULL;

	if (AI_IS_CLIENT(provider))
	{
		AiClient *client = AI_CLIENT(provider);

		if (initial && options->system != NULL)
			ai_client_set_system_prompt(client, options->system);

		ai_client_set_max_tokens(client, options->max_tokens);
	}
	else if (AI_IS_CLI_CLIENT(provider))
	{
		AiCliClient *client = AI_CLI_CLIENT(provider);

		/* A long agentic run that is still printing is not a hung child. */
		ai_cli_client_set_process_timeout_ms(client, 0);

		if (initial && options->system != NULL)
			ai_cli_client_set_system_prompt(client, options->system);

		ai_cli_client_set_max_tokens(client, options->max_tokens);

		/* What a dev server or a script started by it is told apart by. */
		ai_cli_client_set_env(client, "AI_GLIB_SESSION", ai_thread_get_id(self->thread));
	}

	/*
	 * What a window can do that a script cannot: put words into a running
	 * turn, and answer a question in the middle of one. Both need the
	 * engine's two-way protocol, and with it a process can stay for the
	 * next turn. A --set below can still say otherwise.
	 */
	if (options->stream)
	{
		GParamSpec *transport = g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "transport");

		provider_set(provider, "steerable", TRUE);
		provider_set(provider, "keep-process", keep_processes);
		/* an agent's own sign-in is run in the terminal panel, after a yes */
		provider_set(provider, "terminal-auth", TRUE);
		if (AI_IS_CODEX_CLI_CLIENT(provider) && transport != NULL && G_IS_PARAM_SPEC_STRING(transport))
			g_object_set(provider, "transport", "app-server", NULL);
	}

	if (initial && options->continue_session)
		provider_set(provider, "continue-session", TRUE);

	if (options->skip_permissions)
		provider_set(provider, "skip-permissions", TRUE);

	if (!session_apply_overrides(provider, options->sets, error))
	{
		g_object_unref(provider);
		return NULL;
	}

	return provider;
}

/* The record of what answers now, for the rows that show it. */
static void
session_note_provider(AiGuiSession *self, GObject *provider)
{
	g_autofree gchar *name = ai_provider_factory_dup_name(provider);

	ai_thread_set_provider(self->thread, AI_PROVIDER(provider));
	ai_thread_set_field(self->thread, "provider", name);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PROVIDER_NAME]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
}

/* ================================================================
 * Signal plumbing
 * ================================================================ */

/*
 * First handler with an opinion wins.
 *
 * Not g_signal_accumulator_first_wins, which halts after the first
 * handler whatever it returned -- a window that answered DEFAULT would
 * then veto every handler behind it. This is the same accumulator the
 * library's own approval signal uses, for the same reason.
 */
static gboolean
approval_accumulator(
	GSignalInvocationHint *hint,
	GValue                *accumulated,
	const GValue          *handler_return,
	gpointer               data
){
	gint answer = g_value_get_int(handler_return);

	if (answer == AI_TOOL_APPROVAL_DEFAULT)
		return TRUE;

	g_value_set_int(accumulated, answer);
	return FALSE;
}

static AiToolApproval
on_approval_requested(
	AiConversation *conversation,
	AiToolUse      *tool_use,
	gpointer        user_data
){
	AiGuiSession *self = user_data;
	g_autoptr(AiGuiSession) keep = g_object_ref(self);
	gint answer = AI_TOOL_APPROVAL_DEFAULT;

	if (self->approve_all || self->options->skip_permissions)
		return AI_TOOL_APPROVAL_ALLOW;

	/* Somebody shows the library's own requests (::interaction): this one
	 * becomes one of them, with the access mode and what was allowed
	 * before taken into account. */
	if (ai_interactive_has_handler(AI_INTERACTIVE(conversation)))
		return AI_TOOL_APPROVAL_DEFAULT;

	/*
	 * INPUT on the dashboard, for as long as somebody is being asked.
	 *
	 * Published before the handler runs because the handler blocks on a
	 * dialog: waiting until it returned would raise the flag only after
	 * the question had already been answered.
	 */
	self->awaiting_approval++;
	ai_gui_session_publish_work(self);

	g_signal_emit(self, signals[SIGNAL_APPROVAL_REQUESTED], 0, tool_use,
	              &answer);

	self->awaiting_approval--;
	ai_gui_session_publish_work(self);

	/* No window to ask in is not consent; DEFAULT would be ALLOW. */
	return answer == AI_TOOL_APPROVAL_DEFAULT
		? AI_TOOL_APPROVAL_DENY : (AiToolApproval)answer;
}

static void
on_agent_finished(
	AiConversation *conversation,
	const gchar    *agent_id,
	gint            state,
	gpointer        user_data
){
	g_signal_emit(user_data, signals[SIGNAL_AGENT_FINISHED], 0, agent_id,
	              state);
}

/* The state is worked out, not kept; told when it is another one. */
static void
session_check_state(AiGuiSession *self)
{
	AiGuiSessionState state = ai_gui_session_get_state(self);

	if (state == self->shown_state)
		return;
	self->shown_state = state;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
}

static void
on_busy_notify(
	GObject    *conversation,
	GParamSpec *pspec,
	gpointer    user_data
){
	g_object_notify_by_pspec(user_data, properties[PROP_BUSY]);
	session_check_state(user_data);
	ai_gui_session_publish_work(user_data);
}

static void
on_activity_notify(
	GObject    *conversation,
	GParamSpec *pspec,
	gpointer    user_data
){
	g_object_notify_by_pspec(user_data, properties[PROP_ACTIVITY]);
	session_check_state(user_data);
	ai_gui_session_publish_work(user_data);
}

static void
on_mode_notify(GObject *conversation, GParamSpec *pspec, gpointer user_data)
{
	AiGuiSession *self = user_data;

	session_set_field(self, "permission-mode",
		ai_permission_mode_to_string(ai_conversation_get_access_mode(self->conversation)));
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ACCESS_MODE]);
}

static void
on_interaction_resolved(AiInteraction *interaction, gpointer user_data)
{
	AiGuiSession *self = user_data;

	session_check_state(self);
	ai_gui_session_publish_work(self);
}

/* Passed on to whoever draws it; the session only notes that it waits. */
static gboolean
on_interaction(AiConversation *conversation, AiInteraction *interaction, gpointer user_data)
{
	AiGuiSession *self = user_data;
	gboolean taken = FALSE;

	g_signal_emit(self, signals[SIGNAL_INTERACTION], 0, interaction, &taken);
	if (taken)
	{
		g_signal_connect_object(interaction, "resolved",
			G_CALLBACK(on_interaction_resolved), self, G_CONNECT_AFTER);
		session_check_state(self);
		ai_gui_session_publish_work(self);
	}
	return taken;
}

static gboolean
on_noted(gpointer user_data)
{
	AiGuiSession *self = user_data;

	session_check_state(self);
	ai_gui_session_publish_work(self);
	return G_SOURCE_REMOVE;
}

/* Sees a request on its way to whoever takes it, and takes nothing. */
static gboolean
on_interaction_passing(AiConversation *conversation, AiInteraction *interaction, gpointer user_data)
{
	g_signal_connect_object(interaction, "resolved", G_CALLBACK(on_interaction_resolved), user_data,
		G_CONNECT_AFTER);
	g_idle_add_full(G_PRIORITY_DEFAULT, on_noted, g_object_ref(user_data), g_object_unref);
	return FALSE;
}

void
ai_gui_session_note_interactions(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (self->open && self->noting_id == 0)
		self->noting_id = g_signal_connect(self->conversation, "interaction",
			G_CALLBACK(on_interaction_passing), self);
}

/*
 * Only while somebody listens here: whether anything listens to the
 * conversation is what an engine is told before a turn, and one that was
 * told it may ask and is then always refused is worse off than one that
 * knows it cannot.
 */
static void
session_connect_interactions(AiGuiSession *self)
{
	gboolean wanted = g_signal_has_handler_pending(self, signals[SIGNAL_INTERACTION], 0, FALSE);

	if (wanted && self->interaction_id == 0)
		self->interaction_id = g_signal_connect(self->conversation, "interaction",
			G_CALLBACK(on_interaction), self);
	else if (!wanted)
		g_clear_signal_handler(&self->interaction_id, self->conversation);
}

static void
session_connect_conversation(AiGuiSession *self)
{
	self->approval_id = g_signal_connect(self->conversation,
		"approval-requested", G_CALLBACK(on_approval_requested), self);
	self->agent_id = g_signal_connect(self->conversation, "agent-finished",
		G_CALLBACK(on_agent_finished), self);
	self->busy_id = g_signal_connect(self->conversation, "notify::busy",
		G_CALLBACK(on_busy_notify), self);
	self->activity_id = g_signal_connect(self->conversation, "notify::activity",
		G_CALLBACK(on_activity_notify), self);
	self->mode_id = g_signal_connect(self->conversation, "notify::access-mode",
		G_CALLBACK(on_mode_notify), self);
	session_connect_interactions(self);
}

/* ================================================================
 * The dashboard record
 * ================================================================ */

/*
 * What this session looks like from the dashboard.
 *
 * Every field the registry keeps is derived here rather than cached as
 * it changes: the sources of truth are the conversation, the executor
 * and the brigade, and a second copy kept in step by hand is a second
 * copy that eventually is not.
 */
void
ai_gui_session_publish_work(AiGuiSession *self)
{
	GObject *provider;
	AiToolExecutor *executor;
	AiBrigade *brigade;
	g_autoptr(GList) agents = NULL;
	g_autofree gchar *native = NULL;
	g_autofree gchar *activity = NULL;
	g_autoptr(GError) error = NULL;
	const gchar *label;
	GList *iter;
	guint active = 0;
	guint completed = 0;
	guint total;
	guint i;
	gboolean attention;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (self->work == NULL || self->conversation == NULL)
		return;

	provider = ai_conversation_get_provider(self->conversation);
	executor = ai_conversation_get_executor(self->conversation);
	brigade = ai_conversation_get_brigade(self->conversation);
	attention = ai_gui_session_get_state(self) == AI_GUI_SESSION_WAITING;

	if (brigade != NULL)
		agents = ai_brigade_list(brigade);

	for (iter = agents; iter != NULL; iter = iter->next)
	{
		AiAgentState state = ai_agent_get_state(iter->data);

		if (state >= AI_AGENT_STATE_QUEUED && state <= AI_AGENT_STATE_BLOCKED)
			active++;

		if (state == AI_AGENT_STATE_WAITING_INPUT)
			attention = TRUE;
	}

	total = ai_tool_executor_get_n_todos(executor);

	for (i = 0; i < total; i++)
	{
		AiTodoState state;

		ai_tool_executor_get_todo_fields(executor, i, NULL, &state);

		if (state == AI_TODO_COMPLETED)
			completed++;
	}

	if (provider != NULL &&
	    g_object_class_find_property(G_OBJECT_GET_CLASS(provider),
	                                 "session-id") != NULL)
	{
		g_object_get(provider, "session-id", &native, NULL);
	}

	label = ai_conversation_get_activity(self->conversation);
	activity = g_strdup_printf("%s / %u background / %u/%u todos / %"
		G_GINT64_FORMAT "s",
		label != NULL && *label != '\0' ? label : "Ready", active,
		completed, total,
		ai_conversation_get_activity_elapsed(self->conversation)
			/ G_USEC_PER_SEC);

	g_object_set(self->work,
		"provider", ai_gui_session_get_provider_id(self),
		"model", ai_gui_session_get_model(self) != NULL ? ai_gui_session_get_model(self) : "",
		"provider-session", native != NULL ? native : "",
		"activity", activity,
		"title", ai_gui_session_get_title(self),
		"loop-owner", self->loops != NULL ? ai_loop_runner_get_owner(self->loops) : "",
		NULL);

	ai_work_session_update(self->work,
		self->sending || ai_conversation_get_busy(self->conversation) ||
			ai_prompt_queue_get_length(self->queue) != 0,
		attention, active, self->work_outcome);
	/* What a search for is:waiting reads. */
	if (!self->fork_native)
		ai_thread_set_field(self->thread, "status", ai_work_session_get_field(self->work, "status"));

	if (!ai_work_session_save(self->work, self->work_directory, TRUE, &error))
	{
		/*
		 * g_debug: a state directory that will not take a write is the
		 * machine, not a bug here, and the dashboard degrades to showing
		 * this session as disconnected rather than failing a turn.
		 */
		g_debug("ai-gui: cannot publish the dashboard record: %s",
		        error->message);
	}
}

void
ai_gui_session_release_work(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (self->work == NULL)
		return;

	/* Metadata is kept, liveness is not: the row stays visible and
	 * resumable rather than vanishing when a window closes. */
	ai_work_session_save(self->work, self->work_directory, FALSE, NULL);
}

static gboolean
on_heartbeat(gpointer user_data)
{
	AiGuiSession *self = user_data;

	ai_gui_session_publish_work(self);

	/* What a crash now would cost. */
	if (ai_gui_session_get_busy(self))
	{
		guint before = ai_thread_get_n_blocks(self->thread);

		session_record(self, FALSE);
		if (ai_thread_get_n_blocks(self->thread) != before)
			session_save(self);
	}

	/* "next in 4m" goes stale with nobody touching the schedule. */
	if (self->loops != NULL)
		on_loops_changed(self->loops, self);

	return G_SOURCE_CONTINUE;
}

static void
session_start_heartbeat(AiGuiSession *self)
{
	if (self->heartbeat != NULL)
		return;

	/*
	 * Three seconds, against the registry's fifteen-second expiry.
	 *
	 * Held as a #GSource and destroyed with g_source_destroy(), never by
	 * id — see the main-context note in AGENTS.md for why an id from one
	 * context names a different source in another.
	 */
	self->heartbeat = g_timeout_source_new_seconds(3);
	g_source_set_callback(self->heartbeat, on_heartbeat, self, NULL);
	g_source_attach(self->heartbeat, g_main_context_get_thread_default());
}

/*
 * The project identity, with the notify the sidebar re-groups on.
 *
 * Every path that can change it goes through here so there is exactly
 * one place that decides what "never NULL, never empty" means: a session
 * whose group heading vanished would take its row out of the list.
 */
static void
session_set_project(
	AiGuiSession *self,
	const gchar  *project
){
	const gchar *value = project != NULL && *project != '\0'
		? project : self->working_directory;

	if (g_strcmp0(self->project, value) == 0)
		return;

	g_free(self->project);
	self->project = g_strdup(value != NULL ? value : "");
	session_set_field(self, "project", self->project);

	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PROJECT]);
}

/* The issues and pull requests it was linked to. */
static void
session_restore_links(AiGuiSession *self)
{
	guint i;

	for (i = 0; i < ai_thread_get_n_links(self->thread); i++)
	{
		const gchar *url = NULL;
		const gchar *relationship = NULL;

		if (ai_thread_get_link(self->thread, i, &url, &relationship, NULL, NULL))
			ai_work_session_add_link_full(self->work, url,
				relationship != NULL ? relationship : "related", NULL);
	}
}

/* And back into the record, both ways: a link may have been taken off. */
static void
session_record_links(AiGuiSession *self)
{
	g_auto(GStrv) links = NULL;
	guint i;

	if (self->work == NULL)
		return;
	links = ai_work_session_dup_links(self->work);
	for (i = ai_thread_get_n_links(self->thread); i > 0; i--)
	{
		const gchar *url = NULL;

		if (ai_thread_get_link(self->thread, i - 1, &url, NULL, NULL, NULL) &&
			!g_strv_contains((const gchar * const *)links, url))
		{
			g_autofree gchar *gone = g_strdup(url);

			ai_thread_remove_link(self->thread, gone);
		}
	}
	for (i = 0; links[i] != NULL; i++)
		ai_thread_add_link(self->thread, links[i],
			ai_work_session_get_link_relationship(self->work, links[i]),
			ai_work_session_get_link_title(self->work, links[i]),
			ai_work_session_get_link_state(self->work, links[i]));
}

static void
on_work_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiSession *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiWorkSession) work = ai_gui_work_new_finish(result, &error);

	if (work == NULL)
	{
		g_debug("ai-gui: no dashboard record for this session: %s",
		        error != NULL ? error->message : "cancelled");
		g_object_unref(self);
		return;
	}

	/* closed again while git was answering */
	if (self->conversation == NULL)
	{
		g_object_unref(self);
		return;
	}
	session_set_field(self, "branch", ai_work_session_get_field(work, "branch"));

	/*
	 * The record was made with the session; git has now said where it is.
	 * After a /cwd as well: the record moves rather than a second identity
	 * appearing beside it. The id, the links and the title somebody
	 * attached are all in the one being kept.
	 */
	g_object_set(self->work,
		"directory", ai_work_session_get_field(work, "directory"),
		"project", ai_work_session_get_field(work, "project"),
		"branch", ai_work_session_get_field(work, "branch"),
		NULL);
	if (self->work_lock < 0)
	{
		g_autoptr(GError) claim_error = NULL;

		self->work_lock = ai_gui_work_claim(self->work_directory,
			ai_work_session_get_id(self->work), &claim_error);
		if (self->work_lock < 0)
			g_signal_emit(self, signals[SIGNAL_NOTICE], 0,
				_("This conversation is open in another window or terminal as well."));
		session_start_heartbeat(self);
	}

	ai_gui_session_publish_work(self);
	session_set_project(self,
		ai_work_session_get_field(self->work, "project"));

	g_object_unref(self);
}

void
ai_gui_session_set_work_directory(
	AiGuiSession *self,
	const gchar  *directory
){
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	g_free(self->work_directory);
	self->work_directory = directory != NULL ? g_strdup(directory)
		: ai_work_session_default_directory();
}

AiWorkSession *
ai_gui_session_get_work(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->work;
}

gboolean
ai_gui_session_adopt_work(
	AiGuiSession  *self,
	AiWorkSession *work,
	GError       **error
){
	gint lock;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	g_return_val_if_fail(AI_IS_WORK_SESSION(work), FALSE);

	lock = ai_gui_work_claim(self->work_directory,
	                         ai_work_session_get_id(work), error);

	if (lock < 0)
		return FALSE;

	/*
	 * The adopted record replaces whatever registration was in flight.
	 * Cancelling it first is what stops the worker from installing a
	 * second identity a moment later and orphaning this one.
	 */
	g_cancellable_cancel(self->work_cancellable);

	if (self->work_lock >= 0)
		g_close(self->work_lock, NULL);

	self->work_lock = lock;
	g_set_object(&self->work, work);
	g_object_set(self->conversation, "work-session", self->work, NULL);

	/* A recovered record must never keep a previous terminal's target:
	 * this session is a window, not that pane. */
	g_object_set(self->work, "socket", "", "pane", "", NULL);

	session_start_heartbeat(self);
	ai_gui_session_publish_work(self);
	session_set_project(self,
		ai_work_session_get_field(self->work, "project"));

	return TRUE;
}

/* ================================================================
 * Construction
 * ================================================================ */

static void
session_touch(AiGuiSession *self)
{
	ai_thread_record_activity(self->thread, g_get_real_time());
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_UPDATED_AT]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LIFECYCLE]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_UNREAD]);
}

/*
 * The harness layer, built even when --no-expand was given.
 *
 * /help and the listings are how somebody works out why their file is not
 * being found, and that is exactly the moment they will have turned
 * expansion off. ai-tui makes the same call.
 */
static void
session_build_harness(AiGuiSession *self, AiResourceRegistry *scanned)
{
	if (scanned != NULL)
		self->registry = g_object_ref(scanned);
	else
	{
		self->registry = ai_resource_registry_new();
		ai_resource_registry_set_working_directory(self->registry,
		                                           self->working_directory);
		ai_resource_registry_scan(self->registry);
	}
	ai_resource_registry_set_watching(self->registry, TRUE);

	self->commands = ai_command_set_new(self->registry);
	self->completion = ai_completion_context_new(self->commands,
	                                             self->working_directory);

	ai_conversation_set_command_set(self->conversation, self->commands);
	ai_conversation_set_working_directory(self->conversation,
	                                      self->working_directory);
}

/*
 * Ask for this directory's project identity, off the main thread.
 *
 * Run again whenever the working directory changes: ai_work_session_new()
 * shells out to git twice and its own documentation says to keep that off
 * a UI thread, which is the whole reason the sidebar cannot simply
 * compute the group it is drawing.
 *
 * The reference is held for the call. A session closed while git is still
 * answering must still have somewhere for the result to land.
 */
static void
session_register_work(AiGuiSession *self)
{
	/* At once, and before a first turn can start: that reads the linked
	 * issues. What needs git comes later. */
	if (self->work == NULL)
	{
		self->work = g_object_new(AI_TYPE_WORK_SESSION, "directory", self->working_directory,
			"project", ai_gui_session_get_project(self), NULL);
		/* The same one as last time: checkpoints, agents and the lock are
		 * filed under it. */
		ai_work_session_set_id(self->work, ai_thread_get_id(self->thread));
		session_restore_links(self);
		g_object_set(self->conversation, "work-session", self->work, NULL);
	}
	ai_gui_work_new_async(self->working_directory, self->work_cancellable,
	                      on_work_ready, g_object_ref(self));
}

/* ================================================================
 * Loops and goals
 * ================================================================ */

/*
 * The same answer ai-tui gives: a scheduled turn waits for anything in
 * flight -- a turn, a queued follow-up, an approval somebody has not
 * answered -- and fires once when it clears.
 */
static gboolean
on_loops_should_wait(AiLoopRunner *runner, gpointer user_data)
{
	AiGuiSession *self = user_data;

	return self->sending || ai_conversation_get_busy(self->conversation) ||
	       ai_prompt_queue_get_length(self->queue) != 0 || ai_prompt_queue_get_paused(self->queue) || self->awaiting_approval > 0;
}

static gboolean
on_loops_fire(AiLoopRunner *runner, const gchar *id, const gchar *text, gboolean expand, gpointer user_data)
{
	AiGuiSession *self = user_data;

	self->scheduled = TRUE;
	session_dispatch(self, text, NULL, expand);
	self->scheduled = FALSE;
	return self->sending;
}

static void
session_loop_note(AiGuiSession *self, const gchar *text)
{
	session_note(self, AI_VIEW_STATUS_INFO, text, TRUE);
}

static void
on_loops_notice(AiLoopRunner *runner, const gchar *text, gpointer user_data)
{
	session_loop_note(user_data, text);
}

static void
on_loops_changed(AiLoopRunner *runner, gpointer user_data)
{
	AiGuiSession     *self = user_data;
	g_autofree gchar *summary = ai_gui_session_dup_loop_summary(self);

	if (g_strcmp0(summary, self->loop_summary) != 0)
	{
		g_free(self->loop_summary);
		self->loop_summary = g_steal_pointer(&summary);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LOOPS]);
	}
}

/*
 * Keyed by this session's own id, which -- unlike the dashboard record's
 * -- survives a restart. That is what brings a session's loops back when
 * the application is opened again.
 *
 * A second window does not take a schedule another process already
 * claimed: it would fire every prompt twice. The caller shows the
 * returned line, the same sentence ai-tui uses, so the window says it
 * started without them.
 *
 * Returns: (transfer full) (nullable): that line, or %NULL
 */
static gchar *
session_open_loops(AiGuiSession *self)
{
	g_autoptr(GError) error = NULL;
	gchar            *notice = NULL;

	ai_loop_schedule_set_commands(ai_loop_runner_get_schedule(self->loops), self->commands);
	ai_loop_runner_set_working_directory(self->loops, self->working_directory);

	if (!ai_loop_runner_open(self->loops, NULL, ai_thread_get_id(self->thread), g_get_real_time(), &error))
	{
		if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
		{
			notice = g_strdup(_("That session's loops and goals are running in another window; "
			                  "this one starts without them."));
		}
		else
		{
			notice = g_strdup_printf(_("Could not restore loops and goals: %s"), error->message);
		}

		g_debug("ai-gui: %s", notice);
	}

	ai_loop_runner_start(self->loops);
	return notice;
}

AiLoopRunner *
ai_gui_session_get_loops(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->loops;
}

void
ai_gui_session_forget_loops(AiGuiSession *self)
{
	g_autofree gchar *owner = NULL;
	g_autoptr(GError) error = NULL;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (self->loops != NULL)
	{
		ai_loop_runner_stop(self->loops);
		owner = g_strdup(ai_loop_runner_get_owner(self->loops));
		ai_loop_runner_close(self->loops);
	}
	if (owner == NULL)
		owner = g_strdup(ai_thread_get_id(self->thread));

	if (owner != NULL && !ai_loop_store_remove(NULL, owner, &error))
		g_debug("ai-gui: could not delete the schedule for %s: %s", owner, error->message);
}

gchar *
ai_gui_session_dup_loop_summary(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	if (self->loops == NULL)
		return g_strdup(self->loop_summary);
	return ai_loop_schedule_dup_summary(ai_loop_runner_get_schedule(self->loops), g_get_real_time());
}

gboolean
ai_gui_session_has_loops(AiGuiSession *self)
{
	g_autofree gchar *summary = ai_gui_session_dup_loop_summary(self);

	return summary != NULL;
}

static void
on_mcp_started(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_mcp_tools_start_finish(AI_MCP_TOOLS(source), result, &error) &&
		!g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) && self->mcp == AI_MCP_TOOLS(source))
	{
		g_autofree gchar *text = g_strdup_printf("MCP servers: %s", error->message);

		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, text);
	}
}

/* The person's own words, then what the servers say about themselves,
 * which is labelled as theirs. */
static void
session_sync_system(AiGuiSession *self)
{
	g_autofree gchar *servers = self->mcp != NULL ? ai_mcp_tools_dup_instructions(self->mcp) : NULL;
	g_autofree gchar *whole = NULL;

	if (self->conversation == NULL)
		return;
	if (servers == NULL || *servers == '\0')
		whole = g_strdup(self->base_system);
	else
		whole = self->base_system != NULL ? g_strdup_printf("%s\n\n%s", self->base_system, servers) : g_strdup(servers);
	if (g_strcmp0(whole, ai_conversation_get_system_prompt(self->conversation)) != 0)
		ai_conversation_set_system_prompt(self->conversation, whole);
}

const gchar *
ai_gui_session_get_system(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->base_system;
}

void
ai_gui_session_set_system(AiGuiSession *self, const gchar *text)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_str(&self->base_system, text != NULL && *text != '\0' ? text : NULL);
	g_set_str(&self->options->system, self->base_system);
	session_sync_system(self);
}

static void
on_mcp_tools_changed(AiMcpTools *mcp, gpointer user_data)
{
	session_sync_system(user_data);
}

/* Servers as tools, where the tools run here. A wrapped CLI runs its own. */
static void
session_start_mcp(AiGuiSession *self)
{
	GObject *provider = ai_conversation_get_provider(self->conversation);

	if (self->mcp != NULL || AI_IS_CLI_CLIENT(provider) ||
		!ai_conversation_get_local_tools(self->conversation))
		return;
	self->mcp = ai_mcp_tools_new(self->working_directory);
	g_signal_connect_object(self->mcp, "tools-changed", G_CALLBACK(on_mcp_tools_changed), self, 0);
	ai_mcp_tools_set_executor(self->mcp, ai_conversation_get_executor(self->conversation));
	/* gui/ai-gui-html.c, where there is one: pages a server may show */
	if (ai_gui_html_watch_servers != NULL)
		ai_gui_html_watch_servers(self->mcp);
	ai_mcp_tools_start_async(self->mcp, self->open_cancellable, on_mcp_started, g_object_ref(self));
}

static void
on_agents_restored(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(GError) error = NULL;
	gint n = ai_brigade_restore_finish(AI_BRIGADE(source), result, &error);

	if (self->conversation == NULL)
		return;
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_BUSY))
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0,
			_("This conversation's agents belong to another window; new ones are not saved here."));
	else if (error != NULL && !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, error->message);
	else if (n > 0)
	{
		g_autoptr(GList) agents = ai_brigade_list(AI_BRIGADE(source));
		GList *iter;
		guint interrupted = 0;

		for (iter = agents; iter != NULL; iter = iter->next)
			if (ai_agent_get_state(iter->data) == AI_AGENT_STATE_INTERRUPTED)
				interrupted++;
		if (interrupted > 0)
		{
			g_autofree gchar *text = g_strdup_printf(interrupted == 1
				? _("%u agent was interrupted. The agents panel can resume it.")
				: _("%u agents were interrupted. The agents panel can resume them."), interrupted);

			session_note(self, AI_VIEW_STATUS_INFO, text, FALSE);
		}
	}
}

static void
session_start_agents(AiGuiSession *self, AiConfig *config)
{
	AiBrigade *brigade;
	g_autoptr(AiFileAgentStore) store = NULL;
	g_autoptr(AiWorktreeIsolation) isolation = NULL;
	g_autoptr(GError) error = NULL;

	if (!self->options->agents)
		return;
	brigade = ai_conversation_enable_background_agents(self->conversation, AI_GUI_AGENT_MAX);
	if (brigade == NULL)
		return;
	/* Sandboxes are worktrees named after this session, which is what finds
	 * them again after a restart.  Both are there before an agent is. */
	isolation = ai_worktree_isolation_new(self->working_directory, ai_thread_get_id(self->thread));
	ai_brigade_set_isolation(brigade, AI_AGENT_ISOLATION(isolation));
	if (ai_ssh_machines_add(brigade, config, &error) < 0)
		session_note(self, AI_VIEW_STATUS_ERROR, error->message, FALSE);
	store = ai_file_agent_store_new_for_session(ai_thread_get_id(self->thread));
	if (store == NULL)
		return;
	ai_brigade_set_store(brigade, AI_AGENT_STORE(store));
	ai_brigade_restore_async(brigade, self->open_cancellable, on_agents_restored, g_object_ref(self));
}

/* What it asked before it runs: as it was, else as it was configured. */
static void
session_start_mode(AiGuiSession *self, AiConfig *config)
{
	AiPermissionMode mode = AI_PERMISSION_MODE_DEFAULT;
	g_autofree gchar *reason = NULL;
	const gchar *word = ai_thread_get_field(self->thread, "permission-mode");

	if (self->options->skip_permissions)
		mode = AI_PERMISSION_MODE_FULL_ACCESS;
	else if (word == NULL || !ai_permission_mode_from_string(word, &mode))
	{
		word = self->options->permission_mode != NULL ? self->options->permission_mode
			: ai_config_get_permission_mode(config, "ai-gui");
		if (word != NULL)
			ai_permission_mode_from_string(word, &mode);
	}
	if (mode_too_loose(mode) && ai_gui_session_get_external(self))
	{
		ai_gui_session_supports_access_mode(self, mode, &reason);
		session_note(self, AI_VIEW_STATUS_INFO, reason, FALSE);
		g_clear_pointer(&reason, g_free);
		mode = mode == AI_PERMISSION_MODE_DEFAULT ? AI_PERMISSION_MODE_SUPERVISED : AI_PERMISSION_MODE_ACCEPT_EDITS;
		self->approve_all = FALSE;
		self->options->skip_permissions = FALSE;
	}
	if (mode == AI_PERMISSION_MODE_DEFAULT)
		return;
	ai_conversation_set_access_mode(self->conversation, mode, &reason);
	g_set_str(&self->access_note, reason);
	if (reason != NULL)
		session_note(self, AI_VIEW_STATUS_INFO, reason, FALSE);
}

static void
session_configure(AiGuiSession *self, AiResourceRegistry *registry)
{
	g_autoptr(AiConfig) config = NULL;

	ai_conversation_set_stream(self->conversation, self->options->stream);
	ai_conversation_set_max_tokens(self->conversation,
	                               self->options->max_tokens);

	g_free(self->base_system);
	self->base_system = g_strdup(self->options->system);
	if (self->options->system != NULL)
		ai_conversation_set_system_prompt(self->conversation,
		                                  self->options->system);

	if (self->options->local_tools)
		ai_conversation_set_local_tools(self->conversation, TRUE);

	session_build_harness(self, registry);
	session_connect_conversation(self);
	/* Nothing that runs by itself, and nothing that is written. */
	if (self->read_only != NULL)
		return;
	session_connect_context(self);
	if (self->approvals != NULL)
		ai_conversation_set_approval_store(self->conversation, self->approvals,
			ai_gui_session_get_project(self));
	config = ai_config_new();
	ai_conversation_apply_config(self->conversation, config);
	/* On a worker; outside git it does nothing. */
	if (self->checkpoints == NULL)
		self->checkpoints = ai_checkpoint_store_new(self->working_directory, ai_thread_get_id(self->thread));
	ai_checkpoint_store_tidy_async(self->checkpoints, config, self->open_cancellable, NULL, NULL);
	session_start_mode(self, config);
	session_start_agents(self, config);
	session_start_mcp(self);
	session_register_work(self);
}

/* ================================================================
 * The history
 * ================================================================ */

/*
 * What the model is told of what was said before.
 *
 * A wrapped CLI with a session of its own brings its history along, which
 * is more than the messages say. Everything else is given the messages.
 */
static void
session_restore_messages(AiGuiSession *self)
{
	GObject *provider = ai_conversation_get_provider(self->conversation);
	g_autofree gchar *native = NULL;
	g_autoptr(GError) error = NULL;

	if (g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "session-id") != NULL)
		g_object_get(provider, "session-id", &native, NULL);
	if (native != NULL && *native != '\0')
		return;
	if (ai_thread_get_n_messages(self->thread) > 0 &&
		ai_conversation_set_messages(self->conversation, ai_thread_get_messages(self->thread), &error))
		return;
	if (error != NULL)
		g_debug("ai-gui: the history was not restored: %s", error->message);
	if (ai_thread_get_n_blocks(self->thread) > 0)
		session_note(self, AI_VIEW_STATUS_INFO,
			_("Restored for reading. The model has not been told about it."), FALSE);
}

/*
 * The history is not what it was with a turn added: it was compacted,
 * rewound or emptied. What the record holds of it is replaced. The
 * transcript stays whole after a compaction, and is cut after a rewind.
 */
static void
on_history_changed(AiConversation *conversation, AiHistoryChange change, gpointer user_data)
{
	AiGuiSession *self = user_data;
	AiTranscript *transcript = ai_conversation_get_transcript(conversation);
	GList *messages = ai_conversation_get_messages(conversation);
	guint n_blocks;
	guint i;

	if (self->loading || change == AI_HISTORY_RESTORED)
		return;
	if (change == AI_HISTORY_REWOUND || change == AI_HISTORY_CLEARED)
	{
		n_blocks = 0;
		for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
			if (g_object_get_data(G_OBJECT(ai_transcript_get_block(transcript, i)), "ai-gui-note") == NULL)
				n_blocks++;
		ai_thread_truncate(self->thread, ai_thread_get_n_messages(self->thread),
			MIN(n_blocks, ai_thread_get_n_blocks(self->thread)));
		self->blocks_done = ai_transcript_get_n_blocks(transcript);
	}
	ai_thread_set_messages(self->thread, messages, g_get_real_time());
	self->messages_done = g_list_length(messages);
	session_save(self);
}

/* Not while something is about to be sent: it would wait for it. */
static gboolean
on_hold_compaction(AiConversation *conversation, gpointer user_data)
{
	AiGuiSession *self = user_data;

	return self->queue != NULL && ai_prompt_queue_get_length(self->queue) > 0;
}

/* ---- A usage limit ---- */

static gboolean
on_limits_should_wait(AiLimitRecovery *limits, gpointer user_data)
{
	return on_loops_should_wait(NULL, user_data);
}

static gboolean
on_limits_resume(AiLimitRecovery *limits, const gchar *prompt, gpointer user_data)
{
	AiGuiSession *self = user_data;

	self->scheduled = TRUE;
	session_dispatch(self, prompt, NULL, FALSE);
	self->scheduled = FALSE;
	return self->sending;
}

static void
on_limits_changed(AiLimitRecovery *limits, gpointer user_data)
{
	g_signal_emit(user_data, signals[SIGNAL_LIMITS], 0);
}

static void
session_start_limits(AiGuiSession *self)
{
	self->limits = ai_limit_recovery_new(NULL, ai_thread_get_id(self->thread));
	g_signal_connect(self->limits, "should-wait", G_CALLBACK(on_limits_should_wait), self);
	g_signal_connect(self->limits, "resume", G_CALLBACK(on_limits_resume), self);
	g_signal_connect(self->limits, "changed", G_CALLBACK(on_limits_changed), self);
	ai_limit_recovery_load_async(self->limits, self->open_cancellable, NULL, NULL);
	ai_limit_recovery_start(self->limits);
}

AiLimitRecovery *
ai_gui_session_get_limits(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->limits;
}

/* What the conversation does by itself after a turn: writes down what was
 * used, and says how full the context is. */
static void
session_connect_context(AiGuiSession *self)
{
	self->history_id = g_signal_connect(self->conversation, "history-changed",
		G_CALLBACK(on_history_changed), self);
	g_signal_connect(self->conversation, "hold-compaction", G_CALLBACK(on_hold_compaction), self);
	if (ai_conversation_get_local_tools(self->conversation))
		g_object_set(self->conversation, "history-tools", TRUE, NULL);
	session_start_limits(self);
	if (self->catalog != NULL)
		ai_conversation_set_model_catalog(self->conversation, self->catalog);
	if (self->ledger != NULL)
		ai_conversation_set_usage_ledger(self->conversation, self->ledger, ai_thread_get_id(self->thread),
			ai_gui_session_get_project(self));
	if (self->generator != NULL)
		ai_conversation_set_text_generator(self->conversation, self->generator);
}

static void
session_drop_context(AiGuiSession *self)
{
	g_clear_signal_handler(&self->history_id, self->conversation);
	if (self->limits == NULL)
		return;
	g_signal_handlers_disconnect_by_func(self->conversation, G_CALLBACK(on_hold_compaction), self);
	g_signal_handlers_disconnect_by_data(self->limits, self);
	ai_limit_recovery_stop(self->limits);
	g_clear_object(&self->limits);
}

static void
on_queue_notify(GObject *queue, GParamSpec *pspec, gpointer user_data)
{
	AiGuiSession *self = user_data;

	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);
	session_check_state(self);
	session_save(self);
}

/* What was on screen, and what was not sent. */
static void
session_restore(AiGuiSession *self)
{
	AiTranscript *transcript = ai_conversation_get_transcript(self->conversation);
	guint n = ai_thread_get_n_blocks(self->thread);
	guint i;

	self->loading = TRUE;
	for (i = 0; i < n; i++)
	{
		g_autoptr(AiViewBlock) block = ai_thread_dup_view_block(self->thread, i);
		gint64 when = 0;

		if (block == NULL)
			continue;
		ai_view_block_set_complete(block, TRUE);
		if (ai_thread_get_block(self->thread, i, NULL, NULL, &when) && when > 0)
			ai_view_block_set_times(block, when, ai_view_block_get_finished_at(block) > when
				? ai_view_block_get_finished_at(block) : when);
		ai_transcript_append(transcript, block);
	}
	session_restore_messages(self);
	self->blocks_done = ai_transcript_get_n_blocks(transcript);
	self->messages_done = g_list_length(ai_conversation_get_messages(self->conversation));
	/* It was waiting for a turn that ended with the program that held it. */
	if (ai_thread_load_queue(self->thread, self->queue) == 0)
		ai_prompt_queue_set_paused(self->queue, FALSE);
	self->loading = FALSE;
}

/* Everything that runs, made. */
static gboolean
session_go_live(AiGuiSession *self, AiResourceRegistry *registry, GError **error)
{
	const gchar *native = ai_thread_get_field(self->thread, "native-session-id");
	const gchar *account = ai_thread_get_field(self->thread, "account");
	g_autofree gchar *notice = NULL;
	GObject *provider;

	/* A session id beats --continue: they are two answers to "which
	 * session", and this one was chosen. */
	if (native != NULL)
		self->options->continue_session = FALSE;
	provider = session_build_provider(self, ai_thread_get_field(self->thread, "provider"),
		ai_thread_get_field(self->thread, "model"), ai_thread_get_field(self->thread, "effort"),
		TRUE, error);
	if (provider == NULL)
		return FALSE;
	if (account != NULL && AI_IS_CLI_CLIENT(provider) &&
		!ai_cli_client_set_config_dir(AI_CLI_CLIENT(provider), account, error))
	{
		/* never on somebody else's account instead */
		g_object_unref(provider);
		return FALSE;
	}
	if (g_strcmp0(ai_thread_get_field(self->thread, "status"), "FORK") == 0)
		self->fork_native = TRUE;
	if (native != NULL && g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "session-id") != NULL)
	{
		g_object_set(provider, "session-id", native, NULL);
		if (self->fork_native)
			provider_set(provider, "fork-session", TRUE);
	}

	self->conversation = ai_conversation_new(provider);
	self->open = TRUE;
	self->queue = ai_prompt_queue_new();
	g_signal_connect(self->queue, "notify::length", G_CALLBACK(on_queue_notify), self);
	self->work_cancellable = g_cancellable_new();
	g_clear_object(&self->open_cancellable);
	self->open_cancellable = g_cancellable_new();
	self->loops = ai_loop_runner_new();
	g_signal_connect(self->loops, "should-wait", G_CALLBACK(on_loops_should_wait), self);
	g_signal_connect(self->loops, "fire", G_CALLBACK(on_loops_fire), self);
	g_signal_connect(self->loops, "notice", G_CALLBACK(on_loops_notice), self);
	g_signal_connect(self->loops, "changed", G_CALLBACK(on_loops_changed), self);
	session_note_provider(self, provider);
	g_object_unref(provider);

	session_restore(self);
	session_configure(self, registry);
	if (self->read_only == NULL)
	{
		notice = session_open_loops(self);
		session_note(self, AI_VIEW_STATUS_INFO, notice, FALSE);
		on_loops_changed(self->loops, self);
	}

	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_OPEN]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BUSY]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);
	session_check_state(self);
	if (self->read_only != NULL)
		session_follow_begin(self);
	return TRUE;
}

AiGuiSession *
ai_gui_session_new_for_thread(AiThread *thread, const AiGuiOptions *options)
{
	AiGuiSession *self;
	const gchar *directory;

	g_return_val_if_fail(AI_IS_THREAD(thread), NULL);
	g_return_val_if_fail(options != NULL, NULL);

	self = g_object_new(AI_GUI_TYPE_SESSION, NULL);
	self->thread = g_object_ref(thread);
	self->options = ai_gui_options_copy(options);
	self->approve_all = options->approve_all;
	/* The record names its own provider and model; what this run was
	 * started with is for new conversations. */
	g_clear_pointer(&self->options->provider, g_free);
	g_clear_pointer(&self->options->model, g_free);
	directory = ai_thread_get_field(thread, "directory");
	if (directory == NULL)
		directory = options->working_directory;
	self->working_directory = directory != NULL ? g_strdup(directory) : g_get_current_dir();
	self->project = g_strdup(ai_thread_get_field(thread, "project"));
	self->shown_state = ai_gui_session_get_state(self);
	return self;
}

AiGuiSession *
ai_gui_session_new(
	const AiGuiOptions  *options,
	const gchar         *provider_name,
	const gchar         *model,
	GError             **error
){
	g_autoptr(AiThread) thread = ai_thread_new(NULL);
	g_autoptr(AiGuiSession) self = NULL;
	gint64 now = g_get_real_time();

	g_return_val_if_fail(options != NULL, NULL);

	ai_thread_set_field(thread, "provider", provider_name);
	ai_thread_set_field(thread, "model", model);
	ai_thread_set_field(thread, "effort", options->effort);
	ai_thread_set_field(thread, "directory", options->working_directory);
	ai_thread_record_activity(thread, now);
	ai_thread_mark_seen(thread, now);
	self = ai_gui_session_new_for_thread(thread, options);
	ai_thread_set_field(thread, "directory", self->working_directory);
	if (!session_go_live(self, NULL, error))
		return NULL;
	return g_steal_pointer(&self);
}

/* ================================================================
 * Opening and closing
 * ================================================================ */

static void
session_opened(AiGuiSession *self, GError *error)
{
	g_autoptr(AiGuiSession) hold = g_object_ref(self);
	GList *waiting = (GList *)g_steal_pointer(&self->opening);
	GList *iter;

	for (iter = waiting; iter != NULL; iter = iter->next)
	{
		if (error != NULL)
			g_task_return_error(iter->data, g_error_copy(error));
		else
			g_task_return_boolean(iter->data, TRUE);
	}
	g_list_free_full(waiting, g_object_unref);
	g_clear_error(&error);
}

static void
scan_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	AiResourceRegistry *registry = ai_resource_registry_new();

	/* Nobody else has it yet: the walk over the command directories is
	 * done here and the object handed over. */
	ai_resource_registry_set_working_directory(registry, data);
	ai_resource_registry_scan(registry);
	g_task_return_pointer(task, registry, g_object_unref);
}

static void
on_scanned(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(AiResourceRegistry) registry = NULL;
	GError *error = NULL;

	registry = g_task_propagate_pointer(G_TASK(result), &error);
	if (error == NULL && !self->open)
		session_go_live(self, registry, &error);
	session_opened(self, error);
}

static void
session_scan(AiGuiSession *self)
{
	g_autoptr(GTask) task = g_task_new(NULL, self->open_cancellable, on_scanned, g_object_ref(self));

	g_task_set_task_data(task, g_strdup(self->working_directory), g_free);
	g_task_run_in_thread(task, scan_thread);
}

static void
on_thread_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	GError *error = NULL;
	g_autoptr(AiThread) thread = ai_thread_store_load_finish(AI_THREAD_STORE(source), result, &error);

	if (thread == NULL)
	{
		session_opened(self, error);
		return;
	}
	ai_gui_session_take_thread(self, thread);
	session_scan(self);
}

static void
session_load(AiGuiSession *self)
{
	if (self->threads != NULL && (!ai_thread_get_complete(self->thread) || self->reload))
	{
		self->reload = FALSE;
		ai_thread_store_load_async(self->threads, ai_thread_get_id(self->thread), self->open_cancellable,
			on_thread_loaded, g_object_ref(self));
	}
	else
		session_scan(self);
}

static void
session_take_claim(AiGuiSession *self, AiGuiClaim *claim)
{
	g_autofree gchar *reason = ai_gui_claim_dup_reason(claim);
	gboolean background = claim->fd < 0 && claim->holder == NULL && claim->error == NULL;

	if (claim->fd >= 0)
		self->claim = ai_gui_claim_steal_fd(claim);
	if (g_strcmp0(reason, self->read_only) == 0 && background == self->background)
		return;
	g_set_str(&self->read_only, reason);
	self->background = background;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_READ_ONLY]);
}

static void
on_claimed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	GError *error = NULL;
	g_autoptr(AiGuiClaim) claim = ai_gui_claim_finish(result, &error);

	if (claim == NULL || g_cancellable_is_cancelled(self->open_cancellable))
	{
		if (error == NULL)
			error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_CANCELLED, _("Closed again"));
		session_opened(self, error);
		return;
	}
	session_take_claim(self, claim);
	session_load(self);
}

void
ai_gui_session_open_async(
	AiGuiSession        *self,
	AiThreadStore       *threads,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	GTask *task;
	gboolean first;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	task = g_task_new(self, cancellable, callback, user_data);
	if (self->open)
	{
		g_task_return_boolean(task, TRUE);
		g_object_unref(task);
		return;
	}
	first = self->opening == NULL;
	self->opening = g_list_append(self->opening, task);
	if (!first)
		return;
	g_clear_object(&self->open_cancellable);
	self->open_cancellable = g_cancellable_new();
	if (threads != NULL)
		g_set_object(&self->threads, threads);
	/* The claim first, then the record: what is read while it is ours is
	 * what nobody else will change. */
	if (self->threads != NULL && self->claim < 0)
		ai_gui_claim_async(ai_thread_store_get_directory(self->threads), ai_thread_get_id(self->thread), FALSE,
			SESSION_CLAIM_WAIT_MS, self->open_cancellable, on_claimed, g_object_ref(self));
	else
		session_load(self);
}

gboolean
ai_gui_session_open_finish(AiGuiSession *self, GAsyncResult *result, GError **error)
{
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);
	return g_task_propagate_boolean(G_TASK(result), error);
}

typedef struct
{
	guint    waiting;
	guint    timeout_ms;
	GSource *timer;
	AiMcpTools *mcp;
	gboolean done;
} CloseJob;

static void
close_job_free(gpointer data)
{
	CloseJob *job = data;

	if (job->timer != NULL)
	{
		g_source_destroy(job->timer);
		g_source_unref(job->timer);
	}
	g_clear_object(&job->mcp);
	g_free(job);
}

static void
close_finish(GTask *task)
{
	CloseJob *job = g_task_get_task_data(task);

	if (job->done)
		return;
	job->done = TRUE;
	if (job->timer != NULL)
	{
		g_source_destroy(job->timer);
		g_clear_pointer(&job->timer, g_source_unref);
	}
	session_drop_live(g_task_get_source_object(task));
	/* Last: the record is written by whoever has it. The store saves ours
	 * after this, and joins it with what a quick successor wrote. */
	session_release_claim(g_task_get_source_object(task));
	g_task_return_boolean(task, TRUE);
}

static void
close_step(GTask *task)
{
	CloseJob *job = g_task_get_task_data(task);

	if (--job->waiting == 0)
		close_finish(task);
	g_object_unref(task);
}

static void
on_mcp_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	if (!ai_mcp_tools_shutdown_finish(AI_MCP_TOOLS(source), result, &error))
		g_debug("ai-gui: MCP servers: %s", error != NULL ? error->message : "not ended");
	close_step(user_data);
}

static void
on_agents_closed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GError) error = NULL;

	if (!ai_brigade_shutdown_finish(AI_BRIGADE(source), result, &error))
		g_debug("ai-gui: agents: %s", error != NULL ? error->message : "not saved");
	close_step(user_data);
}

static void
on_limits_flushed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	ai_limit_recovery_flush_finish(AI_LIMIT_RECOVERY(source), result, NULL);
	close_step(user_data);
}

static void
on_turn_unwound(GObject *session, GParamSpec *pspec, gpointer user_data)
{
	if (ai_gui_session_get_busy(AI_GUI_SESSION(session)))
		return;
	g_signal_handlers_disconnect_by_func(session, G_CALLBACK(on_turn_unwound), user_data);
	close_step(user_data);
}

static gboolean
on_close_timeout(gpointer user_data)
{
	GTask *task = user_data;
	CloseJob *job = g_task_get_task_data(task);

	g_clear_pointer(&job->timer, g_source_unref);
	g_debug("ai-gui: closed a session without waiting any longer");
	close_finish(task);
	return G_SOURCE_REMOVE;
}

void
ai_gui_session_close_async(
	AiGuiSession        *self,
	guint                timeout_ms,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	CloseJob *job;
	AiBrigade *brigade;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	task = g_task_new(self, NULL, callback, user_data);
	if (self->open_cancellable != NULL)
		g_cancellable_cancel(self->open_cancellable);
	if (!self->open)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	job = g_new0(CloseJob, 1);
	job->waiting = 1;
	g_task_set_task_data(task, job, close_job_free);
	ai_loop_runner_stop(self->loops);
	/* What is queued is kept in the record, not sent because a turn ended. */
	ai_prompt_queue_set_paused(self->queue, TRUE);
	if (ai_gui_session_get_busy(self))
	{
		job->waiting++;
		g_signal_connect_data(self, "notify::busy", G_CALLBACK(on_turn_unwound), g_object_ref(task),
			NULL, G_CONNECT_AFTER);
		ai_gui_session_cancel(self);
	}
	if (self->mcp != NULL)
	{
		job->waiting++;
		job->mcp = g_object_ref(self->mcp);
		ai_mcp_tools_shutdown_async(self->mcp, NULL, on_mcp_closed, g_object_ref(task));
	}
	if (self->limits != NULL)
	{
		job->waiting++;
		ai_limit_recovery_stop(self->limits);
		ai_limit_recovery_flush_async(self->limits, NULL, on_limits_flushed, g_object_ref(task));
	}
	brigade = ai_conversation_get_brigade(self->conversation);
	if (brigade != NULL && ai_brigade_get_store(brigade) != NULL)
	{
		job->waiting++;
		ai_brigade_shutdown_async(brigade, timeout_ms, on_agents_closed, g_object_ref(task));
	}
	if (job->waiting > 1)
	{
		job->timer = g_timeout_source_new(timeout_ms);
		g_source_set_callback(job->timer, on_close_timeout, task, NULL);
		g_source_attach(job->timer, g_main_context_get_thread_default());
	}
	close_step((GTask *)g_object_ref(task));
}

/* The engine goes, the record stays. */
static void
session_drop_live(AiGuiSession *self)
{
	if (!self->open)
		return;
	session_follow_end(self);
	session_count_end(self);
	ai_gui_session_sync_thread(self);
	self->open = FALSE;
	self->sending = FALSE;
	/* Before anything goes: what shows it lets go of the conversation
	 * while there still is one. */
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_OPEN]);

	if (self->open_cancellable != NULL)
		g_cancellable_cancel(self->open_cancellable);
	if (self->capture_timer != NULL)
	{
		g_source_destroy(self->capture_timer);
		g_clear_pointer(&self->capture_timer, g_source_unref);
	}

	g_clear_signal_handler(&self->approval_id, self->conversation);
	g_clear_signal_handler(&self->agent_id, self->conversation);
	g_clear_signal_handler(&self->busy_id, self->conversation);
	g_clear_signal_handler(&self->activity_id, self->conversation);
	g_clear_signal_handler(&self->mode_id, self->conversation);
	g_clear_signal_handler(&self->interaction_id, self->conversation);
	g_clear_signal_handler(&self->noting_id, self->conversation);
	session_drop_context(self);

	/* First: nothing scheduled may start on a session being torn down. */
	g_signal_handlers_disconnect_by_data(self->loops, self);
	g_signal_handlers_disconnect_by_data(self->queue, self);
	ai_loop_runner_stop(self->loops);
	ai_loop_runner_close(self->loops);
	g_clear_object(&self->loops);

	ai_resource_registry_set_watching(self->registry, FALSE);

	if (self->heartbeat != NULL)
	{
		g_source_destroy(self->heartbeat);
		g_clear_pointer(&self->heartbeat, g_source_unref);
	}
	g_cancellable_cancel(self->work_cancellable);
	if (self->work != NULL)
		ai_gui_session_release_work(self);
	if (self->work_lock >= 0)
	{
		g_close(self->work_lock, NULL);
		self->work_lock = -1;
	}

	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);
	g_clear_object(&self->work);
	g_clear_object(&self->work_cancellable);
	g_clear_object(&self->cancellable);
	g_clear_object(&self->mcp);
	g_clear_object(&self->checkpoints);
	g_clear_object(&self->completion);
	g_clear_object(&self->commands);
	g_clear_object(&self->registry);
	g_clear_object(&self->queue);
	g_clear_object(&self->conversation);
	self->no_checkpoints = FALSE;
	self->blocks_done = 0;
	self->messages_done = 0;

	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BUSY]);
	session_check_state(self);
}

void
ai_gui_session_take_thread(AiGuiSession *self, AiThread *thread)
{
	guint i;
	static const guint shown[] = {
		PROP_TITLE, PROP_PROVIDER_NAME, PROP_MODEL, PROP_UPDATED_AT, PROP_PINNED,
		PROP_UNREAD, PROP_LIFECYCLE, PROP_PREVIEW, PROP_PROJECT
	};

	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_return_if_fail(AI_IS_THREAD(thread));

	if (self->open || !g_set_object(&self->thread, thread))
		return;
	g_free(self->project);
	self->project = g_strdup(ai_thread_get_field(thread, "project"));
	if (ai_thread_get_field(thread, "directory") != NULL)
	{
		g_free(self->working_directory);
		self->working_directory = g_strdup(ai_thread_get_field(thread, "directory"));
	}
	for (i = 0; i < G_N_ELEMENTS(shown); i++)
		g_object_notify_by_pspec(G_OBJECT(self), properties[shown[i]]);
	session_check_state(self);
}

gboolean
ai_gui_session_get_open(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return self->open;
}

AiThread *
ai_gui_session_get_thread(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->thread;
}

/* ================================================================
 * Somebody else's: reading along, answering, taking over
 * ================================================================ */

static void
session_release_claim(AiGuiSession *self)
{
	if (self->claim >= 0)
		g_close(self->claim, NULL);
	self->claim = -1;
	self->reload = TRUE;
	self->background = FALSE;
	if (self->read_only == NULL)
		return;
	g_clear_pointer(&self->read_only, g_free);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_READ_ONLY]);
}

static void
session_drop_asked(AiGuiSession *self)
{
	if (self->asked == NULL)
		return;
	g_clear_signal_handler(&self->asked_id, self->asked);
	/* a copy: closing it says nothing to the one that asked */
	ai_interaction_cancel(self->asked, NULL);
	g_clear_object(&self->asked);
}

static void
on_answer_given(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(GError) error = NULL;

	if (!ai_gui_claim_answer_finish(result, &error))
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, error->message);
	/* the next question, or that it goes on */
	ai_gui_session_follow(self);
}

static void
on_asked_resolved(AiInteraction *interaction, gpointer user_data)
{
	AiGuiSession *self = user_data;

	if (ai_interaction_get_state(interaction) == AI_INTERACTION_ANSWERED && self->threads != NULL)
		ai_gui_claim_answer_async(ai_thread_store_get_directory(self->threads), ai_thread_get_id(self->thread),
			interaction, NULL, on_answer_given, g_object_ref(self));
}

/* Shows what it waits for in the card every request has here. */
static void
session_offer_asked(AiGuiSession *self)
{
	g_autoptr(AiThreadRecord) record = NULL;
	g_autoptr(AiInteraction) asked = NULL;

	if (!self->open || self->read_only == NULL)
		return;
	record = ai_thread_record_new_for_thread(self->thread);
	asked = ai_thread_record_dup_interaction(record);
	if (asked == NULL)
	{
		session_drop_asked(self);
		return;
	}
	if (self->asked != NULL && g_strcmp0(ai_interaction_get_id(asked), ai_interaction_get_id(self->asked)) == 0)
		return;
	session_drop_asked(self);
	self->asked = g_steal_pointer(&asked);
	self->asked_id = g_signal_connect(self->asked, "resolved", G_CALLBACK(on_asked_resolved), self);
	session_connect_interactions(self);
	ai_interactive_offer(AI_INTERACTIVE(self->conversation), self->asked);
	session_check_state(self);
}

/* The record as it is on disk now, over the one that was shown: what is
 * the same stays, so that a reader's place is kept. */
static void
session_show_record(AiGuiSession *self, AiThread *thread)
{
	AiTranscript *transcript = ai_conversation_get_transcript(self->conversation);
	g_autoptr(AiThread) before = g_steal_pointer(&self->thread);
	const gchar *draft;
	guint n = ai_thread_get_n_blocks(thread);
	guint same = 0;
	guint i;

	self->thread = g_object_ref(thread);
	self->loading = TRUE;
	while (same < n && same < ai_thread_get_n_blocks(before) && same < ai_transcript_get_n_blocks(transcript))
	{
		AiViewBlockKind kinds[2];
		const gchar *texts[2] = { NULL, NULL };

		if (!ai_thread_get_block(before, same, &kinds[0], &texts[0], NULL) ||
			!ai_thread_get_block(thread, same, &kinds[1], &texts[1], NULL) ||
			kinds[0] != kinds[1] || g_strcmp0(texts[0], texts[1]) != 0)
			break;
		same++;
	}
	if (same < ai_transcript_get_n_blocks(transcript))
		ai_transcript_truncate(transcript, same);
	for (i = same; i < n; i++)
	{
		g_autoptr(AiViewBlock) block = ai_thread_dup_view_block(thread, i);

		/* one that cannot be shown keeps its place, so that the two count alike */
		if (block == NULL)
			block = ai_view_status_block_new(AI_VIEW_STATUS_INFO, "…");
		ai_view_block_set_complete(block, TRUE);
		ai_transcript_append(transcript, block);
	}
	self->blocks_done = ai_transcript_get_n_blocks(transcript);
	self->loading = FALSE;
	/* the draft is this window's */
	draft = ai_thread_get_draft(before, NULL, NULL);
	if (draft != NULL && ai_thread_get_draft(thread, NULL, NULL) == NULL)
		ai_thread_set_draft(thread, draft, -1, NULL, g_get_real_time());
	for (i = 0; i < N_PROPS - 1; i++)
		g_object_notify_by_pspec(G_OBJECT(self), properties[i + 1]);
}

static void
on_followed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiThread) thread = ai_thread_store_load_finish(AI_THREAD_STORE(source), result, &error);

	self->following = FALSE;
	if (thread == NULL)
		g_debug("ai-gui: a conversation that is read along: %s", error->message);
	else if (self->open && self->read_only != NULL)
	{
		session_show_record(self, thread);
		session_offer_asked(self);
		session_check_state(self);
	}
	if (self->follow_again)
	{
		self->follow_again = FALSE;
		ai_gui_session_follow(self);
	}
}

void
ai_gui_session_follow(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!self->open || self->read_only == NULL || self->threads == NULL)
		return;
	if (self->following)
	{
		self->follow_again = TRUE;
		return;
	}
	self->following = TRUE;
	ai_thread_store_load_async(self->threads, ai_thread_get_id(self->thread), self->open_cancellable, on_followed,
		g_object_ref(self));
}

/* It is ours now: everything that was left out is made, over what the
 * other one wrote last. */
static void
session_become_ours(AiGuiSession *self)
{
	session_drop_live(self);
	self->reload = TRUE;
	ai_gui_session_open_async(self, self->threads, NULL, NULL, NULL);
}

static void
on_claim_tried(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(AiGuiClaim) claim = ai_gui_claim_finish(result, NULL);

	self->claiming = FALSE;
	if (claim == NULL || !self->open || self->read_only == NULL)
		return;
	session_take_claim(self, claim);
	if (self->read_only == NULL)
		session_become_ours(self);
	else
		ai_gui_session_follow(self);
}

static void
session_try_claim(AiGuiSession *self, gboolean stop)
{
	if (self->claiming || !self->open || self->read_only == NULL || self->threads == NULL)
		return;
	self->claiming = TRUE;
	ai_gui_claim_async(ai_thread_store_get_directory(self->threads), ai_thread_get_id(self->thread), stop,
		stop ? SESSION_TAKE_OVER_MS : 0, self->open_cancellable, on_claim_tried, g_object_ref(self));
}

static gboolean
on_claim_retry(gpointer user_data)
{
	session_try_claim(user_data, FALSE);
	return G_SOURCE_CONTINUE;
}

static void
session_follow_begin(AiGuiSession *self)
{
	if (self->claim_timer == NULL)
	{
		self->claim_timer = g_timeout_source_new(SESSION_CLAIM_RETRY_MS);
		g_source_set_callback(self->claim_timer, on_claim_retry, self, NULL);
		g_source_attach(self->claim_timer, g_main_context_get_thread_default());
	}
	session_offer_asked(self);
}

static void
session_follow_end(AiGuiSession *self)
{
	if (self->claim_timer != NULL)
	{
		g_source_destroy(self->claim_timer);
		g_clear_pointer(&self->claim_timer, g_source_unref);
	}
	session_drop_asked(self);
}

const gchar *
ai_gui_session_get_read_only(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->read_only;
}

gboolean
ai_gui_session_can_take_over(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return self->read_only != NULL && self->background;
}

void
ai_gui_session_take_over(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!self->open || self->read_only == NULL)
		return;
	if (!self->background)
	{
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, self->read_only);
		return;
	}
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, _("Stopping it…"));
	/* a look that is going on does not stop it: then the next one */
	session_try_claim(self, TRUE);
}

void
ai_gui_session_set_thread_store(AiGuiSession *self, AiThreadStore *threads)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_object(&self->threads, threads);
}

/* ================================================================
 * Sending
 * ================================================================ */

static void
session_capture_after(AiGuiSession *self);

static void
on_turn_event(AiEventSource *source, AiEvent *event, gpointer user_data)
{
	AiGuiSession *self = user_data;
	AiUsage *usage;

	if (ai_event_get_kind(event) != AI_EVENT_USAGE)
		return;
	usage = ai_event_get_usage(event);
	if (usage != NULL)
	{
		self->used_any = TRUE;
		self->used[0] += MAX(ai_usage_get_input_tokens(usage), 0);
		self->used[1] += MAX(ai_usage_get_output_tokens(usage), 0);
		self->used[2] += MAX(ai_usage_get_cache_read_tokens(usage), 0);
		self->used[3] += MAX(ai_usage_get_cache_write_tokens(usage), 0);
	}
	if (ai_event_get_cost_micros(event) >= 0)
		self->used_cost = MAX(self->used_cost, 0) + ai_event_get_cost_micros(event);
}

/* The one that answers this turn: the executor says again what the
 * provider behind it does, and both would count everything twice. */
static void
session_count_begin(AiGuiSession *self)
{
	GObject *source = ai_conversation_get_local_tools(self->conversation)
		? G_OBJECT(ai_conversation_get_executor(self->conversation)) : ai_conversation_get_provider(self->conversation);

	memset(self->used, 0, sizeof self->used);
	self->used_cost = -1;
	self->used_any = FALSE;
	if (source == NULL || !AI_IS_EVENT_SOURCE(source))
		return;
	g_set_weak_pointer(&self->used_source, source);
	self->used_id = g_signal_connect(source, "event", G_CALLBACK(on_turn_event), self);
}

/* Into the record: a row's card and the usage of a session read it. The
 * ledger is the conversation's. */
static void
session_count_end(AiGuiSession *self)
{
	if (self->used_source != NULL)
		g_clear_signal_handler(&self->used_id, self->used_source);
	self->used_id = 0;
	g_clear_weak_pointer(&self->used_source);
	if (self->used_any || self->used_cost >= 0)
	{
		g_autoptr(AiUsage) usage = ai_usage_new((gint)MIN(self->used[0], G_MAXINT), (gint)MIN(self->used[1], G_MAXINT));

		ai_usage_set_cache_tokens(usage, (gint)MIN(self->used[2], G_MAXINT), (gint)MIN(self->used[3], G_MAXINT));
		ai_thread_add_usage(self->thread, self->used_any ? usage : NULL, self->used_cost);
	}
	self->used_any = FALSE;
	self->used_cost = -1;
}

/* A turn is over, however it ended. */
static void
session_turn_done(AiGuiSession *self, gboolean ok, AiCommandResult *command, GError *error)
{
	gboolean cancelled = error != NULL && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);

	/*
	 * :busy is the disjunction of this flag and the conversation's own,
	 * so it has to be notified from here too.
	 *
	 * The conversation clears its half first and notifies then -- while
	 * this flag is still set -- so a frontend watching only that
	 * notification sees "still working" and never hears otherwise. The
	 * symptom is a stop button that stays red after the answer arrives.
	 */
	self->sending = FALSE;
	session_count_end(self);

	/*
	 * DONE means this turn finished, never that the task is finished.
	 * A cancelled turn is STOPPED rather than ERROR: the person who
	 * pressed stop did not hit a failure. Only a real turn sets an
	 * outcome: a /help that reported DONE would tell the dashboard a
	 * model had just finished work.
	 */
	if (command == NULL)
	{
		g_free(self->work_outcome);
		self->work_outcome = g_strdup(ok ? "DONE" : error != NULL && !cancelled ? "ERROR" : "STOPPED");
		ai_thread_set_field(self->thread, "status", self->work_outcome);
		if (self->fork_native && ok)
		{
			/* it has a session of its own now */
			self->fork_native = FALSE;
			provider_set(ai_conversation_get_provider(self->conversation), "fork-session", FALSE);
		}
	}
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BUSY]);
	session_check_state(self);
	session_touch(self);
	if (command == NULL)
		session_capture_after(self);
	ai_gui_session_sync_thread(self);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PREVIEW]);
	session_save(self);

	/*
	 * A built-in resolved instead of a turn: nothing was sent, and the
	 * window has to run it.
	 */
	if (command != NULL)
		g_signal_emit(self, signals[SIGNAL_BUILTIN], 0, command);
	else
		g_signal_emit(self, signals[SIGNAL_TURN_FINISHED], 0, ok,
		              error != NULL && !cancelled ? error->message : NULL);

	/* After every turn, with NULL for one that went well. */
	if (command == NULL && self->limits != NULL)
		ai_limit_recovery_note_error(self->limits, error, ai_gui_session_get_provider_id(self), g_get_real_time());

	/*
	 * Tell the runner how its turn ended. It ignores a turn it did not
	 * start, and while one of its own is in flight every other send is
	 * queued, so the next finish is always that one. A stop pressed on
	 * a scheduled turn pauses a goal rather than failing it.
	 */
	if (self->loops != NULL && ai_loop_runner_get_active_id(self->loops) != NULL)
	{
		if (!ok && command == NULL)
		{
			/* it knows a stop and a usage limit from a failure */
			if (error == NULL)
				ai_loop_runner_turn_cancelled(self->loops, g_get_real_time());
			else
				ai_loop_runner_turn_failed(self->loops, error, g_get_real_time());
		}
		else
		{
			g_autofree gchar *reply = NULL;
			GList *last = g_list_last(ai_conversation_get_messages(self->conversation));

			if (command == NULL && last != NULL && AI_IS_MESSAGE(last->data) &&
			    ai_message_get_role(AI_MESSAGE(last->data)) == AI_ROLE_ASSISTANT)
				reply = ai_message_get_text(AI_MESSAGE(last->data));
			ai_loop_runner_turn_finished(self->loops, reply, NULL, g_get_real_time());
		}
	}

	/*
	 * Pump before dropping the turn's reference: the queue entry takes a
	 * reference of its own, so the object survives either way -- but
	 * unrefing first means a closed session with a queue can be finalised
	 * between the two lines.
	 */
	session_pump_queue(self);
	g_object_unref(self);
}

static void
on_send_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiSession *self = user_data;
	g_autoptr(AiCommandResult) command = NULL;
	g_autoptr(GError) error = NULL;
	gboolean ok;

	ok = ai_conversation_send_input_blocks_finish(AI_CONVERSATION(source),
	                                              result, &command, &error);
	/* closed meanwhile, without waiting for this */
	if (self->conversation != AI_CONVERSATION(source))
	{
		g_object_unref(self);
		return;
	}
	session_turn_done(self, ok, command, error);
}

static void
on_send_verbatim_ready(GObject *source, GAsyncResult *result, gpointer user_data)
{
	AiGuiSession *self = user_data;
	g_autoptr(GError) error = NULL;
	gboolean ok = ai_conversation_send_blocks_finish(AI_CONVERSATION(source), result, &error);

	if (self->conversation != AI_CONVERSATION(source))
	{
		g_object_unref(self);
		return;
	}
	session_turn_done(self, ok, NULL, error);
}

/* ---- Checkpoints ---- */

AiCheckpointStore *
ai_gui_session_get_checkpoints(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	if (self->no_checkpoints || !self->open)
		return NULL;
	if (self->checkpoints == NULL)
		self->checkpoints = ai_checkpoint_store_new(self->working_directory,
			ai_thread_get_id(self->thread));
	return self->checkpoints;
}

/* Which turn the next one is, counted from 1. */
static guint
session_count_turns(AiGuiSession *self)
{
	AiTranscript *transcript = ai_conversation_get_transcript(self->conversation);
	guint n = ai_transcript_get_n_blocks(transcript);
	guint turns = 0;
	guint i;

	for (i = 0; i < n; i++)
		if (AI_IS_VIEW_TURN_BLOCK(ai_transcript_get_block(transcript, i)))
			turns++;
	return turns;
}

/* FALSE: this directory has none, and is not asked again. */
static gboolean
session_capture_failed(AiGuiSession *self, const GError *error)
{
	if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND))
	{
		self->no_checkpoints = TRUE;
		g_clear_object(&self->checkpoints);
		return FALSE;
	}
	return !g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
}

static void
on_captured_after(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpoint) checkpoint = ai_checkpoint_store_capture_finish(AI_CHECKPOINT_STORE(source), result, &error);

	if (checkpoint == NULL && self->open && session_capture_failed(self, error))
	{
		g_autofree gchar *text = g_strdup_printf(_("No checkpoint after this turn: %s"), error->message);

		session_note(self, AI_VIEW_STATUS_INFO, text, FALSE);
	}
	if (self->open)
		g_signal_emit(self, signals[SIGNAL_CHECKPOINT], 0);
}

static void
session_capture_after(AiGuiSession *self)
{
	AiCheckpointStore *store = ai_gui_session_get_checkpoints(self);

	if (store != NULL)
		ai_checkpoint_store_capture_async(store, AI_CHECKPOINT_AFTER_TURN, (gint)session_count_turns(self),
			NULL, NULL, on_captured_after, g_object_ref(self));
}

/* A prompt on its way: the checkpoint first, then the engine. */
typedef struct
{
	AiGuiSession *session;
	gchar        *text;
	GList        *images;
	gboolean      expand;
	GCancellable *capture;
	gboolean      gone;
} Dispatch;

static void
dispatch_free(Dispatch *dispatch)
{
	g_free(dispatch->text);
	g_list_free_full(dispatch->images, g_object_unref);
	g_clear_object(&dispatch->capture);
	g_free(dispatch);
}

/* Takes @dispatch and its reference to the session. */
static void
session_send_now(Dispatch *dispatch)
{
	AiGuiSession *self = dispatch->session;
	AiTranscript *transcript;
	guint before;

	if (self->capture_timer != NULL)
	{
		g_source_destroy(self->capture_timer);
		g_clear_pointer(&self->capture_timer, g_source_unref);
	}
	/* closed, or stopped while the checkpoint was made */
	if (!self->open)
	{
		g_object_unref(self);
		dispatch_free(dispatch);
		return;
	}
	if (g_cancellable_is_cancelled(self->cancellable))
	{
		/* what was typed is not lost: it goes back where it came from */
		g_signal_emit(self, signals[SIGNAL_NOTICE], 0, _("Stopped before it was sent."));
		if (ai_thread_get_draft(self->thread, NULL, NULL) == NULL)
			ai_thread_set_draft(self->thread, dispatch->text, -1, dispatch->images, g_get_real_time());
		session_turn_done(self, FALSE, NULL, NULL);
		dispatch_free(dispatch);
		return;
	}
	transcript = ai_conversation_get_transcript(self->conversation);
	before = ai_transcript_get_n_blocks(transcript);
	session_connect_interactions(self);
	session_count_begin(self);

	if (self->options->expand && dispatch->expand)
		ai_conversation_send_input_blocks_async(self->conversation, dispatch->text,
		                                        dispatch->images, self->cancellable,
		                                        on_send_ready, self);
	else
		ai_conversation_send_blocks_async(self->conversation, dispatch->text, dispatch->text,
		                                  dispatch->images, self->cancellable,
		                                  on_send_verbatim_ready, self);

	/*
	 * The attachments, kept beside the turn block the conversation just
	 * appended: the transcript records "[Images attached]" and not the
	 * bytes. The block is appended synchronously, before the first await;
	 * a built-in resolves without appending anything, which is what the
	 * count guards.
	 */
	if (ai_transcript_get_n_blocks(transcript) > before)
	{
		AiViewBlock *turn = ai_transcript_get_last(transcript);

		if (dispatch->images != NULL && turn != NULL && AI_IS_VIEW_TURN_BLOCK(turn))
		{
			ai_gui_content_attach_images(G_OBJECT(turn), dispatch->images);
			/* its row was bound a moment ago, before they existed */
			ai_view_block_changed(turn);
		}
		ai_thread_set_field(self->thread, "preview", dispatch->text);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PREVIEW]);
		/* A crash from here on keeps what was asked. */
		session_record(self, FALSE);
		session_save(self);
		g_signal_emit(self, signals[SIGNAL_TURN_STARTED], 0);
	}
	dispatch_free(dispatch);
}

static void
on_captured_before(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Dispatch *dispatch = user_data;
	AiGuiSession *self = dispatch->session;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiCheckpoint) checkpoint = ai_checkpoint_store_capture_finish(AI_CHECKPOINT_STORE(source), result, &error);

	if (self->open && checkpoint != NULL)
	{
		g_autofree gchar *number = g_strdup_printf("%u", ai_checkpoint_get_number(checkpoint));
		guint skipped = ai_checkpoint_get_n_skipped(checkpoint);

		session_record(self, TRUE);
		ai_thread_add_checkpoint(self->thread, number, NULL, ai_thread_get_n_messages(self->thread),
			ai_thread_get_n_blocks(self->thread), g_get_real_time());
		/* said once: it is the same files every turn */
		if (skipped > 0 && g_object_get_data(G_OBJECT(self), "ai-said-skipped") == NULL)
		{
			g_autoptr(GString) text = g_string_new(_("Not in this turn's checkpoint, so not undone with it: "));
			guint i;

			for (i = 0; i < MIN(skipped, 5); i++)
			{
				const gchar *path = NULL;

				ai_checkpoint_get_skipped(checkpoint, i, &path, NULL, NULL);
				g_string_append_printf(text, "%s%s", i > 0 ? ", " : "", path);
			}
			if (skipped > 5)
				g_string_append_printf(text, _(" and %u more"), skipped - 5);
			session_note(self, AI_VIEW_STATUS_INFO, text->str, FALSE);
			g_object_set_data(G_OBJECT(self), "ai-said-skipped", GINT_TO_POINTER(TRUE));
		}
	}
	else if (self->open && session_capture_failed(self, error))
	{
		g_autofree gchar *text = g_strdup_printf(_("No checkpoint before this turn: %s"), error->message);

		session_note(self, AI_VIEW_STATUS_INFO, text, FALSE);
	}
	session_send_now(dispatch);
}

static gboolean
on_capture_timeout(gpointer user_data)
{
	Dispatch *dispatch = user_data;

	g_clear_pointer(&dispatch->session->capture_timer, g_source_unref);
	g_cancellable_cancel(dispatch->capture);
	return G_SOURCE_REMOVE;
}

static void session_capture_before(Dispatch *dispatch);

static void
on_dispatch_claimed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Dispatch *dispatch = user_data;
	AiGuiSession *self = dispatch->session;
	g_autoptr(AiGuiClaim) claim = ai_gui_claim_finish(result, NULL);

	if (self->open)
		session_take_claim(self, claim);
	if (self->open && self->read_only != NULL)
	{
		g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_BUSY, self->read_only);

		/* what was typed is not lost */
		if (ai_thread_get_draft(self->thread, NULL, NULL) == NULL)
			ai_thread_set_draft(self->thread, dispatch->text, -1, dispatch->images, g_get_real_time());
		dispatch_free(dispatch);
		session_follow_begin(self);
		session_turn_done(self, FALSE, NULL, error);
		return;
	}
	session_capture_before(dispatch);
}

static void
session_dispatch(
	AiGuiSession *self,
	const gchar  *text,
	GList        *images,
	gboolean      expand
){
	Dispatch *dispatch;

	g_clear_object(&self->cancellable);
	self->cancellable = g_cancellable_new();
	self->sending = TRUE;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_BUSY]);
	session_check_state(self);

	/*
	 * A `/command` never becomes the title: it is not what the
	 * conversation is about, and the first thing somebody does in a new
	 * session is often /help. Nor does a scheduled turn.
	 */
	if (ai_thread_get_title_source(self->thread) == AI_THREAD_TITLE_NONE && !self->scheduled &&
	    text != NULL && text[0] != '/' && text[0] != '\0')
	{
		g_autofree gchar *title = ai_text_generator_local(AI_TEXT_TITLE, text);

		if (title == NULL || *title == '\0')
		{
			g_free(title);
			title = ai_gui_summarise_prompt(text);
		}
		ai_thread_set_title(self->thread, title, AI_THREAD_TITLE_PROMPT);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TITLE]);
		session_ask_title(self, text);
	}
	session_touch(self);

	dispatch = g_new0(Dispatch, 1);
	/*
	 * A reference for the turn. The window can close a session while a
	 * turn is in flight, and the callback still has to run -- cancelling
	 * makes it run sooner, not never.
	 */
	dispatch->session = g_object_ref(self);
	dispatch->text = g_strdup(text);
	dispatch->images = g_list_copy_deep(images, (GCopyFunc)(void (*)(void))g_object_ref, NULL);
	dispatch->expand = expand;

	/* A new conversation: another program can know of it as soon as it
	 * was written, so it is taken before its first turn. */
	if (self->threads != NULL && self->claim < 0 && (text == NULL || text[0] != '/'))
	{
		ai_gui_claim_async(ai_thread_store_get_directory(self->threads), ai_thread_get_id(self->thread), FALSE,
			SESSION_CLAIM_WAIT_MS, NULL, on_dispatch_claimed, dispatch);
		return;
	}
	session_capture_before(dispatch);
}

/* The checkpoint, when there are any, then the turn. */
static void
session_capture_before(Dispatch *dispatch)
{
	AiGuiSession *self = dispatch->session;
	AiCheckpointStore *store;

	/* A built-in changes no file worth keeping; a turn may. */
	store = dispatch->text != NULL && dispatch->text[0] == '/' ? NULL : ai_gui_session_get_checkpoints(self);
	if (store == NULL)
	{
		session_send_now(dispatch);
		return;
	}
	dispatch->capture = g_cancellable_new();
	self->capture_timer = g_timeout_source_new(SESSION_CHECKPOINT_TIMEOUT_MS);
	g_source_set_callback(self->capture_timer, on_capture_timeout, dispatch, NULL);
	g_source_attach(self->capture_timer, g_main_context_get_thread_default());
	ai_checkpoint_store_capture_async(store, AI_CHECKPOINT_BEFORE_TURN, (gint)session_count_turns(self) + 1,
		NULL, dispatch->capture, on_captured_before, dispatch);
}

/* ---- A better title ---- */

static void
on_title_generated(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiSession) self = user_data;
	gboolean from_model = FALSE;
	g_autofree gchar *title = ai_text_generator_generate_finish(AI_TEXT_GENERATOR(source), result, &from_model, NULL);

	/* A name a person gave meanwhile stays: the thread refuses this one. */
	if (title == NULL || !from_model || !ai_thread_set_title(self->thread, title, AI_THREAD_TITLE_MODEL))
		return;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TITLE]);
	session_save(self);
}

static void
session_ask_title(AiGuiSession *self, const gchar *text)
{
	if (self->generator != NULL && ai_text_generator_get_provider(self->generator) != NULL)
		ai_text_generator_generate_async(self->generator, AI_TEXT_TITLE, text, self->open_cancellable,
			on_title_generated, g_object_ref(self));
}

/*
 * A queue entry is an intention, not a commitment.
 *
 * The same rule the brigade follows: a queue cleared while a turn was in
 * flight must not have its entries dispatched when that turn ends, or a
 * cancel reads as a delay.
 */
static void
session_pump_queue(AiGuiSession *self)
{
	g_autofree gchar *text = NULL;
	GList *images = NULL;

	if (!self->open || self->read_only != NULL || self->sending || ai_conversation_get_busy(self->conversation))
		return;

	/* Pop returns NULL while paused and leaves the entry in place. Do not
	 * call it anyway: a turn that ends during an edit must not dispatch,
	 * and unpausing is what starts the queue again. */
	if (ai_prompt_queue_get_paused(self->queue) ||
	    ai_prompt_queue_get_length(self->queue) == 0)
		return;

	text = ai_prompt_queue_pop(self->queue, &images);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);

	if (text != NULL)
		session_dispatch(self, text, images, TRUE);

	g_list_free_full(images, g_object_unref);
}

gboolean
ai_gui_session_send(
	AiGuiSession  *self,
	const gchar   *text,
	GList         *images,
	GError       **error
){
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	g_return_val_if_fail(text != NULL, FALSE);

	if (!self->open)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_INITIALIZED,
			_("This conversation is still being opened."));
		return FALSE;
	}
	if (self->read_only != NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, self->read_only);
		return FALSE;
	}
	if (self->sending || ai_conversation_get_busy(self->conversation) ||
	    ai_prompt_queue_get_paused(self->queue) || ai_prompt_queue_get_length(self->queue) > 0)
	{
		if (!ai_prompt_queue_push(self->queue, text, images, text[0] == '/', error))
			return FALSE;

		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);
		session_pump_queue(self);
		return TRUE;
	}

	session_dispatch(self, text, images, TRUE);
	return TRUE;
}

void
ai_gui_session_cancel(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!self->open)
		return;
	if (self->cancellable != NULL)
		g_cancellable_cancel(self->cancellable);

	ai_conversation_cancel(self->conversation);
}

void
ai_gui_session_interrupt(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!self->open)
		return;
	/* first: the end of the turn is what sends the next one */
	ai_prompt_queue_set_paused(self->queue, FALSE);
	ai_gui_session_cancel(self);
}

void
ai_gui_session_clear_queue(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	ai_prompt_queue_clear(self->queue);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);
}

void
ai_gui_session_clear(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!self->open || self->read_only != NULL)
		return;
	ai_gui_session_cancel(self);
	ai_gui_session_clear_queue(self);
	ai_conversation_clear(self->conversation);
	ai_thread_truncate(self->thread, 0, 0);
	self->blocks_done = ai_transcript_get_n_blocks(ai_conversation_get_transcript(self->conversation));
	self->messages_done = 0;
	session_touch(self);
	session_save(self);
}

/* ---- Words into a running turn ---- */

static AiSteerable *
session_steerable(AiGuiSession *self)
{
	GObject *provider;

	if (!self->open || self->read_only != NULL)
		return NULL;
	provider = ai_conversation_get_provider(self->conversation);
	/* our own loop takes them between two rounds */
	if (!AI_IS_CLI_CLIENT(provider))
		return ai_conversation_get_local_tools(self->conversation)
			? AI_STEERABLE(ai_conversation_get_executor(self->conversation)) : NULL;
	return AI_IS_STEERABLE(provider) && ai_steerable_can_steer(AI_STEERABLE(provider))
		? AI_STEERABLE(provider) : NULL;
}

gboolean
ai_gui_session_can_steer(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return session_steerable(self) != NULL;
}

typedef struct
{
	AiGuiSession *session;
	gchar        *text;
} Steer;

static void
session_queue_steered(AiGuiSession *self, const gchar *text, const gchar *why)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *notice = NULL;

	if (self->open && ai_gui_session_send(self, text, NULL, &error))
		notice = g_strdup_printf(_("%s It is queued and goes out after this turn."), why);
	else
		notice = g_strdup_printf(_("%s It could not be queued either: %s"), why,
			error != NULL ? error->message : _("the conversation is closed"));
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, notice);
}

static void
on_steered(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Steer *steer = user_data;
	g_autoptr(AiGuiSession) self = steer->session;
	g_autofree gchar *text = steer->text;
	g_autofree gchar *line = NULL;
	g_autoptr(GError) error = NULL;
	AiSteerResult outcome = ai_steerable_steer_finish(AI_STEERABLE(source), result, &error);

	g_free(steer);
	/* Only a refusal is known not to have arrived: anything else sent
	 * again would be said twice. */
	if (outcome == AI_STEER_REFUSED)
	{
		g_autofree gchar *why = g_strdup_printf(_("The running turn did not take it (%s)."),
			error != NULL ? error->message : _("no reason given"));

		session_queue_steered(self, text, why);
		return;
	}
	if (!self->open)
		return;
	line = g_strdup_printf(outcome == AI_STEER_DELIVERED ? _("Added to the running turn: %s")
		: _("Sent into the running turn, which did not confirm it: %s"), text);
	session_note(self, AI_VIEW_STATUS_INFO, line, TRUE);
}

void
ai_gui_session_steer(AiGuiSession *self, const gchar *text)
{
	AiSteerable *target;
	Steer *steer;

	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_return_if_fail(text != NULL);

	target = session_steerable(self);
	if (target == NULL)
	{
		session_queue_steered(self, text, _("This provider takes nothing in the middle of a turn."));
		return;
	}
	steer = g_new0(Steer, 1);
	steer->session = g_object_ref(self);
	steer->text = g_strdup(text);
	ai_steerable_steer_async(target, NULL, text, NULL, on_steered, steer);
}

/* ================================================================
 * Provider switching
 * ================================================================ */

gboolean
ai_gui_session_switch_provider(
	AiGuiSession  *self,
	const gchar   *provider_name,
	const gchar   *model,
	GError       **error
){
	g_autoptr(GObject) provider = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	g_return_val_if_fail(provider_name != NULL, FALSE);

	/* One that could not be opened with what it has is given another. */
	if (!self->open)
	{
		ai_thread_set_field(self->thread, "provider", provider_name);
		ai_thread_set_field(self->thread, "model", model);
		ai_thread_set_field(self->thread, "native-session-id", NULL);
		ai_thread_set_field(self->thread, "account", NULL);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PROVIDER_NAME]);
		g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
		session_save(self);
		return TRUE;
	}

	provider = session_build_provider(self, provider_name, model,
		ai_thread_get_field(self->thread, "effort"), FALSE, error);
	if (provider == NULL || !ai_conversation_set_provider(self->conversation, provider, error))
		return FALSE;

	session_note_provider(self, provider);
	session_start_mcp(self);
	session_touch(self);
	session_save(self);
	return TRUE;
}

const gchar *
ai_gui_session_get_effort(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_thread_get_field(self->thread, "effort");
}

gboolean
ai_gui_session_set_effort(AiGuiSession *self, const gchar *effort, GError **error)
{
	GObject *provider;
	g_autofree gchar *previous = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);

	previous = g_strdup(ai_thread_get_field(self->thread, "effort"));
	ai_thread_set_field(self->thread, "effort", effort);
	provider = self->open ? ai_conversation_get_provider(self->conversation) : NULL;
	if (provider != NULL && AI_IS_ACP_CLIENT(provider))
	{
		g_autofree gchar *name = g_strdup(ai_gui_session_get_provider_id(self));
		g_autofree gchar *model = g_strdup(ai_gui_session_get_model(self));

		/* on a preset's command line: another effort is another client */
		if (!ai_gui_session_switch_provider(self, name, model, error))
		{
			ai_thread_set_field(self->thread, "effort", previous);
			return FALSE;
		}
	}
	else if (provider != NULL && AI_IS_CLI_CLIENT(provider))
		ai_cli_client_set_effort_level(AI_CLI_CLIENT(provider), effort);
	else if (provider != NULL && AI_IS_CLIENT(provider))
		ai_client_set_effort_level(AI_CLIENT(provider), effort);
	session_save(self);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MODEL]);
	return TRUE;
}

AiPermissionMode
ai_gui_session_get_access_mode(AiGuiSession *self)
{
	AiPermissionMode mode = AI_PERMISSION_MODE_DEFAULT;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), AI_PERMISSION_MODE_DEFAULT);

	if (self->open)
		return ai_conversation_get_access_mode(self->conversation);
	if (ai_thread_get_field(self->thread, "permission-mode") != NULL)
		ai_permission_mode_from_string(ai_thread_get_field(self->thread, "permission-mode"), &mode);
	return mode;
}

/* What applies where no mode was chosen, or the provider has none. */
gchar *
ai_gui_session_dup_access(AiGuiSession *self, AiPermissionMode *out_mode, gchar **out_detail)
{
	AiPermissionMode mode;
	const gchar *label;
	const gchar *detail;
	GObject *provider;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	mode = ai_gui_session_get_access_mode(self);
	label = ai_permission_mode_get_label(mode);
	detail = ai_permission_mode_get_description(mode);
	provider = self->conversation != NULL ? ai_conversation_get_provider(self->conversation) : NULL;
	if (mode == AI_PERMISSION_MODE_DEFAULT && (self->approve_all || self->options->skip_permissions))
	{
		mode = AI_PERMISSION_MODE_FULL_ACCESS;
		label = ai_permission_mode_get_label(mode);
		detail = ai_permission_mode_get_description(mode);
	}
	else if (mode == AI_PERMISSION_MODE_DEFAULT && provider != NULL && !AI_IS_CLI_CLIENT(provider))
	{
		gboolean tools = ai_conversation_get_local_tools(self->conversation);

		label = tools ? _("Asks first") : _("No tools");
		detail = tools ? _("Every tool asks before it runs") : _("It only answers: no tool runs in this conversation");
	}
	else if (mode == AI_PERMISSION_MODE_DEFAULT)
		label = _("Provider's own");
	if (out_mode != NULL)
		*out_mode = mode;
	if (out_detail != NULL)
		*out_detail = self->access_note != NULL ? g_strdup_printf("%s\n%s", detail, self->access_note) : g_strdup(detail);
	return g_strdup(label);
}

/* The modes in which a command runs without a question: what somebody else
 * wrote could ask for one. The same bound a thread without a window has. */
static gboolean
mode_too_loose(AiPermissionMode mode)
{
	return mode == AI_PERMISSION_MODE_AUTO || mode == AI_PERMISSION_MODE_FULL_ACCESS ||
		mode == AI_PERMISSION_MODE_DEFAULT;
}

gboolean
ai_gui_session_supports_access_mode(AiGuiSession *self, AiPermissionMode mode, gchar **reason)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);

	if (mode_too_loose(mode) && ai_gui_session_get_external(self))
	{
		g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(self->thread);
		g_autofree gchar *note = NULL;

		g_object_get(record, "permission-note", &note, NULL);
		if (reason != NULL)
			*reason = note != NULL ? g_steal_pointer(&note)
				: g_strdup(_("Text from outside has reached it, so commands and the network are asked about."));
		return FALSE;
	}
	return !self->open || ai_conversation_supports_access_mode(self->conversation, mode, reason);
}

/* Somebody else's words started it, and its owner did not say that it may
 * work on its own all the same. */
gboolean
ai_gui_session_get_external(AiGuiSession *self)
{
	g_autoptr(AiThreadRecord) record = NULL;
	gboolean external = FALSE;
	gboolean allowed = FALSE;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);

	record = ai_thread_record_new_for_thread(self->thread);
	g_object_get(record, "external-input", &external, "allow-network", &allowed, NULL);
	return external && !allowed;
}

AiPermissionMode
ai_gui_session_set_access_mode(AiGuiSession *self, AiPermissionMode mode, gchar **reason)
{
	g_autofree gchar *cap = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), AI_PERMISSION_MODE_DEFAULT);

	if (self->read_only != NULL)
	{
		if (reason != NULL)
			*reason = g_strdup(self->read_only);
		return ai_gui_session_get_access_mode(self);
	}
	if (!ai_gui_session_supports_access_mode(self, mode, &cap) && ai_gui_session_get_external(self))
	{
		if (reason != NULL)
			*reason = g_steal_pointer(&cap);
		return ai_gui_session_get_access_mode(self);
	}
	if (!self->open)
	{
		session_set_field(self, "permission-mode", ai_permission_mode_to_string(mode));
		return mode;
	}
	/* These two said "ask nothing" for the whole run; a mode chosen now is
	 * the newer word. */
	self->approve_all = FALSE;
	self->options->skip_permissions = FALSE;
	g_clear_pointer(&self->access_note, g_free);
	mode = ai_conversation_set_access_mode(self->conversation, mode, &self->access_note);
	if (reason != NULL)
		*reason = g_strdup(self->access_note);
	/* the same mode with another reason is news as well */
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ACCESS_MODE]);
	return mode;
}

AiMcpTools *
ai_gui_session_get_mcp(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->mcp;
}

void
ai_gui_session_set_approval_store(AiGuiSession *self, AiApprovalStore *store)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_object(&self->approvals, store);
}

void
ai_gui_session_set_model_catalog(AiGuiSession *self, AiModelCatalog *catalog)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_object(&self->catalog, catalog);
}

void
ai_gui_session_set_usage_ledger(AiGuiSession *self, AiUsageLedger *ledger)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_object(&self->ledger, ledger);
}

void
ai_gui_session_set_text_generator(AiGuiSession *self, AiTextGenerator *generator)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_set_object(&self->generator, generator);
	if (self->open && generator != NULL)
		ai_conversation_set_text_generator(self->conversation, generator);
}

/* ---- Another conversation from this one ---- */

AiGuiSession *
ai_gui_session_fork(AiGuiSession *self, guint n_messages, guint n_blocks)
{
	g_autoptr(AiThread) thread = NULL;
	AiGuiSession *fork;
	GObject *provider;
	gboolean whole;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	ai_gui_session_sync_thread(self);
	whole = n_messages >= ai_thread_get_n_messages(self->thread) && n_blocks >= ai_thread_get_n_blocks(self->thread);
	thread = ai_thread_fork(self->thread, n_messages, n_blocks);
	ai_thread_record_activity(thread, g_get_real_time());
	ai_thread_mark_seen(thread, g_get_real_time());
	fork = ai_gui_session_new_for_thread(thread, self->options);

	/* All of it, and the engine can fork its own session: then what it
	 * read and did comes along, which the messages do not say. */
	provider = self->open ? ai_conversation_get_provider(self->conversation) : NULL;
	if (whole && provider != NULL &&
		g_object_class_find_property(G_OBJECT_GET_CLASS(provider), "fork-session") != NULL)
	{
		ai_thread_set_field(thread, "native-session-id", ai_thread_get_field(self->thread, "native-session-id"));
		fork->fork_native = ai_thread_get_field(thread, "native-session-id") != NULL;
		/* kept with it until its first turn: the id is still the other's */
		if (fork->fork_native)
			ai_thread_set_field(thread, "status", "FORK");
	}
	g_set_object(&fork->approvals, self->approvals);
	g_set_object(&fork->catalog, self->catalog);
	g_set_object(&fork->ledger, self->ledger);
	g_set_object(&fork->generator, self->generator);
	return fork;
}

/* ================================================================
 * Accessors
 * ================================================================ */

const gchar *
ai_gui_session_get_id(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_thread_get_id(self->thread);
}

const gchar *
ai_gui_session_get_title(AiGuiSession *self)
{
	const gchar *title;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	title = ai_thread_get_field(self->thread, "title");
	return title != NULL ? title : "New session";
}

void
ai_gui_session_set_title(
	AiGuiSession *self,
	const gchar  *title
){
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (title == NULL || *title == '\0' ||
	    !ai_thread_set_title(self->thread, title, AI_THREAD_TITLE_PERSON))
		return;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TITLE]);
	session_save(self);
}

const gchar *
ai_gui_session_get_provider_name(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_gui_provider_label(ai_thread_get_field(self->thread, "provider"));
}

const gchar *
ai_gui_session_get_provider_id(AiGuiSession *self)
{
	const gchar *name;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	name = ai_thread_get_field(self->thread, "provider");
	return name != NULL ? name : "";
}

const gchar *
ai_gui_session_get_model(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_thread_get_field(self->thread, "model");
}

const gchar *
ai_gui_session_get_working_directory(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->working_directory;
}

const gchar *
ai_gui_session_get_project(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	if (self->project != NULL && *self->project != '\0')
		return self->project;

	return self->working_directory;
}

const gchar *
ai_gui_session_get_field(AiGuiSession *self, const gchar *field)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_thread_get_field(self->thread, field);
}

gchar *
ai_gui_session_dup_subtitle(AiGuiSession *self)
{
	g_autofree gchar *project = NULL;
	const gchar *model;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	project = ai_project_label_for_path(ai_gui_session_get_project(self));
	model = ai_gui_session_get_model(self);

	return g_strdup_printf("%s · %s · %s", project,
		ai_gui_session_get_provider_name(self),
		model != NULL && *model != '\0' ? model : "default");
}

void
ai_gui_session_set_working_directory(
	AiGuiSession *self,
	const gchar  *path
){
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	g_return_if_fail(path != NULL);

	if (g_strcmp0(self->working_directory, path) == 0)
		return;

	g_free(self->working_directory);
	self->working_directory = g_strdup(path);
	session_set_field(self, "directory", path);

	if (self->open)
	{
		ai_conversation_set_working_directory(self->conversation, path);
		ai_resource_registry_set_working_directory(self->registry, path);
		ai_loop_runner_set_working_directory(self->loops, path);
		ai_resource_registry_scan(self->registry);
		ai_completion_context_set_working_directory(self->completion, path);
		/* each directory has its own checkpoints and its own servers */
		g_clear_object(&self->checkpoints);
		self->no_checkpoints = FALSE;
		if (self->mcp != NULL)
		{
			ai_mcp_tools_shutdown_async(self->mcp, NULL, NULL, NULL);
			g_clear_object(&self->mcp);
			session_start_mcp(self);
		}
	}

	g_object_notify_by_pspec(G_OBJECT(self),
	                         properties[PROP_WORKING_DIRECTORY]);

	/*
	 * The new directory is the project until git says otherwise, so the
	 * row moves to a plausible group immediately rather than sitting
	 * under the old project for as long as two subprocesses take.
	 */
	session_set_project(self, path);
	if (self->open)
		session_register_work(self);
}

gint64
ai_gui_session_get_updated_at(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), 0);
	return ai_thread_get_updated(self->thread) / G_USEC_PER_SEC;
}

/* ---- Where it is in the list ---- */

AiThreadLifecycle
ai_gui_session_get_lifecycle(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), AI_THREAD_ACTIVE);
	return ai_thread_get_lifecycle(self->thread, g_get_real_time());
}

static void
session_lifecycle_changed(AiGuiSession *self)
{
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PINNED]);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LIFECYCLE]);
	session_save(self);
}

void
ai_gui_session_set_lifecycle(AiGuiSession *self, AiThreadLifecycle lifecycle, gint64 until_us)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (ai_thread_set_lifecycle(self->thread, lifecycle, until_us, "person", g_get_real_time()))
		session_lifecycle_changed(self);
}

gboolean
ai_gui_session_undo_lifecycle(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);

	if (!ai_thread_undo_lifecycle(self->thread))
		return FALSE;
	session_lifecycle_changed(self);
	return TRUE;
}

gboolean
ai_gui_session_get_pinned(AiGuiSession *self)
{
	return ai_gui_session_get_lifecycle(self) == AI_THREAD_PINNED;
}

void
ai_gui_session_set_pinned(
	AiGuiSession *self,
	gboolean      pinned
){
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (ai_gui_session_get_pinned(self) != pinned)
		ai_gui_session_set_lifecycle(self, pinned ? AI_THREAD_PINNED : AI_THREAD_ACTIVE, 0);
}

gboolean
ai_gui_session_get_unread(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return ai_thread_get_unread(self->thread);
}

void
ai_gui_session_mark_seen(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	if (!ai_thread_get_unread(self->thread))
		return;
	ai_thread_mark_seen(self->thread, g_get_real_time());
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_UNREAD]);
	session_save(self);
}

void
ai_gui_session_mark_unread(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));

	ai_thread_mark_unread(self->thread);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_UNREAD]);
	session_save(self);
}

/* ---- What it is doing ---- */

AiGuiSessionState
ai_gui_session_get_state(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), AI_GUI_SESSION_IDLE);

	if (self->open)
	{
		g_autolist(AiInteraction) waiting = ai_conversation_list_interactions(self->conversation);
		AiBrigade *brigade = ai_conversation_get_brigade(self->conversation);

		if (self->awaiting_approval > 0 || waiting != NULL)
			return AI_GUI_SESSION_WAITING;
		if (brigade != NULL)
		{
			g_autoptr(GList) agents = ai_brigade_list(brigade);
			GList *iter;

			for (iter = agents; iter != NULL; iter = iter->next)
				if (ai_agent_get_state(iter->data) == AI_AGENT_STATE_WAITING_INPUT)
					return AI_GUI_SESSION_WAITING;
		}
		if (ai_gui_session_get_busy(self))
			return AI_GUI_SESSION_WORKING;
	}
	if (!self->open || self->read_only != NULL)
	{
		/* what a process without a window does with it */
		g_autoptr(AiThreadRecord) record = ai_thread_record_new_for_thread(self->thread);

		switch (ai_thread_record_get_state(record))
		{
			case AI_THREAD_STATE_QUEUED:
			case AI_THREAD_STATE_WORKING:
				return AI_GUI_SESSION_WORKING;
			case AI_THREAD_STATE_WAITING:
				return AI_GUI_SESSION_WAITING;
			case AI_THREAD_STATE_FAILED:
			case AI_THREAD_STATE_DONE:
			case AI_THREAD_STATE_STOPPED:
			default:
				break;
		}
	}
	return g_strcmp0(ai_thread_get_field(self->thread, "status"), "ERROR") == 0
		? AI_GUI_SESSION_FAILED : AI_GUI_SESSION_IDLE;
}

/* What one without a window asks; the cards say it for one that is open. */
gchar *
ai_gui_session_dup_waiting_text(AiGuiSession *self)
{
	g_autoptr(AiThreadRecord) record = NULL;
	gchar *text = NULL;

	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);

	if (ai_gui_session_get_state(self) != AI_GUI_SESSION_WAITING)
		return NULL;
	if (self->open && self->read_only == NULL)
	{
		g_autolist(AiInteraction) waiting = ai_conversation_list_interactions(self->conversation);

		return waiting != NULL ? g_strdup(ai_interaction_get_title(waiting->data)) : NULL;
	}
	record = ai_thread_record_new_for_thread(self->thread);
	g_object_get(record, "waiting-text", &text, NULL);
	return text;
}

const gchar *
ai_gui_session_state_label(AiGuiSessionState state)
{
	switch (state)
	{
		case AI_GUI_SESSION_WORKING: return _("Working");
		case AI_GUI_SESSION_WAITING: return _("Needs you");
		case AI_GUI_SESSION_FAILED:  return _("Failed");
		case AI_GUI_SESSION_IDLE:
		default:                     return NULL;
	}
}

gboolean
ai_gui_session_get_busy(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return self->open && (self->sending || ai_conversation_get_busy(self->conversation));
}

const gchar *
ai_gui_session_get_activity(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	if (!self->open)
		return "";
	return self->capture_timer != NULL ? _("Saving a checkpoint")
		: ai_conversation_get_activity(self->conversation);
}

guint
ai_gui_session_get_queued(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), 0);
	return self->queue != NULL ? ai_prompt_queue_get_length(self->queue) : 0;
}

AiConversation *
ai_gui_session_get_conversation(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->conversation;
}

AiTranscript *
ai_gui_session_get_transcript(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->conversation != NULL ? ai_conversation_get_transcript(self->conversation) : NULL;
}

AiCompletionContext *
ai_gui_session_get_completion(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->completion;
}

AiCommandSet *
ai_gui_session_get_commands(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->commands;
}

GObject *
ai_gui_session_get_provider(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->open ? ai_conversation_get_provider(self->conversation) : NULL;
}

gboolean
ai_gui_session_get_approve_all(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), FALSE);
	return self->approve_all;
}

void
ai_gui_session_set_approve_all(
	AiGuiSession *self,
	gboolean      approve_all
){
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	self->approve_all = approve_all && !ai_gui_session_get_external(self);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_ACCESS_MODE]);
}

AiGuiOptions *
ai_gui_session_get_options(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->options;
}

void
ai_gui_session_set_draft(AiGuiSession *self, const gchar *text, gint cursor, GList *images)
{
	const gchar *before;

	g_return_if_fail(AI_GUI_IS_SESSION(self));

	before = ai_thread_get_draft(self->thread, NULL, NULL);
	if (images == NULL && g_strcmp0(before != NULL ? before : "", text != NULL ? text : "") == 0)
		return;
	ai_thread_set_draft(self->thread, text != NULL && *text != '\0' ? text : NULL, cursor, images,
		g_get_real_time());
	session_save(self);
}

const gchar *
ai_gui_session_get_draft(AiGuiSession *self, gint *out_cursor, GList **out_images)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return ai_thread_get_draft(self->thread, out_cursor, out_images);
}

gchar *
ai_gui_session_export(
	AiGuiSession   *self,
	AiExportFormat  format
){
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	g_return_val_if_fail(self->open, NULL);

	return ai_transcript_export(ai_gui_session_get_transcript(self), format);
}

/* ================================================================
 * GObject boilerplate
 * ================================================================ */

static void
ai_gui_session_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiGuiSession *self = AI_GUI_SESSION(object);

	switch (prop_id)
	{
		case PROP_TITLE:
			g_value_set_string(value, ai_gui_session_get_title(self));
			break;
		case PROP_PROVIDER_NAME:
			g_value_set_string(value, ai_gui_session_get_provider_name(self));
			break;
		case PROP_MODEL:
			g_value_set_string(value, ai_gui_session_get_model(self));
			break;
		case PROP_PROJECT:
			g_value_set_string(value, ai_gui_session_get_project(self));
			break;
		case PROP_WORKING_DIRECTORY:
			g_value_set_string(value, self->working_directory);
			break;
		case PROP_BUSY:
			g_value_set_boolean(value, ai_gui_session_get_busy(self));
			break;
		case PROP_ACTIVITY:
			g_value_set_string(value, ai_gui_session_get_activity(self));
			break;
		case PROP_QUEUED:
			g_value_set_uint(value, ai_gui_session_get_queued(self));
			break;
		case PROP_UPDATED_AT:
			g_value_set_int64(value, ai_gui_session_get_updated_at(self));
			break;
		case PROP_PINNED:
			g_value_set_boolean(value, ai_gui_session_get_pinned(self));
			break;
		case PROP_LOOPS:
			g_value_take_string(value, ai_gui_session_dup_loop_summary(self));
			break;
		case PROP_STATE:
			g_value_set_int(value, (gint)ai_gui_session_get_state(self));
			break;
		case PROP_UNREAD:
			g_value_set_boolean(value, ai_gui_session_get_unread(self));
			break;
		case PROP_LIFECYCLE:
			g_value_set_int(value, (gint)ai_gui_session_get_lifecycle(self));
			break;
		case PROP_OPEN:
			g_value_set_boolean(value, self->open);
			break;
		case PROP_PREVIEW:
			g_value_set_string(value, ai_thread_get_field(self->thread, "preview"));
			break;
		case PROP_ACCESS_MODE:
			g_value_set_int(value, (gint)ai_gui_session_get_access_mode(self));
			break;
		case PROP_READ_ONLY:
			g_value_set_string(value, self->read_only);
			break;
		case PROP_EXTERNAL:
			g_value_set_boolean(value, ai_gui_session_get_external(self));
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_gui_session_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiGuiSession *self = AI_GUI_SESSION(object);

	switch (prop_id)
	{
		case PROP_TITLE:
			ai_gui_session_set_title(self, g_value_get_string(value));
			break;
		case PROP_PINNED:
			ai_gui_session_set_pinned(self, g_value_get_boolean(value));
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_gui_session_dispose(GObject *object)
{
	AiGuiSession *self = AI_GUI_SESSION(object);

	session_drop_live(self);
	session_release_claim(self);
	g_clear_object(&self->threads);
	g_clear_object(&self->open_cancellable);
	g_clear_object(&self->approvals);
	g_clear_object(&self->catalog);
	g_clear_object(&self->ledger);
	g_clear_object(&self->generator);

	G_OBJECT_CLASS(ai_gui_session_parent_class)->dispose(object);
}

static void
ai_gui_session_finalize(GObject *object)
{
	AiGuiSession *self = AI_GUI_SESSION(object);

	g_clear_object(&self->thread);
	g_clear_pointer(&self->options, ai_gui_options_free);
	g_free(self->working_directory);
	g_free(self->base_system);
	g_free(self->project);
	g_free(self->work_directory);
	g_free(self->work_outcome);
	g_free(self->loop_summary);
	g_free(self->read_only);
	g_free(self->access_note);

	G_OBJECT_CLASS(ai_gui_session_parent_class)->finalize(object);
}

static void
ai_gui_session_class_init(AiGuiSessionClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_gui_session_get_property;
	object_class->set_property = ai_gui_session_set_property;
	object_class->dispose = ai_gui_session_dispose;
	object_class->finalize = ai_gui_session_finalize;

	properties[PROP_TITLE] = g_param_spec_string("title", NULL, NULL, NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	properties[PROP_PROVIDER_NAME] = g_param_spec_string("provider-name",
		NULL, NULL, NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_MODEL] = g_param_spec_string("model", NULL, NULL, NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_WORKING_DIRECTORY] = g_param_spec_string(
		"working-directory", NULL, NULL, NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_PROJECT] = g_param_spec_string("project", NULL, NULL,
		NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_BUSY] = g_param_spec_boolean("busy", NULL, NULL, FALSE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_ACTIVITY] = g_param_spec_string("activity", NULL, NULL,
		NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_QUEUED] = g_param_spec_uint("queued", NULL, NULL, 0,
		G_MAXUINT, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_UPDATED_AT] = g_param_spec_int64("updated-at", NULL, NULL,
		0, G_MAXINT64, 0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_PINNED] = g_param_spec_boolean("pinned", NULL, NULL,
		FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

	/*
	 * "2 loops, 1 goal, next in 4m", or NULL. Notified when the schedule
	 * changes and when the heartbeat finds the relative time has moved,
	 * so a sidebar bound to it never shows a stale "next in".
	 */
	properties[PROP_LOOPS] = g_param_spec_string("loop-summary", NULL, NULL,
		NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	properties[PROP_STATE] = g_param_spec_int("state", NULL, NULL, 0, G_MAXINT, 0,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_UNREAD] = g_param_spec_boolean("unread", NULL, NULL, FALSE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_LIFECYCLE] = g_param_spec_int("lifecycle", NULL, NULL, 0, G_MAXINT, 0,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_OPEN] = g_param_spec_boolean("open", NULL, NULL, FALSE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_PREVIEW] = g_param_spec_string("preview", NULL, NULL, NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_ACCESS_MODE] = g_param_spec_int("access-mode", NULL, NULL, 0, G_MAXINT, 0,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/*
	 * Why this window may only read it, as a sentence; NULL when it may
	 * send. Another program has the conversation. A composer shows the
	 * sentence in place of its field, with "take-over" beside it when
	 * ai_gui_session_can_take_over().
	 */
	properties[PROP_READ_ONLY] = g_param_spec_string("read-only", NULL, NULL, NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/* Text from outside (a webhook, a pull request) started it. */
	properties[PROP_EXTERNAL] = g_param_spec_boolean("external", NULL, NULL, FALSE,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/* A turn was given to the engine; its block is in the transcript. */
	signals[SIGNAL_TURN_STARTED] = g_signal_new("turn-started", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * AiGuiSession::interaction:
	 * @self: the session
	 * @interaction: what an agent or a tool asks
	 *
	 * AiInteractive::interaction of the conversation, under the same rules:
	 * take a reference, return %TRUE at once, answer later. Connect before
	 * the first turn. While somebody is connected, ::approval-requested is
	 * not emitted any more: a local tool's request comes here too.
	 *
	 * Returns: %TRUE to take it
	 */
	signals[SIGNAL_INTERACTION] = g_signal_new("interaction", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, g_signal_accumulator_true_handled, NULL, NULL,
		G_TYPE_BOOLEAN, 1, AI_TYPE_INTERACTION);

	/* One sentence for the person, not for the transcript. */
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/* The record is not what is on disk any more. */
	signals[SIGNAL_SAVE] = g_signal_new("save", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/* What ai_gui_session_get_limits() says is another thing. */
	signals[SIGNAL_LIMITS] = g_signal_new("limits-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/* The checkpoint after a turn is there: what it changed can be shown. */
	signals[SIGNAL_CHECKPOINT] = g_signal_new("checkpoint", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/**
	 * AiGuiSession::approval-requested:
	 * @self: the session
	 * @tool_use: the call awaiting an answer
	 *
	 * A local tool wants to run.
	 *
	 * Forwarded from the conversation so the window connects to the
	 * object it already has. A handler that asks a person must spin its
	 * nested loop on g_main_context_get_thread_default(), for the reason
	 * the library's own approval documentation gives.
	 *
	 * Returns: an #AiToolApproval
	 */
	signals[SIGNAL_APPROVAL_REQUESTED] =
		g_signal_new("approval-requested", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, approval_accumulator, NULL, NULL,
		             G_TYPE_INT, 1, AI_TYPE_TOOL_USE);

	/**
	 * AiGuiSession::turn-finished:
	 * @self: the session
	 * @success: whether the turn completed
	 * @message: (nullable): why it did not
	 */
	signals[SIGNAL_TURN_FINISHED] =
		g_signal_new("turn-finished", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, G_TYPE_BOOLEAN, G_TYPE_STRING);

	/**
	 * AiGuiSession::agent-finished:
	 * @self: the session
	 * @agent_id: which agent
	 * @state: the terminal #AiAgentState it reached
	 */
	signals[SIGNAL_AGENT_FINISHED] =
		g_signal_new("agent-finished", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_INT);

	/**
	 * AiGuiSession::builtin-command:
	 * @self: the session
	 * @command: the resolved built-in
	 *
	 * The line was a `/command` this frontend has to run itself.
	 * Nothing was sent to the provider.
	 */
	signals[SIGNAL_BUILTIN] =
		g_signal_new("builtin-command", G_TYPE_FROM_CLASS(klass),
		             G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		             G_TYPE_NONE, 1, AI_TYPE_COMMAND_RESULT);
}

static void
ai_gui_session_init(AiGuiSession *self)
{
	self->work_lock = -1;
	self->claim = -1;
	self->used_cost = -1;
	self->work_directory = ai_work_session_default_directory();
}

AiPromptQueue *
ai_gui_session_get_queue(AiGuiSession *self)
{
	g_return_val_if_fail(AI_GUI_IS_SESSION(self), NULL);
	return self->queue;
}

void
ai_gui_session_resume_queue(AiGuiSession *self)
{
	g_return_if_fail(AI_GUI_IS_SESSION(self));
	if (!self->open)
		return;
	ai_prompt_queue_set_paused(self->queue, FALSE);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_QUEUED]);
	session_pump_queue(self);
}
