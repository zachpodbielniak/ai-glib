/*
 * ai-gui-panel-model.h - What the panels work out, without a toolkit
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything in the panels that can be wrong without a display being
 * involved, so that tests/test-ai-gui-panel-model.c can hold it.
 */

#pragma once

#include <ai-glib.h>

G_BEGIN_DECLS

/* ---- Text from elsewhere ---- */

/* One line, valid UTF-8, no control characters and no direction marks. */
gchar *
ai_gui_plain_line(const gchar *text);

/* The same with its lines kept. */
gchar *
ai_gui_plain_text(const gchar *text);

/* Output of a program as plain text: escape sequences go, a carriage return
 * begins the line again.  @rest keeps a character that was cut in two; it
 * starts empty and goes in front of the next piece. */
gchar *
ai_gui_output_text(const gchar *data, gsize length, GByteArray *rest);

/* ---- Numbers ---- */

/* "1.2M", "340k", "12"; -1 is "unknown". */
gchar *
ai_gui_format_count(gint64 count);

/* "$1.24", "<$0.01", "$1,234"; -1 is "unknown". */
gchar *
ai_gui_format_cost(gint64 micros);

/* "3m", "2h 5m". */
gchar *
ai_gui_format_ms(gint64 ms);

/* A round step for an axis of about @wanted lines up to @max. */
gdouble
ai_gui_axis_step(gdouble max, guint wanted);

/* ---- Charts ---- */

#define AI_GUI_CHART_MAX_SERIES 6   /* the last is "Other" when there are more */

/* A table of numbers: @labels along the axis, one series per entity. */
typedef struct
{
	GPtrArray *labels;     /* gchar* */
	GPtrArray *names;      /* gchar*, one per series */
	GArray    *values;     /* gdouble, series after series */
	gboolean   money;
	gboolean   other;      /* the last series is what did not fit */
} AiGuiChartData;

void
ai_gui_chart_data_free(AiGuiChartData *self);

gdouble
ai_gui_chart_data_get(const AiGuiChartData *self, guint series, guint index);

gdouble
ai_gui_chart_data_total(const AiGuiChartData *self, guint index);

/* @summaries grouped by DAY | @series, as an AiUsageLedger gives them.
 * Every day between the first and the last has a place, also an empty one.
 * @kind is "cost" or a token kind, or "tokens" for input and output. */
AiGuiChartData *
ai_gui_chart_data_by_day(GList *summaries, AiUsageGroup series, const gchar *kind);

/* One bar per label of @group, the largest first, at most @limit. */
AiGuiChartData *
ai_gui_chart_data_by_label(GList *summaries, AiUsageGroup group, const gchar *kind, guint limit);

/* The colour of series @index on @background (0xrrggbb): a fixed order that
 * people who do not see every colour can tell apart, moved until it stands
 * out from @background.  @other is the grey of what is left over. */
guint
ai_gui_chart_colour(guint index, gboolean other, guint background, guint text);

/* WCAG contrast of two colours, 1 to 21. */
gdouble
ai_gui_contrast(guint a, guint b);

/* ---- Files of a project ---- */

typedef struct
{
	gchar    *path;        /* from the project's root */
	gchar    *name;
	guint     depth;
	gboolean  directory;
	gboolean  link;        /* a symbolic link */
	gboolean  outside;     /* that leads out of the project */
	gchar     state;       /* git's letter: M A D R ? U, or 0 */
	gint64    size;
} AiGuiFile;

void
ai_gui_file_free(AiGuiFile *self);

/* The entries of @directory (from @root, "" for itself), folders first.
 * Blocks.  @error for a folder that is not inside @root. */
GPtrArray *
ai_gui_files_list(const gchar *root, const gchar *directory, GCancellable *cancellable, GError **error);

/* Every file git knows or would add, for the filter: at most @limit. */
GPtrArray *
ai_gui_files_find(const gchar *root, guint limit, GCancellable *cancellable, GError **error);

/* path -> letter (as a string), and every folder above a change -> ".". */
GHashTable *
ai_gui_files_git_state(const gchar *root, GCancellable *cancellable);

typedef enum
{
	AI_GUI_DOCUMENT_TEXT = 0,
	AI_GUI_DOCUMENT_IMAGE,
	AI_GUI_DOCUMENT_BINARY
} AiGuiDocumentKind;

typedef struct
{
	gchar             *root;
	gchar             *path;      /* from the root, or absolute when outside */
	AiGuiDocumentKind  kind;
	GBytes            *bytes;
	gchar             *digest;    /* of what was on disk when it was read */
	gboolean           outside;   /* read-only, and why */
	gboolean           read_only;
	gboolean           truncated;
	gboolean           crlf;
	guint              mode;
} AiGuiDocument;

void
ai_gui_document_free(AiGuiDocument *self);

/* Blocks.  A file outside @root, also through a link, is read and marked. */
AiGuiDocument *
ai_gui_document_read(const gchar *root, const gchar *path, GCancellable *cancellable, GError **error);

/* Blocks.  Writes @text over the file if it is what @document read, and
 * updates the document's digest.  G_IO_ERROR_WRONG_ETAG when somebody else
 * changed it; @force writes anyway.  Never outside the root, never through
 * a link. */
gboolean
ai_gui_document_write(AiGuiDocument *document, const gchar *text, gboolean force,
                      GCancellable *cancellable, GError **error);

/* ---- A diff as rows ---- */

typedef enum
{
	AI_GUI_DIFF_FILE = 0,     /* the name of a file, with its counts */
	AI_GUI_DIFF_HUNK,
	AI_GUI_DIFF_LINE,
	AI_GUI_DIFF_NOTE,         /* binary, not loaded, too large */
	AI_GUI_DIFF_COMMENT       /* one line of a comment */
} AiGuiDiffRowKind;

typedef struct
{
	AiGuiDiffRowKind  kind;
	guint             file;
	guint             row;       /* of the file's rendering */
	gint              old_line;  /* indices of the file's lines, or -1 */
	gint              new_line;
	const gchar      *comment;   /* its id; borrowed from the review */
	gchar            *text;      /* NOTE and COMMENT */
} AiGuiDiffRow;

/*
 * What the diff view draws, one entry for each row on screen.
 * @renderings has the library's drawing of each file, or NULL where there
 * is none yet; @folded the indices of closed files.  Comments come after
 * the last line they are about, wrapped to @columns.
 */
GArray *
ai_gui_diff_rows(AiDiff *diff, GPtrArray *renderings, GHashTable *folded, AiReview *review, guint columns);

/* The text of a row, and where it is in its rendering's. */
gchar *
ai_gui_diff_row_dup_text(AiDiff *diff, GPtrArray *renderings, const AiGuiDiffRow *row, guint *start);

/* The next row after @from (before it, when @backwards) whose text has
 * @needle, ignoring case when @needle has no capital.  It wraps; -1 for
 * none. */
gint
ai_gui_diff_search(AiDiff *diff, GPtrArray *renderings, GArray *rows, const gchar *needle, gint from, gboolean backwards);

/* The lines that rows @first to @last cover, for a comment: of one file and
 * on one side.  FALSE with a reason when there are none. */
gboolean
ai_gui_diff_range(AiDiff *diff, GArray *rows, guint first, guint last, gboolean old_side,
                  AiDiffFile **file, AiDiffSide *side, guint *start, guint *end, const gchar **reason);

/* ---- What fills the context ---- */

typedef struct
{
	const gchar *name;      /* "Your messages" */
	gint64       tokens;    /* an estimate: bytes / 4 */
	guint        count;
} AiGuiContextPart;

/* An array of AiGuiContextPart, in a fixed order, empty ones left out. */
GArray *
ai_gui_context_parts(AiConversation *conversation);

G_END_DECLS
