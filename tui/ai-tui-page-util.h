/*
 * ai-tui-page-util.h - What every page of ai-tui is made of
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A page is a struct whose first member is an AiTuiBase, and an AiTuiKind
 * that says how to load and how to build it.  Building is saying what is
 * on the page, top to bottom: sections, rows of cells, notes.  The base
 * does the rest: folds, the cursor (which stays on the same thing when the
 * list changes under it), columns that fit any width, a filter, the key
 * list behind "?", clicks, prompts, and work on other threads.
 *
 * Two rules come from here and not from the pages.  Nothing that is drawn
 * can be wider than it may be or carry a control character, because one
 * writer puts every character down.  And an answer that arrives after the
 * page is gone finds a base that says so: whatever a page starts holds a
 * reference to it.
 */

#pragma once

#include "ai-tui-page.h"

G_BEGIN_DECLS

typedef struct _AiTuiBase AiTuiBase;

/* ---- what a page is ------------------------------------------------- */

/* One act and its keys.  @keys is "s" or "RET|o"; @help NULL hides it. */
typedef struct
{
	const gchar  *keys;
	const gchar  *help;
	void        (*run)(gpointer page);
} AiTuiCommand;

/* A line the cursor can be on. */
typedef struct
{
	gchar           *key;       /* what it is, the same after a reload */
	gint             kind;      /* the page's own; 0 for a section heading */
	gpointer         item;      /* the page's own */
	GDestroyNotify   item_free;
} AiTuiRow;

typedef struct
{
	gsize                 size;
	const AiTuiCommand   *commands;    /* ends with { NULL } */
	void                (*start)(gpointer page, const gchar *argument);
	void                (*load) (gpointer page);                  /* first, and for "g" */
	void                (*build)(gpointer page);
	void                (*open) (gpointer page, AiTuiRow *row);   /* RET, a double click */
	void                (*clear)(gpointer page);                  /* the page's own members */
	gchar              *(*dup_title)(gpointer page);
	void                (*tick) (gpointer page);                  /* NULL: only redraw */
	guint                 tick_seconds;                           /* 0: never */
} AiTuiKind;

struct _AiTuiBase
{
	AiTuiHost        *host;
	const AiTuiPageClass *page;
	const AiTuiKind  *kind;
	AiMinibuffer     *minibuffer;
	GCancellable     *cancellable;   /* what ends with the page */
	gint              refs;
	gboolean          dead;
	guint             width;
	gint              arrived;       /* whether a first load has answered */

	/*< private >*/
	gchar            *error;
	gchar            *doing;         /* the act that runs now */
	gchar            *loading;
	guint             n_loading;
	GHashTable       *loads;
	GPtrArray        *lines;
	GHashTable       *folds;
	GArray           *places;        /* output line -> line */
	gchar            *cursor;
	gchar            *wanted;        /* what ai_tui_select() waits for */
	guint             cursor_index;
	gchar            *filter;
	gpointer          prompt;        /* the question of this page that is open */
	gboolean          quiet;
	gboolean          follow;
	guint             texts;
	gboolean          help;
	gboolean          built;
	gint              indent;
	guint             table;
	guint             next_table;
	gint              hidden;        /* depth inside a folded section */
	GSource          *timer;
	GPtrArray        *handlers;
};

gpointer
ai_tui_page_new(
	const AiTuiPageClass *page,
	const AiTuiKind      *kind,
	AiTuiHost            *host,
	const gchar          *argument
);

void
ai_tui_page_destroy(gpointer page);

gchar *
ai_tui_page_dup_title(gpointer page);

AiRenderedText *
ai_tui_page_render(gpointer page, guint width, guint height, guint *cursor_line);

gboolean
ai_tui_page_key(gpointer page, const gchar *key);

gboolean
ai_tui_page_click(gpointer page, guint line, guint column, gboolean twice);

/* The registration of one page: only create() is a function of its own. */
#define AI_TUI_DEFINE_PAGE(VAR, ID, TITLE, ACTION, KIND, HINTS) \
	static gpointer VAR##_create(AiTuiHost *host, const gchar *argument); \
	const AiTuiPageClass VAR = { \
		ID, TITLE, ACTION, VAR##_create, ai_tui_page_destroy, ai_tui_page_dup_title, \
		ai_tui_page_render, ai_tui_page_key, ai_tui_page_click, HINTS \
	}; \
	static gpointer \
	VAR##_create(AiTuiHost *host, const gchar *argument) \
	{ \
		return ai_tui_page_new(&VAR, &KIND, host, argument); \
	}

/* ---- building: only in AiTuiKind.build ------------------------------ */

typedef enum
{
	AI_TUI_CELL_LEFT  = 0,
	AI_TUI_CELL_RIGHT = 1 << 0,   /* numbers */
	AI_TUI_CELL_FLEX  = 1 << 1,   /* may be cut */
	AI_TUI_CELL_PATH  = 1 << 2,   /* cut at the front: the file's name stays */
	/* Left out first when the page is narrow, _1 before _2 before _3. */
	AI_TUI_CELL_DROP_1 = 3 << 4,
	AI_TUI_CELL_DROP_2 = 2 << 4,
	AI_TUI_CELL_DROP_3 = 1 << 4
} AiTuiCellFlags;

/*
 * A heading that folds.  FALSE: it is folded, and what is built until
 * ai_tui_section_end() is not drawn, so a page need not ask.
 */
gboolean
ai_tui_section(gpointer page, const gchar *key, gboolean open, const gchar *format, ...) G_GNUC_PRINTF(4, 5);

void
ai_tui_section_end(gpointer page);

/*
 * A line for the cursor.  @item belongs to the row from here on.  With
 * @folds TAB opens it, and TRUE says that it is open: its details come
 * next, between ai_tui_details() and ai_tui_details_end().
 */
gboolean
ai_tui_row(gpointer page, const gchar *key, gint kind, gpointer item, GDestroyNotify item_free, gboolean folds);

void
ai_tui_cell(gpointer page, AiTuiCellFlags flags, AiStyleTag tag, const gchar *text);

void
ai_tui_cellf(gpointer page, AiTuiCellFlags flags, AiStyleTag tag, const gchar *format, ...) G_GNUC_PRINTF(4, 5);

/* Rows after this line their columns up among themselves. */
void
ai_tui_table(gpointer page);

void
ai_tui_details(gpointer page);

void
ai_tui_details_end(gpointer page);

/* A short text that wraps; the cursor passes over it. */
void
ai_tui_note(gpointer page, AiStyleTag tag, const gchar *format, ...) G_GNUC_PRINTF(3, 4);

/* Something to read: every line takes the cursor, so that it can be
 * scrolled through. At most @max lines, 0 for all. */
void
ai_tui_text(gpointer page, AiStyleTag tag, const gchar *text, guint max);

/* The same for Markdown somebody wrote: drawn as the transcript draws it. */
void
ai_tui_markdown(gpointer page, const gchar *text, guint max);

/* "Key  value", the value wrapped under itself.  A NULL or "" is left out. */
void
ai_tui_field(gpointer page, const gchar *name, AiStyleTag tag, const gchar *value);

/* What the view layer or the diff renderer drew, line by line.  With a
 * @key each of its lines takes the cursor as "KEY:n". */
void
ai_tui_rendered(gpointer page, AiRenderedText *text, const gchar *key, gint kind);

/* @count of its lines from line @first on; each row has @item, a GObject. */
void
ai_tui_rendered_lines(gpointer page, AiRenderedText *text, const gchar *key, gint kind, gpointer item, guint first, guint count);

/* The n of "KEY:n". */
guint
ai_tui_row_number(const AiTuiRow *row);

void
ai_tui_blank(gpointer page);

/* How wide a line of this page's text may be, inside its indentation. */
guint
ai_tui_inner_width(gpointer page);

/* ---- the cursor ------------------------------------------------------ */

AiTuiRow *
ai_tui_current(gpointer page);

/* The item under the cursor when it is of @kind, else NULL with a message
 * that names what is wanted ("Put the cursor on a file first"). */
gpointer
ai_tui_current_item(gpointer page, gint kind, const gchar *what);

/* Moves it to a row, now or when the row appears. */
void
ai_tui_select(gpointer page, const gchar *key);

/* The next row of @kind in a direction; FALSE when there is none. */
gboolean
ai_tui_step_kind(gpointer page, gint kind, gint direction);

/* From now on the cursor stays on the last line when it is there and more
 * is added, as a transcript is read. */
void
ai_tui_follow(gpointer page);

void
ai_tui_set_open(gpointer page, const gchar *key, gboolean open);

gboolean
ai_tui_get_open(gpointer page, const gchar *key, gboolean fallback);

/* Builds again at the next look and asks for one. */
void
ai_tui_changed(gpointer page);

/*
 * Calls @func(page, ...) for a signal of @object while the page lives; NULL
 * is ai_tui_changed().  The same object and signal twice is once.
 */
void
ai_tui_connect(gpointer page, gpointer object, const gchar *signal, GCallback func);

/* ---- saying ---------------------------------------------------------- */

void
ai_tui_say(gpointer page, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

/* Stays at the top of the page until the next load or act; NULL clears. */
void
ai_tui_set_error(gpointer page, const gchar *text);

/* ---- work on other threads ------------------------------------------- */

/* What a job is given and what an answer gets back: copied when it starts. */
typedef struct
{
	gpointer       object;      /* a GObject */
	gpointer       other;       /* a GObject */
	const gchar   *text;
	const gchar   *text2;
	const gchar   *text3;
	const gchar   *directory;
	const gchar  * const *list;
	gint64         number;
	gint64         number2;
	gboolean       flag;
} AiTuiJob;

typedef gpointer (*AiTuiWork)(AiTuiJob *job, GCancellable *cancellable, GError **error);

/* On the loop, and only while the page lives.  @result may be taken by
 * setting it NULL.  @error is on the page already. */
typedef void (*AiTuiDone)(gpointer page, AiTuiJob *job, gpointer *result, const GError *error);

/*
 * Reads something.  @what is "the worktrees": "Loading the worktrees...",
 * "Could not load the worktrees: ...".  A second load with the same @work
 * and number takes the place of the first.
 */
void
ai_tui_load(
	gpointer          page,
	const gchar      *what,
	const AiTuiJob   *job,
	AiTuiWork         work,
	GDestroyNotify    result_free,
	AiTuiDone         done
);

/*
 * Changes something: one at a time, and not stopped when the page closes,
 * since half a push helps nobody.  @doing is "Pushing topic", @did is what
 * to say afterwards, NULL when @done says it.
 */
gboolean
ai_tui_act(
	gpointer          page,
	const gchar      *doing,
	const gchar      *did,
	const AiTuiJob   *job,
	AiTuiWork         work,
	GDestroyNotify    result_free,
	AiTuiDone         done
);

/* For a library call of its own that is asynchronous already. */
gpointer
ai_tui_ref(gpointer page);

void
ai_tui_unref(gpointer page);

/* A list of objects as the result of work: never NULL for an empty one. */
GPtrArray *
ai_tui_take_list(GList *list);

/* ---- asking ---------------------------------------------------------- */

/* @value is what was typed or chosen.  Not called when it is cancelled. */
typedef void (*AiTuiAnswer)(gpointer page, const gchar *value, AiTuiJob *job);

void
ai_tui_ask(
	gpointer          page,
	const gchar      *name,
	const gchar      *prompt,
	const gchar      *initial,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/* @candidates is taken. */
void
ai_tui_choose(
	gpointer          page,
	const gchar      *name,
	const gchar      *prompt,
	GList            *candidates,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/* The same, but something that is not in the list may be typed too. */
void
ai_tui_choose_or_type(
	gpointer          page,
	const gchar      *name,
	const gchar      *prompt,
	GList            *candidates,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/* Several of them, marked; @value has one on each line. */
void
ai_tui_choose_many(
	gpointer          page,
	const gchar      *name,
	const gchar      *prompt,
	GList            *candidates,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/*
 * "Push topic to origin?", with "No" under the cursor and @yes ("Yes, push
 * topic to origin") below it.  @answer is called for yes and nothing else,
 * with the job as it was when the question was asked.  What follows the
 * first line of @question is shown above it.
 */
void
ai_tui_confirm(
	gpointer          page,
	const gchar      *question,
	const gchar      *yes,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/*
 * A longer text in $EDITOR.  @help is put below a cut line and never comes
 * back.  @answer gets what was written, also when it is empty.
 */
void
ai_tui_ask_editor(
	gpointer          page,
	const gchar      *name,
	const gchar      *initial,
	const gchar      *help,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/*
 * A text from the model that is configured for such texts, or made from
 * @input alone when none is or it has no answer.  Only after somebody asked
 * for it: it may cost money.
 */
void
ai_tui_generate(
	gpointer          page,
	const gchar      *doing,
	AiTextKind        kind,
	const gchar      *input,
	const AiTuiJob   *job,
	AiTuiAnswer       answer
);

/* A candidate whose label and detail may come from outside. */
AiCandidate *
ai_tui_candidate(AiCandidateKind kind, const gchar *label, const gchar *detail, const gchar *value);

/* ---- small things ---------------------------------------------------- */

/* Valid UTF-8 on one line, with control and direction characters shown. */
gchar *
ai_tui_clean(const gchar *text);

/* At most @width columns, "..." where it was cut. */
gchar *
ai_tui_cut(const gchar *text, guint width, gboolean front);

/* "3 files", "1 file". */
gchar *
ai_tui_count(gint64 n, const gchar *one, const gchar *many);

/* "just now", "5m ago", "3d ago"; "" for 0. */
gchar *
ai_tui_ago(gint64 then_us);

/* "12", "3.4k", "1.2M"; "-" below 0. */
gchar *
ai_tui_number(gint64 n);

/* "$1.23", or "unknown" below 0. */
gchar *
ai_tui_money(gint64 micros);

/* A bar of @cells block characters, @part of @whole. */
gchar *
ai_tui_bar(gdouble part, gdouble whole, guint cells);

/* $VISUAL or $EDITOR with a file and a line; runs it over the terminal. */
void
ai_tui_edit_file(gpointer page, const gchar *path, guint line);

/* Asks with the whole address in view, then gives http and https ones to
 * xdg-open. */
void
ai_tui_open_url(gpointer page, const gchar *url);

/* The session's id, or NULL. */
const gchar *
ai_tui_session(gpointer page);

const gchar *
ai_tui_directory(gpointer page);

/* ---- what ai-tui lends to the pages ----------------------------------- */

/*
 * Things the host has one of for a conversation and AiTuiHost has no
 * function for.  Names in use: "mcp-tools" (AiMcpTools), "loop-runner"
 * (AiLoopRunner), "quota" (AiQuota *), "dev-servers" (AiDevServers),
 * "issue-trackers" (GPtrArray of AiIssueTracker), "health"
 * (AiProviderHealthMonitor), "models" (AiModelCatalog), "ledger"
 * (AiUsageLedger), "text-generator" (AiTextGenerator),
 * "thread-store" (AiThreadStore, watched).  A page makes its own where that is
 * possible and says what is missing where it is not.
 */
void
ai_tui_share(AiConversation *conversation, const gchar *name, gpointer object, GDestroyNotify free_func);

gpointer
ai_tui_shared(gpointer page, const gchar *name);

G_END_DECLS
