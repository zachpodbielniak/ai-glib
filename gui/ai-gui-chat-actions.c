/*
 * ai-gui-chat-actions.c - What the conversation does when it is told
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One body for each action, whoever runs it: a key, M-x, a slash command,
 * a menu, a button in a row.  Which pane it is for is asked when it runs.
 */

#include <string.h>

#include "ai-gui-block-row.h"
#include "ai-gui-capture.h"
#include "ai-gui-chat.h"
#include "ai-gui-composer.h"
#include "ai-gui-content.h"
#include "ai-gui-conversation.h"
#include "ai-gui-hub.h"
#include "ai-gui-hooks.h"
#include "ai-gui-i18n.h"
#include "ai-gui-interaction.h"
#include "ai-gui-panel.h"
#include "ai-gui-panel-model.h"
#include "ai-gui-util.h"
#include "ai-gui-voice.h"
#include "ai-gui-window-private.h"

#define ACTION(name) \
	static void name(AiActions *actions, const gchar *argument, gpointer window)

static AiGuiChatView *
chat_of(gpointer window)
{
	GtkWidget *chat = ai_gui_window_get_chat(AI_GUI_WINDOW(window));

	return chat != NULL ? AI_GUI_CHAT_VIEW(chat) : NULL;
}

static AiGuiComposer *
composer_of(gpointer window)
{
	GtkWidget *composer = ai_gui_window_get_composer(AI_GUI_WINDOW(window));

	return composer != NULL ? AI_GUI_COMPOSER(composer) : NULL;
}

static AiGuiInteractionDock *
dock_of(gpointer window)
{
	AiGuiComposer *composer = composer_of(window);

	return composer != NULL ? AI_GUI_INTERACTION_DOCK(ai_gui_composer_get_dock(composer)) : NULL;
}

static void
say(AiActions *actions, const gchar *words)
{
	ai_minibuffer_message(ai_actions_get_minibuffer(actions), words);
}

/* "5" from a count, else 1. */
static gint
count_of(const gchar *argument)
{
	gint64 n = argument != NULL ? g_ascii_strtoll(argument, NULL, 10) : 1;

	return n > 0 && n < 100000 ? (gint)n : 1;
}

/* ================================================================
 * The cursor and the turns
 * ================================================================ */

ACTION(act_select_next)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_move(chat_of(window), count_of(argument));
}

ACTION(act_select_previous)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_move(chat_of(window), -count_of(argument));
}

ACTION(act_select_first)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_select_end(chat_of(window), FALSE);
}

ACTION(act_select_last)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_select_end(chat_of(window), TRUE);
}

ACTION(act_select_none)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_select(chat_of(window), NULL);
}

ACTION(act_next_turn)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_move_turn(chat_of(window), count_of(argument));
}

ACTION(act_previous_turn)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_move_turn(chat_of(window), -count_of(argument));
}

ACTION(act_follow_latest)
{
	if (chat_of(window) == NULL)
		return;
	ai_gui_chat_view_select(chat_of(window), NULL);
	ai_gui_chat_view_scroll_to_bottom(chat_of(window));
}

ACTION(act_half_down)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_scroll(chat_of(window), 0.5 * count_of(argument), 0);
}

ACTION(act_half_up)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_scroll(chat_of(window), -0.5 * count_of(argument), 0);
}

ACTION(act_line_down)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_scroll(chat_of(window), 0.0, count_of(argument));
}

ACTION(act_line_up)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_scroll(chat_of(window), 0.0, -count_of(argument));
}

static void
on_turn_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	if (candidate != NULL && chat_of(window) != NULL)
		ai_gui_chat_view_goto_turn(chat_of(window), (guint)g_ascii_strtoull(ai_candidate_get_value(candidate), NULL, 10));
}

ACTION(act_goto_turn)
{
	AiTurnIndex *turns = chat_of(window) != NULL ? ai_gui_chat_view_get_turns(chat_of(window)) : NULL;
	GList *candidates = NULL;
	guint i;

	if (turns == NULL)
		return;
	if (argument != NULL && g_ascii_isdigit(*argument))
	{
		ai_gui_chat_view_goto_turn(chat_of(window), (guint)MAX(count_of(argument) - 1, 0));
		return;
	}
	for (i = 0; i < ai_turn_index_get_n_turns(turns); i++)
	{
		AiTurn *turn = ai_turn_index_get_turn(turns, i);
		g_autofree gchar *value = g_strdup_printf("%u", i);
		g_autofree gchar *facts = ai_turn_dup_summary(turn);

		candidates = g_list_prepend(candidates, ai_candidate_new(AI_CANDIDATE_MESSAGE, ai_turn_get_title(turn), facts, value));
	}
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), "goto-turn", _("Go to:"), NULL, candidates, TRUE,
		on_turn_chosen, window, NULL);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

ACTION(act_toggle_block)
{
	AiViewBlock *block = chat_of(window) != NULL ? ai_gui_chat_view_get_selected(chat_of(window)) : NULL;

	if (block != NULL)
		ai_view_block_set_expanded(block, !ai_view_block_get_expanded(block));
}

ACTION(act_expand)
{
	AiGuiSession *session = chat_of(window) != NULL ? ai_gui_chat_view_get_session(chat_of(window)) : NULL;
	AiTranscript *transcript;
	gboolean open = TRUE;
	guint i;

	if (session == NULL)
		return;
	/* All of them open, or all shut when one is. */
	transcript = ai_gui_session_get_transcript(session);
	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i);

		if (AI_IS_VIEW_TOOL_BLOCK(block) && ai_view_block_get_expanded(block))
			open = FALSE;
	}
	ai_gui_chat_view_set_expanded_all(chat_of(window), open);
}

ACTION(act_block_actions)
{
	if (chat_of(window) == NULL)
		return;
	if (ai_gui_chat_view_get_selected(chat_of(window)) == NULL)
		ai_gui_chat_view_move(chat_of(window), 1);
	ai_gui_chat_view_open_menu(chat_of(window));
}

/* ================================================================
 * Copying and quoting
 * ================================================================ */

static void
copied(AiActions *actions, gpointer window, const gchar *text)
{
	g_autofree gchar *words = g_strdup_printf(_("Copied %ld characters"), g_utf8_strlen(text, -1));

	gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(window)), text);
	say(actions, words);
}

/* What the keys mean when nothing was picked: the last answer. */
static AiViewBlock *
block_or_last_answer(gpointer window)
{
	AiGuiChatView *chat = chat_of(window);
	AiGuiSession *session = chat != NULL ? ai_gui_chat_view_get_session(chat) : NULL;
	AiTranscript *transcript;
	guint i;

	if (chat == NULL)
		return NULL;
	if (ai_gui_chat_view_get_selected(chat) != NULL)
		return ai_gui_chat_view_get_selected(chat);
	if (session == NULL)
		return NULL;
	transcript = ai_gui_session_get_transcript(session);
	for (i = ai_transcript_get_n_blocks(transcript); i > 0; i--)
		if (AI_IS_VIEW_TEXT_BLOCK(ai_transcript_get_block(transcript, i - 1)))
			return ai_transcript_get_block(transcript, i - 1);
	return NULL;
}

ACTION(act_copy_selection)
{
	g_autofree gchar *text = chat_of(window) != NULL ? ai_gui_chat_view_dup_selected_text(chat_of(window)) : NULL;

	if (text != NULL)
		copied(actions, window, text);
	else
		ai_actions_run(actions, "copy-block");
}

ACTION(act_copy_block)
{
	g_autofree gchar *text = NULL;
	AiExportFormat format = AI_EXPORT_FORMAT_TEXT;
	AiViewBlock *block = block_or_last_answer(window);

	/* With text marked, the key copies what is marked. */
	if (argument == NULL && chat_of(window) != NULL)
		text = ai_gui_chat_view_dup_selected_text(chat_of(window));
	if (text == NULL)
	{
		if (block == NULL)
		{
			say(actions, _("Nothing to copy"));
			return;
		}
		if (argument != NULL && !ai_export_format_from_string(argument, &format))
		{
			ai_gui_window_toast(AI_GUI_WINDOW(window), _("Copy as text, markdown or org."));
			return;
		}
		text = ai_gui_block_dup_text(block, format);
	}
	if (text != NULL)
		copied(actions, window, text);
}

ACTION(act_copy_code)
{
	AiViewBlock *block = block_or_last_answer(window);
	g_auto(GStrv) code = NULL;
	g_autofree gchar *all = NULL;

	if (block == NULL || !AI_IS_VIEW_TEXT_BLOCK(block))
		return;
	code = ai_gui_content_code_blocks(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));
	if (code[0] == NULL)
	{
		say(actions, _("No code in this"));
		return;
	}
	all = g_strjoinv("\n", code);
	copied(actions, window, all);
}

ACTION(act_quote_block)
{
	g_autoptr(AiQuote) quote = chat_of(window) != NULL ? ai_gui_chat_view_dup_quote(chat_of(window)) : NULL;
	AiViewBlock *block = block_or_last_answer(window);

	if (quote == NULL && block != NULL && AI_IS_VIEW_TEXT_BLOCK(block))
		quote = ai_quote_new_from_source(block, 0,
			(guint)strlen(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block))));
	if (quote != NULL && composer_of(window) != NULL)
		ai_gui_composer_quote(composer_of(window), quote);
	else
		say(actions, _("Only an answer can be quoted"));
}

ACTION(act_side_question)
{
	g_autofree gchar *question = g_strdup(argument);
	g_autoptr(AiQuote) quote = chat_of(window) != NULL ? ai_gui_chat_view_dup_quote(chat_of(window)) : NULL;

	/* About what is marked, when something is: it goes with the question. */
	if (quote != NULL && argument != NULL)
	{
		g_autofree gchar *text = ai_quote_format(quote, AI_EXPORT_FORMAT_MARKDOWN);

		g_free(question);
		question = g_strdup_printf("%s\n\n%s", text, argument);
	}
	ai_gui_window_open_panel(AI_GUI_WINDOW(window), "side", question);
}

ACTION(act_read_aloud)
{
	AiViewBlock *block = block_or_last_answer(window);
	g_autofree gchar *selected = chat_of(window) != NULL ? ai_gui_chat_view_dup_selected_text(chat_of(window)) : NULL;

	if (ai_gui_voice_is_reading())
		ai_gui_voice_stop_reading();
	else if (selected != NULL)
		ai_gui_voice_read(AI_GUI_WINDOW(window), selected);
	else if (block != NULL && AI_IS_VIEW_TEXT_BLOCK(block))
		ai_gui_voice_read(AI_GUI_WINDOW(window), ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));
}

/* ================================================================
 * Searching
 * ================================================================ */

static void
on_search_changed(AiGuiChatView *chat, gpointer user_data)
{
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(chat));
	AiMinibuffer *minibuffer = AI_GUI_IS_WINDOW(root) ? ai_gui_window_get_minibuffer(AI_GUI_WINDOW(root)) : NULL;
	g_autofree gchar *note = ai_gui_chat_view_dup_search_note(chat);

	if (minibuffer != NULL && g_strcmp0(ai_minibuffer_get_name(minibuffer), "search-transcript") == 0)
		ai_minibuffer_set_note(minibuffer, note);
}

static void
on_search(const gchar *input, gint direction, gpointer window)
{
	if (chat_of(window) == NULL)
		return;
	if (direction == 0)
		ai_gui_chat_view_set_search(chat_of(window), input);
	else
		ai_gui_chat_view_find(chat_of(window), direction);
}

static void
on_search_done(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	/* Kept, the marks stay for the next and the one before. */
	if (value == NULL && chat_of(window) != NULL)
		ai_gui_chat_view_set_search(chat_of(window), NULL);
}

ACTION(act_search)
{
	AiGuiChatView *chat = chat_of(window);
	AiMinibuffer *minibuffer = ai_actions_get_minibuffer(actions);

	if (chat == NULL)
		return;
	if (argument != NULL)
	{
		ai_gui_chat_view_set_search(chat, argument);
		return;
	}
	g_signal_handlers_disconnect_by_func(chat, (gpointer)on_search_changed, NULL);
	g_signal_connect(chat, "search-changed", G_CALLBACK(on_search_changed), NULL);
	ai_minibuffer_read_search(minibuffer, "search-transcript", _("Search:"), NULL, on_search_done, window, NULL);
	ai_minibuffer_set_search_func(minibuffer, on_search, window, NULL);
}

ACTION(act_search_next)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_find(chat_of(window), 1);
}

ACTION(act_search_previous)
{
	if (chat_of(window) != NULL)
		ai_gui_chat_view_find(chat_of(window), -1);
}

/* ================================================================
 * The draft
 * ================================================================ */

ACTION(act_send)
{
	if (composer_of(window) != NULL)
		ai_gui_composer_send(composer_of(window), FALSE);
}

ACTION(act_queue)
{
	if (composer_of(window) != NULL)
		ai_gui_composer_queue(composer_of(window));
}

ACTION(act_steer)
{
	AiGuiComposer *composer = composer_of(window);

	if (composer == NULL)
		return;
	if (argument != NULL)
		ai_gui_composer_steer(composer, argument);
	else
		/* Into this turn where somebody takes words, whatever Enter does. */
		ai_gui_composer_send_into_turn(composer);
}

ACTION(act_stash)
{
	AiGuiComposer *composer = composer_of(window);

	/* The same key both ways: from an empty box it brings one back. */
	if (composer != NULL && !ai_gui_composer_stash(composer) && !ai_gui_composer_pop_stash(composer))
		say(actions, _("Nothing to put aside, and nothing is"));
}

static void
on_stash_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	AiGuiComposer *composer = composer_of(window);

	if (candidate != NULL && composer != NULL)
		ai_gui_composer_take_stash(composer, (guint)g_ascii_strtoull(ai_candidate_get_value(candidate), NULL, 10));
}

ACTION(act_pop_stash)
{
	AiGuiComposer *composer = composer_of(window);
	g_autoptr(GList) stashes = composer != NULL
		? ai_gui_composer_list_stashes(ai_gui_composer_get_session(composer)) : NULL;
	GList *candidates = NULL;
	GList *at;
	guint i = 0;

	if (stashes == NULL)
	{
		say(actions, _("Nothing is put aside"));
		return;
	}
	if (stashes->next == NULL)
	{
		ai_gui_composer_pop_stash(composer);
		return;
	}
	for (at = stashes; at != NULL; at = at->next, i++)
	{
		g_autofree gchar *line = g_strdup(at->data);
		g_autofree gchar *index = g_strdup_printf("%u", i);

		g_strdelimit(line, "\r\n\t", ' ');
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_MESSAGE, line, NULL, index));
	}
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), NULL, _("Bring back:"), NULL, candidates, TRUE,
		on_stash_chosen, window, NULL);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

static void
on_captured(GBytes *png, const GError *error, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;

	if (png != NULL && composer_of(window) != NULL)
		ai_gui_composer_attach_bytes(composer_of(window), png, "window.png");
	else if (error != NULL)
		ai_gui_window_toast(window, "%s", error->message);
}

ACTION(act_capture)
{
	ai_gui_capture_window(GTK_WINDOW(window), on_captured, g_object_ref(window));
}

ACTION(act_dictate)
{
	if (composer_of(window) != NULL)
		ai_gui_dictation_toggle(AI_GUI_DICTATION(ai_gui_composer_get_dictation(composer_of(window))));
}

/* ---- in the person's own editor ---- */

typedef struct
{
	AiGuiWindow *window;
	gchar       *path;
} Editing;

/* The file goes whatever happened to it. */
static void
editing_free(Editing *self)
{
	g_autoptr(GFile) file = g_file_new_for_path(self->path);

	g_file_delete_async(file, G_PRIORITY_LOW, NULL, NULL, NULL);
	g_object_unref(self->window);
	g_free(self->path);
	g_free(self);
}

static void
on_edited_read(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Editing *self = user_data;
	g_autoptr(GBytes) bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, NULL);

	if (bytes != NULL && composer_of(self->window) != NULL)
	{
		g_autofree gchar *text = g_utf8_make_valid(g_bytes_get_data(bytes, NULL), (gssize)g_bytes_get_size(bytes));

		g_strchomp(text);
		ai_gui_composer_set_text(composer_of(self->window), text);
		ai_gui_composer_focus(composer_of(self->window));
	}
	editing_free(self);
}

static void
on_editor_done(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Editing *self = user_data;
	g_autoptr(GFile) file = g_file_new_for_path(self->path);

	if (!g_subprocess_wait_check_finish(G_SUBPROCESS(source), result, NULL))
	{
		ai_gui_window_toast(self->window, _("The editor did not end well. The draft is as it was."));
		editing_free(self);
		return;
	}
	g_file_load_bytes_async(file, NULL, on_edited_read, self);
}

static void
on_draft_written(GObject *source, GAsyncResult *result, gpointer user_data)
{
	Editing *self = user_data;
	g_autoptr(GError) error = NULL;
	g_auto(GStrv) argv = NULL;
	g_autoptr(GPtrArray) full = g_ptr_array_new();
	g_autoptr(GSubprocess) process = NULL;
	const gchar *editor = g_getenv("VISUAL") != NULL ? g_getenv("VISUAL") : g_getenv("EDITOR");
	guint i;

	if (editor == NULL)
	{
		ai_gui_window_toast(self->window, _("Set VISUAL to an editor with a window of its own."));
		editing_free(self);
		return;
	}
	if (g_file_replace_contents_finish(G_FILE(source), result, NULL, &error) &&
	    g_shell_parse_argv(editor, NULL, &argv, &error))
	{
		for (i = 0; argv[i] != NULL; i++)
			g_ptr_array_add(full, argv[i]);
		g_ptr_array_add(full, self->path);
		g_ptr_array_add(full, NULL);
		process = g_subprocess_newv((const gchar * const *)full->pdata, G_SUBPROCESS_FLAGS_NONE, &error);
	}
	if (process == NULL)
	{
		ai_gui_window_toast(self->window, "%s", error->message);
		editing_free(self);
		return;
	}
	ai_minibuffer_message(ai_gui_window_get_minibuffer(self->window), _("The draft is in your editor"));
	g_subprocess_wait_check_async(process, NULL, on_editor_done, self);
}

ACTION(act_edit_in_editor)
{
	Editing *self;
	g_autofree gchar *text = NULL;
	g_autofree gchar *name = NULL;
	g_autoptr(GFile) file = NULL;
	g_autoptr(GBytes) bytes = NULL;

	if (composer_of(window) == NULL)
		return;
	text = ai_gui_composer_get_text(composer_of(window));
	name = g_strdup_printf("ai-gui-draft-%08x.md", g_random_int());
	self = g_new0(Editing, 1);
	self->window = g_object_ref(window);
	self->path = g_build_filename(g_get_user_runtime_dir(), name, NULL);
	file = g_file_new_for_path(self->path);
	/* not nothing: GIO's asynchronous write refuses an empty one, and then
	 * never answers */
	bytes = text != NULL && *text != '\0' ? g_bytes_new(text, strlen(text)) : g_bytes_new_static("\n", 1);
	g_file_replace_contents_bytes_async(file, bytes, NULL, FALSE, G_FILE_CREATE_PRIVATE, NULL, on_draft_written, self);
}

/* ================================================================
 * Again, and from here
 * ================================================================ */

/* The turn of the cursor, or the last. */
static gint
turn_of(AiGuiChatView *chat, AiConversation *conversation)
{
	AiViewBlock *block = ai_gui_chat_view_get_selected(chat);
	gint turn = block != NULL ? ai_conversation_find_turn(conversation, block) : -1;

	return turn >= 0 ? turn : (gint)ai_conversation_get_n_turns(conversation) - 1;
}

/* What was sent in @turn, taken before the history is shortened. */
static gchar *
turn_text(AiConversation *conversation, gint turn, GList **out_blocks)
{
	AiViewBlock *block = NULL;
	AiMessage *message = NULL;
	GList *at;

	*out_blocks = NULL;
	if (turn < 0 || !ai_conversation_get_turn(conversation, (guint)turn, &block, &message))
		return NULL;
	for (at = message != NULL ? ai_message_get_content_blocks(message) : NULL; at != NULL; at = at->next)
		if (AI_IS_IMAGE_CONTENT(at->data) || AI_IS_DOCUMENT_CONTENT(at->data))
			*out_blocks = g_list_append(*out_blocks, g_object_ref(at->data));
	if (block != NULL && AI_IS_VIEW_TURN_BLOCK(block))
		return g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	return message != NULL ? ai_message_get_text(message) : NULL;
}

/* Says what became of the program's own session: forked at that point with
 * all it did, or begun anew with the words only. */
static gboolean
rewind_to(gpointer window, AiConversation *conversation, guint turn)
{
	g_autofree gchar *words = NULL;
	g_autoptr(GError) error = NULL;
	AiRewindMethod method = AI_REWIND_NONE;

	if (!ai_conversation_rewind_to_turn(conversation, turn, &method, &words, &error))
	{
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", error->message);
		return FALSE;
	}
	if (words != NULL)
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", words);
	else if (method == AI_REWIND_FRESH)
		ai_gui_window_toast(AI_GUI_WINDOW(window),
			_("A new session goes on from here. It knows what was said, not what was done between."));
	return TRUE;
}

static AiGuiSession *
idle_session(gpointer window)
{
	AiGuiSession *session = chat_of(window) != NULL ? ai_gui_chat_view_get_session(chat_of(window)) : NULL;

	if (session != NULL && ai_gui_session_get_busy(session))
	{
		ai_gui_window_toast(AI_GUI_WINDOW(window), _("A turn is running. Stop it first."));
		return NULL;
	}
	return session;
}

ACTION(act_retry)
{
	AiGuiChatView *chat = chat_of(window);
	AiGuiSession *session = idle_session(window);
	AiConversation *conversation;
	g_autofree gchar *text = NULL;
	g_autoptr(GError) error = NULL;
	GList *blocks = NULL;
	gint turn;

	if (session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(session);
	turn = turn_of(chat, conversation);
	text = turn_text(conversation, turn, &blocks);
	if (text != NULL && !rewind_to(window, conversation, (guint)turn))
	{
		g_list_free_full(blocks, g_object_unref);
		return;
	}
	if (text == NULL)
		say(actions, _("Nothing was sent yet"));
	else if (!ai_gui_session_send(session, text, blocks, &error))
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", error != NULL ? error->message : _("It could not be sent."));
	g_list_free_full(blocks, g_object_unref);
	ai_gui_chat_view_select(chat, NULL);
	ai_gui_chat_view_scroll_to_bottom(chat);
}

ACTION(act_edit_from_here)
{
	AiGuiChatView *chat = chat_of(window);
	AiGuiSession *session = idle_session(window);
	AiGuiComposer *composer = composer_of(window);
	AiConversation *conversation;
	g_autofree gchar *text = NULL;
	GList *blocks = NULL;
	gint turn;

	if (session == NULL || composer == NULL)
		return;
	conversation = ai_gui_session_get_conversation(session);
	turn = turn_of(chat, conversation);
	text = turn_text(conversation, turn, &blocks);
	if (text == NULL)
		say(actions, _("There is no message to edit here"));
	else if (rewind_to(window, conversation, (guint)turn))
	{
		ai_gui_composer_stash(composer);
		ai_gui_composer_set_text(composer, text);
		ai_gui_composer_attach_blocks(composer, blocks);
		ai_gui_chat_view_select(chat, NULL);
		ai_gui_composer_focus(composer);
	}
	g_list_free_full(blocks, g_object_unref);
}

/* Everything up to and with the turn the cursor is in, in a conversation
 * of its own. */
ACTION(act_fork_here)
{
	AiGuiChatView *chat = chat_of(window);
	AiGuiSession *session = idle_session(window);
	AiConversation *conversation;
	AiTranscript *transcript;
	g_autoptr(AiGuiSession) fork = NULL;
	AiViewBlock *block = NULL;
	AiMessage *message = NULL;
	guint n_messages = G_MAXUINT;
	guint n_blocks = G_MAXUINT;
	gint turn;
	guint i;

	if (session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(session);
	transcript = ai_gui_session_get_transcript(session);
	turn = turn_of(chat, conversation);
	if (turn < 0)
	{
		say(actions, _("There is no turn to branch after"));
		return;
	}
	/* To where the next one begins; the last turn is all there is. */
	if (ai_conversation_get_turn(conversation, (guint)turn + 1, &block, &message))
	{
		gint at = g_list_index(ai_conversation_get_messages(conversation), message);

		for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
			if (ai_transcript_get_block(transcript, i) == block)
				break;
		if (at < 0 || i == ai_transcript_get_n_blocks(transcript))
		{
			say(actions, _("That turn is in a summary by now, and cannot be branched from"));
			return;
		}
		n_messages = (guint)at;
		n_blocks = i;
	}
	fork = ai_gui_session_fork(session, n_messages, n_blocks);
	ai_gui_session_store_add(ai_gui_hub_get_store(ai_gui_window_get_hub(AI_GUI_WINDOW(window))), fork);
	ai_gui_window_show_session(AI_GUI_WINDOW(window), fork, TRUE);
	say(actions, _("A new session that goes on after this turn. The other one stays as it is."));
}

/* ---- "How to sign in", from an error ---- */

static void
on_health(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(AiProviderHealth) health = ai_provider_health_check_finish(result, NULL);
	const gchar *command = health != NULL ? ai_provider_health_get_login_command(health) : NULL;
	const gchar *message = health != NULL ? ai_provider_health_get_message(health) : NULL;
	AdwDialog *dialog = adw_alert_dialog_new(_("Signing in"), command != NULL
		? _("Run this in a terminal, then try again. It is on the clipboard.") : NULL);
	GtkWidget *label = gtk_label_new(command != NULL ? command
		: message != NULL ? message : _("This provider did not say how."));

	/* Shown and copied, never run: signing in is the person's to do. */
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	if (command != NULL)
	{
		gtk_widget_add_css_class(label, "ai-command");
		gtk_widget_add_css_class(label, "ai-monospace");
		gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(window)), command);
	}
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", _("Close"));
	adw_dialog_present(dialog, GTK_WIDGET(window));
}

/* ---- an ACP agent's own sign-in, in a terminal ---- */

typedef struct
{
	AiGuiWindow *window;
	gchar      **argv;
	gchar      **env;        /* all of it: it can hold keys, and is not shown */
	gchar      **added;      /* what the agent asks for, which is */
} SignIn;

static void
sign_in_free(gpointer data, GClosure *closure)
{
	SignIn *job = data;

	g_object_unref(job->window);
	g_strfreev(job->argv);
	g_strfreev(job->env);
	g_strfreev(job->added);
	g_free(job);
}

static void
on_sign_in_answer(AdwAlertDialog *dialog, const gchar *response, gpointer user_data)
{
	SignIn *job = user_data;

	if (g_str_equal(response, "run"))
		ai_gui_terminal_run(job->window, (const gchar * const *)job->argv, (const gchar * const *)job->env);
	else if (g_str_equal(response, "copy"))
	{
		g_autofree gchar *line = ai_gui_command_line((const gchar * const *)job->argv, (const gchar * const *)job->added);

		gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(job->window)), line);
		ai_gui_window_toast(job->window, "%s", _("Copied. Run it in a terminal, then send the message again."));
	}
}

/* Of @env, what neither this process nor the person's settings have. */
static gchar **
sign_in_added(AiAcpClient *client, const gchar * const *env)
{
	const gchar * const *given = ai_cli_client_get_base_environ(AI_CLI_CLIENT(client));
	g_auto(GStrv) base = given != NULL ? g_strdupv((gchar **)given) : g_get_environ();
	GHashTable *set = ai_cli_client_get_environment(AI_CLI_CLIENT(client));
	GPtrArray *added = g_ptr_array_new();
	guint i;

	for (i = 0; env[i] != NULL; i++)
	{
		const gchar *value = strchr(env[i], '=');
		g_autofree gchar *name = value != NULL ? g_strndup(env[i], (gsize)(value - env[i])) : NULL;

		if (name != NULL && g_strcmp0(value + 1, g_environ_getenv(base, name)) != 0 &&
		    (set == NULL || g_strcmp0(value + 1, g_hash_table_lookup(set, name)) != 0))
			g_ptr_array_add(added, g_strdup(env[i]));
	}
	g_ptr_array_add(added, NULL);
	return (gchar **)g_ptr_array_free(added, FALSE);
}

/* The command is named first, whole.  The agent chose its words, and it is
 * the program that is configured, not one that it names. */
static void
sign_in_ask(AiGuiWindow *window, AiAcpClient *client, guint which)
{
	SignIn *job;
	AdwDialog *dialog;
	GtkWidget *label;
	g_autofree gchar *name = NULL;
	g_autofree gchar *title = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *shown = NULL;
	g_auto(GStrv) argv = NULL;
	g_auto(GStrv) env = NULL;

	if (!ai_acp_client_get_terminal_login(client, which, &name, &argv, &env))
		return;
	job = g_new0(SignIn, 1);
	job->window = g_object_ref(window);
	job->argv = g_steal_pointer(&argv);
	job->env = g_steal_pointer(&env);
	job->added = sign_in_added(client, (const gchar * const *)job->env);
	line = ai_gui_command_line((const gchar * const *)job->argv, (const gchar * const *)job->added);
	shown = ai_gui_plain_text(line);
	title = ai_gui_plain_line(name);
	dialog = adw_alert_dialog_new(title, ai_gui_terminal_is_built()
		? _("This is run in a terminal here, where you answer what it asks:") : _("Run this in a terminal, then send the message again:"));
	label = gtk_label_new(shown);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_widget_set_focusable(label, FALSE);
	gtk_widget_add_css_class(label, "ai-command");
	gtk_widget_add_css_class(label, "ai-monospace");
	adw_alert_dialog_set_extra_child(ADW_ALERT_DIALOG(dialog), label);
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", _("Cancel"));
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "copy", _("Copy it"));
	if (ai_gui_terminal_is_built())
		adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "run", _("Run it here"));
	adw_alert_dialog_set_default_response(ADW_ALERT_DIALOG(dialog), "close");
	adw_alert_dialog_set_close_response(ADW_ALERT_DIALOG(dialog), "close");
	g_signal_connect_data(dialog, "response", G_CALLBACK(on_sign_in_answer), job, sign_in_free, 0);
	adw_dialog_present(dialog, GTK_WIDGET(window));
}

static void
on_sign_in_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	GObject *provider = session != NULL ? ai_gui_session_get_provider(session) : NULL;

	if (candidate != NULL && provider != NULL && AI_IS_ACP_CLIENT(provider))
		sign_in_ask(AI_GUI_WINDOW(window), AI_ACP_CLIENT(provider),
			(guint)g_ascii_strtoull(ai_candidate_get_value(candidate), NULL, 10));
}

/* FALSE: this provider has no such program. */
static gboolean
sign_in_terminal(gpointer window, GObject *provider)
{
	GList *ways = NULL;
	guint n = 0;
	gchar *name = NULL;

	if (provider == NULL || !AI_IS_ACP_CLIENT(provider))
		return FALSE;
	while (n < 32 && ai_acp_client_get_terminal_login(AI_ACP_CLIENT(provider), n, &name, NULL, NULL))
	{
		g_autofree gchar *value = g_strdup_printf("%u", n);
		g_autofree gchar *title = ai_gui_plain_line(name);

		ways = g_list_append(ways, ai_candidate_new(AI_CANDIDATE_PLAIN, title, NULL, value));
		g_clear_pointer(&name, g_free);
		n++;
	}
	if (n == 1)
		sign_in_ask(AI_GUI_WINDOW(window), AI_ACP_CLIENT(provider), 0);
	else if (n > 1)
		ai_minibuffer_read(ai_gui_window_get_minibuffer(AI_GUI_WINDOW(window)), "sign-in", _("Sign in how:"), NULL, ways, TRUE,
			on_sign_in_chosen, window, NULL);
	g_list_free_full(ways, (GDestroyNotify)ai_candidate_free);
	return n > 0;
}

ACTION(act_sign_in)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));

	if (session != NULL && sign_in_terminal(window, ai_gui_session_get_provider(session)))
		return;
	if (session != NULL)
		ai_provider_health_check_async(ai_gui_session_get_provider(session), 8000, NULL, on_health, g_object_ref(window));
}

/* ================================================================
 * Answers
 * ================================================================ */

ACTION(act_approve)
{
	if (dock_of(window) != NULL)
		ai_gui_interaction_dock_answer(dock_of(window), AI_GUI_ANSWER_ALLOW, NULL);
}

ACTION(act_approve_always)
{
	if (dock_of(window) != NULL)
		ai_gui_interaction_dock_answer(dock_of(window), AI_GUI_ANSWER_ALWAYS, NULL);
}

ACTION(act_deny)
{
	if (dock_of(window) != NULL)
		ai_gui_interaction_dock_answer(dock_of(window), AI_GUI_ANSWER_DENY, argument);
}

ACTION(act_answer)
{
	if (dock_of(window) == NULL || !ai_gui_interaction_dock_focus(dock_of(window)))
		say(actions, _("Nothing is waiting for you"));
}

/* ================================================================
 * The table
 * ================================================================ */

typedef struct
{
	const gchar  *name;
	AiActionFunc  func;
} Handler;

static const Handler HANDLERS[] = {
	{ "select-next",           act_select_next },
	{ "select-previous",       act_select_previous },
	{ "select-first",          act_select_first },
	{ "select-last",           act_select_last },
	{ "select-none",           act_select_none },
	{ "next-turn",             act_next_turn },
	{ "previous-turn",         act_previous_turn },
	{ "goto-turn",             act_goto_turn },
	{ "follow-latest",         act_follow_latest },
	{ "scroll-half-down",      act_half_down },
	{ "scroll-half-up",        act_half_up },
	{ "scroll-line-down",      act_line_down },
	{ "scroll-line-up",        act_line_up },
	{ "toggle-block",          act_toggle_block },
	{ "block-actions",         act_block_actions },
	{ "copy-block",            act_copy_block },
	{ "copy-code",             act_copy_code },
	{ "copy-selection",        act_copy_selection },
	{ "quote-block",           act_quote_block },
	{ "read-aloud",            act_read_aloud },
	{ "expand",                act_expand },
	{ "search-transcript",     act_search },
	{ "search-next",           act_search_next },
	{ "search-previous",       act_search_previous },
	{ "send",                  act_send },
	{ "queue-message",         act_queue },
	{ "steer",                 act_steer },
	{ "retry",                 act_retry },
	{ "edit-from-here",        act_edit_from_here },
	{ "side-question",         act_side_question },
	{ "approve",               act_approve },
	{ "approve-always",        act_approve_always },
	{ "deny",                  act_deny },
	{ "answer-question",       act_answer },
	{ "review-plan",           act_answer },
	{ "stash-draft",           act_stash },
	{ "pop-stash",             act_pop_stash },
	{ "edit-in-editor",        act_edit_in_editor },
	{ "attach-window-capture", act_capture },
	{ "dictate",               act_dictate }
};

void
ai_gui_chat_register(AiGuiWindow *window)
{
	AiActions *actions = ai_gui_window_get_actions(window);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(HANDLERS); i++)
		ai_actions_register(actions, HANDLERS[i].name, NULL, NULL, HANDLERS[i].func, window, NULL);

	/* Not one of the table: only a row with an error offers it. */
	ai_actions_register(actions, "sign-in", _("Show how to sign in to the provider"), "Model and permissions",
		act_sign_in, window, NULL);
	ai_actions_register(actions, "fork-from-here", _("Branch a new session after this turn"), "Turns",
		act_fork_here, window, NULL);
}

/* ================================================================
 * The seam (gui/ai-gui-conversation.h)
 * ================================================================ */

gchar *
ai_gui_conversation_dup_refusal(
	const gchar   *name,
	AiGuiChatView *chat,
	AiGuiComposer *composer
){
	static const gchar *const ANSWERS[] = {
		"approve", "approve-always", "deny", "answer-question", "review-plan", NULL };
	static const gchar *const AFTER[] = { "retry", "edit-from-here", "fork-from-here", NULL };
	AiGuiSession *session = chat != NULL ? ai_gui_chat_view_get_session(chat) : NULL;

	if (g_strv_contains(ANSWERS, name) && (composer == NULL || ai_gui_interaction_dock_get_current(
		AI_GUI_INTERACTION_DOCK(ai_gui_composer_get_dock(composer))) == NULL))
		return g_strdup(_("Nothing is waiting for you"));
	if (g_strv_contains(AFTER, name))
	{
		if (session == NULL || ai_transcript_get_n_blocks(ai_gui_session_get_transcript(session)) == 0)
			return g_strdup(_("Nothing was said yet"));
		if (ai_gui_session_get_busy(session))
			return g_strdup(_("A turn is running"));
	}
	if (g_strcmp0(name, "read-aloud") == 0 && !ai_gui_voice_can_speak())
		return g_strdup(_("No voice is set up (voice.tts_url)"));
	if (g_strcmp0(name, "dictate") == 0 && !ai_gui_voice_can_listen())
		return g_strdup(_("No speech service is set up (voice.stt_url)"));
	return NULL;
}

gboolean
ai_gui_conversation_quit(
	AiGuiChatView *chat,
	AiGuiComposer *composer
){
	if (composer != NULL && ai_gui_composer_quit(composer))
		return TRUE;
	if (ai_gui_voice_is_reading())
	{
		ai_gui_voice_stop_reading();
		return TRUE;
	}
	if (chat == NULL)
		return FALSE;
	if (ai_gui_chat_view_get_searching(chat))
	{
		ai_gui_chat_view_set_search(chat, NULL);
		return TRUE;
	}
	if (ai_gui_chat_view_get_selected(chat) != NULL)
	{
		ai_gui_chat_view_select(chat, NULL);
		return TRUE;
	}
	return FALSE;
}
