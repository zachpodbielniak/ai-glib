/*
 * ai-gui-block-row.c - One transcript block, as a widget
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A column in the middle of the pane: a divider where a day begins, the
 * block as its kind is drawn, what was attached to it, and after the last
 * block of a turn how long that took.  The child for a kind is made the
 * first time a row shows that kind and kept: rows are recycled, and
 * making a text view anew on every step of a scroll is what makes one
 * stutter.
 */

#include <string.h>

#include "ai-gui-block-row.h"
#include "ai-gui-content.h"
#include "ai-gui-draft.h"
#include "ai-gui-i18n.h"
#include "ai-gui-markdown.h"
#include "ai-gui-preview.h"
#include "ai-gui-style.h"
#include "ai-gui-toolcard.h"

#define TURN_LINES_MAX (24)

typedef enum
{
	FACE_NONE,
	FACE_TURN,          /* what you said: a bubble on the right */
	FACE_PROSE,         /* an answer */
	FACE_THINKING,
	FACE_TOOLS,
	FACE_NOTE,          /* a short note in the middle */
	FACE_DIVIDER,       /* a note with lines: the history changed here */
	FACE_USAGE,         /* drawn in the turn's last line */
	FACE_ERROR,
	FACE_CARD,          /* a checklist, the agents */
	FACE_PLAN
} RowFace;

struct _AiGuiBlockRow
{
	GtkWidget parent_instance;

	GtkWidget *clamp;
	GtkWidget *column;
	GtkWidget *divider;
	GtkWidget *divider_label;
	GtkWidget *content;
	GtkWidget *attachments;
	GtkWidget *footer;

	/* One of each, when first needed. */
	GtkWidget *bubble;
	GtkWidget *bubble_label;
	GtkWidget *bubble_more;
	GtkWidget *prose;
	GtkWidget *thinking;
	GtkWidget *thinking_head;
	GtkWidget *thinking_label;
	GtkWidget *thinking_tail;
	GtkWidget *thinking_icon;
	GtkWidget *thinking_spinner;
	GtkWidget *thinking_body;
	GtkWidget *tools;
	GtkWidget *note;
	GtkWidget *undo;
	GtkWidget *error;
	GtkWidget *error_label;
	GtkWidget *error_bar;
	GtkWidget *card;
	GtkWidget *card_title;
	GtkWidget *card_state;
	GtkWidget *card_label;
	GtkWidget *card_prose;

	AiViewBlock *block;
	gchar       *directory;
	gchar       *footer_text;
	gchar       *needle;
	GList       *shown_images;     /* compared only */
	gulong       changed_id;
	guint        tick_id;
	gboolean     bubble_whole;
};

G_DEFINE_FINAL_TYPE(AiGuiBlockRow, ai_gui_block_row, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_OPEN_FILE,
	SIGNAL_NOTICE,
	SIGNAL_ACTION,
	SIGNAL_SELECTION_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ================================================================
 * Which face a block has
 * ================================================================ */

/* Notes that say the history is not what it was: a line across.  Only how
 * it is drawn hangs on this, never what it means. */
static const gchar *const DIVIDER_NOTES[] = {
	"Conversation compacted", "Compacted", "Switched ", "Rewound", "Checkpoint", "Restored", "Cleared", "Forked", NULL
};

static RowFace
block_face(AiViewBlock *block)
{
	switch (ai_view_block_get_kind(block))
	{
		case AI_VIEW_BLOCK_TURN:     return FACE_TURN;
		case AI_VIEW_BLOCK_TEXT:     return FACE_PROSE;
		case AI_VIEW_BLOCK_THINKING: return FACE_THINKING;
		case AI_VIEW_BLOCK_TOOL:     return FACE_TOOLS;
		case AI_VIEW_BLOCK_PLAN:     return FACE_PLAN;
		case AI_VIEW_BLOCK_STATUS:
		{
			AiViewStatusBlock *status = AI_VIEW_STATUS_BLOCK(block);
			const gchar *text = ai_view_status_block_get_text(status);
			guint i;

			if (ai_view_status_block_get_status_kind(status) == AI_VIEW_STATUS_ERROR)
				return FACE_ERROR;
			if (ai_view_status_block_get_status_kind(status) == AI_VIEW_STATUS_USAGE)
				return FACE_USAGE;
			if (text == NULL || strchr(text, '\n') != NULL || strlen(text) > 120)
				return FACE_CARD;
			for (i = 0; DIVIDER_NOTES[i] != NULL; i++)
				if (g_str_has_prefix(text, DIVIDER_NOTES[i]))
					return FACE_DIVIDER;
			return FACE_NOTE;
		}
		case AI_VIEW_BLOCK_TODO:
		case AI_VIEW_BLOCK_AGENT:
		default:
			/* A kind this does not know is drawn, not left out. */
			return FACE_CARD;
	}
}

/* ================================================================
 * Passing on what happens inside
 * ================================================================ */

static void
on_open_file(
	GtkWidget   *child,
	const gchar *path,
	guint        line,
	gpointer     user_data
){
	g_signal_emit(user_data, signals[SIGNAL_OPEN_FILE], 0, path, line);
}

static void
on_notice(
	GtkWidget   *child,
	const gchar *text,
	gpointer     user_data
){
	g_signal_emit(user_data, signals[SIGNAL_NOTICE], 0, text);
}

static void
on_selection_changed(
	GtkWidget *child,
	gpointer   user_data
){
	g_signal_emit(user_data, signals[SIGNAL_SELECTION_CHANGED], 0);
}

static void
on_stop(
	GtkWidget *child,
	gpointer   user_data
){
	g_signal_emit(user_data, signals[SIGNAL_ACTION], 0, "stop");
}

static void
on_action_clicked(
	GtkButton *button,
	gpointer   user_data
){
	g_signal_emit(user_data, signals[SIGNAL_ACTION], 0, g_object_get_data(G_OBJECT(button), "ai-action"));
}

static GtkWidget *
action_button(
	AiGuiBlockRow *self,
	const gchar   *words,
	const gchar   *action
){
	GtkWidget *button = gtk_button_new_with_label(words);

	gtk_widget_add_css_class(button, "ai-row-button");
	g_object_set_data_full(G_OBJECT(button), "ai-action", g_strdup(action), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_action_clicked), self);
	return button;
}

static GtkWidget *
prose_new(AiGuiBlockRow *self)
{
	GtkWidget *prose = ai_gui_markdown_new();

	g_signal_connect(prose, "open-file", G_CALLBACK(on_open_file), self);
	g_signal_connect(prose, "notice", G_CALLBACK(on_notice), self);
	g_signal_connect(prose, "selection-changed", G_CALLBACK(on_selection_changed), self);
	return prose;
}

static void
prose_fill(
	AiGuiBlockRow *self,
	GtkWidget     *prose,
	const gchar   *text
){
	ai_gui_markdown_set_directory(AI_GUI_MARKDOWN(prose), self->directory);
	ai_gui_markdown_set_needle(AI_GUI_MARKDOWN(prose), self->needle);
	ai_gui_markdown_set_text(AI_GUI_MARKDOWN(prose), text);
}

/* ================================================================
 * The faces
 * ================================================================ */

static void
on_bubble_more(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiBlockRow *self = user_data;

	self->bubble_whole = !self->bubble_whole;
	ai_gui_block_row_refresh(self);
}

static void
turn_fill(AiGuiBlockRow *self)
{
	const gchar *text = ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(self->block));
	g_autoptr(AiRenderedText) rendered = NULL;
	g_autoptr(PangoAttrList) attributes = NULL;
	gint chars;

	if (self->bubble == NULL)
	{
		self->bubble = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		gtk_widget_add_css_class(self->bubble, "ai-bubble");
		gtk_widget_set_halign(self->bubble, GTK_ALIGN_END);
		gtk_widget_set_margin_start(self->bubble, 48);
		self->bubble_label = ai_gui_text_label_new(FALSE);
		gtk_box_append(GTK_BOX(self->bubble), self->bubble_label);
		self->bubble_more = gtk_button_new_with_label(_("Show all of it"));
		gtk_widget_add_css_class(self->bubble_more, "flat");
		gtk_widget_add_css_class(self->bubble_more, "ai-more");
		gtk_widget_set_halign(self->bubble_more, GTK_ALIGN_START);
		g_signal_connect(self->bubble_more, "clicked", G_CALLBACK(on_bubble_more), self);
		gtk_box_append(GTK_BOX(self->bubble), self->bubble_more);
		gtk_box_append(GTK_BOX(self->content), self->bubble);
	}
	if (text == NULL)
		text = "";
	rendered = ai_gui_draft_highlight(text);
	attributes = ai_gui_style_attributes(rendered);
	ai_gui_mark_needle(attributes, text, self->needle);
	{
		g_autofree gchar *folded = ai_gui_fold(text);
		g_autoptr(GArray) folds = ai_gui_folds(text);
		guint i;

		for (i = folds != NULL ? folds->len : 0; i > 0; i--)
			pango_attr_list_update(attributes, (gint)g_array_index(folds, guint, i - 1), 0, 1);
		gtk_label_set_text(GTK_LABEL(self->bubble_label), folded);
	}
	gtk_label_set_attributes(GTK_LABEL(self->bubble_label), attributes);

	/* A paste of a thousand lines is there, and is not in the way. */
	chars = 0;
	{
		const gchar *p;

		for (p = text; *p != '\0' && chars <= TURN_LINES_MAX; p++)
			chars += *p == '\n';
	}
	if (chars > TURN_LINES_MAX || strlen(text) > 4000)
	{
		gtk_widget_set_visible(self->bubble_more, TRUE);
		gtk_button_set_label(GTK_BUTTON(self->bubble_more), self->bubble_whole ? _("Show less") : _("Show all of it"));
		gtk_label_set_lines(GTK_LABEL(self->bubble_label), self->bubble_whole ? -1 : TURN_LINES_MAX);
		gtk_label_set_ellipsize(GTK_LABEL(self->bubble_label),
			self->bubble_whole ? PANGO_ELLIPSIZE_NONE : PANGO_ELLIPSIZE_END);
	}
	else
	{
		gtk_widget_set_visible(self->bubble_more, FALSE);
		gtk_label_set_lines(GTK_LABEL(self->bubble_label), -1);
		gtk_label_set_ellipsize(GTK_LABEL(self->bubble_label), PANGO_ELLIPSIZE_NONE);
	}
	gtk_widget_set_visible(self->bubble, TRUE);
}

static void
on_thinking_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiBlockRow *self = user_data;

	if (self->block != NULL)
		ai_view_block_set_expanded(self->block, !ai_view_block_get_expanded(self->block));
}

static void
thinking_fill(AiGuiBlockRow *self)
{
	const gchar *text = ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(self->block));
	gboolean open = ai_view_block_get_expanded(self->block);
	gboolean done = ai_view_block_get_complete(self->block);
	gint64 from = ai_view_block_get_created_at(self->block);
	gint64 to = ai_view_block_get_finished_at(self->block);
	g_autofree gchar *words = NULL;
	g_autofree gchar *tail = NULL;

	if (self->thinking == NULL)
	{
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

		self->thinking = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		gtk_widget_add_css_class(self->thinking, "ai-thinking");
		self->thinking_head = gtk_button_new();
		gtk_widget_add_css_class(self->thinking_head, "flat");
		gtk_widget_add_css_class(self->thinking_head, "ai-tool-header");
		gtk_widget_set_halign(self->thinking_head, GTK_ALIGN_START);
		self->thinking_spinner = gtk_spinner_new();
		gtk_box_append(GTK_BOX(line), self->thinking_spinner);
		self->thinking_label = gtk_label_new(NULL);
		gtk_box_append(GTK_BOX(line), self->thinking_label);
		self->thinking_tail = gtk_label_new(NULL);
		gtk_label_set_ellipsize(GTK_LABEL(self->thinking_tail), PANGO_ELLIPSIZE_START);
		gtk_label_set_xalign(GTK_LABEL(self->thinking_tail), 0.0f);
		gtk_widget_add_css_class(self->thinking_tail, "ai-dim");
		gtk_box_append(GTK_BOX(line), self->thinking_tail);
		self->thinking_icon = gtk_image_new();
		gtk_box_append(GTK_BOX(line), self->thinking_icon);
		gtk_button_set_child(GTK_BUTTON(self->thinking_head), line);
		g_signal_connect(self->thinking_head, "clicked", G_CALLBACK(on_thinking_clicked), self);
		gtk_box_append(GTK_BOX(self->thinking), self->thinking_head);
		self->thinking_body = prose_new(self);
		gtk_widget_add_css_class(self->thinking_body, "ai-thinking-body");
		gtk_box_append(GTK_BOX(self->thinking), self->thinking_body);
		gtk_box_append(GTK_BOX(self->content), self->thinking);
	}
	if (!done)
	{
		words = g_strdup(_("Thinking"));
	}
	else if (from > 0 && to - from >= G_USEC_PER_SEC)
	{
		g_autofree gchar *took = ai_view_format_duration(to - from);

		words = g_strdup_printf(_("Thought for %s"), took);
	}
	else
	{
		words = g_strdup(_("Thought"));
	}
	gtk_label_set_text(GTK_LABEL(self->thinking_label), words);
	gtk_widget_set_visible(self->thinking_spinner, !done);
	gtk_spinner_set_spinning(GTK_SPINNER(self->thinking_spinner), !done);

	/* While it thinks, the end of the thought; afterwards just the fact. */
	if (!done && !open && text != NULL)
	{
		const gchar *end = text + strlen(text);
		const gchar *start = end;
		guint n = 0;

		while (start > text && n++ < 120)
			start = g_utf8_find_prev_char(text, start);
		tail = g_strndup(start != NULL ? start : text, (gsize)(end - (start != NULL ? start : text)));
		g_strdelimit(tail, "\r\n\t", ' ');
	}
	gtk_label_set_text(GTK_LABEL(self->thinking_tail), tail != NULL ? tail : "");
	gtk_widget_set_visible(self->thinking_tail, tail != NULL);
	gtk_image_set_from_icon_name(GTK_IMAGE(self->thinking_icon), open ? "pan-down-symbolic" : "pan-end-symbolic");
	gtk_accessible_update_state(GTK_ACCESSIBLE(self->thinking_head), GTK_ACCESSIBLE_STATE_EXPANDED, open, -1);
	prose_fill(self, self->thinking_body, open ? text : "");
	gtk_widget_set_visible(self->thinking_body, open);
	gtk_widget_set_visible(self->thinking, TRUE);
}

static void
tools_fill(AiGuiBlockRow *self)
{
	if (self->tools == NULL)
	{
		self->tools = ai_gui_toolcard_new();
		g_signal_connect(self->tools, "open-file", G_CALLBACK(on_open_file), self);
		g_signal_connect(self->tools, "stop", G_CALLBACK(on_stop), self);
		gtk_box_append(GTK_BOX(self->content), self->tools);
	}
	ai_gui_toolcard_set_block(AI_GUI_TOOLCARD(self->tools), AI_VIEW_TOOL_BLOCK(self->block));
	gtk_widget_set_visible(self->tools, TRUE);
}

static void
note_fill(
	AiGuiBlockRow *self,
	const gchar   *text
){
	if (self->note == NULL)
	{
		self->note = ai_gui_text_label_new(FALSE);
		gtk_widget_add_css_class(self->note, "ai-note");
		gtk_label_set_justify(GTK_LABEL(self->note), GTK_JUSTIFY_CENTER);
		gtk_label_set_xalign(GTK_LABEL(self->note), 0.5f);
		gtk_box_append(GTK_BOX(self->content), self->note);
	}
	gtk_label_set_text(GTK_LABEL(self->note), text);
	gtk_widget_set_visible(self->note, TRUE);
}

static void
error_fill(AiGuiBlockRow *self)
{
	const gchar *text = ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(self->block));
	AiGuiErrorKind kind = ai_gui_content_error_kind(text);
	GtkWidget *child;

	if (kind == AI_GUI_ERROR_CANCELLED)
	{
		/* Somebody stopped it.  That is not an error to them. */
		note_fill(self, text);
		return;
	}
	if (self->error == NULL)
	{
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
		GtkWidget *icon = gtk_image_new_from_icon_name("dialog-error-symbolic");

		self->error = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
		gtk_widget_add_css_class(self->error, "ai-error-card");
		gtk_widget_add_css_class(icon, "ai-call-failed");
		gtk_widget_set_valign(icon, GTK_ALIGN_START);
		gtk_box_append(GTK_BOX(line), icon);
		self->error_label = ai_gui_text_label_new(FALSE);
		gtk_widget_set_hexpand(self->error_label, TRUE);
		gtk_box_append(GTK_BOX(line), self->error_label);
		gtk_box_append(GTK_BOX(self->error), line);
		self->error_bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		gtk_box_append(GTK_BOX(self->error), self->error_bar);
		gtk_box_append(GTK_BOX(self->content), self->error);
	}
	{
		g_autofree gchar *folded = ai_gui_fold(text != NULL && *text != '\0' ? text : _("Something went wrong"));

		gtk_label_set_text(GTK_LABEL(self->error_label), folded);
	}
	while ((child = gtk_widget_get_first_child(self->error_bar)) != NULL)
		gtk_box_remove(GTK_BOX(self->error_bar), child);

	/* The thing that helps first; trying again always. */
	switch (kind)
	{
		case AI_GUI_ERROR_LIMIT:
			gtk_box_append(GTK_BOX(self->error_bar),
				action_button(self, _("Continue when it resets"), "resume-at-reset"));
			gtk_box_append(GTK_BOX(self->error_bar),
				action_button(self, _("Use another provider"), "switch-provider"));
			break;
		case AI_GUI_ERROR_SIGN_IN:
			gtk_box_append(GTK_BOX(self->error_bar),
				action_button(self, _("How to sign in"), "sign-in"));
			gtk_box_append(GTK_BOX(self->error_bar),
				action_button(self, _("Use another provider"), "switch-provider"));
			break;
		case AI_GUI_ERROR_CONTEXT:
			gtk_box_append(GTK_BOX(self->error_bar),
				action_button(self, _("Make room"), "compact"));
			break;
		case AI_GUI_ERROR_OTHER:
		case AI_GUI_ERROR_CANCELLED:
		default:
			break;
	}
	gtk_box_append(GTK_BOX(self->error_bar), action_button(self, _("Try again"), "retry"));
	gtk_widget_set_visible(self->error, TRUE);
}

static void
card_fill(
	AiGuiBlockRow *self,
	const gchar   *title,
	const gchar   *state,
	const gchar   *markdown
){
	if (self->card == NULL)
	{
		GtkWidget *head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);

		self->card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
		gtk_widget_add_css_class(self->card, "ai-card");
		self->card_title = gtk_label_new(NULL);
		gtk_widget_add_css_class(self->card_title, "ai-card-title");
		gtk_label_set_xalign(GTK_LABEL(self->card_title), 0.0f);
		gtk_widget_set_hexpand(self->card_title, TRUE);
		gtk_box_append(GTK_BOX(head), self->card_title);
		self->card_state = gtk_label_new(NULL);
		gtk_widget_add_css_class(self->card_state, "ai-caption");
		gtk_box_append(GTK_BOX(head), self->card_state);
		gtk_box_append(GTK_BOX(self->card), head);
		self->card_label = ai_gui_text_label_new(FALSE);
		gtk_box_append(GTK_BOX(self->card), self->card_label);
		self->card_prose = prose_new(self);
		gtk_box_append(GTK_BOX(self->card), self->card_prose);
		gtk_box_append(GTK_BOX(self->content), self->card);
	}
	gtk_label_set_text(GTK_LABEL(self->card_title), title != NULL ? title : "");
	gtk_label_set_text(GTK_LABEL(self->card_state), state != NULL ? state : "");
	gtk_widget_set_visible(gtk_widget_get_parent(self->card_title), title != NULL);
	gtk_widget_set_visible(self->card_prose, markdown != NULL);
	gtk_widget_set_visible(self->card_label, markdown == NULL);
	prose_fill(self, self->card_prose, markdown);
	if (markdown == NULL)
	{
		/* Lines the library has laid out: shown as it says. */
		g_autoptr(AiRenderedText) rendered = ai_view_block_render_expanded(self->block, 0);
		g_autoptr(PangoAttrList) attributes = ai_gui_style_attributes(rendered);

		ai_gui_mark_needle(attributes, ai_rendered_text_get_text(rendered), self->needle);
		gtk_label_set_text(GTK_LABEL(self->card_label), ai_rendered_text_get_text(rendered));
		gtk_label_set_attributes(GTK_LABEL(self->card_label), attributes);
	}
	gtk_widget_set_visible(self->card, TRUE);
}

static void
plan_fill(AiGuiBlockRow *self)
{
	AiViewPlanBlock *view = AI_VIEW_PLAN_BLOCK(self->block);
	AiPlan *plan = ai_view_plan_block_get_plan(view);
	g_autofree gchar *markdown = ai_plan_to_markdown(plan);
	const gchar *state = NULL;

	if (ai_plan_get_proposal(plan))
	{
		switch (ai_view_plan_block_get_state(view))
		{
			case AI_VIEW_PLAN_ACCEPTED: state = _("Accepted"); break;
			case AI_VIEW_PLAN_DECLINED: state = _("Sent back"); break;
			case AI_VIEW_PLAN_OPEN:
			default:                    state = _("Waiting for you"); break;
		}
	}
	card_fill(self, _("Plan"), state, markdown);
	gtk_widget_add_css_class(self->card, "ai-plan-card");
}

/* ================================================================
 * What was attached
 * ================================================================ */

static void
on_thumbnail_clicked(
	GtkButton *button,
	gpointer   user_data
){
	ai_gui_preview_present_image(GTK_WIDGET(button), g_object_get_data(G_OBJECT(button), "ai-image"),
		g_object_get_data(G_OBJECT(button), "ai-name"));
}

static void
on_document_clicked(
	GtkButton *button,
	gpointer   user_data
){
	AiDocumentContent *document = g_object_get_data(G_OBJECT(button), "ai-document");
	g_autofree gchar *text = ai_document_content_dup_text(document);

	ai_gui_preview_present_text(GTK_WIDGET(button), ai_document_content_get_name(document),
		text != NULL ? text : _("This file has no text to show."));
}

static GtkWidget *
document_chip(AiDocumentContent *document)
{
	GtkWidget *button = gtk_button_new();
	GtkWidget *content = adw_button_content_new();
	const gchar *name = ai_document_content_get_name(document);

	adw_button_content_set_icon_name(ADW_BUTTON_CONTENT(content), "text-x-generic-symbolic");
	adw_button_content_set_label(ADW_BUTTON_CONTENT(content), name != NULL ? name : _("document"));
	gtk_button_set_child(GTK_BUTTON(button), content);
	gtk_widget_add_css_class(button, "ai-picture-button");
	gtk_widget_set_valign(button, GTK_ALIGN_END);
	g_object_set_data_full(G_OBJECT(button), "ai-document", g_object_ref(document), g_object_unref);
	g_signal_connect(button, "clicked", G_CALLBACK(on_document_clicked), NULL);
	return button;
}

static void
attachments_fill(AiGuiBlockRow *self)
{
	GList *images = ai_gui_content_get_images(G_OBJECT(self->block));
	GtkWidget *child;
	guint index = 1;

	gtk_widget_set_visible(self->attachments, images != NULL);
	if (images == self->shown_images)
		return;
	self->shown_images = images;
	while ((child = gtk_widget_get_first_child(self->attachments)) != NULL)
		gtk_box_remove(GTK_BOX(self->attachments), child);
	for (; images != NULL; images = images->next, index++)
	{
		GtkWidget *thumbnail = NULL;
		GtkWidget *button;

		if (AI_IS_DOCUMENT_CONTENT(images->data))
			gtk_box_append(GTK_BOX(self->attachments), document_chip(images->data));
		else if (AI_IS_IMAGE_CONTENT(images->data))
			thumbnail = ai_gui_preview_thumbnail(images->data, 120);
		if (thumbnail == NULL)
			continue;
		button = gtk_button_new();
		gtk_button_set_child(GTK_BUTTON(button), thumbnail);
		gtk_widget_add_css_class(button, "flat");
		gtk_widget_add_css_class(button, "ai-thumbnail-button");
		gtk_widget_set_tooltip_text(button, _("Look at this picture"));
		g_object_set_data_full(G_OBJECT(button), "ai-image", g_object_ref(images->data), g_object_unref);
		g_object_set_data_full(G_OBJECT(button), "ai-name", g_strdup_printf("attachment-%u.png", index), g_free);
		g_signal_connect(button, "clicked", G_CALLBACK(on_thumbnail_clicked), NULL);
		gtk_box_append(GTK_BOX(self->attachments), button);
	}
}

/* ================================================================
 * Drawing it again
 * ================================================================ */

static void
footer_sync(AiGuiBlockRow *self)
{
	g_autofree gchar *words = NULL;
	const gchar *usage = NULL;

	if (self->block != NULL && block_face(self->block) == FACE_USAGE)
		usage = ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(self->block));
	if (usage != NULL && self->footer_text != NULL)
		words = g_strdup_printf("%s \xc2\xb7 %s", self->footer_text, usage);
	else
		words = g_strdup(usage != NULL ? usage : self->footer_text);
	gtk_label_set_text(GTK_LABEL(self->footer), words != NULL ? words : "");
	gtk_label_set_xalign(GTK_LABEL(self->footer),
		self->block != NULL && AI_IS_VIEW_TURN_BLOCK(self->block) ? 1.0f : 0.0f);
	gtk_widget_set_visible(self->footer, words != NULL);
}

void
ai_gui_block_row_refresh(AiGuiBlockRow *self)
{
	GtkWidget *child;
	RowFace face = FACE_NONE;

	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (self->tick_id != 0)
	{
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->tick_id);
		self->tick_id = 0;
	}
	if (self->block != NULL)
		face = block_face(self->block);
	for (child = gtk_widget_get_first_child(self->content); child != NULL; child = gtk_widget_get_next_sibling(child))
		gtk_widget_set_visible(child, FALSE);
	if (self->card != NULL)
		gtk_widget_remove_css_class(self->card, "ai-plan-card");
	gtk_widget_remove_css_class(self->column, "ai-row-turn");
	footer_sync(self);
	if (self->block == NULL)
	{
		gtk_widget_set_visible(self->attachments, FALSE);
		return;
	}
	switch (face)
	{
		case FACE_TURN:
			gtk_widget_add_css_class(self->column, "ai-row-turn");
			turn_fill(self);
			break;
		case FACE_PROSE:
			if (self->prose == NULL)
			{
				self->prose = prose_new(self);
				gtk_box_append(GTK_BOX(self->content), self->prose);
			}
			prose_fill(self, self->prose, ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(self->block)));
			ai_gui_markdown_set_block(AI_GUI_MARKDOWN(self->prose), AI_VIEW_TEXT_BLOCK(self->block));
			gtk_widget_set_visible(self->prose, TRUE);
			break;
		case FACE_THINKING:
			thinking_fill(self);
			break;
		case FACE_TOOLS:
			tools_fill(self);
			break;
		case FACE_NOTE:
		case FACE_DIVIDER:
			note_fill(self, ai_view_status_block_get_text(AI_VIEW_STATUS_BLOCK(self->block)));
			break;
		case FACE_ERROR:
			error_fill(self);
			break;
		case FACE_PLAN:
			plan_fill(self);
			break;
		case FACE_CARD:
			card_fill(self, AI_IS_VIEW_TODO_BLOCK(self->block) ? _("To do")
				: AI_IS_VIEW_AGENT_BLOCK(self->block) ? _("Agents") : NULL, NULL, NULL);
			break;
		case FACE_USAGE:
		case FACE_NONE:
		default:
			break;
	}
	if (self->note != NULL)
	{
		if (face == FACE_DIVIDER)
			gtk_widget_add_css_class(self->note, "ai-note-divider");
		else
			gtk_widget_remove_css_class(self->note, "ai-note-divider");
	}
	attachments_fill(self);
}

static gboolean
on_tick(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiBlockRow *self = AI_GUI_BLOCK_ROW(widget);

	self->tick_id = 0;
	ai_gui_block_row_refresh(self);
	return G_SOURCE_REMOVE;
}

/* Once a frame, however many deltas came in it. */
static void
on_block_changed(
	AiViewBlock *block,
	gpointer     user_data
){
	AiGuiBlockRow *self = user_data;

	if (self->tick_id == 0)
		self->tick_id = gtk_widget_add_tick_callback(GTK_WIDGET(self), on_tick, NULL, NULL);
}

void
ai_gui_block_row_set_block(
	AiGuiBlockRow *self,
	AiViewBlock   *block
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (self->block == block)
		return;
	if (self->block != NULL)
		g_clear_signal_handler(&self->changed_id, self->block);
	g_clear_object(&self->block);
	self->bubble_whole = FALSE;
	/* The last one to hold an answer ends a server that works on it. */
	if (self->prose != NULL)
		ai_gui_markdown_set_block(AI_GUI_MARKDOWN(self->prose), NULL);
	if (block == NULL)
	{
		/* Let go of it, and keep the widgets as they are: the next block
		 * comes before this is drawn. */
		if (self->tick_id != 0)
			gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->tick_id);
		self->tick_id = 0;
		return;
	}
	self->block = g_object_ref(block);
	self->changed_id = g_signal_connect(block, "changed", G_CALLBACK(on_block_changed), self);
	ai_gui_block_row_refresh(self);
}

AiViewBlock *
ai_gui_block_row_get_block(AiGuiBlockRow *self)
{
	g_return_val_if_fail(AI_GUI_IS_BLOCK_ROW(self), NULL);
	return self->block;
}

void
ai_gui_block_row_restyle(AiGuiBlockRow *self)
{
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (self->prose != NULL)
		ai_gui_markdown_restyle(AI_GUI_MARKDOWN(self->prose));
	if (self->thinking_body != NULL)
		ai_gui_markdown_restyle(AI_GUI_MARKDOWN(self->thinking_body));
	if (self->card_prose != NULL)
		ai_gui_markdown_restyle(AI_GUI_MARKDOWN(self->card_prose));
	if (self->tools != NULL)
		ai_gui_toolcard_restyle(AI_GUI_TOOLCARD(self->tools));
	ai_gui_block_row_refresh(self);
}

void
ai_gui_block_row_set_directory(
	AiGuiBlockRow *self,
	const gchar   *directory
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));
	g_set_str(&self->directory, directory);
}

void
ai_gui_block_row_set_context(
	AiGuiBlockRow *self,
	const gchar   *divider,
	const gchar   *footer
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	gtk_widget_set_visible(self->divider, divider != NULL);
	if (divider != NULL)
		gtk_label_set_text(GTK_LABEL(self->divider_label), divider);
	if (g_set_str(&self->footer_text, footer))
		footer_sync(self);
}

void
ai_gui_block_row_set_undo(
	AiGuiBlockRow *self,
	gboolean       undo
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (undo && self->undo == NULL)
	{
		self->undo = action_button(self, _("Undo"), "compact undo");
		gtk_widget_set_halign(self->undo, GTK_ALIGN_CENTER);
		gtk_box_append(GTK_BOX(self->column), self->undo);
	}
	if (self->undo != NULL)
		gtk_widget_set_visible(self->undo, undo);
}

void
ai_gui_block_row_set_cursor(
	AiGuiBlockRow *self,
	gboolean       cursor
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (cursor)
		gtk_widget_add_css_class(self->content, "ai-row-cursor");
	else
		gtk_widget_remove_css_class(self->content, "ai-row-cursor");
	gtk_accessible_update_state(GTK_ACCESSIBLE(self), GTK_ACCESSIBLE_STATE_SELECTED, cursor, -1);
}

void
ai_gui_block_row_set_needle(
	AiGuiBlockRow *self,
	const gchar   *needle
){
	g_return_if_fail(AI_GUI_IS_BLOCK_ROW(self));

	if (g_set_str(&self->needle, needle) && self->block != NULL)
		ai_gui_block_row_refresh(self);
}

/* ================================================================
 * What is in it
 * ================================================================ */

/* The prose that is showing, if any. */
static AiGuiMarkdown *
row_prose(AiGuiBlockRow *self)
{
	GtkWidget *all[] = { self->prose, self->thinking_body, self->card_prose };
	guint i;

	for (i = 0; i < G_N_ELEMENTS(all); i++)
		if (all[i] != NULL && gtk_widget_get_mapped(all[i]))
			return AI_GUI_MARKDOWN(all[i]);
	return NULL;
}

gchar *
ai_gui_block_row_dup_selected_text(AiGuiBlockRow *self)
{
	AiGuiMarkdown *prose;
	gint start = 0;
	gint end = 0;

	g_return_val_if_fail(AI_GUI_IS_BLOCK_ROW(self), NULL);
	prose = row_prose(self);
	if (prose != NULL)
		return ai_gui_markdown_dup_selected_text(prose);
	if (self->bubble_label != NULL && gtk_widget_get_mapped(self->bubble_label) &&
	    gtk_label_get_selection_bounds(GTK_LABEL(self->bubble_label), &start, &end))
	{
		return g_utf8_substring(gtk_label_get_text(GTK_LABEL(self->bubble_label)), start, end);
	}
	return NULL;
}

AiQuote *
ai_gui_block_row_dup_quote(AiGuiBlockRow *self)
{
	AiGuiMarkdown *prose;
	guint start = 0;
	guint len = 0;

	g_return_val_if_fail(AI_GUI_IS_BLOCK_ROW(self), NULL);
	prose = row_prose(self);
	if (self->block == NULL || prose == NULL || !AI_IS_VIEW_TEXT_BLOCK(self->block) ||
	    !ai_gui_markdown_get_selection(prose, &start, &len))
		return NULL;
	return ai_quote_new_from_source(self->block, start, len);
}

gchar *
ai_gui_block_dup_text(
	AiViewBlock    *block,
	AiExportFormat  format
){
	g_return_val_if_fail(AI_IS_VIEW_BLOCK(block), NULL);

	/* An answer is Markdown already, and a prompt is what was typed. */
	if (format != AI_EXPORT_FORMAT_ORG)
	{
		if (AI_IS_VIEW_TEXT_BLOCK(block))
			return g_strdup(ai_view_text_block_get_text(AI_VIEW_TEXT_BLOCK(block)));
		if (AI_IS_VIEW_TURN_BLOCK(block))
			return g_strdup(ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
		if (AI_IS_VIEW_THINKING_BLOCK(block))
			return g_strdup(ai_view_thinking_block_get_text(AI_VIEW_THINKING_BLOCK(block)));
		if (AI_IS_VIEW_PLAN_BLOCK(block))
			return ai_plan_to_markdown(ai_view_plan_block_get_plan(AI_VIEW_PLAN_BLOCK(block)));
	}
	if (format == AI_EXPORT_FORMAT_TEXT)
	{
		/* Open, whatever the row shows: "Ran 3 commands" is the one thing
		 * nobody wants to paste. */
		g_autoptr(AiRenderedText) rendered = ai_view_block_render_expanded(block, 0);

		return g_strdup(ai_rendered_text_get_text(rendered));
	}
	{
		g_autoptr(AiTranscript) alone = ai_transcript_new();

		ai_transcript_append(alone, block);
		return ai_transcript_export(alone, format);
	}
}

/* ================================================================
 * GObject
 * ================================================================ */

const gchar *
ai_gui_block_row_css(void)
{
	return
	".ai-row { padding: 3px 12px; }\n"
	".ai-row-turn { padding-top: 14px; }\n"
	".ai-row-content { border-radius: 10px; padding: 2px 10px; }\n"
	".ai-row-cursor { background-color: alpha(@accent_bg_color, 0.12);"
	" box-shadow: inset 3px 0 0 0 @accent_bg_color; }\n"
	".ai-bubble { background-color: alpha(@accent_bg_color, 0.16); border-radius: 18px;"
	" border-bottom-right-radius: 6px; padding: 8px 14px; }\n"
	".ai-caption, .ai-footer, .ai-note, .ai-day { color: alpha(@window_fg_color, 0.6); font-size: 0.82em;"
	" font-feature-settings: \"tnum\"; }\n"
	".ai-footer { padding: 2px 10px 6px 10px; }\n"
	".ai-dim { color: alpha(@window_fg_color, 0.6); }\n"
	".ai-day { font-weight: bold; }\n"
	".ai-day-line { margin: 14px 10px 6px 10px; }\n"
	".ai-day-line separator { background-color: alpha(@window_fg_color, 0.14); }\n"
	".ai-note { margin: 4px 0; }\n"
	".ai-note-divider { border-top: 1px solid alpha(@window_fg_color, 0.14); padding-top: 6px; margin: 10px 40px 4px 40px; }\n"
	/* prose */
	".ai-part { margin-top: 5px; margin-bottom: 5px; }\n"
	".ai-part-item { margin-top: 1px; margin-bottom: 2px; }\n"
	".ai-h1 { font-size: 1.35em; font-weight: 800; margin-top: 14px; }\n"
	".ai-h2 { font-size: 1.18em; font-weight: 800; margin-top: 12px; }\n"
	".ai-h3 { font-size: 1.05em; font-weight: 700; margin-top: 8px; }\n"
	".ai-marker { color: alpha(@window_fg_color, 0.55); }\n"
	".ai-task { color: @accent_color; }\n"
	".ai-task-done { opacity: 0.65; }\n"
	".ai-quote { border-left: 3px solid alpha(@window_fg_color, 0.22); padding-left: 12px; margin-top: 0; margin-bottom: 0; }\n"
	".ai-math { font-size: 1.08em; padding: 4px 18px; }\n"
	".ai-rule { margin: 12px 0; background-color: alpha(@window_fg_color, 0.14); }\n"
	".ai-code-card { background-color: mix(@window_bg_color, @window_fg_color, 0.045);"
	" border: 1px solid alpha(@window_fg_color, 0.09); border-radius: 12px; }\n"
	".ai-code-bar { padding: 2px 4px 0 14px; min-height: 26px; }\n"
	/* Whole pixels: at 11.73px, which is 0.88 of GNOME's text, GTK draws
	 * Fedora's monospace without the top row of its f and l. */
	".ai-code-text { padding: 4px 14px 12px 14px; font-size: round(0.92em, 1px); }\n"
	".ai-output .ai-code-text, .ai-diff .ai-code-text { font-size: round(0.88em, 1px); }\n"
	".ai-diff .ai-code-text { padding-top: 8px; }\n"
	".ai-diagram .ai-code-text { line-height: 0.94; }\n"
	".ai-small-button { min-width: 24px; min-height: 24px; padding: 0 4px; color: alpha(@window_fg_color, 0.65); }\n"
	".ai-table { border: 1px solid alpha(@window_fg_color, 0.12); border-radius: 10px; }\n"
	".ai-table-cell { padding: 6px 12px; border-bottom: 1px solid alpha(@window_fg_color, 0.08); }\n"
	".ai-table-header { font-weight: bold; background-color: alpha(@window_fg_color, 0.05); }\n"
	".ai-table-last { border-bottom: none; }\n"
	".ai-table-copy { margin: 2px; opacity: 0; }\n"
	".ai-table:hover .ai-table-copy, .ai-table-copy:focus-within { opacity: 1; background-color: @popover_bg_color; border-radius: 8px; }\n"
	".ai-picture-button { border-radius: 999px; font-weight: normal; font-size: 0.92em; padding: 3px 14px; min-height: 26px; }\n"
	/* thinking and tools: quiet until they are wanted */
	".ai-tool-header { padding: 2px 8px; min-height: 26px; margin-left: -8px; font-weight: normal; border-radius: 8px;"
	" color: alpha(@window_fg_color, 0.78); }\n"
	".ai-thinking-body { border-left: 2px solid alpha(@window_fg_color, 0.14); padding-left: 12px; margin-left: 4px;"
	" color: alpha(@window_fg_color, 0.68); font-size: 0.95em; }\n"
	".ai-tool-calls { padding: 6px 0 6px 12px; margin-left: 7px; border-left: 2px solid alpha(@window_fg_color, 0.10); }\n"
	".ai-tool-call { background: none; padding: 0; }\n"
	".ai-tool-name { font-weight: bold; font-size: 0.92em; }\n"
	".ai-command { background-color: mix(@window_bg_color, @window_fg_color, 0.045); border-radius: 8px;"
	" padding: 6px 12px; font-size: round(0.92em, 1px); }\n"
	".ai-target { font-family: monospace; font-size: round(0.9em, 1px); font-weight: normal; padding: 0 6px; min-height: 22px;"
	" color: @accent_color; }\n"
	".ai-more { font-size: 0.85em; font-weight: normal; padding: 0 8px; min-height: 22px; color: alpha(@window_fg_color, 0.7); }\n"
	".ai-added { color: @success_color; font-size: 0.88em; font-feature-settings: \"tnum\"; }\n"
	".ai-removed { color: @error_color; font-size: 0.88em; font-feature-settings: \"tnum\"; }\n"
	".ai-card { background-color: @card_bg_color; color: @card_fg_color; border: 1px solid alpha(@window_fg_color, 0.08);"
	" border-radius: 12px; padding: 10px 14px; }\n"
	".ai-card-title { font-weight: bold; }\n"
	".ai-plan-card { border-color: alpha(@accent_bg_color, 0.45); }\n"
	".ai-error-card { background-color: alpha(@error_bg_color, 0.10); border: 1px solid alpha(@error_bg_color, 0.35);"
	" border-radius: 12px; padding: 10px 14px; }\n"
	".ai-row-button { border-radius: 999px; padding: 3px 14px; min-height: 24px; font-size: 0.92em; }\n";
}

static void
ai_gui_block_row_dispose(GObject *object)
{
	AiGuiBlockRow *self = AI_GUI_BLOCK_ROW(object);

	if (self->tick_id != 0)
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->tick_id);
	self->tick_id = 0;
	if (self->block != NULL)
		g_clear_signal_handler(&self->changed_id, self->block);
	g_clear_object(&self->block);
	g_clear_pointer(&self->directory, g_free);
	g_clear_pointer(&self->footer_text, g_free);
	g_clear_pointer(&self->needle, g_free);
	g_clear_pointer(&self->clamp, gtk_widget_unparent);
	G_OBJECT_CLASS(ai_gui_block_row_parent_class)->dispose(object);
}

static void
ai_gui_block_row_class_init(AiGuiBlockRowClass *klass)
{
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	G_OBJECT_CLASS(klass)->dispose = ai_gui_block_row_dispose;
	gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(widget_class, "aiblockrow");

	signals[SIGNAL_OPEN_FILE] = g_signal_new("open-file", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 2, G_TYPE_STRING, G_TYPE_UINT);
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_ACTION] = g_signal_new("action", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);
	signals[SIGNAL_SELECTION_CHANGED] = g_signal_new("selection-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_gui_block_row_init(AiGuiBlockRow *self)
{
	GtkWidget *line;

	self->clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(self->clamp), 860);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(self->clamp), 760);
	gtk_widget_set_parent(self->clamp, GTK_WIDGET(self));

	self->column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->column, "ai-row");
	adw_clamp_set_child(ADW_CLAMP(self->clamp), self->column);

	self->divider = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	gtk_widget_add_css_class(self->divider, "ai-day-line");
	line = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_widget_set_hexpand(line, TRUE);
	gtk_widget_set_valign(line, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(self->divider), line);
	self->divider_label = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->divider_label, "ai-day");
	gtk_box_append(GTK_BOX(self->divider), self->divider_label);
	line = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
	gtk_widget_set_hexpand(line, TRUE);
	gtk_widget_set_valign(line, GTK_ALIGN_CENTER);
	gtk_box_append(GTK_BOX(self->divider), line);
	gtk_widget_set_visible(self->divider, FALSE);
	gtk_box_append(GTK_BOX(self->column), self->divider);

	self->content = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->content, "ai-row-content");
	gtk_box_append(GTK_BOX(self->column), self->content);

	self->attachments = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
	gtk_widget_set_margin_top(self->attachments, 6);
	gtk_widget_set_halign(self->attachments, GTK_ALIGN_END);
	gtk_widget_set_visible(self->attachments, FALSE);
	gtk_box_append(GTK_BOX(self->column), self->attachments);

	self->footer = gtk_label_new(NULL);
	gtk_widget_add_css_class(self->footer, "ai-footer");
	gtk_label_set_xalign(GTK_LABEL(self->footer), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(self->footer), PANGO_ELLIPSIZE_END);
	gtk_widget_set_visible(self->footer, FALSE);
	gtk_box_append(GTK_BOX(self->column), self->footer);
}

GtkWidget *
ai_gui_block_row_new(void)
{
	return g_object_new(AI_GUI_TYPE_BLOCK_ROW, NULL);
}
