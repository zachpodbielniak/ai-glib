/*
 * ai-gui-keys.c - Key sequences, actions and the minibuffer, in GTK
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Three controllers on the window.  One in the capture phase names each
 * key and gives it to the open prompt, to the panel with the keyboard,
 * or to the keymap, before a GtkTextView can eat it.  One in the bubble
 * phase sees an Escape nobody wanted: in doom and vim that is the normal
 * state.  And a click, which drops a half typed sequence and closes a
 * prompt it is not in.
 *
 * While a prompt is open the minibuffer has the focus and an input
 * method of its own, so dead keys, compose sequences and IBus work in it
 * as they do in a text field.  The widget that had the focus gets it
 * back before the answer is acted on.
 *
 * Ported from lattice's clients/gtk/lattice-gtk-keys.c, same author.
 */

#include <string.h>

#include "ai-gui-i18n.h"
#include "ai-gui-keys.h"

/* Rows of matches shown at once; the library keeps the window on them. */
#define KEYS_ROWS (10)
#define KEYS_PICTURE_SIZE (20)

typedef struct
{
	GtkWidget *button;   /* weak */
	gchar     *action;
	gchar     *text;
} KeysButton;

struct _AiGuiKeys
{
	AdwApplicationWindow *window;    /* borrowed: it owns this */
	AiMinibuffer         *minibuffer;
	AiKeymap             *keymap;
	AiActions            *actions;
	GPtrArray            *buttons;   /* KeysButton */

	AiGuiKeyFilter        filter;
	gpointer              filter_data;
	GFunc                 normal_func;
	gpointer              normal_data;

	/* the minibuffer, top to bottom */
	GtkWidget *root;
	GtkWidget *list;
	GtkWidget *note;
	GtkWidget *prompt_actions;
	GtkWidget *status;
	GtkWidget *hints;

	GtkEventController   *capture;
	GtkIMContext         *im;
	gchar                *preedit;
	gboolean              prompting;
	GtkWidget            *before;      /* weak: had the focus */
	gchar                *announced;
	guint                 first;       /* match index of the top row */

	/* the text field being composed in, if it says so */
	GtkWidget            *composing;   /* weak */
	gulong                composing_id;
	gboolean              has_preedit;

	GHashTable           *pictures;    /* path to GdkTexture */
	GCancellable         *cancellable;
};

/* ================================================================
 * Style
 * ================================================================ */

const gchar *
ai_gui_keys_css(void)
{
	return
	".ai-minibuffer {\n"
	"  background: @popover_bg_color;\n"
	"  color: @popover_fg_color;\n"
	"  border-top: 1px solid alpha(@accent_color, 0.55);\n"
	"  box-shadow: 0 -6px 18px alpha(black, 0.18);\n"
	"  padding: 6px 10px 7px 10px;\n"
	"  outline: none;\n"
	"}\n"
	".ai-minibuffer.message {\n"
	"  border: 1px solid alpha(currentColor, 0.12); border-radius: 10px; margin: 8px; padding: 4px 6px;\n"
	"  box-shadow: 0 3px 12px alpha(black, 0.25);\n"
	"}\n"
	".ai-minibuffer-list { margin-bottom: 5px; }\n"
	".ai-minibuffer-row { padding: 3px 8px; border-radius: 7px; min-height: 22px; }\n"
	".ai-minibuffer-row.selected { background: alpha(@accent_color, 0.20); }\n"
	".ai-minibuffer-row.disabled { opacity: 0.5; }\n"
	".ai-minibuffer-row image { opacity: 0.75; }\n"
	".ai-minibuffer-mark { color: @accent_color; font-weight: bold; min-width: 10px; }\n"
	".ai-minibuffer-note { opacity: 0.65; font-size: 0.9em; padding: 0 8px 4px 8px; }\n"
	".ai-minibuffer-actions { border-top: 1px solid alpha(currentColor, 0.12); padding-top: 4px; margin-bottom: 4px; }\n"
	".ai-minibuffer-status { font-family: monospace; padding: 1px 8px; }\n"
	".ai-minibuffer-hints { font-size: 0.86em; padding: 3px 8px 0 8px; }\n";
}

/* ================================================================
 * Drawing
 * ================================================================ */

static void
clear_box(GtkWidget *box)
{
	GtkWidget *child;

	while ((child = gtk_widget_get_first_child(box)) != NULL)
		gtk_box_remove(GTK_BOX(box), child);
}

/* A named colour of the theme in force as "#rrggbb", or @fallback.  A
 * span in Pango markup cannot name a CSS colour. */
static gchar *
theme_colour(AiGuiKeys *self, const gchar *name, const gchar *fallback)
{
	GdkRGBA rgba;
	GtkStyleContext *context;

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
	context = gtk_widget_get_style_context(self->root);
	if (!gtk_style_context_lookup_color(context, name, &rgba))
		return g_strdup(fallback);
G_GNUC_END_IGNORE_DEPRECATIONS
	/* libadwaita's accents can lie outside sRGB */
	return g_strdup_printf("#%02x%02x%02x", (guint)(CLAMP(rgba.red, 0.0, 1.0) * 255.0 + 0.5),
		(guint)(CLAMP(rgba.green, 0.0, 1.0) * 255.0 + 0.5), (guint)(CLAMP(rgba.blue, 0.0, 1.0) * 255.0 + 0.5));
}

/* @text as markup with the matched characters marked.  Nothing in it is
 * ever read as markup: names of files and sessions are anybody's. */
static gchar *
highlight(const gchar *text, const guint *positions, gsize n_positions, const gchar *colour)
{
	GString *out = g_string_new(NULL);
	const gchar *p;
	guint i = 0;
	gsize next = 0;

	for (p = text != NULL ? text : ""; *p != '\0'; p = g_utf8_next_char(p), i++)
	{
		g_autofree gchar *one = NULL;

		/* a line break in a name would break the row */
		if (*p == '\n' || *p == '\r' || *p == '\t')
			one = g_strdup(" ");
		else
			one = g_markup_escape_text(p, g_utf8_next_char(p) - p);
		if (next < n_positions && positions[next] == i)
		{
			g_string_append_printf(out, "<span foreground=\"%s\" weight=\"bold\">%s</span>", colour, one);
			next++;
		}
		else
			g_string_append(out, one);
	}
	return g_string_free(out, FALSE);
}

static const gchar *
kind_icon(AiCandidateKind kind)
{
	switch (kind)
	{
		case AI_CANDIDATE_SESSION:   return "user-available-symbolic";
		case AI_CANDIDATE_PROJECT:   return "folder-symbolic";
		case AI_CANDIDATE_FILE:      return "text-x-generic-symbolic";
		case AI_CANDIDATE_DIRECTORY: return "folder-symbolic";
		case AI_CANDIDATE_MODEL:     return "applications-science-symbolic";
		case AI_CANDIDATE_PROVIDER:  return "network-server-symbolic";
		case AI_CANDIDATE_AGENT:     return "system-users-symbolic";
		case AI_CANDIDATE_MESSAGE:   return "chat-message-new-symbolic";
		case AI_CANDIDATE_DIFF:      return "document-edit-symbolic";
		case AI_CANDIDATE_SETTING:   return "preferences-system-symbolic";
		case AI_CANDIDATE_PLAIN:
		case AI_CANDIDATE_ACTION:
		case AI_CANDIDATE_SKILL:
		case AI_CANDIDATE_COMMAND:
		case AI_CANDIDATE_BRANCH:
		case AI_CANDIDATE_PROMPT_ACTION:
		default:
			return NULL;
	}
}

typedef struct
{
	AiGuiKeys *self;   /* not owned: the cancellable guards it */
	gchar     *path;
} PictureLoad;

static void
picture_load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	GError *error = NULL;
	GdkTexture *texture = gdk_texture_new_from_filename(data, &error);

	if (texture == NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, texture, g_object_unref);
}

static void keys_draw(AiGuiKeys *self);

static void
on_picture_loaded(GObject *source, GAsyncResult *result, gpointer user_data)
{
	PictureLoad *load = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GdkTexture) texture = g_task_propagate_pointer(G_TASK(result), &error);

	if (texture != NULL)
	{
		g_hash_table_replace(load->self->pictures, g_strdup(load->path), g_steal_pointer(&texture));
		keys_draw(load->self);
	}
	/* cancelled: the keys are gone; unreadable: the row has no picture */
	g_free(load->path);
	g_free(load);
}

/* A picture from a file, read off the loop and drawn when it is there. */
static GtkWidget *
picture_for(AiGuiKeys *self, const gchar *path)
{
	GtkWidget *image = gtk_image_new();

	gtk_image_set_pixel_size(GTK_IMAGE(image), KEYS_PICTURE_SIZE);
	if (g_hash_table_contains(self->pictures, path))
	{
		GdkTexture *texture = g_hash_table_lookup(self->pictures, path);

		if (texture != NULL)
			gtk_image_set_from_paintable(GTK_IMAGE(image), GDK_PAINTABLE(texture));
	}
	else
	{
		PictureLoad *load = g_new0(PictureLoad, 1);
		g_autoptr(GTask) task = NULL;

		load->self = self;
		load->path = g_strdup(path);
		g_hash_table_insert(self->pictures, g_strdup(path), NULL);
		task = g_task_new(NULL, self->cancellable, on_picture_loaded, load);
		g_task_set_task_data(task, g_strdup(path), g_free);
		g_task_run_in_thread(task, picture_load_thread);
	}
	return image;
}

static GtkWidget *
match_row(AiGuiKeys *self, guint index, const gchar *colour)
{
	AiMinibuffer *mb = self->minibuffer;
	const AiCandidate *candidate = ai_minibuffer_get_match(mb, index);
	AiCandidateKind kind = ai_candidate_get_kind(candidate);
	gboolean action = kind == AI_CANDIDATE_PROMPT_ACTION;
	const gchar *icon = ai_candidate_get_icon(candidate);
	const gchar *reason = ai_candidate_get_disabled_reason(candidate);
	const gchar *detail = reason != NULL ? reason : ai_candidate_get_detail(candidate);
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
	GtkWidget *label = gtk_label_new(NULL);
	g_autofree guint *positions = NULL;
	g_autofree gchar *markup = NULL;
	gsize n = 0;

	g_object_set_data(G_OBJECT(row), "ai-match", GUINT_TO_POINTER(index + 1));
	gtk_widget_add_css_class(row, "ai-minibuffer-row");
	if ((gint)index == ai_minibuffer_get_selected(mb))
		gtk_widget_add_css_class(row, "selected");
	if (reason != NULL)
		gtk_widget_add_css_class(row, "disabled");

	if (ai_minibuffer_get_multiple(mb) && !action)
	{
		GtkWidget *mark = gtk_label_new(ai_minibuffer_is_marked(mb, index) ? "✓" : " ");

		gtk_widget_add_css_class(mark, "ai-minibuffer-mark");
		gtk_box_append(GTK_BOX(row), mark);
	}
	if (icon != NULL && g_path_is_absolute(icon))
		gtk_box_append(GTK_BOX(row), picture_for(self, icon));
	else if (icon != NULL || kind_icon(kind) != NULL)
		gtk_box_append(GTK_BOX(row), gtk_image_new_from_icon_name(icon != NULL ? icon : kind_icon(kind)));

	positions = ai_minibuffer_dup_match_positions(mb, index, FALSE, &n);
	markup = highlight(ai_candidate_get_label(candidate), positions, n, colour);
	gtk_label_set_markup(GTK_LABEL(label), markup);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(label), kind == AI_CANDIDATE_FILE || kind == AI_CANDIDATE_DIRECTORY
		? PANGO_ELLIPSIZE_MIDDLE : PANGO_ELLIPSIZE_END);
	/* names line up in a column, with what they are beside them */
	if (detail != NULL && *detail != '\0' && !action)
	{
		gtk_label_set_width_chars(GTK_LABEL(label), 24);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 38);
	}
	else
		gtk_widget_set_hexpand(label, TRUE);
	gtk_box_append(GTK_BOX(row), label);

	if (detail != NULL && *detail != '\0')
	{
		GtkWidget *second = gtk_label_new(NULL);
		g_autofree guint *at = NULL;
		g_autofree gchar *text = NULL;
		gsize m = 0;

		if (reason == NULL)
			at = ai_minibuffer_dup_match_positions(mb, index, TRUE, &m);
		text = highlight(detail, at, m, colour);
		gtk_label_set_markup(GTK_LABEL(second), text);
		gtk_label_set_xalign(GTK_LABEL(second), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(second), PANGO_ELLIPSIZE_END);
		gtk_widget_set_hexpand(second, TRUE);
		gtk_widget_add_css_class(second, "dim-label");
		gtk_box_append(GTK_BOX(row), second);
	}
	return row;
}

/* The matches around the selection, the note, the prompt's own actions. */
static void
draw_matches(AiGuiKeys *self, gboolean prompt)
{
	AiMinibuffer *mb = self->minibuffer;
	guint n = prompt ? ai_minibuffer_get_n_matches(mb) : 0;
	guint n_actions = prompt ? ai_minibuffer_get_n_actions(mb) : 0;
	guint rows = n - MIN(n, n_actions);
	const gchar *note = prompt ? ai_minibuffer_get_note(mb) : NULL;
	g_autofree gchar *colour = theme_colour(self, "accent_color", "#3584e4");
	guint i;

	clear_box(self->list);
	clear_box(self->prompt_actions);
	self->first = prompt ? ai_minibuffer_get_first_visible(mb, KEYS_ROWS) : 0;
	for (i = self->first; i < rows && i < self->first + KEYS_ROWS; i++)
		gtk_box_append(GTK_BOX(self->list), match_row(self, i, colour));
	for (i = rows; i < n; i++)
		gtk_box_append(GTK_BOX(self->prompt_actions), match_row(self, i, colour));
	gtk_widget_set_visible(self->list, rows > 0);
	gtk_widget_set_visible(self->prompt_actions, n_actions > 0);
	if (note == NULL && rows > KEYS_ROWS)
	{
		gint selected = ai_minibuffer_get_selected(mb);
		g_autofree gchar *count = g_strdup_printf("%d / %u", MAX(selected, 0) + 1, rows);

		gtk_label_set_text(GTK_LABEL(self->note), count);
	}
	else
		gtk_label_set_text(GTK_LABEL(self->note), note != NULL ? note : "");
	gtk_widget_set_visible(self->note, note != NULL || rows > KEYS_ROWS);
}

static void
draw_status(AiGuiKeys *self)
{
	AiMinibuffer *mb = self->minibuffer;
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *accent = theme_colour(self, "accent_color", "#3584e4");
	const gchar *message = ai_minibuffer_get_message(mb);

	switch (ai_minibuffer_get_state(mb))
	{
		case AI_MINIBUFFER_PROMPT:
		{
			const gchar *input = ai_minibuffer_get_input(mb);
			const gchar *at = g_utf8_offset_to_pointer(input, ai_minibuffer_get_cursor(mb));
			g_autofree gchar *prompt = g_markup_escape_text(ai_minibuffer_get_prompt(mb), -1);
			g_autofree gchar *before = g_markup_escape_text(input, at - input);
			g_autofree gchar *composing = g_markup_escape_text(self->preedit != NULL ? self->preedit : "", -1);
			g_autofree gchar *after = g_markup_escape_text(at, -1);

			g_string_append_printf(out, "<span foreground=\"%s\" weight=\"bold\">%s</span> %s<u>%s</u>"
				"<span foreground=\"%s\">▏</span>%s", accent, prompt, before, composing, accent, after);
			if (message != NULL)
			{
				g_autofree gchar *text = g_markup_escape_text(message, -1);

				g_string_append_printf(out, "  <span alpha=\"65%%\">[%s]</span>", text);
			}
			break;
		}
		case AI_MINIBUFFER_ECHO:
		{
			g_autofree gchar *text = g_markup_escape_text(ai_minibuffer_get_sequence(mb), -1);

			g_string_append_printf(out, "<span foreground=\"%s\" weight=\"bold\">%s</span>", accent, text);
			break;
		}
		case AI_MINIBUFFER_MESSAGE:
		{
			g_autofree gchar *text = g_markup_escape_text(message != NULL ? message : "", -1);

			g_string_append(out, text);
			break;
		}
		case AI_MINIBUFFER_HIDDEN:
		default:
			break;
	}
	gtk_label_set_markup(GTK_LABEL(self->status), out->str);
}

static void
draw_hints(AiGuiKeys *self)
{
	g_autolist(AiKeyHint) hints = ai_minibuffer_dup_hints(self->minibuffer);
	g_autoptr(GString) out = g_string_new(NULL);
	g_autofree gchar *accent = theme_colour(self, "accent_color", "#3584e4");
	g_autofree gchar *link = theme_colour(self, "success_color", "#26a269");
	gboolean echo = ai_minibuffer_get_state(self->minibuffer) == AI_MINIBUFFER_ECHO;
	GList *iter;

	for (iter = hints; iter != NULL; iter = iter->next)
	{
		const AiKeyHint *hint = iter->data;
		const gchar *what = ai_key_hint_get_is_prefix(hint) || ai_key_hint_get_action(hint) == NULL || !echo
			? ai_key_hint_get_description(hint) : ai_key_hint_get_action(hint);
		g_autofree gchar *key = g_markup_escape_text(ai_key_hint_get_key(hint), -1);
		g_autofree gchar *raw = g_strdup(what != NULL ? what : ai_key_hint_get_action(hint));
		g_autofree gchar *text = NULL;
		g_auto(GStrv) words = NULL;

		/* a pair stays on one line: no-break spaces inside it */
		words = g_strsplit(raw != NULL ? raw : "", " ", -1);
		g_free(raw);
		raw = g_strjoinv("\xc2\xa0", words);
		text = g_markup_escape_text(raw, -1);
		g_string_append_printf(out, "%s<span foreground=\"%s\" weight=\"bold\">%s</span>\xc2\xa0",
			out->len > 0 ? "   " : "", accent, key);
		if (ai_key_hint_get_is_prefix(hint))
			g_string_append_printf(out, "<span foreground=\"%s\">%s</span>", link, text);
		else
			g_string_append_printf(out, "<span alpha=\"75%%\">%s</span>", text);
	}
	gtk_label_set_markup(GTK_LABEL(self->hints), out->str);
	gtk_widget_set_visible(self->hints, out->len > 0);
}

/* What a screen reader says: the prompt, then each selection. */
static void
announce(AiGuiKeys *self)
{
	AiMinibuffer *mb = self->minibuffer;
	g_autofree gchar *text = NULL;

	switch (ai_minibuffer_get_state(mb))
	{
		case AI_MINIBUFFER_PROMPT:
		{
			gint selected = ai_minibuffer_get_selected(mb);
			const AiCandidate *candidate = selected >= 0 ? ai_minibuffer_get_match(mb, (guint)selected) : NULL;

			gtk_accessible_update_property(GTK_ACCESSIBLE(self->root),
				GTK_ACCESSIBLE_PROPERTY_LABEL, ai_minibuffer_get_prompt(mb), -1);
			if (candidate != NULL)
				text = g_strdup(ai_candidate_get_label(candidate));
			break;
		}
		case AI_MINIBUFFER_MESSAGE:
			text = g_strdup(ai_minibuffer_get_message(mb));
			break;
		case AI_MINIBUFFER_ECHO:
			text = g_strdup(ai_minibuffer_get_sequence(mb));
			break;
		case AI_MINIBUFFER_HIDDEN:
		default:
			break;
	}
	if (text != NULL && g_strcmp0(text, self->announced) != 0)
		gtk_accessible_announce(GTK_ACCESSIBLE(self->root), text,
			GTK_ACCESSIBLE_ANNOUNCEMENT_PRIORITY_MEDIUM);
	g_free(self->announced);
	self->announced = g_steal_pointer(&text);
}

static void
keys_draw(AiGuiKeys *self)
{
	AiMinibufferState state = ai_minibuffer_get_state(self->minibuffer);

	if (self->root == NULL)
		return;
	gtk_widget_set_visible(self->root, state != AI_MINIBUFFER_HIDDEN);
	if (state == AI_MINIBUFFER_HIDDEN)
	{
		clear_box(self->list);
		clear_box(self->prompt_actions);
		g_clear_pointer(&self->announced, g_free);
		return;
	}
	draw_matches(self, state == AI_MINIBUFFER_PROMPT);
	draw_status(self);
	draw_hints(self);
	/* A word about what was done is a small thing in the corner: the whole
	 * edge would cover the composer somebody goes on typing in. */
	{
		gboolean small = state == AI_MINIBUFFER_MESSAGE && !gtk_widget_get_visible(self->hints);

		if (small)
			gtk_widget_add_css_class(self->root, "message");
		else
			gtk_widget_remove_css_class(self->root, "message");
		gtk_widget_set_halign(self->root, small ? GTK_ALIGN_START : GTK_ALIGN_FILL);
	}
	announce(self);
}

/* ================================================================
 * The focus while a prompt is open
 * ================================================================ */

static void
follow_prompt(AiGuiKeys *self)
{
	gboolean open = ai_minibuffer_get_state(self->minibuffer) == AI_MINIBUFFER_PROMPT;
	GtkRoot *root = GTK_ROOT(self->window);

	if (open == self->prompting)
		return;
	self->prompting = open;
	if (open)
	{
		GtkWidget *focus = gtk_root_get_focus(root);

		g_set_weak_pointer(&self->before, focus);
		gtk_widget_set_visible(self->root, TRUE);
		gtk_widget_grab_focus(self->root);
		gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(self->capture), self->im);
		gtk_im_context_set_client_widget(self->im, self->root);
		gtk_im_context_focus_in(self->im);
		return;
	}
	gtk_im_context_reset(self->im);
	gtk_im_context_focus_out(self->im);
	gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(self->capture), NULL);
	g_clear_pointer(&self->preedit, g_free);
	/* unless the focus went somewhere else on purpose */
	if (gtk_root_get_focus(root) == self->root || gtk_root_get_focus(root) == NULL)
	{
		if (self->before != NULL && gtk_widget_get_mapped(self->before))
			gtk_widget_grab_focus(self->before);
		else
			gtk_root_set_focus(root, NULL);
	}
	g_clear_weak_pointer(&self->before);
}

static void
on_minibuffer_changed(AiMinibuffer *minibuffer, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	if (self->root == NULL)
		return;
	follow_prompt(self);
	keys_draw(self);
}

static void
on_im_commit(GtkIMContext *context, const gchar *text, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	if (self->prompting)
		ai_minibuffer_insert(self->minibuffer, text);
}

static void
on_im_preedit(GtkIMContext *context, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	g_clear_pointer(&self->preedit, g_free);
	gtk_im_context_get_preedit_string(context, &self->preedit, NULL, NULL);
	keys_draw(self);
}

/* ================================================================
 * Mouse
 * ================================================================ */

/* The match under a point of @box, or -1. */
static gint
match_at(GtkWidget *box, gdouble x, gdouble y)
{
	GtkWidget *at;

	for (at = gtk_widget_pick(box, x, y, GTK_PICK_DEFAULT); at != NULL && at != box; at = gtk_widget_get_parent(at))
	{
		guint index = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(at), "ai-match"));

		if (index > 0)
			return (gint)index - 1;
	}
	return -1;
}

/* The gesture is on the box: choosing draws the rows again, which must
 * not take the gesture's own widget away. */
static void
on_match_released(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y, gpointer user_data)
{
	AiGuiKeys *self = user_data;
	GtkWidget *box = gtk_event_controller_get_widget(GTK_EVENT_CONTROLLER(gesture));
	GdkModifierType state = gtk_event_controller_get_current_event_state(GTK_EVENT_CONTROLLER(gesture));
	gint index = match_at(box, x, y);

	if (index < 0)
		return;
	if ((state & GDK_CONTROL_MASK) && ai_minibuffer_get_multiple(self->minibuffer))
		ai_minibuffer_toggle_mark(self->minibuffer, (guint)index);
	else
		ai_minibuffer_choose(self->minibuffer, (guint)index);
}

static gboolean
on_scroll(GtkEventControllerScroll *controller, gdouble dx, gdouble dy, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	if (!self->prompting || dy == 0.0)
		return GDK_EVENT_PROPAGATE;
	ai_minibuffer_handle_key(self->minibuffer, dy > 0.0 ? "Down" : "Up");
	return GDK_EVENT_STOP;
}

/* A click anywhere drops a half typed sequence, and one outside an open
 * prompt cancels it and then does what it would have done. */
static void
on_window_pressed(GtkGestureClick *gesture, gint n_press, gdouble x, gdouble y, gpointer user_data)
{
	AiGuiKeys *self = user_data;
	GtkWidget *at = gtk_widget_pick(GTK_WIDGET(self->window), x, y, GTK_PICK_DEFAULT);

	if (self->root == NULL || (at != NULL && (at == self->root || gtk_widget_is_ancestor(at, self->root))))
		return;
	if (self->prompting)
		ai_minibuffer_cancel(self->minibuffer);
	else if (ai_keymap_get_pending(self->keymap) != NULL)
		ai_actions_reset(self->actions);
}

/* ================================================================
 * Keys
 * ================================================================ */

gchar *
ai_gui_keys_name(GtkWidget *widget, guint keyval, guint keycode, GdkModifierType state)
{
	AiKeyModifiers mods = AI_KEY_MODIFIER_NONE;
	gunichar ch;

	if (state & GDK_CONTROL_MASK)
		mods |= AI_KEY_MODIFIER_CTRL;
	if (state & GDK_ALT_MASK)
		mods |= AI_KEY_MODIFIER_ALT;
	if (state & GDK_SHIFT_MASK)
		mods |= AI_KEY_MODIFIER_SHIFT;
	if (state & GDK_SUPER_MASK)
		mods |= AI_KEY_MODIFIER_SUPER;
	/* A chord on a layout without Latin letters is the key's place on the
	 * first layout that has them: Ctrl and the key where C is. */
	if ((mods & (AI_KEY_MODIFIER_CTRL | AI_KEY_MODIFIER_ALT)) && gdk_keyval_to_unicode(keyval) > 0x7f)
	{
		gint group;

		for (group = 0; group < 4; group++)
		{
			guint other = 0;

			if (gdk_display_translate_key(gtk_widget_get_display(widget),
				keycode, state & GDK_SHIFT_MASK, group, &other, NULL, NULL, NULL) &&
				gdk_keyval_to_unicode(other) > 0x20 && gdk_keyval_to_unicode(other) < 0x7f)
			{
				keyval = other;
				break;
			}
		}
	}
	/* Return, Tab, BackSpace and Escape have control codes: by name */
	ch = gdk_keyval_to_unicode(keyval);
	if (ch < 0x20 || ch == 0x7f)
		ch = 0;
	return ai_key_name(ch, gdk_keyval_name(keyval), mods);
}

static GtkWidget *
focused(AiGuiKeys *self)
{
	return gtk_root_get_focus(GTK_ROOT(self->window));
}

gboolean
ai_gui_keys_is_typing(AiGuiKeys *self)
{
	GtkWidget *focus;

	g_return_val_if_fail(self != NULL, TRUE);

	focus = focused(self);
	if (focus == NULL)
		return FALSE;
	if (GTK_IS_TEXT_VIEW(focus))
		return gtk_text_view_get_editable(GTK_TEXT_VIEW(focus));
	if (GTK_IS_TEXT(focus) || GTK_IS_EDITABLE(focus))
		return TRUE;
	/* something that takes letters in its own way, such as a shell */
	for (; focus != NULL; focus = gtk_widget_get_parent(focus))
		if (g_object_get_data(G_OBJECT(focus), "ai-gui-typing") != NULL)
			return TRUE;
	return FALSE;
}

static void
on_clipboard_text(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(AiMinibuffer) minibuffer = user_data;
	g_autofree gchar *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);

	if (text != NULL && ai_minibuffer_get_state(minibuffer) == AI_MINIBUFFER_PROMPT)
		ai_minibuffer_insert(minibuffer, text);
}

gboolean
ai_gui_keys_feed(AiGuiKeys *self, const gchar *key, gboolean typing)
{
	g_return_val_if_fail(self != NULL, FALSE);

	if (key == NULL)
		return FALSE;
	if (ai_minibuffer_get_state(self->minibuffer) == AI_MINIBUFFER_PROMPT)
	{
		/* Ctrl+V as well: nothing else could be meant by it here, and
		 * page down has the Page Down key */
		if (strcmp(key, "C-y") == 0 || (strcmp(key, "C-v") == 0 &&
			ai_keymap_get_profile(self->keymap) == AI_KEYMAP_PROFILE_NONE))
		{
			gdk_clipboard_read_text_async(gtk_widget_get_clipboard(GTK_WIDGET(self->window)),
				self->cancellable, on_clipboard_text, g_object_ref(self->minibuffer));
			return TRUE;
		}
		/* a prompt is modal: what it does not know goes nowhere else */
		ai_minibuffer_handle_key(self->minibuffer, key);
		return TRUE;
	}
	if (self->filter != NULL && ai_keymap_get_pending(self->keymap) == NULL &&
		self->filter(key, typing, self->filter_data))
		return TRUE;
	return ai_actions_handle_key(self->actions, key, typing);
}

static gboolean
on_key_pressed(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	AiGuiKeys *self = user_data;
	g_autofree gchar *key = NULL;
	gboolean typing;

	/* a dialog has its own keys */
	if (adw_application_window_get_visible_dialog(self->window) != NULL)
		return GDK_EVENT_PROPAGATE;
	key = ai_gui_keys_name(GTK_WIDGET(self->window), keyval, keycode, state);
	if (key == NULL)
		return GDK_EVENT_PROPAGATE;
	/* composing: every key is the input method's, except a chord */
	if (!self->prompting && self->has_preedit && !(state & (GDK_CONTROL_MASK | GDK_ALT_MASK)))
		return GDK_EVENT_PROPAGATE;
	typing = ai_gui_keys_is_typing(self) || !ai_keymap_is_modal(self->keymap);
	return ai_gui_keys_feed(self, key, typing);
}

/* Escape that nobody took, in a profile with a normal state. */
static gboolean
on_key_bubbled(GtkEventControllerKey *controller, guint keyval, guint keycode, GdkModifierType state, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	if (keyval != GDK_KEY_Escape || (state & (GDK_CONTROL_MASK | GDK_ALT_MASK | GDK_SHIFT_MASK)) ||
		!ai_keymap_is_modal(self->keymap) || !ai_gui_keys_is_typing(self) ||
		adw_application_window_get_visible_dialog(self->window) != NULL)
		return GDK_EVENT_PROPAGATE;
	if (self->normal_func != NULL)
		self->normal_func(self, self->normal_data);
	/* whatever that did, the text field does not keep the keyboard */
	if (ai_gui_keys_is_typing(self))
		gtk_root_set_focus(GTK_ROOT(self->window), NULL);
	ai_minibuffer_message(self->minibuffer, "-- NORMAL --");
	return GDK_EVENT_STOP;
}

static void
on_preedit_changed(GtkWidget *widget, const gchar *preedit, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	self->has_preedit = preedit != NULL && *preedit != '\0';
}

static void
drop_composing(AiGuiKeys *self)
{
	if (self->composing != NULL)
		g_clear_signal_handler(&self->composing_id, self->composing);
	self->composing_id = 0;
	g_clear_weak_pointer(&self->composing);
	self->has_preedit = FALSE;
}

static void
on_focus_changed(GObject *window, GParamSpec *pspec, gpointer user_data)
{
	AiGuiKeys *self = user_data;
	GtkWidget *focus = focused(self);

	drop_composing(self);
	if (focus == NULL || g_signal_lookup("preedit-changed", G_OBJECT_TYPE(focus)) == 0)
		return;
	g_set_weak_pointer(&self->composing, focus);
	self->composing_id = g_signal_connect(focus, "preedit-changed", G_CALLBACK(on_preedit_changed), self);
}

/* Away or behind a dialog: a half typed C-x must not wait for the person. */
static void
on_interrupted(GObject *window, GParamSpec *pspec, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	if (gtk_window_is_active(GTK_WINDOW(window)) &&
		adw_application_window_get_visible_dialog(ADW_APPLICATION_WINDOW(window)) == NULL)
		return;
	if (ai_keymap_get_pending(self->keymap) != NULL)
		ai_actions_reset(self->actions);
}

/* ================================================================
 * Buttons
 * ================================================================ */

static void
keys_button_free(gpointer data)
{
	KeysButton *button = data;

	g_clear_weak_pointer(&button->button);
	g_free(button->action);
	g_free(button->text);
	g_free(button);
}

gchar *
ai_gui_keys_dup_hint(AiGuiKeys *self, const gchar *text, const gchar *action)
{
	g_autofree gchar *name = NULL;
	g_autofree gchar *where = NULL;
	g_autofree gchar *shown = NULL;

	g_return_val_if_fail(self != NULL, NULL);

	if (action == NULL)
		return g_strdup(text);
	where = ai_keymap_where_is(self->keymap, action);
	if (where == NULL)
	{
		gsize length = strcspn(action, " ");

		name = g_strndup(action, length);
		where = ai_keymap_where_is(self->keymap, name);
	}
	if (where == NULL)
		return g_strdup(text);
	/* written out for people with desktop shortcuts, as Emacs writes it
	 * for the others */
	shown = ai_keymap_get_profile(self->keymap) == AI_KEYMAP_PROFILE_NONE
		? ai_key_sequence_describe(where) : g_strdup(where);
	return g_strdup_printf("%s (%s)", text, shown);
}

static void
refresh_button(AiGuiKeys *self, KeysButton *button)
{
	g_autofree gchar *hint = NULL;

	if (button->button == NULL)
		return;
	hint = ai_gui_keys_dup_hint(self, button->text, button->action);
	gtk_widget_set_tooltip_text(button->button, hint);
}

static void
on_keymap_changed(AiKeymap *keymap, gpointer user_data)
{
	AiGuiKeys *self = user_data;
	guint i;

	for (i = 0; i < self->buttons->len; i++)
		refresh_button(self, g_ptr_array_index(self->buttons, i));
}

static void
on_button_clicked(GtkButton *button, gpointer user_data)
{
	AiGuiKeys *self = user_data;

	ai_actions_run(self->actions, g_object_get_data(G_OBJECT(button), "ai-action"));
}

void
ai_gui_keys_bind_button(AiGuiKeys *self, GtkWidget *button, const gchar *action, const gchar *text)
{
	KeysButton *entry;

	g_return_if_fail(self != NULL);
	g_return_if_fail(GTK_IS_BUTTON(button));
	g_return_if_fail(action != NULL);

	g_object_set_data_full(G_OBJECT(button), "ai-action", g_strdup(action), g_free);
	g_signal_connect(button, "clicked", G_CALLBACK(on_button_clicked), self);
	gtk_accessible_update_property(GTK_ACCESSIBLE(button), GTK_ACCESSIBLE_PROPERTY_LABEL, text, -1);
	entry = g_new0(KeysButton, 1);
	g_set_weak_pointer(&entry->button, button);
	entry->action = g_strdup(action);
	entry->text = g_strdup(text);
	g_ptr_array_add(self->buttons, entry);
	refresh_button(self, entry);
}

GtkWidget *
ai_gui_keys_icon_button(AiGuiKeys *self, const gchar *icon, const gchar *action, const gchar *text)
{
	GtkWidget *button = gtk_button_new_from_icon_name(icon);

	gtk_widget_add_css_class(button, "flat");
	gtk_widget_set_valign(button, GTK_ALIGN_CENTER);
	ai_gui_keys_bind_button(self, button, action, text);
	return button;
}

/* ================================================================
 * Life
 * ================================================================ */

AiMinibuffer *
ai_gui_keys_get_minibuffer(AiGuiKeys *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->minibuffer;
}

AiKeymap *
ai_gui_keys_get_keymap(AiGuiKeys *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->keymap;
}

AiActions *
ai_gui_keys_get_actions(AiGuiKeys *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->actions;
}

void
ai_gui_keys_set_filter(AiGuiKeys *self, AiGuiKeyFilter filter, gpointer user_data)
{
	g_return_if_fail(self != NULL);
	self->filter = filter;
	self->filter_data = user_data;
}

void
ai_gui_keys_set_normal_func(AiGuiKeys *self, GFunc func, gpointer user_data)
{
	g_return_if_fail(self != NULL);
	self->normal_func = func;
	self->normal_data = user_data;
}

void
ai_gui_keys_reload(AiGuiKeys *self, AiConfig *config)
{
	g_autoptr(AiKeymap) fresh = NULL;
	g_auto(GStrv) lines = NULL;
	GList *problems;

	g_return_if_fail(self != NULL);
	g_return_if_fail(AI_IS_CONFIG(config));

	fresh = ai_keymap_new_from_config(config, "ai-gui", AI_KEYMAP_FRONTEND_DESKTOP);
	ai_actions_reset(self->actions);
	ai_keymap_set_profile(self->keymap, ai_keymap_get_profile(fresh));
	lines = ai_config_dup_bindings(config, "ai-gui");
	problems = ai_keymap_set_user_bindings(self->keymap, (const gchar * const *)lines);
	g_list_free_full(problems, g_free);
	ai_minibuffer_set_which_key_delay(self->minibuffer, ai_config_get_which_key_delay(config, "ai-gui"));
}

static GtkWidget *
minibuffer_label(const gchar *css_class)
{
	GtkWidget *label = gtk_label_new(NULL);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, css_class);
	return label;
}

static GtkWidget *
minibuffer_list(AiGuiKeys *self, const gchar *css_class)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkGesture *click = gtk_gesture_click_new();

	gtk_widget_add_css_class(box, css_class);
	g_signal_connect(click, "released", G_CALLBACK(on_match_released), self);
	gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(click));
	return box;
}

GtkWidget *
ai_gui_keys_wrap(AiGuiKeys *self, GtkWidget *content)
{
	GtkWidget *overlay = gtk_overlay_new();
	GtkEventController *scroll = gtk_event_controller_scroll_new(
		GTK_EVENT_CONTROLLER_SCROLL_VERTICAL | GTK_EVENT_CONTROLLER_SCROLL_DISCRETE);

	g_return_val_if_fail(self != NULL, content);

	self->root = g_object_new(GTK_TYPE_BOX, "orientation", GTK_ORIENTATION_VERTICAL,
		"accessible-role", GTK_ACCESSIBLE_ROLE_SEARCH_BOX, "focusable", TRUE,
		"valign", GTK_ALIGN_END, "visible", FALSE, NULL);
	gtk_widget_add_css_class(self->root, "ai-minibuffer");
	g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), self);
	gtk_widget_add_controller(self->root, scroll);

	self->list = minibuffer_list(self, "ai-minibuffer-list");
	self->note = minibuffer_label("ai-minibuffer-note");
	self->prompt_actions = minibuffer_list(self, "ai-minibuffer-actions");
	self->status = minibuffer_label("ai-minibuffer-status");
	/* the caret is near the end: cut the front of a long line */
	gtk_label_set_ellipsize(GTK_LABEL(self->status), PANGO_ELLIPSIZE_START);
	self->hints = minibuffer_label("ai-minibuffer-hints");
	gtk_label_set_wrap(GTK_LABEL(self->hints), TRUE);
	gtk_label_set_wrap_mode(GTK_LABEL(self->hints), PANGO_WRAP_WORD);

	gtk_box_append(GTK_BOX(self->root), self->list);
	gtk_box_append(GTK_BOX(self->root), self->note);
	gtk_box_append(GTK_BOX(self->root), self->prompt_actions);
	gtk_box_append(GTK_BOX(self->root), self->status);
	gtk_box_append(GTK_BOX(self->root), self->hints);

	gtk_overlay_set_child(GTK_OVERLAY(overlay), content);
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), self->root);
	g_object_add_weak_pointer(G_OBJECT(self->root), (gpointer *)&self->root);
	return overlay;
}

static void
texture_unref(gpointer data)
{
	if (data != NULL)
		g_object_unref(data);
}

AiGuiKeys *
ai_gui_keys_new(AdwApplicationWindow *window, AiConfig *config)
{
	AiGuiKeys *self;
	GtkEventController *bubble = gtk_event_controller_key_new();
	GtkGesture *click = gtk_gesture_click_new();

	g_return_val_if_fail(ADW_IS_APPLICATION_WINDOW(window), NULL);
	g_return_val_if_fail(AI_IS_CONFIG(config), NULL);

	self = g_new0(AiGuiKeys, 1);
	self->window = window;
	self->cancellable = g_cancellable_new();
	self->pictures = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, texture_unref);
	self->buttons = g_ptr_array_new_with_free_func(keys_button_free);
	self->keymap = ai_keymap_new_from_config(config, "ai-gui", AI_KEYMAP_FRONTEND_DESKTOP);
	self->minibuffer = ai_minibuffer_new();
	ai_minibuffer_set_which_key_delay(self->minibuffer, ai_config_get_which_key_delay(config, "ai-gui"));
	self->actions = ai_actions_new(self->minibuffer, self->keymap);

	g_signal_connect(self->minibuffer, "changed", G_CALLBACK(on_minibuffer_changed), self);
	g_signal_connect(self->keymap, "changed", G_CALLBACK(on_keymap_changed), self);

	self->im = gtk_im_multicontext_new();
	g_signal_connect(self->im, "commit", G_CALLBACK(on_im_commit), self);
	g_signal_connect(self->im, "preedit-changed", G_CALLBACK(on_im_preedit), self);

	self->capture = gtk_event_controller_key_new();
	gtk_event_controller_set_propagation_phase(self->capture, GTK_PHASE_CAPTURE);
	g_signal_connect(self->capture, "key-pressed", G_CALLBACK(on_key_pressed), self);
	gtk_widget_add_controller(GTK_WIDGET(window), self->capture);

	gtk_event_controller_set_propagation_phase(bubble, GTK_PHASE_BUBBLE);
	g_signal_connect(bubble, "key-pressed", G_CALLBACK(on_key_bubbled), self);
	gtk_widget_add_controller(GTK_WIDGET(window), bubble);

	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(click), GTK_PHASE_CAPTURE);
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
	g_signal_connect(click, "pressed", G_CALLBACK(on_window_pressed), self);
	gtk_widget_add_controller(GTK_WIDGET(window), GTK_EVENT_CONTROLLER(click));

	g_signal_connect(window, "notify::focus-widget", G_CALLBACK(on_focus_changed), self);
	g_signal_connect(window, "notify::is-active", G_CALLBACK(on_interrupted), self);
	g_signal_connect(window, "notify::visible-dialog", G_CALLBACK(on_interrupted), self);
	return self;
}

void
ai_gui_keys_free(AiGuiKeys *self)
{
	guint i;

	if (self == NULL)
		return;
	g_cancellable_cancel(self->cancellable);
	drop_composing(self);
	g_signal_handlers_disconnect_by_data(self->window, self);
	g_signal_handlers_disconnect_by_data(self->minibuffer, self);
	g_signal_handlers_disconnect_by_data(self->keymap, self);
	g_signal_handlers_disconnect_by_data(self->im, self);
	for (i = 0; i < self->buttons->len; i++)
	{
		KeysButton *button = g_ptr_array_index(self->buttons, i);

		if (button->button != NULL)
			g_signal_handlers_disconnect_by_data(button->button, self);
	}
	g_clear_weak_pointer(&self->before);
	g_clear_weak_pointer(&self->root);
	/* the controllers go with the window; until then they see nothing */
	g_signal_handlers_disconnect_by_data(self->capture, self);
	gtk_event_controller_key_set_im_context(GTK_EVENT_CONTROLLER_KEY(self->capture), NULL);
	{
		g_autoptr(GListModel) controllers = gtk_widget_observe_controllers(GTK_WIDGET(self->window));
		guint n = g_list_model_get_n_items(controllers);

		for (i = 0; i < n; i++)
		{
			g_autoptr(GObject) controller = g_list_model_get_item(controllers, i);

			g_signal_handlers_disconnect_by_data(controller, self);
		}
	}
	g_clear_object(&self->actions);
	g_clear_object(&self->minibuffer);
	g_clear_object(&self->keymap);
	g_clear_object(&self->im);
	g_clear_object(&self->cancellable);
	g_ptr_array_unref(self->buttons);
	g_hash_table_unref(self->pictures);
	g_free(self->preedit);
	g_free(self->announced);
	g_free(self);
}
