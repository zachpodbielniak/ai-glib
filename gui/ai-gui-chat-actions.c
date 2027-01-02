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
#include "ai-gui-controls.h"
#include "ai-gui-hooks.h"
#include "ai-gui-interaction.h"
#include "ai-gui-panel.h"
#include "ai-gui-voice.h"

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
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), "goto-turn", "Go to:", NULL, candidates, TRUE,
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
	g_autofree gchar *words = g_strdup_printf("Copied %ld characters", g_utf8_strlen(text, -1));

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
			say(actions, "Nothing to copy");
			return;
		}
		if (argument != NULL && !ai_export_format_from_string(argument, &format))
		{
			ai_gui_window_toast(AI_GUI_WINDOW(window), "Copy as text, markdown or org.");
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
		say(actions, "No code in this");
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
		say(actions, "Only an answer can be quoted");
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
	ai_minibuffer_read_search(minibuffer, "search-transcript", "Search:", NULL, on_search_done, window, NULL);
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
		/* Into this turn, whatever Enter does. */
		ai_gui_composer_send(composer, !ai_gui_composer_get_prefer_steer());
}

ACTION(act_clear_draft)
{
	if (composer_of(window) != NULL)
		ai_gui_composer_set_text(composer_of(window), "");
}

ACTION(act_stash)
{
	AiGuiComposer *composer = composer_of(window);

	/* The same key both ways: from an empty box it brings one back. */
	if (composer != NULL && !ai_gui_composer_stash(composer) && !ai_gui_composer_pop_stash(composer))
		say(actions, "Nothing to put aside, and nothing is");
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
		say(actions, "Nothing is put aside");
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
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), NULL, "Bring back:", NULL, candidates, TRUE,
		on_stash_chosen, window, NULL);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

static void
attach_path(AiGuiComposer *composer, const gchar *value, const gchar *directory)
{
	g_autofree gchar *path = ai_minibuffer_expand_path(value, directory);
	g_autoptr(GFile) file = g_file_new_for_path(path);

	ai_gui_composer_attach_file(composer, file);
}

static void
on_attach_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	AiGuiComposer *composer = composer_of(window);
	AiGuiSession *session = composer != NULL ? ai_gui_composer_get_session(composer) : NULL;
	const gchar *directory = session != NULL ? ai_gui_session_get_working_directory(session) : NULL;
	GList *answers;
	GList *at;

	if (value == NULL || composer == NULL)
		return;
	answers = ai_minibuffer_dup_answers(ai_gui_window_get_minibuffer(AI_GUI_WINDOW(window)));
	if (answers == NULL)
		attach_path(composer, value, directory);
	for (at = answers; at != NULL; at = at->next)
		attach_path(composer, ai_candidate_get_value(at->data), directory);
	g_list_free_full(answers, (GDestroyNotify)ai_candidate_free);
	ai_gui_composer_focus(composer);
}

ACTION(act_find_file)
{
	AiGuiComposer *composer = composer_of(window);
	AiGuiSession *session = composer != NULL ? ai_gui_composer_get_session(composer) : NULL;
	AiMinibuffer *minibuffer = ai_actions_get_minibuffer(actions);

	if (session == NULL)
		return;
	if (argument != NULL)
	{
		attach_path(composer, argument, ai_gui_session_get_working_directory(session));
		return;
	}
	ai_minibuffer_read_file(minibuffer, "find-file", "Attach:", NULL, ai_gui_session_get_working_directory(session),
		FALSE, on_attach_chosen, window, NULL);
	ai_minibuffer_set_multiple(minibuffer, TRUE);
}

ACTION(act_attach_clipboard)
{
	if (composer_of(window) != NULL)
		ai_gui_composer_paste_image(composer_of(window));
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
		ai_gui_window_toast(self->window, "The editor did not end well. The draft is as it was.");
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
		ai_gui_window_toast(self->window, "Set VISUAL to an editor with a window of its own.");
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
	ai_minibuffer_message(ai_gui_window_get_minibuffer(self->window), "The draft is in your editor");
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
	bytes = g_bytes_new(text, strlen(text));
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
			"A new session goes on from here. It knows what was said, not what was done between.");
	return TRUE;
}

static AiGuiSession *
idle_session(gpointer window)
{
	AiGuiSession *session = chat_of(window) != NULL ? ai_gui_chat_view_get_session(chat_of(window)) : NULL;

	if (session != NULL && ai_gui_session_get_busy(session))
	{
		ai_gui_window_toast(AI_GUI_WINDOW(window), "A turn is running. Stop it first.");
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
		say(actions, "Nothing was sent yet");
	else if (!ai_gui_session_send(session, text, blocks, &error))
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", error != NULL ? error->message : "It could not be sent.");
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
		say(actions, "There is no message to edit here");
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

static void
on_compacted(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autofree gchar *words = NULL;
	g_autoptr(GError) error = NULL;

	ai_conversation_compact_finish(AI_CONVERSATION(source), result, &words, &error);
	ai_gui_window_toast(window, "%s", error != NULL ? error->message : words != NULL ? words : "Done");
}

ACTION(act_compact)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	AiConversation *conversation;
	g_autofree gchar *reason = NULL;
	g_autoptr(GError) error = NULL;

	if (session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(session);
	if (g_strcmp0(argument, "undo") == 0)
	{
		if (!ai_conversation_undo_compaction(conversation, &error))
			ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", error->message);
		return;
	}
	if (ai_conversation_get_compact_method(conversation, &reason) == AI_COMPACT_NONE)
	{
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", reason != NULL ? reason : "There is nothing to summarise.");
		return;
	}
	say(actions, "Making room");
	ai_conversation_compact_async(conversation, argument, NULL, on_compacted, g_object_ref(window));
}

/* ---- "How to sign in", from an error ---- */

static void
on_health(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiGuiWindow) window = user_data;
	g_autoptr(AiProviderHealth) health = ai_provider_health_check_finish(result, NULL);
	const gchar *command = health != NULL ? ai_provider_health_get_login_command(health) : NULL;
	const gchar *message = health != NULL ? ai_provider_health_get_message(health) : NULL;
	AdwDialog *dialog = adw_alert_dialog_new("Signing in", command != NULL
		? "Run this in a terminal, then try again. It is on the clipboard." : NULL);
	GtkWidget *label = gtk_label_new(command != NULL ? command
		: message != NULL ? message : "This provider did not say how.");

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
	adw_alert_dialog_add_response(ADW_ALERT_DIALOG(dialog), "close", "Close");
	adw_dialog_present(dialog, GTK_WIDGET(window));
}

ACTION(act_sign_in)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));

	if (session != NULL)
		ai_provider_health_check_async(ai_gui_session_get_provider(session), 8000, NULL, on_health, g_object_ref(window));
}

/* ================================================================
 * Answers and modes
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
		say(actions, "Nothing is waiting for you");
}

static void
apply_mode(gpointer window, AiPermissionMode mode)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	g_autofree gchar *words = session != NULL ? ai_gui_mode_apply(session, mode) : NULL;

	if (words != NULL)
		ai_gui_window_toast(AI_GUI_WINDOW(window), "%s", words);
}

static void
on_mode_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	AiPermissionMode mode;

	if (candidate != NULL && ai_permission_mode_from_string(ai_candidate_get_value(candidate), &mode))
		apply_mode(window, mode);
}

static const AiPermissionMode MODES[] = {
	AI_PERMISSION_MODE_PLAN, AI_PERMISSION_MODE_SUPERVISED, AI_PERMISSION_MODE_ACCEPT_EDITS,
	AI_PERMISSION_MODE_AUTO, AI_PERMISSION_MODE_FULL_ACCESS
};

ACTION(act_permission_mode)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	AiConversation *conversation = session != NULL ? ai_gui_session_get_conversation(session) : NULL;
	AiPermissionMode mode;
	GList *candidates = NULL;
	guint i;

	if (conversation == NULL)
		return;
	if (argument != NULL)
	{
		if (ai_permission_mode_from_string(argument, &mode))
			apply_mode(window, mode);
		else
			ai_gui_window_toast(AI_GUI_WINDOW(window), "The modes are plan, supervised, accept-edits, auto and full-access.");
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(MODES); i++)
	{
		AiCandidate *candidate = ai_candidate_new(AI_CANDIDATE_SETTING, ai_permission_mode_get_label(MODES[i]),
			ai_permission_mode_get_description(MODES[i]), ai_permission_mode_to_string(MODES[i]));
		g_autofree gchar *reason = NULL;

		if (!ai_conversation_supports_access_mode(conversation, MODES[i], &reason))
			ai_candidate_set_disabled_reason(candidate, reason != NULL ? reason : "Not with this provider");
		candidates = g_list_append(candidates, candidate);
	}
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), "permission-mode", "Without asking:", NULL, candidates, TRUE,
		on_mode_chosen, window, NULL);
	ai_minibuffer_select(ai_actions_get_minibuffer(actions),
		ai_permission_mode_to_string(ai_conversation_get_access_mode(conversation)));
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

ACTION(act_cycle_mode)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	AiConversation *conversation = session != NULL ? ai_gui_session_get_conversation(session) : NULL;
	guint i;
	guint step;

	if (conversation == NULL)
		return;
	for (i = 0; i < G_N_ELEMENTS(MODES) && MODES[i] != ai_conversation_get_access_mode(conversation); i++);
	for (step = 1; step <= G_N_ELEMENTS(MODES); step++)
	{
		AiPermissionMode next = MODES[(i + step) % G_N_ELEMENTS(MODES)];

		/* Everything allowed is chosen, never come upon by pressing a key
		 * once too often. */
		if (next == AI_PERMISSION_MODE_FULL_ACCESS || !ai_conversation_supports_access_mode(conversation, next, NULL))
			continue;
		apply_mode(window, next);
		say(actions, ai_permission_mode_get_label(ai_conversation_get_access_mode(conversation)));
		return;
	}
}

ACTION(act_plan_mode)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));

	if (session != NULL)
		apply_mode(window, ai_conversation_get_access_mode(ai_gui_session_get_conversation(session)) ==
			AI_PERMISSION_MODE_PLAN ? AI_PERMISSION_MODE_SUPERVISED : AI_PERMISSION_MODE_PLAN);
}

static void
on_effort_chosen(const gchar *value, const AiCandidate *candidate, gpointer window)
{
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));

	if (value != NULL && session != NULL && !ai_gui_effort_set(ai_gui_session_get_provider(session), value))
		ai_gui_window_toast(AI_GUI_WINDOW(window), "This provider does not take that effort.");
}

ACTION(act_effort)
{
	static const gchar *const LEVELS[] = { "low", "medium", "high", "xhigh", "max" };
	AiGuiSession *session = ai_gui_window_get_session(AI_GUI_WINDOW(window));
	const gchar *now = session != NULL ? ai_gui_effort_get(ai_gui_session_get_provider(session)) : NULL;
	GList *candidates = NULL;
	guint i;

	if (argument != NULL || session == NULL)
	{
		on_effort_chosen(argument, NULL, window);
		return;
	}
	for (i = 0; i < G_N_ELEMENTS(LEVELS); i++)
		candidates = g_list_append(candidates, ai_candidate_new(AI_CANDIDATE_SETTING, LEVELS[i], NULL, LEVELS[i]));
	ai_minibuffer_read(ai_actions_get_minibuffer(actions), "switch-effort", "Effort:", NULL, candidates, TRUE,
		on_effort_chosen, window, NULL);
	if (now != NULL)
		ai_minibuffer_select(ai_actions_get_minibuffer(actions), now);
	g_list_free_full(candidates, (GDestroyNotify)ai_candidate_free);
}

/* ================================================================
 * The table
 * ================================================================ */

typedef struct
{
	const gchar  *name;
	AiActionFunc  func;
	gboolean      spare;     /* only when the window has none of its own */
} Handler;

static const Handler HANDLERS[] = {
	{ "select-next",           act_select_next, FALSE },
	{ "select-previous",       act_select_previous, FALSE },
	{ "select-first",          act_select_first, FALSE },
	{ "select-last",           act_select_last, FALSE },
	{ "select-none",           act_select_none, FALSE },
	{ "next-turn",             act_next_turn, FALSE },
	{ "previous-turn",         act_previous_turn, FALSE },
	{ "goto-turn",             act_goto_turn, FALSE },
	{ "follow-latest",         act_follow_latest, FALSE },
	{ "scroll-half-down",      act_half_down, FALSE },
	{ "scroll-half-up",        act_half_up, FALSE },
	{ "scroll-line-down",      act_line_down, FALSE },
	{ "scroll-line-up",        act_line_up, FALSE },
	{ "toggle-block",          act_toggle_block, FALSE },
	{ "block-actions",         act_block_actions, FALSE },
	{ "copy-block",            act_copy_block, FALSE },
	{ "copy-code",             act_copy_code, FALSE },
	{ "copy-selection",        act_copy_selection, FALSE },
	{ "quote-block",           act_quote_block, FALSE },
	{ "read-aloud",            act_read_aloud, FALSE },
	{ "expand",                act_expand, FALSE },
	{ "search-transcript",     act_search, FALSE },
	{ "search-next",           act_search_next, FALSE },
	{ "search-previous",       act_search_previous, FALSE },
	{ "send",                  act_send, FALSE },
	{ "queue-message",         act_queue, FALSE },
	{ "steer",                 act_steer, FALSE },
	{ "retry",                 act_retry, FALSE },
	{ "edit-from-here",        act_edit_from_here, FALSE },
	{ "side-question",         act_side_question, FALSE },
	{ "approve",               act_approve, FALSE },
	{ "approve-always",        act_approve_always, FALSE },
	{ "deny",                  act_deny, FALSE },
	{ "answer-question",       act_answer, FALSE },
	{ "review-plan",           act_answer, FALSE },
	{ "clear-draft",           act_clear_draft, FALSE },
	{ "stash-draft",           act_stash, FALSE },
	{ "pop-stash",             act_pop_stash, FALSE },
	{ "edit-in-editor",        act_edit_in_editor, FALSE },
	{ "find-file",             act_find_file, FALSE },
	{ "attach-clipboard",      act_attach_clipboard, FALSE },
	{ "attach-window-capture", act_capture, FALSE },
	{ "dictate",               act_dictate, FALSE },
	{ "permission-mode",       act_permission_mode, TRUE },
	{ "cycle-permission-mode", act_cycle_mode, TRUE },
	{ "plan-mode",             act_plan_mode, TRUE },
	{ "switch-effort",         act_effort, TRUE },
	{ "compact",               act_compact, TRUE }
};

void
ai_gui_chat_register(AiGuiWindow *window)
{
	AiActions *actions = ai_gui_window_get_actions(window);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(HANDLERS); i++)
		if (!HANDLERS[i].spare || !ai_actions_has(actions, HANDLERS[i].name))
			ai_actions_register(actions, HANDLERS[i].name, NULL, NULL, HANDLERS[i].func, window, NULL);

	/* Not one of the table: only a row with an error offers it. */
	ai_actions_register(actions, "sign-in", "Show how to sign in to the provider", "Model and permissions",
		act_sign_in, window, NULL);
}

gchar *
ai_gui_chat_dup_refusal(
	AiGuiWindow *window,
	const gchar *name
){
	static const gchar *const ANSWERS[] = {
		"approve", "approve-always", "deny", "answer-question", "review-plan", NULL };
	static const gchar *const AFTER[] = { "retry", "edit-from-here", "compact", NULL };
	AiGuiSession *session = ai_gui_window_get_session(window);

	if (g_strv_contains(ANSWERS, name) &&
	    (dock_of(window) == NULL || ai_gui_interaction_dock_get_current(dock_of(window)) == NULL))
		return g_strdup("Nothing is waiting for you");
	if (g_strv_contains(AFTER, name))
	{
		if (session == NULL || ai_transcript_get_n_blocks(ai_gui_session_get_transcript(session)) == 0)
			return g_strdup("Nothing was said yet");
		if (ai_gui_session_get_busy(session))
			return g_strdup("A turn is running");
	}
	if (g_strcmp0(name, "read-aloud") == 0 && !ai_gui_voice_can_speak())
		return g_strdup("No voice is set up (voice.tts_url)");
	if (g_strcmp0(name, "dictate") == 0 && !ai_gui_voice_can_listen())
		return g_strdup("No speech service is set up (voice.stt_url)");
	return NULL;
}
