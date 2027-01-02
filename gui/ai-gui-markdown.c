/*
 * ai-gui-markdown.c - Prose as widgets: tables, code, lists, pictures
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include <string.h>

#include "ai-gui-content.h"
#include "ai-gui-draft.h"
#include "ai-gui-i18n.h"
#include "ai-gui-markdown.h"
#include "ai-gui-preview.h"
#include "ai-gui-style.h"

#define PARTS_MAX      (300)     /* widgets for one block before "show the rest" */
#define CODE_LINES_MAX (400)
#define TABLE_ROWS_MAX (200)

/* ================================================================
 * Text in a label, and the way back to its source
 * ================================================================ */

/* One run of the library's text inside a label, and where the two differ:
 * @cuts has what was taken out (the indent of a continued list item) and
 * what was put in (the folds of a line that is too long), in the run's
 * own offsets and in order. */
typedef struct
{
	guint at;
	guint removed;
	guint added;
} TextCut;

typedef struct
{
	AiRenderedText *rendered;
	guint           start;       /* in the label */
	guint           len;         /* in the label */
	GArray         *cuts;        /* of TextCut */
} TextRun;

static void
text_run_clear(gpointer data)
{
	TextRun *run = data;

	g_clear_pointer(&run->rendered, ai_rendered_text_unref);
	g_clear_pointer(&run->cuts, g_array_unref);
}

static guint
text_run_to_rendered(
	const TextRun *run,
	guint          offset       /* from the start of the run in the label */
){
	guint i;

	for (i = 0; i < run->cuts->len; i++)
	{
		const TextCut *cut = &g_array_index(run->cuts, TextCut, i);

		/* @offset counts as the run does up to here. */
		if (cut->at > offset)
			break;
		if (offset < cut->at + cut->added)
			return cut->at;
		offset = offset - cut->added + cut->removed;
	}
	return offset;
}

static const TextRun *
text_run_at(
	GtkWidget *label,
	guint      offset
){
	GArray *runs = g_object_get_data(G_OBJECT(label), "ai-runs");
	guint i;

	for (i = 0; runs != NULL && i < runs->len; i++)
	{
		const TextRun *run = &g_array_index(runs, TextRun, i);

		if (offset >= run->start && offset < run->start + run->len)
			return run;
	}
	return NULL;
}

/* Where the text at a place goes, or NULL. */
static gchar *
label_target_at(
	GtkWidget  *label,
	gdouble     x,
	gdouble     y,
	AiStyleTag *out_tag
){
	PangoLayout *layout = gtk_label_get_layout(GTK_LABEL(label));
	const TextRun *run;
	gint left = 0;
	gint top = 0;
	gint index = 0;
	gint trailing = 0;

	if (layout == NULL)
		return NULL;
	gtk_label_get_layout_offsets(GTK_LABEL(label), &left, &top);
	if (!pango_layout_xy_to_index(layout, ((gint)x - left) * PANGO_SCALE,
	                              ((gint)y - top) * PANGO_SCALE, &index, &trailing))
		return NULL;
	run = text_run_at(label, (guint)index);
	if (run == NULL)
		return NULL;
	return ai_gui_content_span_at(run->rendered,
		text_run_to_rendered(run, (guint)index - run->start), out_tag);
}

void
ai_gui_mark_needle(
	PangoAttrList *attributes,
	const gchar   *text,
	const gchar   *needle
){
	g_autofree gchar *folded_needle = NULL;
	glong needle_chars;
	const gchar *p;

	if (needle == NULL || *needle == '\0' || text == NULL)
		return;

	/* Folding changes lengths, so it is compared where it starts and
	 * never mapped back. */
	folded_needle = g_utf8_casefold(needle, -1);
	needle_chars = g_utf8_strlen(needle, -1);
	for (p = text; *p != '\0'; p = g_utf8_next_char(p))
	{
		const gchar *end = p;
		g_autofree gchar *piece = NULL;
		PangoAttribute *mark;
		glong i;

		if (g_unichar_tolower(g_utf8_get_char(p)) != g_unichar_tolower(g_utf8_get_char(needle)))
			continue;
		for (i = 0; i < needle_chars && *end != '\0'; i++)
			end = g_utf8_next_char(end);
		piece = g_utf8_casefold(p, end - p);
		if (strcmp(piece, folded_needle) != 0)
			continue;
		mark = pango_attr_background_new(0xffff, 0xd5d5, 0x4a4a);
		mark->start_index = (guint)(p - text);
		mark->end_index = (guint)(end - text);
		pango_attr_list_insert(attributes, mark);
		mark = pango_attr_foreground_new(0x1a1a, 0x1a1a, 0x1a1a);
		mark->start_index = (guint)(p - text);
		mark->end_index = (guint)(end - text);
		pango_attr_list_insert(attributes, mark);
	}
}

/* ================================================================
 * Links, and copying
 * ================================================================ */

void
ai_gui_copy(
	GtkWidget   *widget,
	const gchar *text
){
	if (text == NULL)
		return;
	gdk_clipboard_set_text(gtk_widget_get_clipboard(widget), text);
	gtk_accessible_announce(GTK_ACCESSIBLE(widget), _("Copied"),
	                        GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_LOW);
}

static void
on_popover_closed(
	GtkPopover *popover,
	gpointer    user_data
){
	/* After the click that closed it has been handled. */
	g_idle_add_once((GSourceOnceFunc)gtk_widget_unparent, popover);
}

static void
on_link_open(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = user_data;
	g_autoptr(GtkUriLauncher) launcher = NULL;
	GtkRoot *root = gtk_widget_get_root(popover);

	launcher = gtk_uri_launcher_new(g_object_get_data(G_OBJECT(popover), "ai-target"));
	gtk_uri_launcher_launch(launcher, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL,
	                        NULL, NULL, NULL);
	gtk_popover_popdown(GTK_POPOVER(popover));
}

static void
on_link_copy(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *popover = user_data;

	ai_gui_copy(popover, g_object_get_data(G_OBJECT(popover), "ai-target"));
	gtk_popover_popdown(GTK_POPOVER(popover));
}

void
ai_gui_link_ask(
	GtkWidget   *widget,
	gdouble      x,
	gdouble      y,
	const gchar *target
){
	GdkRectangle where = { (gint)x, (gint)y, 1, 1 };
	AiGuiLinkKind kind = ai_gui_content_link_kind(target);
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *label;
	GtkWidget *button;

	gtk_widget_set_parent(popover, widget);
	g_object_set_data_full(G_OBJECT(popover), "ai-target", g_strdup(target), g_free);
	g_signal_connect(popover, "closed", G_CALLBACK(on_popover_closed), NULL);

	label = gtk_label_new(kind == AI_GUI_LINK_WEB ? _("This link goes to") : _("This is not opened from here"));
	gtk_widget_add_css_class(label, "ai-caption");
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_box_append(GTK_BOX(box), label);

	label = ai_gui_text_label_new(TRUE);
	gtk_label_set_text(GTK_LABEL(label), target);
	gtk_label_set_max_width_chars(GTK_LABEL(label), 52);
	gtk_box_append(GTK_BOX(box), label);

	if (kind == AI_GUI_LINK_WEB)
	{
		button = gtk_button_new_with_label(_("Open"));
		g_signal_connect(button, "clicked", G_CALLBACK(on_link_open), popover);
		gtk_box_append(GTK_BOX(bar), button);
	}
	button = gtk_button_new_with_label(_("Copy address"));
	g_signal_connect(button, "clicked", G_CALLBACK(on_link_copy), popover);
	gtk_box_append(GTK_BOX(bar), button);
	gtk_box_append(GTK_BOX(box), bar);

	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_popover_set_pointing_to(GTK_POPOVER(popover), &where);
	gtk_popover_popup(GTK_POPOVER(popover));
}

/* ================================================================
 * Scrolling sideways
 * ================================================================ */

#define AI_GUI_TYPE_SIDE_SCROLLER (ai_gui_side_scroller_get_type())
G_DECLARE_FINAL_TYPE(AiGuiSideScroller, ai_gui_side_scroller, AI_GUI, SIDE_SCROLLER, GtkWidget)

struct _AiGuiSideScroller
{
	GtkWidget  parent_instance;
	GtkWidget *scroller;
	GtkWidget *child;
	gint       most;          /* 0: as tall as it is */
};

G_DEFINE_FINAL_TYPE(AiGuiSideScroller, ai_gui_side_scroller, GTK_TYPE_WIDGET)

static void
side_scroller_measure(
	GtkWidget      *widget,
	GtkOrientation  orientation,
	gint            for_size,
	gint           *minimum,
	gint           *natural,
	gint           *minimum_baseline,
	gint           *natural_baseline
){
	AiGuiSideScroller *self = AI_GUI_SIDE_SCROLLER(widget);
	gint least = 0;
	gint most = 0;

	gtk_widget_measure(self->child, GTK_ORIENTATION_HORIZONTAL, -1, &least, &most, NULL, NULL);
	if (orientation == GTK_ORIENTATION_HORIZONTAL)
	{
		gtk_widget_measure(self->scroller, orientation, -1, minimum, NULL, NULL, NULL);
		*minimum = MIN(*minimum, 60);
		*natural = MAX(most, *minimum);
		return;
	}
	gtk_widget_measure(self->child, orientation, MAX(least, for_size < 0 ? most : for_size),
		minimum, natural, NULL, NULL);
	if (self->most > 0)
		*minimum = MIN(*minimum, self->most);
	*natural = *minimum;
}

static void
side_scroller_dispose(GObject *object)
{
	AiGuiSideScroller *self = AI_GUI_SIDE_SCROLLER(object);

	self->child = NULL;
	g_clear_pointer(&self->scroller, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_side_scroller_parent_class)->dispose(object);
}

static void
side_scroller_allocate(
	GtkWidget *widget,
	gint       width,
	gint       height,
	gint       baseline
){
	gtk_widget_allocate(AI_GUI_SIDE_SCROLLER(widget)->scroller, width, height, baseline, NULL);
}

static void
ai_gui_side_scroller_class_init(AiGuiSideScrollerClass *klass)
{
	G_OBJECT_CLASS(klass)->dispose = side_scroller_dispose;
	GTK_WIDGET_CLASS(klass)->measure = side_scroller_measure;
	GTK_WIDGET_CLASS(klass)->size_allocate = side_scroller_allocate;
}

static void
ai_gui_side_scroller_init(AiGuiSideScroller *self)
{
	self->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
	gtk_widget_set_parent(self->scroller, GTK_WIDGET(self));
}

GtkWidget *
ai_gui_side_scroller_new(GtkWidget *child)
{
	AiGuiSideScroller *self = g_object_new(AI_GUI_TYPE_SIDE_SCROLLER, NULL);

	self->child = child;
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroller), child);
	return GTK_WIDGET(self);
}

GtkWidget *
ai_gui_bounded_scroller_new(
	GtkWidget *child,
	gint       most
){
	GtkWidget *widget = ai_gui_side_scroller_new(child);
	AiGuiSideScroller *self = AI_GUI_SIDE_SCROLLER(widget);

	self->most = most;
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroller), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);

	/* A bar that is always there says that there is more. */
	gtk_scrolled_window_set_overlay_scrolling(GTK_SCROLLED_WINDOW(self->scroller), FALSE);
	return widget;
}

/* ================================================================
 * Labels and code cards
 * ================================================================ */

/* Four columns to a tab, in the font it is drawn in. */
static void
on_mono_mapped(
	GtkWidget *label,
	gpointer   user_data
){
	g_autoptr(PangoLayout) layout = gtk_widget_create_pango_layout(label, "    ");
	g_autoptr(PangoTabArray) tabs = NULL;
	gint width = 0;

	pango_layout_get_size(layout, &width, NULL);
	tabs = pango_tab_array_new_with_positions(1, FALSE, PANGO_TAB_LEFT, width);
	gtk_label_set_tabs(GTK_LABEL(label), tabs);
}

GtkWidget *
ai_gui_text_label_new(gboolean monospace)
{
	GtkWidget *label = gtk_label_new(NULL);

	gtk_label_set_wrap(GTK_LABEL(label), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(label), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_natural_wrap_mode(GTK_LABEL(label), GTK_NATURAL_WRAP_WORD);
	gtk_label_set_selectable(GTK_LABEL(label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_yalign(GTK_LABEL(label), 0.0f);
	if (monospace)
	{
		gtk_widget_add_css_class(label, "ai-monospace");
		g_signal_connect(label, "map", G_CALLBACK(on_mono_mapped), NULL);
	}
	return label;
}

static void
on_code_copy(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_copy(GTK_WIDGET(button), g_object_get_data(G_OBJECT(user_data), "ai-copy"));
	gtk_button_set_icon_name(button, "object-select-symbolic");
	gtk_widget_set_tooltip_text(GTK_WIDGET(button), _("Copied"));
}

static void
on_code_wrap(
	GtkToggleButton *button,
	gpointer         user_data
){
	GtkWidget *label = g_object_get_data(G_OBJECT(user_data), "ai-label");

	gtk_label_set_wrap(GTK_LABEL(label), gtk_toggle_button_get_active(button));
}

static void
code_card_fill(
	GtkWidget      *card,
	AiRenderedText *rendered,
	const gchar    *copy_text,
	const gchar    *needle
);

static void
on_code_all(
	GtkButton *button,
	gpointer   user_data
){
	GtkWidget *card = user_data;
	g_autofree gchar *copy = g_strdup(g_object_get_data(G_OBJECT(card), "ai-copy"));
	AiRenderedText *rendered = g_object_get_data(G_OBJECT(card), "ai-rendered");

	g_object_set_data(G_OBJECT(card), "ai-all", GINT_TO_POINTER(1));
	ai_rendered_text_ref(rendered);
	code_card_fill(card, rendered, copy, NULL);
	ai_rendered_text_unref(rendered);
}

/* The text of a card, again: the widgets stay, so a fence that is being
 * written does not flicker and keeps its wrap setting. */
static void
code_card_fill(
	GtkWidget      *card,
	AiRenderedText *rendered,
	const gchar    *copy_text,
	const gchar    *needle
){
	GtkWidget *label = g_object_get_data(G_OBJECT(card), "ai-label");
	GtkWidget *more = g_object_get_data(G_OBJECT(card), "ai-more");
	g_autoptr(PangoAttrList) attributes = ai_gui_style_attributes(rendered);
	const gchar *text = ai_rendered_text_get_text(rendered);
	g_autofree gchar *folded = NULL;
	const gchar *p = text;
	guint lines = 0;

	g_object_set_data_full(G_OBJECT(card), "ai-copy", g_strdup(copy_text), g_free);
	g_object_set_data_full(G_OBJECT(card), "ai-rendered", ai_rendered_text_ref(rendered),
	                       (GDestroyNotify)ai_rendered_text_unref);

	while (lines < CODE_LINES_MAX && (p = strchr(p, '\n')) != NULL)
	{
		p++;
		lines++;
	}
	ai_gui_mark_needle(attributes, text, needle);
	if (p != NULL && *p != '\0' && g_object_get_data(G_OBJECT(card), "ai-all") == NULL)
	{
		g_autofree gchar *shown = g_strndup(text, (gsize)(p - text) - 1);
		g_autofree gchar *words = NULL;
		guint rest = 1;

		for (; *p != '\0'; p++)
			rest += *p == '\n';
		words = g_strdup_printf(_("Show %u more lines"), rest);
		gtk_button_set_label(GTK_BUTTON(more), words);
		gtk_widget_set_visible(more, TRUE);
		folded = ai_gui_fold(shown);
	}
	else
	{
		gtk_widget_set_visible(more, FALSE);
		folded = ai_gui_fold(text);
	}
	{
		g_autoptr(GArray) folds = ai_gui_folds(text);
		guint i;

		for (i = folds != NULL ? folds->len : 0; i > 0; i--)
			pango_attr_list_update(attributes, (gint)g_array_index(folds, guint, i - 1), 0, 1);
	}
	/* Only other colours: what is marked in it stays marked. */
	if (strcmp(gtk_label_get_text(GTK_LABEL(label)), folded) != 0)
		gtk_label_set_text(GTK_LABEL(label), folded);
	gtk_label_set_attributes(GTK_LABEL(label), attributes);
}

GtkWidget *
ai_gui_code_card_new(
	const gchar    *title,
	AiRenderedText *rendered,
	const gchar    *copy_text
){
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	GtkWidget *label = ai_gui_text_label_new(TRUE);
	GtkWidget *name = gtk_label_new(title != NULL && *title != '\0' ? title : _("text"));
	GtkWidget *button;

	gtk_widget_add_css_class(card, "ai-code-card");
	gtk_widget_add_css_class(bar, "ai-code-bar");
	gtk_widget_set_overflow(card, GTK_OVERFLOW_HIDDEN);

	gtk_widget_add_css_class(name, "ai-caption");
	gtk_label_set_xalign(GTK_LABEL(name), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_set_hexpand(name, TRUE);
	gtk_box_append(GTK_BOX(bar), name);

	button = gtk_toggle_button_new();
	gtk_button_set_icon_name(GTK_BUTTON(button), "format-justify-left-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "ai-small-button");
	gtk_widget_set_tooltip_text(button, _("Wrap long lines"));
	g_signal_connect(button, "toggled", G_CALLBACK(on_code_wrap), card);
	gtk_box_append(GTK_BOX(bar), button);

	button = gtk_button_new_from_icon_name("edit-copy-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "ai-small-button");
	gtk_widget_set_tooltip_text(button, _("Copy"));
	g_signal_connect(button, "clicked", G_CALLBACK(on_code_copy), card);
	gtk_box_append(GTK_BOX(bar), button);
	gtk_box_append(GTK_BOX(card), bar);

	gtk_label_set_wrap(GTK_LABEL(label), FALSE);
	gtk_widget_add_css_class(label, "ai-code-text");
	gtk_box_append(GTK_BOX(card), ai_gui_side_scroller_new(label));

	button = gtk_button_new_with_label("");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_visible(button, FALSE);
	g_signal_connect(button, "clicked", G_CALLBACK(on_code_all), card);
	gtk_box_append(GTK_BOX(card), button);

	g_object_set_data(G_OBJECT(card), "ai-label", label);
	g_object_set_data(G_OBJECT(card), "ai-name", name);
	g_object_set_data(G_OBJECT(card), "ai-more", button);
	if (rendered != NULL)
		code_card_fill(card, rendered, copy_text, NULL);
	return card;
}

/* ================================================================
 * The parts
 * ================================================================ */

typedef enum
{
	PART_TEXT,
	PART_HEADING,
	PART_ITEM,
	PART_CODE,
	PART_DIAGRAM,
	PART_MATH,
	PART_TABLE,
	PART_IMAGE,
	PART_RULE
} PartKind;

typedef struct
{
	PartKind   kind;
	guint      depth;        /* quotation */
	gchar     *key;          /* the source it was made from */
	guint      first;        /* block in the document */
	guint      count;        /* blocks: paragraphs that share a label */
	guint      source;       /* offset of its first byte */
	GtkWidget *outer;        /* in the column, with the bars of a quotation */
	GtkWidget *inner;
} Part;

struct _AiGuiMarkdown
{
	GtkWidget parent_instance;

	GtkWidget   *box;
	GtkWidget   *more;
	GPtrArray   *parts;
	AiMarkupDoc *doc;
	gchar       *directory;
	gchar       *needle;
	AiViewTextBlock *block;     /* who knows the colours of the code */
	guint        coloured;      /* which of its colours are drawn */
	gboolean     all;
	guint        selection_id;
};

G_DEFINE_FINAL_TYPE(AiGuiMarkdown, ai_gui_markdown, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_OPEN_FILE,
	SIGNAL_NOTICE,
	SIGNAL_SELECTION_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

static void markdown_rebuild(AiGuiMarkdown *self, gboolean afresh);

static void
part_free(gpointer data)
{
	Part *part = data;

	g_free(part->key);
	g_free(part);
}

/* Open what the text at a place names. */
static void
markdown_follow(
	AiGuiMarkdown *self,
	GtkWidget     *label,
	gdouble        x,
	gdouble        y,
	const gchar   *target,
	AiStyleTag     tag
){
	g_autofree gchar *path = NULL;
	g_autofree gchar *alone = NULL;
	guint line = 0;

	if (tag == AI_STYLE_LINK && ai_gui_content_link_kind(target) != AI_GUI_LINK_FILE)
	{
		if (ai_gui_content_link_kind(target) != AI_GUI_LINK_ANCHOR)
			ai_gui_link_ask(label, x, y, target);
		return;
	}
	path = tag == AI_STYLE_LINK ? ai_gui_content_link_path(target) : g_strdup(target);
	if (path == NULL)
		return;
	alone = ai_gui_content_split_location(path, &line);
	g_signal_emit(self, signals[SIGNAL_OPEN_FILE], 0, alone, line);
}

static gboolean
on_selection_settled(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiMarkdown *self = user_data;

	self->selection_id = 0;
	g_signal_emit(self, signals[SIGNAL_SELECTION_CHANGED], 0);
	return G_SOURCE_REMOVE;
}

static void
on_label_released(
	GtkGestureClick *gesture,
	gint             n_press,
	gdouble          x,
	gdouble          y,
	gpointer         user_data
){
	AiGuiMarkdown *self = user_data;
	GtkWidget *label = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	g_autofree gchar *target = NULL;
	AiStyleTag tag = AI_STYLE_DEFAULT;

	/* The label settles its selection after this handler. */
	if (self->selection_id == 0)
		self->selection_id = gtk_widget_add_tick_callback(GTK_WIDGET(self),
			on_selection_settled, self, NULL);
	if (n_press != 1 || gtk_label_get_selection_bounds(GTK_LABEL(label), NULL, NULL))
		return;
	target = label_target_at(label, x, y, &tag);
	if (target != NULL)
		markdown_follow(self, label, x, y, target, tag);
}

/* What is under the pointer, and where it goes, before it is pressed. */
static void
on_label_motion(
	GtkEventControllerMotion *controller,
	gdouble                   x,
	gdouble                   y,
	gpointer                  user_data
){
	GtkWidget *label = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(controller));
	g_autofree gchar *target = label_target_at(label, x, y, NULL);

	gtk_widget_set_cursor_from_name(label, target != NULL ? "pointer" : "text");
	if (g_strcmp0(gtk_widget_get_tooltip_text(label), target) != 0)
		gtk_widget_set_tooltip_text(label, target);
}

static GtkWidget *
markdown_label_new(AiGuiMarkdown *self)
{
	GtkWidget *label = ai_gui_text_label_new(FALSE);
	GtkGesture *click = gtk_gesture_click_new();
	GtkEventController *motion = gtk_event_controller_motion_new();

	g_signal_connect(click, "released", G_CALLBACK(on_label_released), self);
	gtk_widget_add_controller(label, GTK_EVENT_CONTROLLER(click));
	g_signal_connect(motion, "motion", G_CALLBACK(on_label_motion), self);
	gtk_widget_add_controller(label, motion);
	return label;
}

static gint
compare_cuts(
	gconstpointer a,
	gconstpointer b
){
	const TextCut *one = a;
	const TextCut *two = b;

	return one->at < two->at ? -1 : one->at > two->at;
}

/*
 * Blocks [first, first + count) in one label.
 *
 * @skip bytes of the first are left out (the marker of a list item, which
 * has a label of its own), and with them as much of the indent of every
 * line after it.
 */
static void
label_fill(
	AiGuiMarkdown *self,
	GtkWidget     *label,
	guint          first,
	guint          count,
	guint          skip
){
	GArray *runs = g_array_new(FALSE, FALSE, sizeof(TextRun));
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(PangoAttrList) all = pango_attr_list_new();
	guint columns = 0;
	guint i;

	g_array_set_clear_func(runs, text_run_clear);
	for (i = 0; i < count; i++)
	{
		TextRun run = { NULL, 0, 0, NULL };
		g_autoptr(PangoAttrList) attributes = NULL;
		const gchar *source;
		GSList *list;
		GSList *at;
		guint c;

		run.rendered = ai_markup_doc_render_block(self->doc, first + i, 0);
		run.cuts = g_array_new(FALSE, FALSE, sizeof(TextCut));
		source = ai_rendered_text_get_text(run.rendered);
		if (i == 0 && skip > 0)
		{
			g_autofree gchar *marker = g_strndup(source, skip);
			TextCut cut = { 0, skip, 0 };
			const gchar *line;

			columns = (guint)g_utf8_strlen(marker, -1);
			g_array_append_val(run.cuts, cut);
			for (line = strchr(source, '\n'); line != NULL; line = strchr(line + 1, '\n'))
			{
				guint spaces = (guint)strspn(line + 1, " ");

				cut.at = (guint)(line + 1 - source);
				cut.removed = MIN(spaces, columns);
				if (cut.removed > 0)
					g_array_append_val(run.cuts, cut);
			}
		}
		{
			g_autoptr(GArray) folds = ai_gui_folds(source);

			for (c = 0; folds != NULL && c < folds->len; c++)
			{
				TextCut cut = { g_array_index(folds, guint, c), 0, 1 };

				/* An indent is at the beginning of a line and a fold is
				 * far into one: the order is kept by sorting them. */
				g_array_append_val(run.cuts, cut);
			}
			if (folds != NULL)
				g_array_sort(run.cuts, compare_cuts);
		}

		/* A half line between paragraphs, not a whole empty one. */
		if (text->len > 0)
		{
			PangoAttribute *gap = pango_attr_scale_new(0.55);

			gap->start_index = (guint)text->len + 1;
			gap->end_index = (guint)text->len + 2;
			pango_attr_list_insert(all, gap);
			g_string_append(text, "\n\n");
		}
		run.start = (guint)text->len;
		attributes = ai_gui_style_attributes(run.rendered);
		{
			guint from = 0;

			for (c = 0; c < run.cuts->len; c++)
			{
				const TextCut *cut = &g_array_index(run.cuts, TextCut, c);

				g_string_append_len(text, source + from, cut->at - from);
				if (cut->added > 0)
					g_string_append_c(text, '\n');
				from = cut->at + cut->removed;
			}
			g_string_append(text, source + from);
		}
		run.len = (guint)text->len - run.start;

		for (c = 0; c < ai_rendered_text_get_n_links(run.rendered); c++)
		{
			PangoAttribute *line = pango_attr_underline_new(PANGO_UNDERLINE_SINGLE);
			guint link = 0;
			guint len = 0;

			/* To be seen without a colour, too. */
			ai_rendered_text_get_link(run.rendered, c, &link, &len, NULL);
			line->start_index = link;
			line->end_index = link + len;
			pango_attr_list_insert(attributes, line);
		}

		/* Attributes go where their bytes went. */
		for (c = run.cuts->len; c > 0; c--)
		{
			const TextCut *cut = &g_array_index(run.cuts, TextCut, c - 1);

			pango_attr_list_update(attributes, (gint)cut->at, (gint)cut->removed, (gint)cut->added);
		}
		list = pango_attr_list_get_attributes(attributes);
		for (at = list; at != NULL; at = at->next)
		{
			PangoAttribute *attribute = at->data;

			if (attribute->end_index != PANGO_ATTR_INDEX_TO_TEXT_END)
				attribute->end_index += run.start;
			attribute->start_index += run.start;
			pango_attr_list_insert(all, attribute);
		}
		g_slist_free(list);
		g_array_append_val(runs, run);
	}
	ai_gui_mark_needle(all, text->str, self->needle);
	gtk_label_set_text(GTK_LABEL(label), text->str);
	gtk_label_set_attributes(GTK_LABEL(label), all);
	g_object_set_data_full(G_OBJECT(label), "ai-runs", runs, (GDestroyNotify)g_array_unref);
}

/* ---- a list item: its marker, and its text beside it ---- */

static void
item_fill(
	AiGuiMarkdown *self,
	Part          *part
){
	AiMarkupBlock *block = ai_markup_doc_get_block(self->doc, part->first);
	g_autoptr(AiRenderedText) rendered = ai_markup_doc_render_block(self->doc, part->first, 0);
	GtkWidget *marker = gtk_widget_get_first_child(part->inner);
	GtkWidget *label = gtk_widget_get_next_sibling(marker);
	AiStyleTag tag = AI_STYLE_DIM;
	guint start = 0;
	guint len = 0;
	g_autofree gchar *sign = NULL;
	guint level = MAX(ai_markup_block_get_level(block), 1);

	/* The library draws the marker first, in a span of its own. */
	if (!ai_rendered_text_get_span(rendered, 0, &start, &len, &tag) || start != 0)
		len = 0;
	sign = g_strndup(ai_rendered_text_get_text(rendered), len);
	g_strchomp(sign);
	gtk_label_set_text(GTK_LABEL(marker), sign);
	gtk_widget_set_margin_start(part->inner, (gint)(MIN(level, 8) - 1) * 22);

	gtk_widget_remove_css_class(part->inner, "ai-task-done");
	gtk_widget_remove_css_class(marker, "ai-task");
	if (ai_markup_block_get_check(block) != AI_MARKUP_CHECK_NONE)
	{
		gtk_widget_add_css_class(marker, "ai-task");
		if (ai_markup_block_get_check(block) == AI_MARKUP_CHECK_DONE)
			gtk_widget_add_css_class(part->inner, "ai-task-done");
	}
	label_fill(self, label, part->first, 1, len);
}

static GtkWidget *
item_new(AiGuiMarkdown *self)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	GtkWidget *marker = gtk_label_new(NULL);
	GtkWidget *label = markdown_label_new(self);

	gtk_label_set_width_chars(GTK_LABEL(marker), 2);
	gtk_label_set_xalign(GTK_LABEL(marker), 1.0f);
	gtk_label_set_yalign(GTK_LABEL(marker), 0.0f);
	gtk_widget_add_css_class(marker, "ai-marker");
	gtk_box_append(GTK_BOX(box), marker);
	gtk_widget_set_hexpand(label, TRUE);
	gtk_box_append(GTK_BOX(box), label);
	return box;
}

/* ---- a table ---- */

static void
on_table_copy(
	GtkButton *button,
	gpointer   user_data
){
	AiMarkupBlock *table = g_object_get_data(G_OBJECT(user_data), "ai-table");
	g_autofree gchar *text = g_strcmp0(gtk_button_get_label(button), _("Copy as TSV")) == 0
		? ai_gui_table_to_tsv(table) : ai_gui_table_to_markdown(table);
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);

	ai_gui_copy(GTK_WIDGET(button), text);
	if (popover != NULL)
		gtk_popover_popdown(GTK_POPOVER(popover));
}

static GtkWidget *
table_new(
	AiGuiMarkdown *self,
	guint          index
){
	AiMarkupBlock *table = ai_markup_doc_get_block(self->doc, index);
	guint rows = ai_markup_block_get_n_rows(table);
	guint columns = ai_markup_block_get_n_columns(table);
	guint headers = ai_markup_block_get_n_header_rows(table);
	guint shown = self->all ? rows : MIN(rows, TABLE_ROWS_MAX);
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *grid = gtk_grid_new();
	GtkWidget *menu;
	GtkWidget *popover;
	GtkWidget *box;
	guint r;
	guint c;
	guint i;

	gtk_widget_add_css_class(overlay, "ai-table");
	gtk_widget_set_overflow(overlay, GTK_OVERFLOW_HIDDEN);
	gtk_widget_set_halign(overlay, GTK_ALIGN_START);
	for (c = 0; c < columns; c++)
	{
		GtkWidget *cells[TABLE_ROWS_MAX + 1];
		guint widest = 0;
		guint seen = 0;

		for (r = 0; r < shown; r++)
		{
			g_autoptr(AiRenderedText) cell = ai_markup_doc_render_cell(self->doc, index, r, c);
			g_autoptr(PangoAttrList) attributes = NULL;
			GtkWidget *label = markdown_label_new(self);
			AiMarkupAlign align = ai_markup_block_get_align(table, c);
			GArray *runs;
			TextRun run = { NULL, 0, 0, NULL };

			if (cell == NULL)
				cell = ai_rendered_text_new();
			attributes = ai_gui_style_attributes(cell);
			ai_gui_mark_needle(attributes, ai_rendered_text_get_text(cell), self->needle);
			gtk_label_set_text(GTK_LABEL(label), ai_rendered_text_get_text(cell));
			gtk_label_set_attributes(GTK_LABEL(label), attributes);
			gtk_label_set_xalign(GTK_LABEL(label), align == AI_MARKUP_ALIGN_RIGHT ? 1.0f
				: align == AI_MARKUP_ALIGN_CENTER ? 0.5f : 0.0f);
			gtk_label_set_max_width_chars(GTK_LABEL(label), 48);
			gtk_widget_add_css_class(label, "ai-table-cell");
			if (r < headers)
				gtk_widget_add_css_class(label, "ai-table-header");
			if (r + 1 == shown)
				gtk_widget_add_css_class(label, "ai-table-last");

			run.len = ai_rendered_text_get_length(cell);
			run.cuts = g_array_new(FALSE, FALSE, sizeof(TextCut));
			widest = MAX(widest, ai_style_text_width(ai_rendered_text_get_text(cell)));
			run.rendered = g_steal_pointer(&cell);
			runs = g_array_new(FALSE, FALSE, sizeof(TextRun));
			g_array_set_clear_func(runs, text_run_clear);
			g_array_append_val(runs, run);
			g_object_set_data_full(G_OBJECT(label), "ai-runs", runs, (GDestroyNotify)g_array_unref);

			gtk_grid_attach(GTK_GRID(grid), label, (gint)c, (gint)r, 1, 1);
			if (seen < G_N_ELEMENTS(cells))
				cells[seen++] = label;
		}

		/* Narrower than this it scrolls instead of breaking every word. */
		for (i = 0; i < seen; i++)
			gtk_label_set_width_chars(GTK_LABEL(cells[i]), (gint)MIN(widest, 22));
	}
	gtk_overlay_set_child(GTK_OVERLAY(overlay), ai_gui_side_scroller_new(grid));

	g_object_set_data_full(G_OBJECT(overlay), "ai-table", ai_markup_block_ref(table),
	                       (GDestroyNotify)ai_markup_block_unref);
	menu = gtk_menu_button_new();
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(menu), "edit-copy-symbolic");
	gtk_widget_add_css_class(menu, "flat");
	gtk_widget_add_css_class(menu, "ai-small-button");
	gtk_widget_add_css_class(menu, "ai-table-copy");
	gtk_widget_set_tooltip_text(menu, _("Copy this table"));
	gtk_widget_set_halign(menu, GTK_ALIGN_END);
	gtk_widget_set_valign(menu, GTK_ALIGN_START);
	popover = gtk_popover_new();
	box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	for (i = 0; i < 2; i++)
	{
		GtkWidget *button = gtk_button_new_with_label(i == 0 ? _("Copy as TSV") : _("Copy as Markdown"));

		gtk_widget_add_css_class(button, "flat");
		g_signal_connect(button, "clicked", G_CALLBACK(on_table_copy), overlay);
		gtk_box_append(GTK_BOX(box), button);
	}
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(menu), popover);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), menu);
	return overlay;
}

/* ---- a picture ---- */

static void
on_image_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(GtkWidget) button = user_data;
	g_autoptr(AiAttachment) picture = ai_attachment_load_finish(result, NULL);
	g_autoptr(GdkTexture) texture = NULL;

	/* By its bytes, never by its name: see ai_gui_content_sniff_image(). */
	if (picture != NULL && ai_attachment_get_kind(picture) == AI_ATTACHMENT_IMAGE)
		texture = gdk_texture_new_from_bytes(ai_attachment_get_bytes(picture), NULL);
	gtk_widget_set_sensitive(button, TRUE);
	if (texture == NULL)
	{
		gtk_button_set_label(GTK_BUTTON(button), _("This is not a picture that can be shown"));
		return;
	}
	{
		GtkWidget *shown = gtk_picture_new_for_paintable(GDK_PAINTABLE(texture));

		gtk_picture_set_content_fit(GTK_PICTURE(shown), GTK_CONTENT_FIT_SCALE_DOWN);
		gtk_widget_set_size_request(shown, -1, MIN(360, gdk_texture_get_height(texture)));
		gtk_button_set_child(GTK_BUTTON(button), shown);
		gtk_widget_add_css_class(button, "ai-thumbnail-button");
		g_object_set_data(G_OBJECT(button), "ai-shown", GINT_TO_POINTER(1));
	}
}

static void
on_image_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiMarkdown *self = user_data;
	const gchar *path = g_object_get_data(G_OBJECT(button), "ai-path");

	if (g_object_get_data(G_OBJECT(button), "ai-shown") != NULL)
	{
		g_signal_emit(self, signals[SIGNAL_OPEN_FILE], 0, path, 0u);
		return;
	}
	gtk_widget_set_sensitive(GTK_WIDGET(button), FALSE);
	ai_attachment_load_async(path, NULL, on_image_loaded, g_object_ref(button));
}

static void
on_remote_image_clicked(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_link_ask(GTK_WIDGET(button), 24.0, 12.0, user_data);
}

static void
free_target(
	gpointer  data,
	GClosure *closure
){
	g_free(data);
}

/*
 * A picture is fetched from nowhere and read from the disk only after a
 * click: a model that writes ![](https://host/?q=...) must not make this
 * program send anything, and a path it names is not opened unasked.
 */
static GtkWidget *
image_new(
	AiGuiMarkdown *self,
	guint          index
){
	AiMarkupBlock *block = ai_markup_doc_get_block(self->doc, index);
	const gchar *target = ai_markup_block_get_target(block);
	g_autoptr(AiRenderedText) rendered = ai_markup_doc_render_block(self->doc, index, 0);
	GtkWidget *button;
	g_autofree gchar *words = NULL;

	if (ai_gui_content_link_kind(target) == AI_GUI_LINK_FILE)
	{
		g_autofree gchar *path = ai_gui_content_link_path(target);
		g_autofree gchar *name = g_path_get_basename(path);

		words = g_strdup_printf(_("Show the picture %s"), name);
		button = gtk_button_new_with_label(words);
		g_object_set_data_full(G_OBJECT(button), "ai-path",
			g_path_is_absolute(path) || self->directory == NULL ? g_strdup(path)
				: g_build_filename(self->directory, path, NULL), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_image_clicked), self);
	}
	else
	{
		words = g_strdup_printf(_("%s, on the web and not loaded"), ai_rendered_text_get_text(rendered));
		button = gtk_button_new_with_label(words);
		g_signal_connect_data(button, "clicked", G_CALLBACK(on_remote_image_clicked),
		                      g_strdup(target != NULL ? target : ""), free_target, 0);
	}
	gtk_widget_set_tooltip_text(button, target);
	gtk_widget_add_css_class(button, "ai-picture-button");
	gtk_label_set_ellipsize(GTK_LABEL(gtk_button_get_child(GTK_BUTTON(button))), PANGO_ELLIPSIZE_MIDDLE);
	gtk_widget_set_halign(button, GTK_ALIGN_START);
	return button;
}

/* ---- one part ---- */

static PartKind
part_kind(AiMarkupKind kind)
{
	switch (kind)
	{
		case AI_MARKUP_HEADING:   return PART_HEADING;
		case AI_MARKUP_LIST_ITEM: return PART_ITEM;
		case AI_MARKUP_CODE:      return PART_CODE;
		case AI_MARKUP_DIAGRAM:   return PART_DIAGRAM;
		case AI_MARKUP_MATH:      return PART_MATH;
		case AI_MARKUP_TABLE:     return PART_TABLE;
		case AI_MARKUP_IMAGE:     return PART_IMAGE;
		case AI_MARKUP_RULE:      return PART_RULE;
		case AI_MARKUP_PARAGRAPH:
		case AI_MARKUP_FOOTNOTE:
		case AI_MARKUP_META:
		default:                  return PART_TEXT;
	}
}

static void
part_fill(
	AiGuiMarkdown *self,
	Part          *part
){
	AiMarkupBlock *block = ai_markup_doc_get_block(self->doc, part->first);

	switch (part->kind)
	{
		case PART_TEXT:
			label_fill(self, part->inner, part->first, part->count, 0);
			break;
		case PART_HEADING:
		{
			static const gchar *const LEVELS[] = { "ai-h1", "ai-h2", "ai-h3" };
			guint level = CLAMP(ai_markup_block_get_level(block), 1, 3);
			guint i;

			for (i = 0; i < G_N_ELEMENTS(LEVELS); i++)
				gtk_widget_remove_css_class(part->inner, LEVELS[i]);
			gtk_widget_add_css_class(part->inner, LEVELS[level - 1]);
			label_fill(self, part->inner, part->first, 1, 0);
			break;
		}
		case PART_ITEM:
			item_fill(self, part);
			break;
		case PART_CODE:
		case PART_DIAGRAM:
		{
			g_autoptr(AiRenderedText) rendered = self->block != NULL
				? ai_view_text_block_render_part(self->block, self->doc, part->first)
				: ai_markup_doc_render_block(self->doc, part->first, 0);
			g_autofree gchar *code = ai_markup_block_dup_content(block);
			const gchar *language = ai_markup_block_get_language(block);
			GtkWidget *name = g_object_get_data(G_OBJECT(part->inner), "ai-name");

			gtk_label_set_text(GTK_LABEL(name),
				language != NULL && *language != '\0' ? language : _("text"));
			code_card_fill(part->inner, rendered, code, self->needle);
			break;
		}
		case PART_MATH:
		{
			g_autofree gchar *tex = ai_markup_block_dup_content(block);

			label_fill(self, part->inner, part->first, 1, 0);
			gtk_widget_set_tooltip_text(part->inner, tex);
			break;
		}
		case PART_TABLE:
		case PART_IMAGE:
		case PART_RULE:
			break;
	}
}

static Part *
part_new(
	AiGuiMarkdown *self,
	const Part    *wanted
){
	Part *part = g_new0(Part, 1);
	guint i;

	*part = *wanted;
	switch (part->kind)
	{
		case PART_TEXT:
			part->inner = markdown_label_new(self);
			break;
		case PART_HEADING:
			part->inner = markdown_label_new(self);
			gtk_accessible_update_property(GTK_ACCESSIBLE(part->inner),
			                               GTK_ACCESSIBLE_PROPERTY_LEVEL, 2, -1);
			break;
		case PART_ITEM:
			part->inner = item_new(self);
			break;
		case PART_CODE:
			part->inner = ai_gui_code_card_new(NULL, NULL, NULL);
			break;
		case PART_DIAGRAM:
			part->inner = ai_gui_code_card_new(NULL, NULL, NULL);
			gtk_widget_add_css_class(part->inner, "ai-diagram");
			break;
		case PART_MATH:
			part->inner = markdown_label_new(self);
			gtk_widget_add_css_class(part->inner, "ai-math");
			break;
		case PART_TABLE:
			part->inner = table_new(self, part->first);
			break;
		case PART_IMAGE:
			part->inner = image_new(self, part->first);
			break;
		case PART_RULE:
			part->inner = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
			gtk_widget_add_css_class(part->inner, "ai-rule");
			break;
	}
	part_fill(self, part);

	/* A bar for each level of a quotation, down its whole height. */
	part->outer = part->inner;
	for (i = 0; i < MIN(part->depth, 6); i++)
	{
		GtkWidget *quote = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

		gtk_widget_add_css_class(quote, "ai-quote");
		gtk_box_append(GTK_BOX(quote), part->outer);
		part->outer = quote;
	}
	gtk_widget_add_css_class(part->outer, part->kind == PART_ITEM ? "ai-part-item" : "ai-part");
	return part;
}

static void
part_remove(
	AiGuiMarkdown *self,
	guint          index
){
	Part *part = g_ptr_array_index(self->parts, index);

	gtk_box_remove(GTK_BOX(self->box), part->outer);
	g_ptr_array_remove_index(self->parts, index);
}

static void
markdown_rebuild(
	AiGuiMarkdown *self,
	gboolean       afresh
){
	const gchar *source = ai_markup_doc_get_source(self->doc);
	guint n = ai_markup_doc_get_n_blocks(self->doc);
	guint block = 0;
	guint at = 0;

	while (afresh && self->parts->len > 0)
		part_remove(self, self->parts->len - 1);

	while (block < n && (self->all || at < PARTS_MAX))
	{
		AiMarkupBlock *first = ai_markup_doc_get_block(self->doc, block);
		Part wanted = { 0 };
		Part *have = at < self->parts->len ? g_ptr_array_index(self->parts, at) : NULL;
		guint start = 0;
		guint len = 0;
		guint end;

		wanted.kind = part_kind(ai_markup_block_get_kind(first));
		wanted.depth = ai_markup_block_get_quote_depth(first);
		wanted.first = block;
		wanted.count = 1;
		ai_markup_block_get_range(first, &start, &len);
		end = start + len;
		wanted.source = start;

		/* Paragraphs after each other are one label: a selection can go
		 * over all of them. */
		while (wanted.kind == PART_TEXT && block + wanted.count < n && wanted.count < 12)
		{
			AiMarkupBlock *next = ai_markup_doc_get_block(self->doc, block + wanted.count);

			if (part_kind(ai_markup_block_get_kind(next)) != PART_TEXT ||
			    ai_markup_block_get_quote_depth(next) != wanted.depth ||
			    ai_markup_block_get_indent(next) != ai_markup_block_get_indent(first))
				break;
			ai_markup_block_get_range(next, &start, &len);
			end = start + len;
			wanted.count++;
		}
		wanted.key = g_strdup_printf("%d.%u.%u.%d.%.*s", (gint)wanted.kind, wanted.depth,
			ai_markup_block_get_level(first), ai_markup_block_get_complete(first),
			(gint)(end - wanted.source), source + wanted.source);
		block += wanted.count;

		if (have != NULL && strcmp(have->key, wanted.key) == 0)
		{
			/* The same words; the document they point into is new. */
			have->first = wanted.first;
			if (have->source != wanted.source)
			{
				have->source = wanted.source;
				part_fill(self, have);
			}
			g_free(wanted.key);
			at++;
			continue;
		}
		if (have != NULL && have->kind == wanted.kind && have->depth == wanted.depth &&
		    have->kind != PART_TABLE && have->kind != PART_IMAGE)
		{
			g_free(have->key);
			have->key = wanted.key;
			have->first = wanted.first;
			have->count = wanted.count;
			have->source = wanted.source;
			part_fill(self, have);
			at++;
			continue;
		}
		if (have != NULL)
			part_remove(self, at);
		{
			Part *part = part_new(self, &wanted);
			Part *before = at > 0 ? g_ptr_array_index(self->parts, at - 1) : NULL;

			gtk_box_insert_child_after(GTK_BOX(self->box), part->outer,
			                           before != NULL ? before->outer : NULL);
			g_ptr_array_insert(self->parts, (gint)at, part);
		}
		at++;
	}
	while (self->parts->len > at)
		part_remove(self, self->parts->len - 1);

	gtk_widget_set_visible(self->more, block < n);
	if (block < n)
	{
		g_autofree gchar *words = g_strdup_printf(_("Show the rest (%u more parts)"), n - block);

		gtk_button_set_label(GTK_BUTTON(self->more), words);
	}
}

static void
on_more_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiMarkdown *self = user_data;

	self->all = TRUE;
	markdown_rebuild(self, FALSE);
}

void
ai_gui_markdown_set_text(
	AiGuiMarkdown *self,
	const gchar   *text
){
	g_return_if_fail(AI_GUI_IS_MARKDOWN(self));

	if (text == NULL)
		text = "";
	if (self->doc != NULL && strcmp(ai_markup_doc_get_source(self->doc), text) == 0)
		return;
	g_clear_pointer(&self->doc, ai_markup_doc_unref);
	self->doc = ai_markup_doc_new(text);
	if (*text == '\0')
		self->all = FALSE;
	markdown_rebuild(self, FALSE);
}

void
ai_gui_markdown_set_block(
	AiGuiMarkdown   *self,
	AiViewTextBlock *block
){
	guint coloured = 0;
	gboolean other;
	guint i;

	g_return_if_fail(AI_GUI_IS_MARKDOWN(self));
	g_return_if_fail(block == NULL || AI_IS_VIEW_TEXT_BLOCK(block));

	/* One that is complete is asked about once, one that has colours is
	 * drawn with them: only the code again, and nothing that was marked
	 * in the prose is lost. */
	if (block != NULL && ai_view_block_get_complete(AI_VIEW_BLOCK(block)))
		coloured = 1 + ai_view_text_block_get_colours(block);
	other = g_set_object(&self->block, block);
	if ((!other && coloured == self->coloured) || block == NULL || self->doc == NULL)
	{
		self->coloured = coloured;
		return;
	}
	self->coloured = coloured;
	for (i = 0; i < self->parts->len; i++)
	{
		Part *part = g_ptr_array_index(self->parts, i);

		if (part->kind == PART_CODE)
			part_fill(self, part);
	}
}

void
ai_gui_markdown_set_directory(
	AiGuiMarkdown *self,
	const gchar   *directory
){
	g_return_if_fail(AI_GUI_IS_MARKDOWN(self));
	g_set_str(&self->directory, directory);
}

void
ai_gui_markdown_restyle(AiGuiMarkdown *self)
{
	g_return_if_fail(AI_GUI_IS_MARKDOWN(self));

	if (self->doc != NULL)
		markdown_rebuild(self, TRUE);
}

void
ai_gui_markdown_set_needle(
	AiGuiMarkdown *self,
	const gchar   *needle
){
	g_return_if_fail(AI_GUI_IS_MARKDOWN(self));

	if (needle != NULL && *needle == '\0')
		needle = NULL;
	if (g_set_str(&self->needle, needle) && self->doc != NULL)
		markdown_rebuild(self, TRUE);
}

/* ================================================================
 * What is selected
 * ================================================================ */

static GtkWidget *
find_selected(GtkWidget *widget)
{
	GtkWidget *child;

	if (GTK_IS_LABEL(widget) && gtk_label_get_selectable(GTK_LABEL(widget)) &&
	    gtk_label_get_selection_bounds(GTK_LABEL(widget), NULL, NULL))
		return widget;
	for (child = gtk_widget_get_first_child(widget); child != NULL;
	     child = gtk_widget_get_next_sibling(child))
	{
		GtkWidget *found = find_selected(child);

		if (found != NULL)
			return found;
	}
	return NULL;
}

/* The label with a selection, and its bounds in bytes. */
static GtkWidget *
markdown_selection(
	AiGuiMarkdown *self,
	guint         *out_start,
	guint         *out_end
){
	GtkWidget *label = find_selected(self->box);
	const gchar *text;
	gint start = 0;
	gint end = 0;

	if (label == NULL || !gtk_label_get_selection_bounds(GTK_LABEL(label), &start, &end))
		return NULL;
	text = gtk_label_get_text(GTK_LABEL(label));
	*out_start = (guint)(g_utf8_offset_to_pointer(text, start) - text);
	*out_end = (guint)(g_utf8_offset_to_pointer(text, end) - text);
	return label;
}

gchar *
ai_gui_markdown_dup_selected_text(AiGuiMarkdown *self)
{
	guint start = 0;
	guint end = 0;
	GtkWidget *label;

	g_return_val_if_fail(AI_GUI_IS_MARKDOWN(self), NULL);
	label = markdown_selection(self, &start, &end);
	return label != NULL
		? g_strndup(gtk_label_get_text(GTK_LABEL(label)) + start, end - start) : NULL;
}

gboolean
ai_gui_markdown_get_selection(
	AiGuiMarkdown *self,
	guint         *out_start,
	guint         *out_len
){
	GtkWidget *label;
	GArray *runs;
	guint start = 0;
	guint end = 0;
	guint from = G_MAXUINT;
	guint to = 0;
	guint i;

	g_return_val_if_fail(AI_GUI_IS_MARKDOWN(self), FALSE);

	label = markdown_selection(self, &start, &end);
	if (label == NULL)
		return FALSE;
	runs = g_object_get_data(G_OBJECT(label), "ai-runs");
	for (i = 0; runs != NULL && i < runs->len; i++)
	{
		const TextRun *run = &g_array_index(runs, TextRun, i);
		guint a = MAX(start, run->start);
		guint b = MIN(end, run->start + run->len);
		guint source = 0;
		guint len = 0;

		if (a >= b)
			continue;
		a = text_run_to_rendered(run, a - run->start);
		b = text_run_to_rendered(run, b - run->start - 1) + 1;
		if (!ai_rendered_text_get_source_range(run->rendered, a, b - a, &source, &len))
			continue;
		from = MIN(from, source);
		to = MAX(to, source + len);
	}

	/* Code has no map of its own: the whole block is what is quoted. */
	if (from >= to)
	{
		for (i = 0; i < self->parts->len; i++)
		{
			Part *part = g_ptr_array_index(self->parts, i);

			if (!gtk_widget_is_ancestor(label, part->outer) && label != part->outer)
				continue;
			ai_markup_block_get_range(ai_markup_doc_get_block(self->doc, part->first), &from, &to);
			to += from;
			break;
		}
	}
	if (from >= to)
		return FALSE;
	*out_start = from;
	*out_len = to - from;
	return TRUE;
}

/* ================================================================
 * GObject
 * ================================================================ */

static void
ai_gui_markdown_dispose(GObject *object)
{
	AiGuiMarkdown *self = AI_GUI_MARKDOWN(object);

	g_clear_pointer(&self->box, gtk_widget_unparent);
	g_clear_pointer(&self->parts, g_ptr_array_unref);
	g_clear_pointer(&self->doc, ai_markup_doc_unref);
	g_clear_object(&self->block);
	g_clear_pointer(&self->directory, g_free);
	g_clear_pointer(&self->needle, g_free);
	G_OBJECT_CLASS(ai_gui_markdown_parent_class)->dispose(object);
}

static void
ai_gui_markdown_class_init(AiGuiMarkdownClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_markdown_dispose;
	gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(widget_class, "aimarkdown");

	signals[SIGNAL_OPEN_FILE] = g_signal_new("open-file", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_UINT);
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_SELECTION_CHANGED] = g_signal_new("selection-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_markdown_init(AiGuiMarkdown *self)
{
	self->parts = g_ptr_array_new_with_free_func(part_free);
	self->box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_set_parent(self->box, GTK_WIDGET(self));
	self->more = gtk_button_new_with_label("");
	gtk_widget_add_css_class(self->more, "flat");
	gtk_widget_set_visible(self->more, FALSE);
	g_signal_connect(self->more, "clicked", G_CALLBACK(on_more_clicked), self);
	gtk_box_append(GTK_BOX(self->box), self->more);
}

GtkWidget *
ai_gui_markdown_new(void)
{
	return g_object_new(AI_GUI_TYPE_MARKDOWN, NULL);
}
