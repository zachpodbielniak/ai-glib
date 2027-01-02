/*
 * ai-gui-toolcard.c - A group of tool calls: one quiet line that opens
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The summary, the states and the numbers are the library's.  What is here
 * is which widget each kind of call gets: a command its output, an edit
 * its diff, a search its places.  Nothing scrolls vertically inside the
 * transcript: a long text shows its end or its beginning and opens whole.
 */

#include <string.h>

#include "ai-gui-content.h"
#include "ai-gui-draft.h"
#include "ai-gui-html.h"
#include "ai-gui-i18n.h"
#include "ai-gui-markdown.h"
#include "ai-gui-style.h"
#include "ai-gui-toolcard.h"

#define LIVE_LINES   (12)
#define RESULT_LINES (14)
#define DIFF_ROWS    (60)
#define HITS_MAX     (12)

/* ================================================================
 * A diff, with its lines tinted edge to edge
 * ================================================================ */

#define AI_GUI_TYPE_DIFF_TEXT (ai_gui_diff_text_get_type())
G_DECLARE_FINAL_TYPE(AiGuiDiffText, ai_gui_diff_text, AI_GUI, DIFF_TEXT, GtkWidget)

struct _AiGuiDiffText
{
	GtkWidget  parent_instance;
	GtkWidget *label;
	GArray    *rows;     /* of gint[2]: byte in the text, +1 / -1 */
};

G_DEFINE_FINAL_TYPE(AiGuiDiffText, ai_gui_diff_text, GTK_TYPE_WIDGET)

static void
diff_text_snapshot(
	GtkWidget   *widget,
	GtkSnapshot *snapshot
){
	AiGuiDiffText *self = AI_GUI_DIFF_TEXT(widget);
	PangoLayout *layout = gtk_label_get_layout(GTK_LABEL(self->label));
	graphene_point_t origin = GRAPHENE_POINT_INIT(0.0f, 0.0f);
	gint top = 0;
	guint i;

	gtk_label_get_layout_offsets(GTK_LABEL(self->label), NULL, &top);
	if (gtk_widget_compute_point(self->label, widget, &origin, &origin))
		top += (gint)origin.y;
	for (i = 0; i < self->rows->len; i++)
	{
		const gint *row = (const gint *)(gpointer)self->rows->data + i * 2;
		PangoRectangle where;
		GdkRGBA colour;

		if (!ai_gui_style_tag_colour(row[1] > 0 ? AI_STYLE_ADDED : AI_STYLE_REMOVED, &colour))
			continue;
		colour.alpha = 0.13f;
		pango_layout_index_to_pos(layout, row[0], &where);
		gtk_snapshot_append_color(snapshot, &colour,
			&GRAPHENE_RECT_INIT(0.0f, (gfloat)(top + where.y / PANGO_SCALE),
				(gfloat)gtk_widget_get_width(widget), (gfloat)(where.height / PANGO_SCALE) + 1.0f));
	}
	GTK_WIDGET_CLASS(ai_gui_diff_text_parent_class)->snapshot(widget, snapshot);
}

static void
diff_text_dispose(GObject *object)
{
	AiGuiDiffText *self = AI_GUI_DIFF_TEXT(object);

	g_clear_pointer(&self->label, gtk_widget_unparent);
	g_clear_pointer(&self->rows, g_array_unref);
	G_OBJECT_CLASS(ai_gui_diff_text_parent_class)->dispose(object);
}

static void
ai_gui_diff_text_class_init(AiGuiDiffTextClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = diff_text_dispose;
	GTK_WIDGET_CLASS(klass)->snapshot = diff_text_snapshot;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
}

static void
ai_gui_diff_text_init(AiGuiDiffText *self)
{
	self->rows = g_array_new(FALSE, FALSE, 2 * sizeof(gint));
	self->label = ai_gui_text_label_new(TRUE);
	gtk_label_set_wrap(GTK_LABEL(self->label), FALSE);
	gtk_widget_add_css_class(self->label, "ai-code-text");
	gtk_widget_set_parent(self->label, GTK_WIDGET(self));
}

typedef struct
{
	const gchar *text;
	GdkRGBA      added;
	GdkRGBA      removed;
} DiffInk;

static gboolean
same_ink(
	const PangoColor *a,
	const GdkRGBA    *b
){
	return ABS(a->red / 65535.0 - b->red) < 0.01 && ABS(a->green / 65535.0 - b->green) < 0.01 &&
	       ABS(a->blue / 65535.0 - b->blue) < 0.01;
}

/* The tint behind a line says what it is.  Green on green would only be
 * harder to read, so of the colour no more than the sign keeps it. */
static gboolean
keep_only_sign(
	PangoAttribute *attribute,
	gpointer        user_data
){
	const DiffInk *ink = user_data;
	const PangoColor *colour;

	if (attribute->klass->type != PANGO_ATTR_FOREGROUND)
		return FALSE;
	colour = &((PangoAttrColor *)attribute)->color;
	if (!same_ink(colour, &ink->added) && !same_ink(colour, &ink->removed))
		return FALSE;
	if (ink->text[attribute->start_index] != '+' && ink->text[attribute->start_index] != '-')
		return TRUE;
	attribute->end_index = attribute->start_index + 1;
	return FALSE;
}

GtkWidget *
ai_gui_diff_text_new(AiDiff *diff)
{
	AiGuiDiffText *self = g_object_new(AI_GUI_TYPE_DIFF_TEXT, NULL);
	g_autoptr(AiDiffRendering) drawn = ai_diff_render(diff, AI_DIFF_LAYOUT_UNIFIED, 0);
	AiRenderedText *text = ai_diff_rendering_get_text(drawn);
	g_autoptr(PangoAttrList) attributes = ai_gui_style_attributes(text);
	guint n = ai_diff_rendering_get_n_emphasis(drawn);
	guint skip = G_MAXUINT;
	guint i;

	{
		DiffInk ink;
		PangoAttrList *taken;

		ink.text = ai_rendered_text_get_text(text);
		if (ai_gui_style_tag_colour(AI_STYLE_ADDED, &ink.added) &&
		    ai_gui_style_tag_colour(AI_STYLE_REMOVED, &ink.removed))
		{
			taken = pango_attr_list_filter(attributes, keep_only_sign, &ink);
			g_clear_pointer(&taken, pango_attr_list_unref);
		}
	}

	/* Lines are indices here, and -1 is "not on this side". */
	for (i = 0; i < ai_diff_rendering_get_n_rows(drawn); i++)
	{
		AiDiffRowKind kind = AI_DIFF_ROW_FILE;
		guint start = 0;
		gint old_line = 0;
		gint new_line = 0;
		gint row[2];

		if (!ai_diff_rendering_get_row(drawn, i, &kind, &start, NULL, NULL, &old_line, &new_line) ||
		    kind != AI_DIFF_ROW_LINE)
			continue;

		/* The name of the one file and its place are in the line above
		 * this card already. */
		if (skip == G_MAXUINT)
			skip = ai_diff_get_n_files(diff) == 1 ? start : 0;
		if (old_line >= 0 && new_line >= 0)
			continue;
		row[0] = (gint)(start - skip);
		row[1] = new_line >= 0 ? 1 : -1;
		g_array_append_val(self->rows, row);
	}
	for (i = 0; i < n; i++)
	{
		guint start = 0;
		guint len = 0;
		AiDiffLineKind kind = AI_DIFF_LINE_CONTEXT;
		PangoAttribute *mark;
		GdkRGBA colour;

		if (!ai_diff_rendering_get_emphasis(drawn, i, &start, &len, &kind) ||
		    !ai_gui_style_tag_colour(kind == AI_DIFF_LINE_ADDED ? AI_STYLE_ADDED : AI_STYLE_REMOVED, &colour))
			continue;
		mark = pango_attr_background_new((guint16)(colour.red * 65535), (guint16)(colour.green * 65535),
		                                 (guint16)(colour.blue * 65535));
		mark->start_index = start;
		mark->end_index = start + len;
		pango_attr_list_insert(attributes, mark);
		mark = pango_attr_background_alpha_new(0x4000);
		mark->start_index = start;
		mark->end_index = start + len;
		pango_attr_list_insert(attributes, mark);
	}
	if (skip == G_MAXUINT)
		skip = 0;
	if (skip > 0)
		pango_attr_list_update(attributes, 0, (gint)skip, 0);
	{
		/* Without the line break the last row ends in. */
		g_autofree gchar *shown = g_strdup(ai_rendered_text_get_text(text) + skip);

		g_strchomp(shown);
		gtk_label_set_text(GTK_LABEL(self->label), shown);
	}
	gtk_label_set_attributes(GTK_LABEL(self->label), attributes);
	return GTK_WIDGET(self);
}

/* ================================================================
 * The card
 * ================================================================ */

struct _AiGuiToolcard
{
	GtkWidget parent_instance;

	GtkWidget *box;
	GtkWidget *header;
	GtkWidget *icon;
	GtkWidget *spinner;
	GtkWidget *summary;
	GtkWidget *added;
	GtkWidget *removed;
	GtkWidget *failed;
	GtkWidget *chevron;
	GtkWidget *calls;

	AiViewToolBlock *block;
	GPtrArray       *keys;       /* what each call's widget was made from */
	GHashTable      *whole;      /* calls whose text is shown whole */
};

G_DEFINE_FINAL_TYPE(AiGuiToolcard, ai_gui_toolcard, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_OPEN_FILE,
	SIGNAL_STOP,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void toolcard_refresh(AiGuiToolcard *self);

static const gchar *
category_icon(AiToolCategory category)
{
	switch (category)
	{
		case AI_TOOL_CATEGORY_FILE_READ:  return "text-x-generic-symbolic";
		case AI_TOOL_CATEGORY_FILE_WRITE: return "document-edit-symbolic";
		case AI_TOOL_CATEGORY_COMMAND:    return "utilities-terminal-symbolic";
		case AI_TOOL_CATEGORY_SEARCH:     return "system-search-symbolic";
		case AI_TOOL_CATEGORY_NETWORK:    return "network-workgroup-symbolic";
		case AI_TOOL_CATEGORY_TASK:       return "view-list-symbolic";
		case AI_TOOL_CATEGORY_OTHER:
		case AI_TOOL_N_CATEGORIES:
		default:                          return "applications-system-symbolic";
	}
}

static const gchar *
state_icon(AiToolCallState state)
{
	switch (state)
	{
		case AI_TOOL_CALL_OK:      return "object-select-symbolic";
		case AI_TOOL_CALL_FAILED:  return "dialog-error-symbolic";
		case AI_TOOL_CALL_DENIED:  return "action-unavailable-symbolic";
		case AI_TOOL_CALL_RUNNING: return "content-loading-symbolic";
		case AI_TOOL_CALL_PENDING:
		default:                   return "content-loading-symbolic";
	}
}

static const gchar *
state_words(AiToolCallState state)
{
	switch (state)
	{
		case AI_TOOL_CALL_OK:      return _("Done");
		case AI_TOOL_CALL_FAILED:  return _("Failed");
		case AI_TOOL_CALL_DENIED:  return _("Refused");
		case AI_TOOL_CALL_RUNNING: return _("Running");
		case AI_TOOL_CALL_PENDING:
		default:                   return _("Waiting");
	}
}

static const gchar *
state_class(AiToolCallState state)
{
	switch (state)
	{
		case AI_TOOL_CALL_OK:     return "ai-call-ok";
		case AI_TOOL_CALL_FAILED:
		case AI_TOOL_CALL_DENIED: return "ai-call-failed";
		case AI_TOOL_CALL_PENDING:
		case AI_TOOL_CALL_RUNNING:
		default:                  return "ai-call-pending";
	}
}

/* Text of a program, fit to be drawn: valid, without the escape sequences
 * that colour it, and with every other character that is not seen spelled
 * out.  In a command nothing is left out at all: what runs is what is
 * shown.  The copy button gives what it really was. */
static gchar *
presentable(
	const gchar *text,
	gboolean     command
){
	g_autofree gchar *valid = g_utf8_make_valid(text, -1);
	GString *out = g_string_sized_new(strlen(valid));
	const gchar *p = valid;

	while (*p != '\0')
	{
		gunichar c = g_utf8_get_char(p);

		if (c == 0x1b && !command)
		{
			p++;
			if (*p == '[')
			{
				p++;
				while (*p != '\0' && (*p < '@' || *p > '~') && *p != '\n')
					p++;
				if (*p != '\0' && *p != '\n')
					p++;
			}
			else if (*p == ']')
			{
				while (*p != '\0' && *p != 0x07 && *p != 0x1b && *p != '\n')
					p++;
				if (*p == 0x07)
					p++;
			}
			continue;
		}
		if (c == '\r' && !command && p[1] != '\n' && p[1] != '\0')
		{
			/* A progress bar draws over its line: keep the last. */
			gchar *line = strrchr(out->str, '\n');

			g_string_truncate(out, line != NULL ? (gsize)(line + 1 - out->str) : 0);
		}
		else if (c == '\n' || c == '\t' || (!g_unichar_iscntrl(c) && g_unichar_type(c) != G_UNICODE_FORMAT))
		{
			g_string_append_unichar(out, c);
		}
		else if (c != '\r' || command)
		{
			g_string_append_printf(out, "<U+%04X>", c);
		}
		p = g_utf8_next_char(p);
	}
	return g_string_free(out, FALSE);
}

/* The last or the first @max lines, and how many were left out. */
static gchar *
some_lines(
	const gchar *text,
	guint        max,
	gboolean     last,
	guint       *out_rest
){
	gsize len = strlen(text);
	guint lines = 0;
	gsize i;

	while (len > 0 && text[len - 1] == '\n')
		len--;
	*out_rest = 0;
	for (i = 0; i < len; i++)
		lines += text[i] == '\n';
	if (lines + 1 <= max)
		return g_strndup(text, len);
	*out_rest = lines + 1 - max;
	if (last)
	{
		guint n = 0;

		for (i = len; i > 0; i--)
			if (text[i - 1] == '\n' && ++n == max)
				break;
		return g_strndup(text + i, len - i);
	}
	for (i = 0, lines = 0; i < len; i++)
		if (text[i] == '\n' && ++lines == max)
			break;
	return g_strndup(text, i);
}

static void
on_open_target(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiToolcard *self = user_data;

	g_signal_emit(self, signals[SIGNAL_OPEN_FILE], 0,
		g_object_get_data(G_OBJECT(button), "ai-path"),
		GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(button), "ai-line")));
}

static GtkWidget *
target_button(
	AiGuiToolcard *self,
	const gchar   *words,
	const gchar   *path,
	guint          line
){
	GtkWidget *button = gtk_button_new();
	GtkWidget *label = gtk_label_new(words);

	gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_START);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_button_set_child(GTK_BUTTON(button), label);
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "ai-target");
	gtk_widget_set_tooltip_text(button, path);
	g_object_set_data_full(G_OBJECT(button), "ai-path", g_strdup(path), g_free);
	g_object_set_data(G_OBJECT(button), "ai-line", GUINT_TO_POINTER(line));
	g_signal_connect(button, "clicked", G_CALLBACK(on_open_target), self);
	return button;
}

static void
on_show_whole(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiToolcard *self = user_data;

	g_hash_table_add(self->whole, g_strdup(g_object_get_data(G_OBJECT(button), "ai-call")));
	g_ptr_array_set_size(self->keys, 0);
	toolcard_refresh(self);
}

static void
on_stop_clicked(
	GtkButton *button,
	gpointer   user_data
){
	g_signal_emit(user_data, signals[SIGNAL_STOP], 0);
}

/* A bounded text in a card of its own, with a button for the rest. */
static void
append_output(
	AiGuiToolcard *self,
	GtkWidget     *box,
	AiToolCall    *call,
	const gchar   *text,
	guint          max,
	gboolean       last,
	gboolean       error
){
	gboolean whole = g_hash_table_contains(self->whole, ai_tool_call_get_id(call));
	g_autofree gchar *clean = presentable(text, FALSE);
	g_autofree gchar *shown = NULL;
	g_autoptr(AiRenderedText) rendered = ai_rendered_text_new();
	GtkWidget *card;
	GtkWidget *more = NULL;
	guint rest = 0;

	shown = whole ? g_strdup(clean) : some_lines(clean, max, last, &rest);
	ai_rendered_text_append(rendered, shown, error ? AI_STYLE_ERROR : AI_STYLE_DEFAULT);
	card = ai_gui_code_card_new(error ? "error" : "output", rendered, text);
	gtk_widget_add_css_class(card, "ai-output");
	if (rest > 0)
	{
		g_autofree gchar *words = g_strdup_printf(last ? _("%u lines before this") : _("%u more lines"), rest);

		more = gtk_button_new_with_label(words);
		gtk_widget_add_css_class(more, "flat");
		gtk_widget_add_css_class(more, "ai-more");
		gtk_widget_set_halign(more, GTK_ALIGN_START);
		g_object_set_data_full(G_OBJECT(more), "ai-call", g_strdup(ai_tool_call_get_id(call)), g_free);
		g_signal_connect(more, "clicked", G_CALLBACK(on_show_whole), self);
	}
	if (more != NULL && last)
		gtk_box_append(GTK_BOX(box), more);
	gtk_box_append(GTK_BOX(box), card);
	if (more != NULL && !last)
		gtk_box_append(GTK_BOX(box), more);
}

static void
append_hits(
	AiGuiToolcard *self,
	GtkWidget     *box,
	AiToolCall    *call,
	GPtrArray     *hits,
	guint          more
){
	GtkWidget *list = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	guint i;

	gtk_widget_add_css_class(list, "ai-hits");
	for (i = 0; i < hits->len; i++)
	{
		AiGuiHit *hit = g_ptr_array_index(hits, i);
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		g_autofree gchar *words = hit->line > 0
			? g_strdup_printf("%s:%u", hit->path, hit->line) : g_strdup(hit->path);

		gtk_box_append(GTK_BOX(line), target_button(self, words, hit->path, hit->line));
		if (hit->text != NULL && *hit->text != '\0')
		{
			GtkWidget *text = gtk_label_new(hit->text);

			gtk_label_set_ellipsize(GTK_LABEL(text), PANGO_ELLIPSIZE_END);
			gtk_label_set_xalign(GTK_LABEL(text), 0.0f);
			gtk_widget_set_hexpand(text, TRUE);
			gtk_widget_add_css_class(text, "ai-monospace");
			gtk_widget_add_css_class(text, "ai-dim");
			gtk_box_append(GTK_BOX(line), text);
		}
		gtk_box_append(GTK_BOX(list), line);
	}
	gtk_box_append(GTK_BOX(box), list);
	if (more > 0)
	{
		g_autofree gchar *words = g_strdup_printf(_("%u more"), more);
		GtkWidget *button = gtk_button_new_with_label(words);

		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "ai-more");
		gtk_widget_set_halign(button, GTK_ALIGN_START);
		g_object_set_data_full(G_OBJECT(button), "ai-call", g_strdup(ai_tool_call_get_id(call)), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_show_whole), self);
		gtk_box_append(GTK_BOX(box), button);
	}
}

static const gchar *
command_of(AiToolCall *call)
{
	AiToolUse *use = ai_tool_call_get_tool_use(call);
	JsonNode *root = use != NULL ? ai_tool_use_get_input(use) : NULL;
	JsonNode *node;

	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
		return ai_tool_call_get_target(call);
	node = json_object_get_member(json_node_get_object(root), "command");
	if (node != NULL && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
		return json_node_get_string(node);
	return ai_tool_call_get_target(call);
}

/* One call, opened. */
static GtkWidget *
call_new(
	AiGuiToolcard *self,
	AiToolCall    *call,
	gboolean       detail
){
	AiToolCallState state = ai_tool_call_get_state(call);
	AiToolCategory category = ai_tool_call_get_category(call);
	const gchar *target = ai_tool_call_get_target(call);
	const gchar *result = ai_tool_call_get_result(call);
	const gchar *live = ai_tool_call_get_live_output(call);
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *icon;
	GtkWidget *name;
	gint64 duration = ai_tool_call_get_duration_us(call);
	gboolean running = state == AI_TOOL_CALL_RUNNING || state == AI_TOOL_CALL_PENDING;

	gtk_widget_add_css_class(box, "ai-tool-call");

	icon = gtk_image_new_from_icon_name(state_icon(state));
	gtk_widget_add_css_class(icon, state_class(state));
	gtk_widget_set_tooltip_text(icon, state_words(state));
	gtk_box_append(GTK_BOX(line), icon);
	name = gtk_label_new(ai_tool_call_get_name(call));
	gtk_widget_add_css_class(name, "ai-tool-name");
	gtk_box_append(GTK_BOX(line), name);

	if (target != NULL && *target != '\0' && category != AI_TOOL_CATEGORY_COMMAND)
	{
		GtkWidget *shown;

		if (category == AI_TOOL_CATEGORY_FILE_READ || category == AI_TOOL_CATEGORY_FILE_WRITE)
		{
			guint at = 0;
			g_autofree gchar *full = ai_tool_call_dup_full_target(call, NULL);
			g_autofree gchar *path = ai_gui_content_split_location(full != NULL ? full : target, &at);

			shown = target_button(self, target, path, at);
		}
		else
		{
			shown = gtk_label_new(target);
			gtk_label_set_ellipsize(GTK_LABEL(shown), PANGO_ELLIPSIZE_END);
			gtk_label_set_xalign(GTK_LABEL(shown), 0.0f);
			gtk_widget_add_css_class(shown, "ai-monospace");
			gtk_widget_add_css_class(shown, "ai-dim");
			gtk_widget_set_tooltip_text(shown, target);
		}
		gtk_box_append(GTK_BOX(line), shown);
	}
	{
		GtkWidget *space = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		gtk_widget_set_hexpand(space, TRUE);
		gtk_box_append(GTK_BOX(line), space);
	}
	if (ai_tool_call_get_lines_added(call) + ai_tool_call_get_lines_removed(call) > 0)
	{
		g_autofree gchar *plus = g_strdup_printf("+%u", ai_tool_call_get_lines_added(call));
		g_autofree gchar *minus = g_strdup_printf("\xe2\x88\x92%u", ai_tool_call_get_lines_removed(call));
		GtkWidget *label = gtk_label_new(plus);

		gtk_widget_add_css_class(label, "ai-added");
		gtk_box_append(GTK_BOX(line), label);
		label = gtk_label_new(minus);
		gtk_widget_add_css_class(label, "ai-removed");
		gtk_box_append(GTK_BOX(line), label);
	}
	if (duration >= G_USEC_PER_SEC / 10 && !running)
	{
		g_autofree gchar *words = ai_view_format_duration(duration);
		GtkWidget *label = gtk_label_new(words);

		gtk_widget_add_css_class(label, "ai-caption");
		gtk_box_append(GTK_BOX(line), label);
	}
	if (running && category == AI_TOOL_CATEGORY_COMMAND)
	{
		GtkWidget *stop = gtk_button_new_from_icon_name("media-playback-stop-symbolic");

		gtk_widget_add_css_class(stop, "flat");
		gtk_widget_add_css_class(stop, "ai-small-button");
		gtk_widget_set_tooltip_text(stop, _("Stop this turn and its command"));
		g_signal_connect(stop, "clicked", G_CALLBACK(on_stop_clicked), self);
		gtk_box_append(GTK_BOX(line), stop);
	}
	gtk_box_append(GTK_BOX(box), line);

	/* The whole command, always: an ellipsis is where the rm is. */
	if (category == AI_TOOL_CATEGORY_COMMAND)
	{
		const gchar *command = command_of(call);

		if (command != NULL && *command != '\0')
		{
			GtkWidget *label = ai_gui_text_label_new(TRUE);
			g_autofree gchar *clean = presentable(command, TRUE);
			g_autofree gchar *folded = ai_gui_fold(clean);

			gtk_label_set_text(GTK_LABEL(label), folded);
			gtk_widget_add_css_class(label, "ai-command");
			gtk_box_append(GTK_BOX(box), label);
		}
	}
	{
		/* A page the call brought, whatever else it printed. */
		GtkWidget *page = ai_gui_html_card_new(ai_tool_call_get_id(call));

		if (page != NULL)
			gtk_box_append(GTK_BOX(box), page);
	}
	if (!detail && !running)
		return box;

	if (category == AI_TOOL_CATEGORY_FILE_WRITE)
	{
		g_autoptr(AiDiff) diff = ai_gui_content_call_diff(call);

		if (diff != NULL)
		{
			GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

			gtk_widget_add_css_class(card, "ai-code-card");
			gtk_widget_add_css_class(card, "ai-diff");
			gtk_widget_set_overflow(card, GTK_OVERFLOW_HIDDEN);
			if (ai_diff_get_additions(diff) + ai_diff_get_deletions(diff) <= DIFF_ROWS ||
			    g_hash_table_contains(self->whole, ai_tool_call_get_id(call)))
			{
				gtk_box_append(GTK_BOX(card), ai_gui_side_scroller_new(ai_gui_diff_text_new(diff)));
			}
			else
			{
				g_autofree gchar *words = g_strdup_printf(_("Show the change (+%u \xe2\x88\x92%u)"),
					ai_diff_get_additions(diff), ai_diff_get_deletions(diff));
				GtkWidget *button = gtk_button_new_with_label(words);

				gtk_widget_add_css_class(button, "flat");
				g_object_set_data_full(G_OBJECT(button), "ai-call", g_strdup(ai_tool_call_get_id(call)), g_free);
				g_signal_connect(button, "clicked", G_CALLBACK(on_show_whole), self);
				gtk_box_append(GTK_BOX(card), button);
			}
			gtk_box_append(GTK_BOX(box), card);
			/* "The file has been updated" says nothing the diff does not. */
			if (!ai_tool_call_get_is_error(call))
				return box;
		}
	}
	if (running)
	{
		if (live != NULL && *live != '\0')
			append_output(self, box, call, live, LIVE_LINES, TRUE, FALSE);
		return box;
	}
	if (result == NULL || *result == '\0')
		return box;
	if (!ai_tool_call_get_is_error(call) &&
	    (category == AI_TOOL_CATEGORY_SEARCH || category == AI_TOOL_CATEGORY_FILE_READ))
	{
		guint more = 0;
		guint max = g_hash_table_contains(self->whole, ai_tool_call_get_id(call)) ? 2000 : HITS_MAX;
		g_autoptr(GPtrArray) hits = ai_gui_content_parse_hits(result, max, &more);

		if (hits != NULL)
		{
			append_hits(self, box, call, hits, more);
			return box;
		}
	}
	append_output(self, box, call, result, RESULT_LINES, category == AI_TOOL_CATEGORY_COMMAND,
	              ai_tool_call_get_is_error(call));
	return box;
}

static void
toolcard_refresh(AiGuiToolcard *self)
{
	AiViewToolBlock *block = self->block;
	gboolean open;
	gboolean running = FALSE;
	guint n;
	guint n_failed = 0;
	guint i;
	guint at = 0;
	GtkWidget *child;
	g_autofree gchar *summary = NULL;
	gchar *numbers;

	if (block == NULL)
		return;
	n = ai_view_tool_block_get_n_calls(block);
	open = ai_view_block_get_expanded(AI_VIEW_BLOCK(block));

	/* ---- the line ---- */
	summary = ai_view_tool_block_get_summary(block);
	numbers = summary != NULL ? g_strrstr(summary, "  +") : NULL;
	if (numbers != NULL && g_ascii_isdigit(numbers[3]))
		*numbers = '\0';
	gtk_label_set_text(GTK_LABEL(self->summary), summary);
	for (i = 0; i < n; i++)
	{
		AiToolCall *call = ai_view_tool_block_get_call(block, i);
		AiToolCallState state = ai_tool_call_get_state(call);

		running |= state == AI_TOOL_CALL_RUNNING || state == AI_TOOL_CALL_PENDING;
		n_failed += state == AI_TOOL_CALL_FAILED || state == AI_TOOL_CALL_DENIED;
	}
	running &= !ai_view_block_get_complete(AI_VIEW_BLOCK(block));
	gtk_image_set_from_icon_name(GTK_IMAGE(self->icon), n > 0
		? category_icon(ai_tool_call_get_category(ai_view_tool_block_get_call(block, 0)))
		: category_icon(AI_TOOL_CATEGORY_OTHER));
	gtk_widget_set_visible(self->spinner, running);
	gtk_widget_set_visible(self->icon, !running);
	gtk_spinner_set_spinning(GTK_SPINNER(self->spinner), running);
	gtk_image_set_from_icon_name(GTK_IMAGE(self->chevron), open ? "pan-down-symbolic" : "pan-end-symbolic");
	gtk_accessible_update_state(GTK_ACCESSIBLE(self->header), GTK_ACCESSIBLE_STATE_EXPANDED, open, -1);
	{
		guint added = ai_view_tool_block_get_lines_added(block);
		guint removed = ai_view_tool_block_get_lines_removed(block);
		g_autofree gchar *plus = g_strdup_printf("+%u", added);
		g_autofree gchar *minus = g_strdup_printf("\xe2\x88\x92%u", removed);

		gtk_label_set_text(GTK_LABEL(self->added), plus);
		gtk_label_set_text(GTK_LABEL(self->removed), minus);
		gtk_widget_set_visible(self->added, added + removed > 0);
		gtk_widget_set_visible(self->removed, added + removed > 0);
	}
	gtk_widget_set_visible(self->failed, n_failed > 0);

	/* ---- the calls: all of them open, or the one that is running ---- */
	child = gtk_widget_get_first_child(self->calls);
	for (i = 0; i < n; i++)
	{
		AiToolCall *call = ai_view_tool_block_get_call(block, i);
		AiToolCallState state = ai_tool_call_get_state(call);
		const gchar *live = ai_tool_call_get_live_output(call);
		const gchar *result = ai_tool_call_get_result(call);
		gboolean busy = running && state == AI_TOOL_CALL_RUNNING && live != NULL && *live != '\0';
		g_autofree gchar *key = NULL;
		GtkWidget *fresh;

		if (!open && !busy)
			continue;
		key = g_strdup_printf("%s.%d.%d.%u.%u.%u.%s", ai_tool_call_get_id(call), (gint)state, open,
			live != NULL ? g_str_hash(live) : 0, result != NULL ? (guint)strlen(result) + 1 : 0,
			ai_tool_call_get_lines_added(call) + ai_tool_call_get_lines_removed(call),
			ai_tool_call_get_target(call) != NULL ? ai_tool_call_get_target(call) : "");
		if (child != NULL && at < self->keys->len && strcmp(g_ptr_array_index(self->keys, at), key) == 0)
		{
			child = gtk_widget_get_next_sibling(child);
			at++;
			continue;
		}
		fresh = call_new(self, call, open);
		if (child != NULL)
		{
			GtkWidget *next = gtk_widget_get_next_sibling(child);

			gtk_box_insert_child_after(GTK_BOX(self->calls), fresh, child);
			gtk_box_remove(GTK_BOX(self->calls), child);
			child = next;
		}
		else
		{
			gtk_box_append(GTK_BOX(self->calls), fresh);
		}
		if (at < self->keys->len)
			g_ptr_array_remove_index(self->keys, at);
		g_ptr_array_insert(self->keys, (gint)at, g_steal_pointer(&key));
		at++;
	}
	while (child != NULL)
	{
		GtkWidget *next = gtk_widget_get_next_sibling(child);

		gtk_box_remove(GTK_BOX(self->calls), child);
		child = next;
	}
	if (self->keys->len > at)
		g_ptr_array_set_size(self->keys, (gint)at);
	gtk_widget_set_visible(self->calls, at > 0);
}

static void
on_header_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiToolcard *self = user_data;

	if (self->block != NULL)
		ai_view_block_set_expanded(AI_VIEW_BLOCK(self->block),
			!ai_view_block_get_expanded(AI_VIEW_BLOCK(self->block)));
}

void
ai_gui_toolcard_set_block(
	AiGuiToolcard   *self,
	AiViewToolBlock *block
){
	g_return_if_fail(AI_GUI_IS_TOOLCARD(self));

	if (self->block != block)
	{
		g_ptr_array_set_size(self->keys, 0);
		g_hash_table_remove_all(self->whole);
		g_set_object(&self->block, block);
	}
	toolcard_refresh(self);
}

void
ai_gui_toolcard_restyle(AiGuiToolcard *self)
{
	g_return_if_fail(AI_GUI_IS_TOOLCARD(self));
	g_ptr_array_set_size(self->keys, 0);
	toolcard_refresh(self);
}

static void
ai_gui_toolcard_dispose(GObject *object)
{
	AiGuiToolcard *self = AI_GUI_TOOLCARD(object);

	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_object(&self->block);
	g_clear_pointer(&self->keys, g_ptr_array_unref);
	g_clear_pointer(&self->whole, g_hash_table_unref);
	G_OBJECT_CLASS(ai_gui_toolcard_parent_class)->dispose(object);
}

static void
ai_gui_toolcard_class_init(AiGuiToolcardClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = ai_gui_toolcard_dispose;
	gtk_widget_class_set_layout_manager_type(GTK_WIDGET_CLASS(klass), GTK_TYPE_BIN_LAYOUT);
	signals[SIGNAL_OPEN_FILE] = g_signal_new("open-file", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_UINT);
	signals[SIGNAL_STOP] = g_signal_new("stop", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_toolcard_init(AiGuiToolcard *self)
{
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

	self->keys = g_ptr_array_new_with_free_func(g_free);
	self->whole = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->box, "ai-tool-card");
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));

	self->icon = gtk_image_new();
	self->spinner = gtk_spinner_new();
	gtk_widget_add_css_class(self->icon, "ai-dim");
	gtk_box_append(GTK_BOX(line), self->icon);
	gtk_box_append(GTK_BOX(line), self->spinner);
	self->summary = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->summary), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_xalign(GTK_LABEL(self->summary), 0.0f);
	gtk_box_append(GTK_BOX(line), self->summary);
	self->added = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->added, "ai-added");
	gtk_box_append(GTK_BOX(line), self->added);
	self->removed = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->removed, "ai-removed");
	gtk_box_append(GTK_BOX(line), self->removed);
	self->failed = gtk_image_new_from_icon_name("dialog-error-symbolic");
	gtk_widget_add_css_class(self->failed, "ai-call-failed");
	gtk_widget_set_tooltip_text(self->failed, _("Something in here failed"));
	gtk_box_append(GTK_BOX(line), self->failed);
	self->chevron = gtk_image_new();
	gtk_widget_add_css_class(self->chevron, "ai-dim");
	gtk_box_append(GTK_BOX(line), self->chevron);

	self->header = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(self->header), line);
	gtk_widget_add_css_class(self->header, "flat");
	gtk_widget_add_css_class(self->header, "ai-tool-header");
	gtk_widget_set_halign(self->header, GTK_ALIGN_START);
	g_signal_connect(self->header, "clicked", G_CALLBACK(on_header_clicked), self);
	gtk_box_append(GTK_BOX(self->box), self->header);

	self->calls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	gtk_widget_add_css_class(self->calls, "ai-tool-calls");
	gtk_box_append(GTK_BOX(self->box), self->calls);
}

GtkWidget *
ai_gui_toolcard_new(void)
{
	return g_object_new(AI_GUI_TYPE_TOOLCARD, NULL);
}
