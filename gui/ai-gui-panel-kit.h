/*
 * ai-gui-panel-kit.h - What every panel of ai-gui is made of
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Most panels are the same thing: work on a thread, a list of rows with a
 * filter, the details of the row that is selected, actions with a key each,
 * and a question before anything happens.  The kit is that, once.  A panel
 * supplies what to read, how a row reads, and what its actions do.
 *
 * Rules the kit keeps, so that a panel cannot forget them:
 *   - I/O is a function that runs on a thread and gets copies.  Its answer
 *     is dropped when the panel is gone or has asked for something newer.
 *   - An action that changes something goes through ai_gui_kit_confirm(),
 *     which shows all of what will happen; Cancel is the first answer.
 *   - One change at a time.  While it runs the panel says what runs.
 *   - Text from elsewhere is plain text: no markup, no control characters.
 */

#pragma once

#include "ai-gui-panel.h"
#include "ai-gui-session.h"

#if defined(__has_include)
#if __has_include("ai-gui-i18n.h")
#include "ai-gui-i18n.h"
#endif
#endif
#ifndef _
#define _(text) (text)
#define N_(text) (text)
#define ngettext_gui(one, many, n) ((n) == 1 ? (one) : (many))
#endif

G_BEGIN_DECLS

/* ---- Rows ---- */

typedef enum
{
	AI_GUI_ROW_ITEM = 0,
	AI_GUI_ROW_HEADING
} AiGuiRowKind;

/* What a row or a badge says with colour; a word always says it too. */
typedef enum
{
	AI_GUI_TONE_NONE = 0,
	AI_GUI_TONE_OK,
	AI_GUI_TONE_WARN,
	AI_GUI_TONE_BAD,
	AI_GUI_TONE_WORK,
	AI_GUI_TONE_DIM
} AiGuiTone;

#define AI_GUI_TYPE_ROW (ai_gui_row_get_type())
G_DECLARE_FINAL_TYPE(AiGuiRow, ai_gui_row, AI_GUI, ROW, GObject)

/* Filled in by whoever makes the row and not changed once it is in a list. */
struct _AiGuiRow
{
	GObject        parent_instance;
	AiGuiRowKind   kind;
	gchar         *id;        /* selection is kept by it */
	gchar         *title;
	gchar         *subtitle;
	gchar         *meta;      /* time, counts: right, dim */
	gchar         *badge;
	AiGuiTone      badge_tone;
	const gchar   *icon;      /* static; symbolic */
	AiGuiTone      tone;      /* of the icon */
	gboolean       dim;
	gboolean       mono;      /* the title is a command, a path, a hash */
	guint          depth;
	gint           tag;       /* the panel's own */
	gboolean       marked;    /* the kit's; see ai_gui_kit_set_marks() */
	GtkWidget     *box;       /* the kit's: where it is drawn, or NULL */
	gpointer       data;
	GDestroyNotify data_free;
};

AiGuiRow *
ai_gui_row_new(const gchar *id, const gchar *title, const gchar *subtitle);

AiGuiRow *
ai_gui_row_new_heading(const gchar *title);

void
ai_gui_row_set_badge(AiGuiRow *self, const gchar *badge, AiGuiTone tone);

void
ai_gui_row_set_data(AiGuiRow *self, gpointer data, GDestroyNotify data_free);

/* ---- The kit ---- */

#define AI_GUI_TYPE_KIT (ai_gui_kit_get_type())
G_DECLARE_FINAL_TYPE(AiGuiKit, ai_gui_kit, AI_GUI, KIT, GtkWidget)

typedef enum
{
	AI_GUI_ACT_NONE    = 0,
	AI_GUI_ACT_PANEL   = 1 << 0,  /* about the panel and not about a row */
	AI_GUI_ACT_PRIMARY = 1 << 1,  /* a button of its own, not in the menu */
	AI_GUI_ACT_DANGER  = 1 << 2   /* drawn as one */
} AiGuiActFlags;

typedef void   (*AiGuiActFunc) (AiGuiKit *kit, AiGuiRow *row);

/* NULL when it can be done; "" when it makes no sense here (it is not
 * shown); otherwise why not. */
typedef gchar *(*AiGuiWhyFunc) (AiGuiKit *kit, AiGuiRow *row);

typedef struct
{
	const gchar   *key;     /* "RET", "x", "C-s"; NULL for none */
	const gchar   *label;   /* "Stop" */
	const gchar   *icon;
	guint          flags;
	AiGuiActFunc   run;
	AiGuiWhyFunc   why_not;
} AiGuiAct;

/* On a thread: reads, and gives a result or an error. */
typedef gpointer (*AiGuiWorkFunc)(gpointer input, GCancellable *cancellable, GError **error);

/* On the loop, only while the panel exists.  @result is the function's. */
typedef void (*AiGuiDoneFunc)(AiGuiKit *kit, gpointer result, const GError *error);

/* The details of a row; a floating widget, or NULL for none. */
typedef GtkWidget *(*AiGuiDetailFunc)(AiGuiKit *kit, AiGuiRow *row);

typedef void     (*AiGuiRefreshFunc)(AiGuiKit *kit);
typedef gboolean (*AiGuiKeyFunc)    (AiGuiKit *kit, const gchar *key);
typedef void     (*AiGuiAskFunc)    (AiGuiKit *kit, const gchar *value, gpointer data);

/* @acts ends with a zero row and stays alive.  @state belongs to the kit. */
GtkWidget *
ai_gui_kit_new(AiGuiWindow *window, const AiGuiAct *acts, gpointer state, GDestroyNotify state_free);

gpointer
ai_gui_kit_state(AiGuiKit *self);

const AiGuiAct *
ai_gui_kit_get_acts(AiGuiKit *self);

AiGuiWindow *
ai_gui_kit_window(AiGuiKit *self);

/* The conversation the panel is about; NULL for none. */
AiGuiSession *
ai_gui_kit_session(AiGuiKit *self);

/* For AiGuiPanelClass: set_session and key.  Both take the panel's widget. */
void
ai_gui_kit_set_session(GtkWidget *panel, AiGuiSession *session);

gboolean
ai_gui_kit_key(GtkWidget *panel, const gchar *key);

/* Called on a refresh, and when the session changed. */
void
ai_gui_kit_set_refresh(AiGuiKit *self, AiGuiRefreshFunc func);

/* Called when the session changed, before the refresh. */
void
ai_gui_kit_set_switched(AiGuiKit *self, AiGuiRefreshFunc func);

void
ai_gui_kit_refresh(AiGuiKit *self);

/* Refreshes every @seconds while the panel is on screen; 0 stops. */
void
ai_gui_kit_set_interval(AiGuiKit *self, guint seconds);

/* Called when the panel became wide or narrow. */
void
ai_gui_kit_set_resized(AiGuiKit *self, AiGuiRefreshFunc func);

void
ai_gui_kit_set_key_hook(AiGuiKit *self, AiGuiKeyFunc func);

/* A line of the key help that is not an action: "j k", "move". */
void
ai_gui_kit_add_key_help(AiGuiKit *self, const gchar *key, const gchar *what);

void
ai_gui_kit_set_detail(AiGuiKit *self, AiGuiDetailFunc func);

/* In place of the list. */
void
ai_gui_kit_set_content(AiGuiKit *self, GtkWidget *content);

/* Between the head and the list; a composer under it. */
void
ai_gui_kit_set_top(AiGuiKit *self, GtkWidget *top);

void
ai_gui_kit_set_bottom(AiGuiKit *self, GtkWidget *bottom);

/* The line at the top: what is shown, not the panel's name again. */
void
ai_gui_kit_set_caption(AiGuiKit *self, const gchar *caption);

void
ai_gui_kit_set_filter(AiGuiKit *self, gboolean filter);

gboolean
ai_gui_kit_get_wide(AiGuiKit *self);

/* ---- What is shown ---- */

void
ai_gui_kit_show_loading(AiGuiKit *self, const gchar *words);

/* A page when there is nothing else, a strip over what is there otherwise. */
void
ai_gui_kit_show_error(AiGuiKit *self, const gchar *message);

void
ai_gui_kit_show_empty(AiGuiKit *self, const gchar *icon, const gchar *title, const gchar *what_to_do);

/* The content set with ai_gui_kit_set_content(). */
void
ai_gui_kit_show_content(AiGuiKit *self);

/* Takes @rows, a GPtrArray of AiGuiRow.  The selection and the scroll
 * position stay; rows that did not change are not drawn again. */
void
ai_gui_kit_take_rows(AiGuiKit *self, GPtrArray *rows);

AiGuiRow *
ai_gui_kit_get_selected(AiGuiKit *self);

gboolean
ai_gui_kit_select(AiGuiKit *self, const gchar *id);

/* Several rows at once: m marks one and goes on to the next, Ctrl and a
 * click marks as well, ESC ends it. */
void
ai_gui_kit_set_marks(AiGuiKit *self, gboolean marks);

/* (transfer container): the marked rows in their order, or the selected
 * one when none is; empty for neither. */
GPtrArray *
ai_gui_kit_dup_marked(AiGuiKit *self);

guint
ai_gui_kit_get_n_marked(AiGuiKit *self);

void
ai_gui_kit_mark(AiGuiKit *self, AiGuiRow *row, gboolean marked);

void
ai_gui_kit_unmark_all(AiGuiKit *self);

guint
ai_gui_kit_get_n_rows(AiGuiKit *self);

/* The row at @index of what the filter lets through, borrowed. */
AiGuiRow *
ai_gui_kit_get_row(AiGuiKit *self, guint index);

/* The buttons, when what they can do changed without a new row. */
void
ai_gui_kit_update_acts(AiGuiKit *self);

/* The details drawn again. */
void
ai_gui_kit_update_detail(AiGuiKit *self);

void
ai_gui_kit_run_act(AiGuiKit *self, const gchar *key);

/* ---- Work ---- */

/* The newest load wins; the one before it is cancelled and its answer
 * dropped.  @input is freed on the loop. */
void
ai_gui_kit_load(AiGuiKit *self, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
                AiGuiDoneFunc done, GDestroyNotify result_free);

/* The same for what belongs to one row: it does not stop the rows. */
void
ai_gui_kit_load_detail(AiGuiKit *self, AiGuiWorkFunc work, gpointer input, GDestroyNotify input_free,
                       AiGuiDoneFunc done, GDestroyNotify result_free);

/* A change, or a slow look that must not be dropped by a refresh.  @doing
 * is shown with a button that cancels ("Pushing main to origin/main").
 * FALSE, and a word to the person, when one is running already. */
gboolean
ai_gui_kit_act(AiGuiKit *self, const gchar *doing, AiGuiWorkFunc work, gpointer input,
               GDestroyNotify input_free, AiGuiDoneFunc done, GDestroyNotify result_free);

gboolean
ai_gui_kit_is_acting(AiGuiKit *self);

/* Cancelled when the panel goes away. */
GCancellable *
ai_gui_kit_get_cancellable(AiGuiKit *self);

/* ---- Words to and from the person ---- */

void
ai_gui_kit_say(AiGuiKit *self, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

/* In the minibuffer.  @candidates is taken.  @func is not called when the
 * person leaves, or when the panel is gone. */
void
ai_gui_kit_ask(AiGuiKit *self, const gchar *name, const gchar *prompt, const gchar *initial,
               GList *candidates, gboolean require_match, const gchar *note,
               AiGuiAskFunc func, gpointer data, GDestroyNotify data_free);

/* Shows @detail whole, and asks.  @verb is what happens ("Delete 3 files").
 * @func gets @verb as its value and is called on yes only. */
void
ai_gui_kit_confirm(AiGuiKit *self, const gchar *title, const gchar *detail, const gchar *verb,
                   gboolean danger, AiGuiAskFunc func, gpointer data, GDestroyNotify data_free);

/* The same with a second way to do it; @func gets the verb chosen. */
void
ai_gui_kit_confirm_either(AiGuiKit *self, const gchar *title, const gchar *detail,
                          const gchar *verb, const gchar *other, gboolean danger,
                          AiGuiAskFunc func, gpointer data, GDestroyNotify data_free);

/* Several lines, in the panel: a message, a description.  @func gets it. */
void
ai_gui_kit_write(AiGuiKit *self, const gchar *title, const gchar *hint, const gchar *initial,
                 const gchar *verb, AiGuiAskFunc func, gpointer data, GDestroyNotify data_free);

/* ---- Cards, for details ---- */

GtkWidget *
ai_gui_card_page(void);

GtkWidget *
ai_gui_card_heading(const gchar *title);

/* @title may be NULL. */
GtkWidget *
ai_gui_card_new(GtkWidget *page, const gchar *title);

void
ai_gui_card_fact(GtkWidget *card, const gchar *label, const gchar *value, AiGuiTone tone);

/* Whole and selectable. */
GtkWidget *
ai_gui_card_text(GtkWidget *card, const gchar *text, gboolean mono, gboolean dim);

/* The library's "label   value" lines as facts; the first line is left out. */
void
ai_gui_card_details(GtkWidget *card, const gchar *details);

GtkWidget *
ai_gui_card_button(GtkWidget *card, const gchar *label, const gchar *icon, GCallback clicked, gpointer data);

/* Markdown, drawn by the view layer. */
GtkWidget *
ai_gui_card_markdown(GtkWidget *card, const gchar *markdown);

void
ai_gui_card_append(GtkWidget *card, GtkWidget *child);

GtkWidget *
ai_gui_badge_new(const gchar *text, AiGuiTone tone);

/* ---- What most panels ask about the conversation ---- */

const gchar *
ai_gui_kit_directory(AiGuiKit *self);

/* The id checkpoints, agents and reviews are kept under. */
const gchar *
ai_gui_kit_session_id(AiGuiKit *self);

/* FALSE, with the page that says so, when there is no conversation. */
gboolean
ai_gui_kit_need_session(AiGuiKit *self);

/* "5 min ago"; NULL for 0. */
gchar *
ai_gui_kit_dup_time(gint64 time_us);

/* The same for "2026-12-29T08:00:00Z"; what is no time is given back. */
gchar *
ai_gui_kit_dup_iso_time(const gchar *text);

void
ai_gui_kit_copy(AiGuiKit *self, const gchar *text);

void
ai_gui_kit_open_uri(AiGuiKit *self, const gchar *uri);

/* The servers of the conversation: what scripts and terminals started. */
AiDevServers *
ai_gui_kit_dev_servers(AiGuiKit *self);

/* ---- An argument for a panel that is open ---- */

typedef void (*AiGuiGoFunc)(AiGuiKit *kit, const gchar *argument);

/* @id is the panel's.  An action that opens it again with an argument calls
 * @go and keeps the panel, with what was typed and marked in it. */
void
ai_gui_kit_set_go(AiGuiKit *self, const gchar *id, AiGuiGoFunc go);

/* ---- A place to write, under what it is about ---- */

/* A rounded field that grows: RET sends, S-RET is a new line, ESC leaves.
 * @func gets the text, which is then emptied.  For ai_gui_kit_set_bottom(). */
GtkWidget *
ai_gui_kit_pill_new(AiGuiKit *self, const gchar *hint, const gchar *verb, AiGuiAskFunc func, AiGuiRefreshFunc leave);

void
ai_gui_pill_set_text(GtkWidget *pill, const gchar *text);

void
ai_gui_pill_focus(GtkWidget *pill);

/* ---- Lists and colours outside the kit's own list ---- */

/* A list view that draws AiGuiRow as the kit does. */
GtkWidget *
ai_gui_row_list_new(GtkSelectionModel *model);

/* The page's background and text, as the theme has them. */
void
ai_gui_page_colour(GdkRGBA *out);

/* For a mark, a cursor, the only series of a chart. */
void
ai_gui_accent_colour(GdkRGBA *out);

guint
ai_gui_rgb(const GdkRGBA *colour);

G_END_DECLS
