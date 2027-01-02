/*
 * ai-gui-composer.c - The message box
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * From the top: what waits for an answer, what is queued, a bar when a
 * secret was pasted, and the pill with the message in it and its controls
 * inside.  What is decided about the text is in gui/ai-gui-draft.c.
 */

#include <string.h>

#include "ai-gui-capture.h"
#include "ai-gui-composer.h"
#include "ai-gui-content.h"
#include "ai-gui-controls.h"
#include "ai-gui-draft.h"
#include "ai-gui-html.h"
#include "ai-gui-i18n.h"
#include "ai-gui-interaction.h"
#include "ai-gui-markdown.h"
#include "ai-gui-preview.h"
#include "ai-gui-queue.h"
#include "ai-gui-style.h"
#include "ai-gui-voice.h"

#define COMPLETION_MAX   (40)
#define ATTACHMENTS_MAX  (40)
#define HIGHLIGHT_MAX    (64 * 1024)
#define SECRET_TTL       (24 * 60 * 60)

/* One line of the completion list, wherever it comes from. */
typedef struct
{
	const gchar *category;
	const gchar *icon;
	gchar       *label;
	gchar       *detail;
	gchar       *origin;
	gchar       *insert;       /* what takes the place of the word */
	gchar       *thread;       /* a conversation: attached, not inserted */
	guint        start;        /* of the word, as its source counts it */
	gboolean     is_directory;
} Completion;

struct _AiGuiComposer
{
	GtkWidget parent_instance;

	GtkWidget *clamp;
	GtkWidget *dock;
	GtkWidget *strip;
	GtkWidget *secret_bar;
	GtkWidget *secret_label;
	GtkWidget *pill;
	GtkWidget *chips;
	GtkWidget *scroller;
	GtkWidget *view;
	GtkWidget *ghost;           /* the placeholder, or a next prompt */
	GtkWidget *dictation;
	GtkWidget *mode_button;
	GtkWidget *model_button;
	GtkWidget *model_label;
	GtkWidget *provider_drop;
	GtkWidget *model_drop;
	GtkWidget *effort_box;
	GtkWidget *meter;
	GtkWidget *send_button;
	GtkWidget *send_icon;
	GtkWidget *send_label;

	GtkWidget *popover;
	GtkWidget *popover_list;
	GtkWidget *popover_scroller;

	AiGuiSession *session;
	GPtrArray    *attachments;  /* AiAttachment */
	guint         loading;      /* files on their way in */
	GList        *blocks;       /* ready to be taken */
	gchar        *blocks_text;
	gboolean      preparing;
	gboolean      interrupt;     /* what is being sent ends the turn */
	AiAttachmentStore *store;
	GCancellable *cancellable;  /* for what is this widget's alone */

	AiGuiHistory *history;
	gchar        *secret_passed; /* the text somebody said may go as it is */
	gchar        *long_paste;    /* pasted and not attached: the bar asks */
	gchar        *long_redacted;
	gboolean      pasting;       /* one is being looked through */

	GPtrArray    *completions;  /* Completion */
	guint         completion_start;
	guint         completion_end;
	guint         completion_serial;
	GList        *threads;      /* AiThread rows, for '@' */
	gint64        threads_at;
	gboolean      threads_asked;
	GList        *requests;     /* AiForgeRequest, for '#' */
	GList        *issues;       /* AiIssue, of the forge and the trackers */
	gchar        *requests_directory;
	gint64        requests_at;
	guint         requests_asked;   /* lists still to come */
	AiCompletionResult *files;  /* the last directory that answered */
	gchar        *files_text;   /* the message it was about */
	guint         files_cursor;
	gchar        *files_wanted; /* what was asked for and has not answered */
	guint         files_wanted_cursor;

	GtkStringList *providers;
	GtkStringList *models;
	GCancellable  *models_cancellable;
	gchar         *pending_model;

	gchar   *preedit;
	gulong   busy_id;
	gulong   queue_id;
	gulong   suggest_id;
	guint    highlight_id;
	gboolean ghost_is_prompt;
	gboolean ghost_dismissed;
	gboolean busy;
	gboolean updating;
	gboolean syncing;
};

G_DEFINE_FINAL_TYPE(AiGuiComposer, ai_gui_composer, GTK_TYPE_WIDGET)

enum
{
	SIGNAL_SUBMIT,
	SIGNAL_STOP,
	SIGNAL_NOTICE,
	SIGNAL_DRAFT_CHANGED,
	SIGNAL_STASHES_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];
static const gchar *composer_while_busy = "queue";

static void composer_update_completion(AiGuiComposer *self);
static void composer_rebuild_chips(AiGuiComposer *self);
static void composer_load_models(AiGuiComposer *self);
static void composer_choose_files(AiGuiComposer *self);
static void composer_sync_button(AiGuiComposer *self);
static void composer_sync_ghost(AiGuiComposer *self);
static gboolean composer_check_secrets(AiGuiComposer *self);

static void
composer_notice(
	AiGuiComposer *self,
	const gchar   *format,
	...
) G_GNUC_PRINTF(2, 3);

static void
composer_notice(
	AiGuiComposer *self,
	const gchar   *format,
	...
){
	g_autofree gchar *text = NULL;
	va_list args;

	va_start(args, format);
	text = g_strdup_vprintf(format, args);
	va_end(args);
	g_signal_emit(self, signals[SIGNAL_NOTICE], 0, text);
}

void
ai_gui_composer_set_while_busy(const gchar *word)
{
	composer_while_busy = g_intern_string(word != NULL ? word : "queue");
}

gboolean
ai_gui_composer_take_interrupt(AiGuiComposer *self)
{
	gboolean interrupt;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), FALSE);
	interrupt = self->interrupt;
	self->interrupt = FALSE;
	return interrupt;
}

/* ================================================================
 * Attachments
 * ================================================================ */

static void
on_chip_removed(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;

	g_ptr_array_remove(self->attachments, g_object_get_data(G_OBJECT(button), "ai-attachment"));
	composer_rebuild_chips(self);
	gtk_widget_grab_focus(self->view);
}

static void
on_chip_opened(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;
	AiAttachment *attachment = g_object_get_data(G_OBJECT(button), "ai-attachment");
	GBytes *bytes = ai_attachment_get_bytes(attachment);

	if (ai_attachment_get_kind(attachment) == AI_ATTACHMENT_IMAGE && bytes != NULL)
	{
		g_autoptr(AiImageContent) image = ai_gui_content_image_from_bytes(bytes, NULL);

		if (image != NULL)
			ai_gui_preview_present_image(GTK_WIDGET(self), image, ai_attachment_get_name(attachment));
		return;
	}
	if (ai_attachment_get_kind(attachment) == AI_ATTACHMENT_TEXT && bytes != NULL)
	{
		g_autofree gchar *text = g_strndup(g_bytes_get_data(bytes, NULL), g_bytes_get_size(bytes));

		ai_gui_preview_present_text(GTK_WIDGET(self), ai_attachment_get_name(attachment), text);
		return;
	}
	if (ai_attachment_get_path(attachment) != NULL)
		ai_gui_preview_present_file(GTK_WIDGET(self), ai_attachment_get_path(attachment));
}

static const gchar *
attachment_icon(AiAttachmentKind kind)
{
	switch (kind)
	{
		case AI_ATTACHMENT_IMAGE: return "image-x-generic-symbolic";
		case AI_ATTACHMENT_PDF:   return "x-office-document-symbolic";
		case AI_ATTACHMENT_TEXT:  return "text-x-generic-symbolic";
		case AI_ATTACHMENT_OTHER:
		default:                  return "package-x-generic-symbolic";
	}
}

static void
composer_rebuild_chips(AiGuiComposer *self)
{
	GtkWidget *child;
	guint i;

	while ((child = gtk_widget_get_first_child(self->chips)) != NULL)
		adw_wrap_box_remove(ADW_WRAP_BOX(self->chips), child);
	for (i = 0; i < self->attachments->len; i++)
	{
		AiAttachment *attachment = g_ptr_array_index(self->attachments, i);
		g_autofree gchar *description = ai_attachment_dup_description(attachment);
		GtkWidget *chip = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
		GtkWidget *open = gtk_button_new();
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
		GtkWidget *face = NULL;
		GtkWidget *label;
		GtkWidget *remove;

		gtk_widget_add_css_class(chip, "ai-chip");

		/* The picture itself: four chips that say "image" are four chips
		 * nobody can tell apart. */
		if (ai_attachment_get_kind(attachment) == AI_ATTACHMENT_IMAGE && ai_attachment_get_bytes(attachment) != NULL)
		{
			g_autoptr(AiImageContent) image = ai_gui_content_image_from_bytes(ai_attachment_get_bytes(attachment), NULL);

			face = image != NULL ? ai_gui_preview_thumbnail(image, 26) : NULL;
		}
		if (face == NULL)
			face = gtk_image_new_from_icon_name(attachment_icon(ai_attachment_get_kind(attachment)));
		gtk_box_append(GTK_BOX(line), face);
		label = gtk_label_new(ai_attachment_get_name(attachment));
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_label_set_max_width_chars(GTK_LABEL(label), 22);
		gtk_box_append(GTK_BOX(line), label);
		gtk_button_set_child(GTK_BUTTON(open), line);
		gtk_widget_add_css_class(open, "flat");
		gtk_widget_set_tooltip_text(open, description);
		g_object_set_data(G_OBJECT(open), "ai-attachment", attachment);
		g_signal_connect(open, "clicked", G_CALLBACK(on_chip_opened), self);
		gtk_box_append(GTK_BOX(chip), open);

		remove = gtk_button_new_from_icon_name("window-close-symbolic");
		gtk_widget_add_css_class(remove, "flat");
		gtk_widget_add_css_class(remove, "ai-small-button");
		gtk_widget_set_tooltip_text(remove, _("Do not attach this"));
		g_object_set_data(G_OBJECT(remove), "ai-attachment", attachment);
		g_signal_connect(remove, "clicked", G_CALLBACK(on_chip_removed), self);
		gtk_box_append(GTK_BOX(chip), remove);
		adw_wrap_box_append(ADW_WRAP_BOX(self->chips), chip);
	}
	if (self->loading > 0)
	{
		GtkWidget *spinner = gtk_spinner_new();

		gtk_spinner_start(GTK_SPINNER(spinner));
		adw_wrap_box_append(ADW_WRAP_BOX(self->chips), spinner);
	}
	gtk_widget_set_visible(self->chips, self->attachments->len > 0 || self->loading > 0);
	composer_sync_button(self);
}

guint
ai_gui_composer_get_n_attachments(AiGuiComposer *self)
{
	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), 0);
	return self->attachments->len;
}

static gboolean
composer_may_attach(AiGuiComposer *self)
{
	if (self->attachments->len + self->loading < ATTACHMENTS_MAX)
		return TRUE;
	composer_notice(self, _("%d files is the most for one message. Send these first."), ATTACHMENTS_MAX);
	return FALSE;
}

static void
composer_take_attachment(
	AiGuiComposer *self,
	AiAttachment  *attachment
){
	g_ptr_array_add(self->attachments, attachment);
	composer_rebuild_chips(self);
}

void
ai_gui_composer_attach_bytes(
	AiGuiComposer *self,
	GBytes        *bytes,
	const gchar   *name
){
	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	g_return_if_fail(bytes != NULL);

	if (composer_may_attach(self))
		composer_take_attachment(self, ai_attachment_new_from_bytes(bytes, name));
}

void
ai_gui_composer_attach_blocks(
	AiGuiComposer *self,
	GList         *blocks
){
	guint n = 1;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	for (; blocks != NULL; blocks = blocks->next, n++)
	{
		if (AI_IS_IMAGE_CONTENT(blocks->data))
		{
			AiImage *image = ai_image_content_get_image(blocks->data);
			g_autofree gchar *name = g_strdup_printf("attachment-%u.png", n);

			if (image != NULL && ai_image_get_bytes(image) != NULL)
				ai_gui_composer_attach_bytes(self, ai_image_get_bytes(image), name);
		}
		else if (AI_IS_DOCUMENT_CONTENT(blocks->data))
		{
			GBytes *bytes = ai_document_content_get_bytes(blocks->data);

			if (bytes != NULL)
				ai_gui_composer_attach_bytes(self, bytes, ai_document_content_get_name(blocks->data));
		}
	}
}

static void
on_attachment_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	AiAttachment *attachment = ai_attachment_load_finish(result, &error);

	self->loading--;
	if (attachment == NULL)
	{
		/* Said, not logged: a silent refusal looks like a drag that
		 * missed the window. */
		composer_notice(self, "%s", error->message);
		composer_rebuild_chips(self);
		return;
	}
	composer_take_attachment(self, attachment);
}

static void
on_kind_known(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(source), result, NULL);
	g_autofree gchar *path = g_file_get_path(G_FILE(source));

	/* A folder is named and not read: what is in it is the agent's to
	 * look at. */
	if (info != NULL && g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY)
	{
		g_autofree gchar *mention = strchr(path, ' ') != NULL
			? g_strdup_printf("@\"%s/\"", path) : g_strdup_printf("@%s/", path);

		self->loading--;
		composer_rebuild_chips(self);
		ai_gui_composer_insert(self, mention);
		return;
	}
	ai_attachment_load_async(path, self->cancellable, on_attachment_loaded, g_object_ref(self));
}

void
ai_gui_composer_attach_file(
	AiGuiComposer *self,
	GFile         *file
){
	g_autofree gchar *path = NULL;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	g_return_if_fail(G_IS_FILE(file));

	path = g_file_get_path(file);
	if (path == NULL)
	{
		composer_notice(self, _("That is not a file on this machine."));
		return;
	}
	if (!composer_may_attach(self))
		return;
	self->loading++;
	composer_rebuild_chips(self);
	g_file_query_info_async(file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE, G_PRIORITY_DEFAULT,
		self->cancellable, on_kind_known, g_object_ref(self));
}

/* ================================================================
 * Pasting
 * ================================================================ */

typedef struct
{
	GdkTexture *texture;
} Encode;

static void
encode_thread(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	g_task_return_pointer(task, gdk_texture_save_to_png_bytes(data), (GDestroyNotify)g_bytes_unref);
}

static void
on_paste_encoded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiComposer *self = AI_GUI_COMPOSER(source);
	g_autoptr(GBytes) png = g_task_propagate_pointer(G_TASK(result), NULL);

	self->loading--;
	composer_rebuild_chips(self);
	if (png != NULL)
		ai_gui_composer_attach_bytes(self, png, "pasted.png");
}

static void
on_clipboard_texture(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GdkTexture) texture = gdk_clipboard_read_texture_finish(GDK_CLIPBOARD(source), result, NULL);
	g_autoptr(GTask) task = NULL;

	if (texture == NULL)
	{
		composer_notice(self, _("There is no picture on the clipboard."));
		return;
	}
	self->loading++;
	composer_rebuild_chips(self);
	task = g_task_new(self, NULL, on_paste_encoded, NULL);
	g_task_set_task_data(task, g_steal_pointer(&texture), g_object_unref);
	g_task_run_in_thread(task, encode_thread);
}

void
ai_gui_composer_paste_image(AiGuiComposer *self)
{
	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	if (composer_may_attach(self))
		gdk_clipboard_read_texture_async(gtk_widget_get_clipboard(GTK_WIDGET(self)), NULL,
			on_clipboard_texture, g_object_ref(self));
}

static void
on_clipboard_files(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	const GValue *value = gdk_clipboard_read_value_finish(GDK_CLIPBOARD(source), result, NULL);
	GSList *files;

	if (value == NULL)
		return;
	for (files = g_value_get_boxed(value); files != NULL; files = files->next)
		ai_gui_composer_attach_file(self, files->data);
}

/* A long text on its way to being a file.  It is looked through first: a
 * log or an .env is where a key is most likely to be, and nobody reads one
 * before pasting it. */
typedef struct
{
	gchar *text;
	gchar *redacted;
	guint  n_secrets;
} LongPaste;

static void
long_paste_free(gpointer data)
{
	LongPaste *paste = data;

	ai_secret_wipe(paste->text);
	g_free(paste->redacted);
	g_free(paste);
}

static void
long_paste_thread(
	GTask        *task,
	gpointer      source,
	gpointer      task_data,
	GCancellable *cancellable
){
	LongPaste *paste = task_data;
	GList *found = ai_secret_scan(paste->text);

	paste->n_secrets = g_list_length(found);
	if (found != NULL)
		paste->redacted = ai_secret_redact(paste->text);
	g_list_free_full(found, (GDestroyNotify)ai_secret_match_free);
	g_task_return_boolean(task, TRUE);
}

static void
composer_attach_long(
	AiGuiComposer *self,
	const gchar   *text
){
	composer_take_attachment(self, ai_attachment_new_from_text(text, "pasted.txt"));
	composer_notice(self, _("That was long, so it is attached as a file."));
}

static void
composer_drop_long(AiGuiComposer *self)
{
	g_clear_pointer(&self->long_paste, ai_secret_wipe);
	g_clear_pointer(&self->long_redacted, g_free);
	gtk_widget_set_visible(self->secret_bar, FALSE);
}

static void
on_long_paste_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiComposer *self = AI_GUI_COMPOSER(source);
	LongPaste *paste = g_task_get_task_data(G_TASK(result));

	self->pasting = FALSE;
	/* pasted into one conversation, and another is shown by now */
	if (self->session == NULL || self->session != user_data)
		return;
	if (paste->n_secrets == 0)
	{
		composer_attach_long(self, paste->text);
		return;
	}
	self->long_paste = g_steal_pointer(&paste->text);
	self->long_redacted = g_steal_pointer(&paste->redacted);
	{
		g_autofree gchar *words = paste->n_secrets == 1
			? g_strdup(_("The long text has something like a secret in it, and is not attached yet"))
			: g_strdup_printf(_("The long text has %u things like secrets in it, and is not attached yet"), paste->n_secrets);

		gtk_label_set_text(GTK_LABEL(self->secret_label), words);
	}
	gtk_widget_set_visible(self->secret_bar, TRUE);
}

static void
composer_take_long_paste(
	AiGuiComposer *self,
	const gchar   *text
){
	LongPaste *paste;
	g_autoptr(GTask) task = NULL;

	if (self->pasting || self->long_paste != NULL)
	{
		composer_notice(self, "%s", _("Say first what to do with the long text that was pasted before."));
		return;
	}
	if (!composer_may_attach(self))
		return;
	paste = g_new0(LongPaste, 1);
	paste->text = g_strdup(text);
	self->pasting = TRUE;
	/* The session is only compared, never used through this pointer. */
	task = g_task_new(self, NULL, on_long_paste_read, self->session);
	g_task_set_task_data(task, paste, long_paste_free);
	g_task_run_in_thread(task, long_paste_thread);
}

static void
on_clipboard_text(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autofree gchar *text = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(source), result, NULL);
	GtkTextBuffer *buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(self->view));

	if (text == NULL || *text == '\0')
		return;
	if (strlen(text) > AI_ATTACHMENT_PASTE_LIMIT)
	{
		/* A log in the message box is a message box nobody can use. */
		composer_take_long_paste(self, text);
		return;
	}
	gtk_text_buffer_begin_user_action(buffer);
	gtk_text_buffer_delete_selection(buffer, TRUE, TRUE);
	gtk_text_buffer_insert_at_cursor(buffer, text, -1);
	gtk_text_buffer_end_user_action(buffer);
	gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(self->view), gtk_text_buffer_get_insert(buffer));
	composer_check_secrets(self);
}

/* Every way of pasting comes through here: the key, the menu, the middle
 * of a keymap. */
static void
on_paste_clipboard(
	GtkTextView *view,
	gpointer     user_data
){
	AiGuiComposer *self = user_data;
	GdkClipboard *clipboard = gtk_widget_get_clipboard(GTK_WIDGET(view));
	GdkContentFormats *formats = gdk_clipboard_get_formats(clipboard);

	g_signal_stop_emission_by_name(view, "paste-clipboard");
	if (gdk_content_formats_contain_gtype(formats, GDK_TYPE_FILE_LIST))
		gdk_clipboard_read_value_async(clipboard, GDK_TYPE_FILE_LIST, G_PRIORITY_DEFAULT, NULL,
			on_clipboard_files, g_object_ref(self));
	else if (gdk_content_formats_contain_gtype(formats, G_TYPE_STRING))
		gdk_clipboard_read_text_async(clipboard, NULL, on_clipboard_text, g_object_ref(self));
	else if (gdk_content_formats_contain_gtype(formats, GDK_TYPE_TEXTURE))
		ai_gui_composer_paste_image(self);
}

/* ================================================================
 * A secret in it
 * ================================================================ */

/* %TRUE when there is none, or when it may go as it is. */
static gboolean
composer_check_secrets(AiGuiComposer *self)
{
	g_autofree gchar *text = ai_gui_composer_get_text(self);
	GList *found = NULL;
	gboolean clear;

	/* The bar is asking about a long text: that answer comes first. */
	if (self->long_paste != NULL)
		return FALSE;
	if (self->secret_passed == NULL || strcmp(self->secret_passed, text) != 0)
		found = ai_secret_scan(text);
	clear = found == NULL;
	if (!clear)
	{
		guint n = g_list_length(found);
		g_autofree gchar *words = n == 1
			? g_strdup_printf(_("This looks like a secret: %s"), ai_secret_match_get_name(found->data))
			: g_strdup_printf(_("%u things in here look like secrets"), n);

		gtk_label_set_text(GTK_LABEL(self->secret_label), words);
	}
	gtk_widget_set_visible(self->secret_bar, !clear);
	g_list_free_full(found, (GDestroyNotify)ai_secret_match_free);
	return clear;
}

static void
on_secured(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = ai_secret_vault_protect_finish(AI_SECRET_VAULT(source), result, &error);

	gtk_widget_set_sensitive(self->secret_bar, TRUE);
	if (text == NULL)
	{
		composer_notice(self, "%s", error->message);
		return;
	}
	if (self->long_paste != NULL)
	{
		composer_drop_long(self);
		composer_attach_long(self, text);
		return;
	}
	ai_gui_composer_set_text(self, text);
	g_set_str(&self->secret_passed, text);
	gtk_widget_set_visible(self->secret_bar, FALSE);
	composer_notice(self, _("It is in a file only you can read, and the message names the file."));
	gtk_widget_grab_focus(self->view);
}

/* One for the program, made when something is put in it.  A vault takes its
 * files along when it is freed, and a message names one that an agent reads
 * turns later: not the composer's, whose conversation can be closed and
 * opened again. */
static AiSecretVault *secret_files = NULL;

void
ai_gui_composer_forget_secrets(void)
{
	g_clear_object(&secret_files);
}

static void
on_secret_secure(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;
	g_autofree gchar *text = self->long_paste != NULL
		? g_strdup(self->long_paste) : ai_gui_composer_get_text(self);

	if (secret_files == NULL)
		secret_files = ai_secret_vault_new(NULL);
	gtk_widget_set_sensitive(self->secret_bar, FALSE);
	ai_secret_vault_protect_async(secret_files, text, SECRET_TTL, self->cancellable, on_secured, g_object_ref(self));
}

static void
on_secret_redact(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;
	g_autofree gchar *text = NULL;
	g_autofree gchar *redacted = NULL;

	if (self->long_paste != NULL)
	{
		redacted = g_steal_pointer(&self->long_redacted);
		composer_drop_long(self);
		composer_attach_long(self, redacted);
		return;
	}
	text = ai_gui_composer_get_text(self);
	redacted = ai_secret_redact(text);
	ai_gui_composer_set_text(self, redacted);
	gtk_widget_set_visible(self->secret_bar, FALSE);
	gtk_widget_grab_focus(self->view);
}

static void
on_secret_keep(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;

	if (self->long_paste != NULL)
	{
		g_autofree gchar *text = g_steal_pointer(&self->long_paste);

		composer_drop_long(self);
		composer_attach_long(self, text);
		return;
	}
	g_free(self->secret_passed);
	self->secret_passed = ai_gui_composer_get_text(self);
	gtk_widget_set_visible(self->secret_bar, FALSE);
	gtk_widget_grab_focus(self->view);
}

/* ================================================================
 * The text
 * ================================================================ */

static GtkTextBuffer *
composer_buffer(AiGuiComposer *self)
{
	return gtk_text_view_get_buffer(GTK_TEXT_VIEW(self->view));
}

gchar *
ai_gui_composer_get_text(AiGuiComposer *self)
{
	GtkTextIter start;
	GtkTextIter end;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);

	gtk_text_buffer_get_bounds(composer_buffer(self), &start, &end);
	return gtk_text_buffer_get_text(composer_buffer(self), &start, &end, FALSE);
}

/* Mentions, the command, code: recoloured once for each change. */
static gboolean
on_highlight(
	GtkWidget     *widget,
	GdkFrameClock *clock,
	gpointer       user_data
){
	AiGuiComposer *self = AI_GUI_COMPOSER(widget);
	GtkTextBuffer *buffer = composer_buffer(self);
	g_autofree gchar *text = ai_gui_composer_get_text(self);
	g_autoptr(AiRenderedText) shown = NULL;
	GtkTextIter start;
	GtkTextIter end;
	guint i;

	self->highlight_id = 0;
	gtk_text_buffer_get_bounds(buffer, &start, &end);
	gtk_text_buffer_remove_all_tags(buffer, &start, &end);
	if (strlen(text) > HIGHLIGHT_MAX)
		return G_SOURCE_REMOVE;
	shown = ai_gui_draft_highlight(text);
	for (i = 0; i < ai_rendered_text_get_n_spans(shown); i++)
	{
		guint at = 0;
		guint len = 0;
		AiStyleTag tag = AI_STYLE_DEFAULT;
		GtkTextTag *mark;
		const gchar *name;
		GdkRGBA colour;

		if (!ai_rendered_text_get_span(shown, i, &at, &len, &tag) || tag == AI_STYLE_DEFAULT)
			continue;
		name = ai_style_tag_to_string(tag);
		mark = gtk_text_tag_table_lookup(gtk_text_buffer_get_tag_table(buffer), name);
		if (mark == NULL)
			mark = gtk_text_buffer_create_tag(buffer, name, NULL);
		if (ai_gui_style_tag_colour(tag, &colour))
			g_object_set(mark, "foreground-rgba", &colour, NULL);
		if (tag == AI_STYLE_CODE || tag == AI_STYLE_DIM)
			g_object_set(mark, "family", "monospace", NULL);
		gtk_text_buffer_get_iter_at_offset(buffer, &start, (gint)g_utf8_pointer_to_offset(text, text + at));
		gtk_text_buffer_get_iter_at_offset(buffer, &end, (gint)g_utf8_pointer_to_offset(text, text + at + len));
		gtk_text_buffer_apply_tag(buffer, mark, &start, &end);
	}
	return G_SOURCE_REMOVE;
}

static void
composer_queue_highlight(AiGuiComposer *self)
{
	if (self->highlight_id == 0)
		self->highlight_id = gtk_widget_add_tick_callback(GTK_WIDGET(self), on_highlight, NULL, NULL);
}

void
ai_gui_composer_set_text(
	AiGuiComposer *self,
	const gchar   *text
){
	GtkTextIter end;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	self->updating = TRUE;
	gtk_text_buffer_set_text(composer_buffer(self), text != NULL ? text : "", -1);
	gtk_text_buffer_get_end_iter(composer_buffer(self), &end);
	gtk_text_buffer_place_cursor(composer_buffer(self), &end);
	self->updating = FALSE;
}

gchar *
ai_gui_composer_take_text(AiGuiComposer *self)
{
	gchar *text;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);

	text = ai_gui_composer_get_text(self);
	ai_gui_history_add(self->history, text);
	ai_gui_composer_set_text(self, "");
	g_clear_pointer(&self->secret_passed, g_free);
	gtk_widget_set_visible(self->secret_bar, FALSE);
	if (self->blocks_text != NULL && *self->blocks_text != '\0')
	{
		gchar *both = *text != '\0' ? g_strdup_printf("%s\n\n%s", text, self->blocks_text)
		                            : g_strdup(self->blocks_text);

		g_free(text);
		text = both;
	}
	g_clear_pointer(&self->blocks_text, g_free);
	return text;
}

GList *
ai_gui_composer_take_images(AiGuiComposer *self)
{
	GList *blocks;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);

	blocks = g_steal_pointer(&self->blocks);
	g_ptr_array_set_size(self->attachments, 0);
	composer_rebuild_chips(self);
	return blocks;
}

void
ai_gui_composer_insert(
	AiGuiComposer *self,
	const gchar   *text
){
	GtkTextBuffer *buffer;
	GtkTextIter iter;
	GtkTextIter before;
	g_autofree gchar *padded = NULL;
	gboolean space = FALSE;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	if (text == NULL || *text == '\0')
		return;
	buffer = composer_buffer(self);
	gtk_text_buffer_get_iter_at_mark(buffer, &iter, gtk_text_buffer_get_insert(buffer));
	before = iter;
	if (gtk_text_iter_backward_char(&before))
		space = !g_unichar_isspace(gtk_text_iter_get_char(&before));

	/* A mention run into the word before it is another word. */
	padded = g_strdup_printf("%s%s%s", space ? " " : "", text, g_str_has_suffix(text, "\n") ? "" : " ");
	gtk_text_buffer_insert(buffer, &iter, padded, -1);
	gtk_widget_grab_focus(self->view);
}

void
ai_gui_composer_quote(
	AiGuiComposer *self,
	AiQuote       *quote
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *draft = NULL;
	g_autofree gchar *all = NULL;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	g_return_if_fail(quote != NULL);

	text = ai_quote_format(quote, AI_EXPORT_FORMAT_MARKDOWN);
	g_strchomp(text);
	draft = ai_gui_composer_get_text(self);

	/* Under what is written, with an empty line for the comment: several
	 * quotations make a list of remarks. */
	g_strchomp(draft);
	all = g_strdup_printf("%s%s%s\n\n", draft, *draft != '\0' ? "\n\n" : "", text);
	ai_gui_composer_set_text(self, all);
	gtk_widget_grab_focus(self->view);
	gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(self->view), gtk_text_buffer_get_insert(composer_buffer(self)));
}

void
ai_gui_composer_focus(AiGuiComposer *self)
{
	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	gtk_widget_grab_focus(self->view);
}

/* ================================================================
 * Stashes: in the conversation's record, attachments and all
 * ================================================================ */

static void
composer_record_changed(AiGuiComposer *self)
{
	g_signal_emit_by_name(self->session, "save");
	g_signal_emit(self, signals[SIGNAL_STASHES_CHANGED], 0);
}

/* What is attached, as the record keeps it. */
static GList *
composer_dup_blocks(AiGuiComposer *self)
{
	GList *blocks = NULL;
	guint i;

	for (i = 0; i < self->attachments->len; i++)
	{
		AiAttachment *attachment = g_ptr_array_index(self->attachments, i);
		AiContentBlock *block = ai_attachment_to_content(attachment,
			ai_attachment_get_kind(attachment) == AI_ATTACHMENT_IMAGE ? AI_ATTACHMENT_AS_IMAGE : AI_ATTACHMENT_AS_DOCUMENT);

		if (block != NULL)
			blocks = g_list_append(blocks, block);
	}
	return blocks;
}

GList *
ai_gui_composer_list_stashes(AiGuiSession *session)
{
	AiThread *thread = session != NULL ? ai_gui_session_get_thread(session) : NULL;
	GList *list = NULL;
	guint i;

	for (i = 0; thread != NULL && i < ai_thread_get_n_stashes(thread); i++)
	{
		const gchar *text = NULL;

		if (ai_thread_get_stash(thread, i, NULL, &text, NULL, NULL))
			list = g_list_prepend(list, (gpointer)text);
	}
	return list;
}

gboolean
ai_gui_composer_stash(AiGuiComposer *self)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *name = NULL;
	GList *blocks;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), FALSE);

	text = ai_gui_composer_get_text(self);
	g_strstrip(text);
	if (self->session == NULL || (*text == '\0' && self->attachments->len == 0))
		return FALSE;
	blocks = composer_dup_blocks(self);
	name = ai_thread_add_stash(ai_gui_session_get_thread(self->session), NULL, text, blocks, g_get_real_time());
	g_list_free_full(blocks, g_object_unref);
	g_ptr_array_set_size(self->attachments, 0);
	composer_rebuild_chips(self);
	ai_gui_composer_set_text(self, "");
	composer_record_changed(self);
	return TRUE;
}

gboolean
ai_gui_composer_take_stash(
	AiGuiComposer *self,
	guint          index
){
	AiThread *thread;
	g_autofree gchar *name = NULL;
	g_autofree gchar *text = NULL;
	const gchar *kept_name = NULL;
	const gchar *kept_text = NULL;
	GList *blocks = NULL;
	guint n;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), FALSE);

	thread = self->session != NULL ? ai_gui_session_get_thread(self->session) : NULL;
	n = thread != NULL ? ai_thread_get_n_stashes(thread) : 0;
	if (index >= n || !ai_thread_get_stash(thread, n - 1 - index, &kept_name, &kept_text, &blocks, NULL))
		return FALSE;
	name = g_strdup(kept_name);
	text = g_strdup(kept_text);

	/* What is being written changes places with it, and is not lost. */
	ai_gui_composer_stash(self);
	ai_thread_remove_stash(thread, name);
	ai_gui_composer_set_text(self, text);
	ai_gui_composer_attach_blocks(self, blocks);
	g_list_free_full(blocks, g_object_unref);
	gtk_widget_grab_focus(self->view);
	composer_record_changed(self);
	return TRUE;
}

gboolean
ai_gui_composer_pop_stash(AiGuiComposer *self)
{
	return ai_gui_composer_take_stash(self, 0);
}

/* ================================================================
 * Sending
 * ================================================================ */

static AiGuiDraftAction
composer_action(
	AiGuiComposer *self,
	gboolean       alternate,
	const gchar   *while_busy
){
	g_autofree gchar *text = ai_gui_composer_get_text(self);
	AiPromptQueue *queue = self->session != NULL ? ai_gui_session_get_queue(self->session) : NULL;
	AiGuiDraftState state = { 0 };

	g_strstrip(text);
	state.busy = self->busy;
	state.has_files = self->attachments->len > 0 || self->loading > 0;
	state.has_content = *text != '\0' || state.has_files;
	state.is_command = *text == '/';
	state.can_steer = self->busy && ai_gui_session_can_steer(self->session);
	state.while_busy = while_busy;
	state.alternate = alternate;
	state.queued = queue != NULL ? ai_prompt_queue_get_length(queue) : 0;
	state.queue_paused = queue != NULL && ai_prompt_queue_get_paused(queue);
	return ai_gui_draft_decide(&state);
}

static void
composer_sync_button(AiGuiComposer *self)
{
	AiGuiDraftAction action = composer_action(self, FALSE, composer_while_busy);
	g_autofree gchar *words = NULL;
	const gchar *label = NULL;

	gtk_image_set_from_icon_name(GTK_IMAGE(self->send_icon), ai_gui_draft_action_icon(action));
	if (action == AI_GUI_DRAFT_STEER)
		label = _("Steer");
	else if (action == AI_GUI_DRAFT_QUEUE)
		label = _("Queue");
	else if (action == AI_GUI_DRAFT_INTERRUPT)
		label = _("Interrupt");
	else if (action == AI_GUI_DRAFT_RESUME)
		label = _("Resume");
	gtk_label_set_text(GTK_LABEL(self->send_label), label != NULL ? label : "");
	gtk_widget_set_visible(self->send_label, label != NULL);
	if (action == AI_GUI_DRAFT_STEER || action == AI_GUI_DRAFT_QUEUE || action == AI_GUI_DRAFT_INTERRUPT)
	{
		AiGuiDraftAction other = composer_action(self, TRUE, composer_while_busy);

		words = other != action
			? g_strdup_printf(_("%s (Enter). Alt+Enter: %s"), ai_gui_draft_action_label(action), ai_gui_draft_action_label(other))
			: g_strdup_printf(_("%s (Enter)"), ai_gui_draft_action_label(action));
	}
	else
	{
		words = g_strdup(ai_gui_draft_action_label(action));
	}
	gtk_widget_set_tooltip_text(self->send_button, words);
	gtk_widget_set_sensitive(self->send_button, action != AI_GUI_DRAFT_NOTHING && !self->preparing);
	if (action == AI_GUI_DRAFT_STOP)
		gtk_widget_add_css_class(self->send_button, "ai-send-stop");
	else
		gtk_widget_remove_css_class(self->send_button, "ai-send-stop");
}

static void
on_blocks_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	GList *blocks = NULL;
	gchar *text = NULL;

	self->preparing = FALSE;
	gtk_widget_set_sensitive(self->view, TRUE);
	if (!ai_attachment_store_prepare_finish(AI_ATTACHMENT_STORE(source), result, &blocks, &text, &error))
	{
		composer_sync_button(self);
		composer_notice(self, "%s", error->message);
		return;
	}
	g_list_free_full(self->blocks, g_object_unref);
	self->blocks = blocks;
	g_free(self->blocks_text);
	self->blocks_text = text;
	g_signal_emit(self, signals[SIGNAL_SUBMIT], 0);
	gtk_widget_grab_focus(self->view);
}

/* To the window, which sends it or puts it in the queue.  What is
 * attached is made ready first: copied out of the way of an edit, and in
 * the form this provider takes. */
static void
composer_submit(AiGuiComposer *self)
{
	GList *files = NULL;
	guint i;

	if (self->attachments->len == 0)
	{
		g_signal_emit(self, signals[SIGNAL_SUBMIT], 0);
		return;
	}
	if (self->store == NULL)
		self->store = ai_attachment_store_new(NULL);
	for (i = self->attachments->len; i > 0; i--)
		files = g_list_prepend(files, g_ptr_array_index(self->attachments, i - 1));
	self->preparing = TRUE;
	gtk_widget_set_sensitive(self->view, FALSE);
	composer_sync_button(self);
	ai_attachment_store_prepare_async(self->store, files,
		self->session != NULL && AI_IS_PROVIDER(ai_gui_session_get_provider(self->session))
			? AI_PROVIDER(ai_gui_session_get_provider(self->session)) : NULL,
		self->session != NULL ? ai_gui_session_get_working_directory(self->session) : NULL,
		self->cancellable, on_blocks_ready, g_object_ref(self));
	g_list_free(files);
}

void
ai_gui_composer_steer(
	AiGuiComposer *self,
	const gchar   *text
){
	g_autoptr(GError) error = NULL;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	g_return_if_fail(text != NULL);

	if (self->session == NULL || *text == '\0')
		return;
	/* A refusal is queued by the session, and nothing else is: an answer
	 * that did not come is not a no. */
	if (self->busy && *text != '/')
		ai_gui_session_steer(self->session, text);
	else if (!ai_gui_session_send(self->session, text, NULL, &error))
		composer_notice(self, "%s", error != NULL ? error->message : _("It could not be queued."));
}

static void
composer_perform(
	AiGuiComposer    *self,
	AiGuiDraftAction  action
){
	if (self->preparing)
		return;
	if (self->loading > 0 || self->pasting)
	{
		composer_notice(self, _("A file is still being read."));
		return;
	}
	switch (action)
	{
		case AI_GUI_DRAFT_STOP:
			g_signal_emit(self, signals[SIGNAL_STOP], 0);
			return;
		case AI_GUI_DRAFT_RESUME:
			ai_gui_session_resume_queue(self->session);
			composer_sync_button(self);
			return;
		case AI_GUI_DRAFT_NOTHING:
			return;
		case AI_GUI_DRAFT_SEND:
		case AI_GUI_DRAFT_QUEUE:
		case AI_GUI_DRAFT_STEER:
		case AI_GUI_DRAFT_INTERRUPT:
		default:
			break;
	}
	if (!composer_check_secrets(self))
	{
		gtk_widget_add_css_class(self->secret_bar, "ai-secret-held");
		return;
	}
	gtk_widget_remove_css_class(self->secret_bar, "ai-secret-held");
	if (action == AI_GUI_DRAFT_STEER)
	{
		g_autofree gchar *text = ai_gui_composer_take_text(self);

		ai_gui_composer_steer(self, text);
		return;
	}
	self->interrupt = action == AI_GUI_DRAFT_INTERRUPT;
	composer_submit(self);
}

void
ai_gui_composer_send(
	AiGuiComposer *self,
	gboolean       alternate
){
	AiGuiDraftAction action;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	action = composer_action(self, alternate, composer_while_busy);

	/* Enter in an empty box does not stop anything: only the button and
	 * the key for it do. */
	if (action != AI_GUI_DRAFT_STOP)
		composer_perform(self, action);
}

void
ai_gui_composer_send_into_turn(AiGuiComposer *self)
{
	AiGuiDraftAction action;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	action = composer_action(self, FALSE, "steer");
	if (action != AI_GUI_DRAFT_STOP)
		composer_perform(self, action);
}

void
ai_gui_composer_queue(AiGuiComposer *self)
{
	AiGuiDraftAction action;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));
	action = composer_action(self, FALSE, composer_while_busy);
	if (action == AI_GUI_DRAFT_STEER || action == AI_GUI_DRAFT_INTERRUPT)
		action = AI_GUI_DRAFT_QUEUE;
	if (action != AI_GUI_DRAFT_STOP)
		composer_perform(self, action);
}

static void
on_send_clicked(
	GtkButton *button,
	gpointer   user_data
){
	composer_perform(user_data, composer_action(user_data, FALSE, composer_while_busy));
}

/* ================================================================
 * Completion
 * ================================================================ */

static void
completion_free(gpointer data)
{
	Completion *item = data;

	g_free(item->label);
	g_free(item->detail);
	g_free(item->origin);
	g_free(item->insert);
	g_free(item->thread);
	g_free(item);
}

/* GtkTextIter counts characters and everything else here counts bytes:
 * the two conversions live in these two functions. */
static guint
composer_cursor_bytes(
	AiGuiComposer  *self,
	gchar         **out_text
){
	GtkTextIter cursor;
	gchar *text = ai_gui_composer_get_text(self);
	guint offset;

	gtk_text_buffer_get_iter_at_mark(composer_buffer(self), &cursor,
		gtk_text_buffer_get_insert(composer_buffer(self)));
	offset = (guint)(g_utf8_offset_to_pointer(text, gtk_text_iter_get_offset(&cursor)) - text);
	*out_text = text;
	return offset;
}

static void
composer_replace_bytes(
	AiGuiComposer *self,
	const gchar   *text,
	guint          from,
	guint          to,
	const gchar   *replacement
){
	GtkTextBuffer *buffer = composer_buffer(self);
	GtkTextIter start;
	GtkTextIter end;

	gtk_text_buffer_get_iter_at_offset(buffer, &start, (gint)g_utf8_pointer_to_offset(text, text + from));
	gtk_text_buffer_get_iter_at_offset(buffer, &end, (gint)g_utf8_pointer_to_offset(text, text + to));
	self->updating = TRUE;
	gtk_text_buffer_begin_user_action(buffer);
	gtk_text_buffer_delete(buffer, &start, &end);
	gtk_text_buffer_insert(buffer, &start, replacement, -1);
	gtk_text_buffer_end_user_action(buffer);
	self->updating = FALSE;
}

static void
composer_hide_completion(AiGuiComposer *self)
{
	g_ptr_array_set_size(self->completions, 0);
	gtk_popover_popdown(GTK_POPOVER(self->popover));
}

static gboolean
composer_completion_visible(AiGuiComposer *self)
{
	return self->completions->len > 0 && gtk_widget_get_visible(self->popover);
}

/* ---- another conversation, as a file ---- */

static void
on_thread_loaded(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(AiThread) thread = ai_thread_store_load_finish(AI_THREAD_STORE(source), result, &error);
	g_autoptr(AiTranscript) transcript = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *title = NULL;
	guint i;

	self->loading--;
	composer_rebuild_chips(self);
	if (thread == NULL)
	{
		composer_notice(self, "%s", error->message);
		return;
	}
	transcript = ai_transcript_new();
	for (i = 0; i < ai_thread_get_n_blocks(thread); i++)
	{
		g_autoptr(AiViewBlock) block = ai_thread_dup_view_block(thread, i);

		if (block != NULL)
			ai_transcript_append(transcript, block);
	}
	text = ai_transcript_export(transcript, AI_EXPORT_FORMAT_MARKDOWN);
	g_object_get(thread, "title", &title, NULL);
	name = g_strdup_printf("%s.md", title != NULL && *title != '\0' ? title : "conversation");
	g_strdelimit(name, "/\\", '-');
	composer_take_attachment(self, ai_attachment_new_from_text(text, name));
}

static void
composer_accept_completion(
	AiGuiComposer *self,
	guint          index
){
	g_autofree gchar *text = NULL;
	g_autofree gchar *insert = NULL;
	g_autofree gchar *thread = NULL;
	Completion *item;
	gboolean again;

	if (index >= self->completions->len)
		return;
	item = g_ptr_array_index(self->completions, index);
	composer_cursor_bytes(self, &text);

	/* A folder is a step and not an answer: the cursor stays in it. */
	insert = item->is_directory ? g_strdup(item->insert) : g_strdup_printf("%s ", item->insert);
	again = item->is_directory;
	thread = g_strdup(item->thread);
	composer_replace_bytes(self, text, item->start,
		MIN(self->completion_end, (guint)strlen(text)), insert);
	composer_hide_completion(self);
	if (thread != NULL && composer_may_attach(self))
	{
		g_autoptr(AiThreadStore) store = ai_thread_store_new(NULL);

		self->loading++;
		composer_rebuild_chips(self);
		ai_thread_store_load_async(store, thread, self->cancellable, on_thread_loaded, g_object_ref(self));
	}
	if (again)
		composer_update_completion(self);
}

static void
on_candidate_activated(
	GtkListBox    *list,
	GtkListBoxRow *row,
	gpointer       user_data
){
	composer_accept_completion(user_data, (guint)gtk_list_box_row_get_index(row));
}

/* The first of each kind has its kind above it. */
static void
on_completion_header(
	GtkListBoxRow *row,
	GtkListBoxRow *before,
	gpointer       user_data
){
	const gchar *category = g_object_get_data(G_OBJECT(row), "ai-category");
	GtkWidget *label;

	if (before != NULL && g_strcmp0(category, g_object_get_data(G_OBJECT(before), "ai-category")) == 0)
	{
		gtk_list_box_row_set_header(row, NULL);
		return;
	}
	label = gtk_label_new(category);
	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "ai-completion-category");
	gtk_list_box_row_set_header(row, label);
}

static void
composer_show_completions(AiGuiComposer *self)
{
	GtkWidget *child;
	guint i;
	GtkTextIter at;
	GdkRectangle where;
	gint x = 0;
	gint y = 0;
	graphene_point_t point;

	while ((child = gtk_widget_get_first_child(self->popover_list)) != NULL)
		gtk_list_box_remove(GTK_LIST_BOX(self->popover_list), child);
	if (self->completions->len == 0)
	{
		composer_hide_completion(self);
		return;
	}
	for (i = 0; i < self->completions->len; i++)
	{
		Completion *item = g_ptr_array_index(self->completions, i);
		GtkWidget *row = gtk_list_box_row_new();
		GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
		GtkWidget *icon = gtk_image_new_from_icon_name(item->icon);
		GtkWidget *label = gtk_label_new(item->label);

		gtk_widget_add_css_class(icon, "ai-dim");
		gtk_box_append(GTK_BOX(line), icon);
		gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
		gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_MIDDLE);
		gtk_box_append(GTK_BOX(line), label);
		if (item->detail != NULL && *item->detail != '\0')
		{
			label = gtk_label_new(item->detail);
			gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
			gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
			gtk_widget_set_hexpand(label, TRUE);
			gtk_widget_add_css_class(label, "ai-caption");
			gtk_box_append(GTK_BOX(line), label);
		}
		if (item->origin != NULL && *item->origin != '\0')
		{
			/* Beside the description, not in it: with the two joined, the
			 * part that tells two commands of one name apart is the first
			 * to be cut off. */
			label = gtk_label_new(item->origin);
			gtk_widget_add_css_class(label, "ai-caption");
			gtk_box_append(GTK_BOX(line), label);
		}
		gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), line);
		g_object_set_data(G_OBJECT(row), "ai-category", (gpointer)item->category);
		gtk_list_box_append(GTK_LIST_BOX(self->popover_list), row);
	}
	gtk_list_box_select_row(GTK_LIST_BOX(self->popover_list),
		gtk_list_box_get_row_at_index(GTK_LIST_BOX(self->popover_list), 0));

	/* By the word, and as wide as the window lets it be. */
	gtk_text_buffer_get_iter_at_mark(composer_buffer(self), &at, gtk_text_buffer_get_insert(composer_buffer(self)));
	gtk_text_view_get_iter_location(GTK_TEXT_VIEW(self->view), &at, &where);
	gtk_text_view_buffer_to_window_coords(GTK_TEXT_VIEW(self->view), GTK_TEXT_WINDOW_WIDGET, where.x, where.y, &x, &y);
	point = GRAPHENE_POINT_INIT((gfloat)x, (gfloat)y);
	if (gtk_widget_compute_point(self->view, GTK_WIDGET(self), &point, &point))
	{
		where.x = (gint)point.x;
		where.y = (gint)point.y;
		where.width = 1;
		gtk_popover_set_pointing_to(GTK_POPOVER(self->popover), &where);
	}
	gtk_widget_set_size_request(self->popover_scroller, CLAMP(gtk_widget_get_width(GTK_WIDGET(self)) - 60, 240, 460), -1);
	gtk_popover_popup(GTK_POPOVER(self->popover));
}

static Completion *
completion_add(
	AiGuiComposer *self,
	const gchar   *category,
	const gchar   *icon,
	const gchar   *label,
	const gchar   *detail,
	const gchar   *insert
){
	Completion *item;

	if (self->completions->len >= COMPLETION_MAX)
		return NULL;
	item = g_new0(Completion, 1);
	item->category = category;
	item->icon = icon;
	item->label = g_strdup(label);
	item->detail = g_strdup(detail);
	item->insert = g_strdup(insert);
	item->start = self->completion_start;
	g_ptr_array_add(self->completions, item);
	return item;
}

static gboolean
matches(
	const gchar *query,
	const gchar *a,
	const gchar *b
){
	g_autofree gchar *needle = g_utf8_casefold(query, -1);
	g_autofree gchar *first = g_utf8_casefold(a != NULL ? a : "", -1);
	g_autofree gchar *second = g_utf8_casefold(b != NULL ? b : "", -1);

	return *needle == '\0' || strstr(first, needle) != NULL || strstr(second, needle) != NULL;
}

/* ---- what comes from elsewhere, asked for once and kept a while ---- */

static void
on_threads_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	GList *list = ai_thread_store_list_finish(AI_THREAD_STORE(source), result, NULL);

	g_list_free_full(self->threads, g_object_unref);
	self->threads = list;
	self->threads_at = g_get_monotonic_time();
	self->threads_asked = FALSE;
	if (gtk_widget_get_mapped(GTK_WIDGET(self)))
		composer_update_completion(self);
}

static void
composer_want_threads(AiGuiComposer *self)
{
	g_autoptr(AiThreadStore) store = NULL;

	if (self->threads_asked ||
	    (self->threads_at > 0 && g_get_monotonic_time() - self->threads_at < 60 * G_USEC_PER_SEC))
		return;
	self->threads_asked = TRUE;
	store = ai_thread_store_new(NULL);
	ai_thread_store_list_async(store, self->cancellable, on_threads_listed, g_object_ref(self));
}

static void
composer_took_list(AiGuiComposer *self)
{
	self->requests_at = g_get_monotonic_time();
	self->requests_asked--;
	if (gtk_widget_get_mapped(GTK_WIDGET(self)))
		composer_update_completion(self);
}

static void
on_requests_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	GList *list = ai_forge_list_requests_finish(AI_FORGE(source), result, &error);

	if (error != NULL)
		g_debug("ai-gui: no requests to offer: %s", error->message);
	g_list_free_full(self->requests, g_object_unref);
	self->requests = list;
	composer_took_list(self);
}

static void
take_issues(AiGuiComposer *self, GList *list, GError *error)
{
	if (error != NULL)
		g_debug("ai-gui: no issues to offer: %s", error->message);
	self->issues = g_list_concat(self->issues, list);
	composer_took_list(self);
}

static void
on_issues_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	GList *list = ai_forge_list_issues_finish(AI_FORGE(source), result, &error);

	take_issues(self, list, error);
}

static void
on_tracker_listed(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GError) error = NULL;
	GList *list = ai_issue_tracker_search_finish(AI_ISSUE_TRACKER(source), result, &error);

	take_issues(self, list, error);
}

static gboolean
is_set(const gchar *name)
{
	const gchar *value = g_getenv(name);

	return value != NULL && *value != '\0';
}

static void
composer_want_tracker(
	AiGuiComposer  *self,
	AiIssueTracker *tracker
){
	self->requests_asked++;
	ai_issue_tracker_search_async(tracker, NULL, 50, self->cancellable, on_tracker_listed, g_object_ref(self));
	g_object_unref(tracker);
}

/* A process and the network: only once '#' was typed, and not again for
 * five minutes. */
static void
composer_want_requests(AiGuiComposer *self)
{
	const gchar *directory = self->session != NULL ? ai_gui_session_get_working_directory(self->session) : NULL;
	g_autoptr(AiForge) forge = NULL;

	if (directory == NULL || self->requests_asked > 0)
		return;
	if (g_strcmp0(directory, self->requests_directory) == 0 && self->requests_at > 0 &&
	    g_get_monotonic_time() - self->requests_at < 300 * G_USEC_PER_SEC)
		return;
	g_list_free_full(g_steal_pointer(&self->issues), g_object_unref);
	if (g_strcmp0(directory, self->requests_directory) != 0)
	{
		g_list_free_full(self->requests, g_object_unref);
		self->requests = NULL;
	}
	g_set_str(&self->requests_directory, directory);
	self->requests_asked = 2;
	forge = ai_forge_new(directory);
	ai_forge_list_requests_async(forge, "open", self->cancellable, on_requests_listed, g_object_ref(self));
	ai_forge_list_issues_async(forge, "open", self->cancellable, on_issues_listed, g_object_ref(self));
	if (is_set("JIRA_URL"))
		composer_want_tracker(self, AI_ISSUE_TRACKER(ai_jira_tracker_new(NULL, NULL, NULL)));
	if (is_set("LINEAR_API_KEY"))
		composer_want_tracker(self, AI_ISSUE_TRACKER(ai_linear_tracker_new(NULL, NULL)));
}

/* ---- files: a directory is read on a worker ---- */

/* They are not for the next message: a turn may have made more by then. */
static void
composer_drop_files(AiGuiComposer *self)
{
	g_clear_object(&self->files);
	g_clear_pointer(&self->files_text, g_free);
	g_clear_pointer(&self->files_wanted, g_free);
}

static void
on_files(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	GWeakRef *ref = user_data;
	g_autoptr(AiGuiComposer) self = g_weak_ref_get(ref);
	g_autoptr(AiCompletionResult) found = ai_completion_context_query_finish(AI_COMPLETION_CONTEXT(source), result, NULL);

	g_weak_ref_clear(ref);
	g_free(ref);
	/* A later one is on its way, or this is another conversation's. */
	if (self == NULL || found == NULL || self->session == NULL ||
	    ai_gui_session_get_completion(self->session) != AI_COMPLETION_CONTEXT(source))
		return;
	g_set_object(&self->files, found);
	g_free(self->files_text);
	self->files_text = g_steal_pointer(&self->files_wanted);
	self->files_cursor = self->files_wanted_cursor;
	if (gtk_widget_get_mapped(GTK_WIDGET(self)))
		composer_update_completion(self);
}

static void
composer_want_files(
	AiGuiComposer *self,
	const gchar   *text,
	guint          cursor
){
	GWeakRef *ref;

	if (g_strcmp0(text, self->files_text) == 0 && cursor == self->files_cursor)
		return;
	if (g_strcmp0(text, self->files_wanted) == 0 && cursor == self->files_wanted_cursor)
		return;
	g_set_str(&self->files_wanted, text);
	self->files_wanted_cursor = cursor;
	ref = g_new0(GWeakRef, 1);
	g_weak_ref_init(ref, self);
	ai_completion_context_query_async(ai_gui_session_get_completion(self->session), text, cursor, self->cancellable, on_files, ref);
}

/* Until the directory answers, those of the last answer that still fit:
 * the list does not blink at every letter. */
static void
composer_add_files(
	AiGuiComposer *self,
	const gchar   *text,
	guint          cursor
){
	g_autofree gchar *fragment = NULL;
	guint start;
	guint n = 0;
	guint i;

	if (self->files == NULL || ai_completion_result_get_kind(self->files) != AI_COMPLETION_PATH)
		return;
	start = ai_completion_result_get_start(self->files);
	if (start == 0 || start > cursor || cursor > strlen(text) || text[start - 1] != '@' ||
	    strncmp(text, self->files_text, start) != 0)
		return;
	fragment = g_strndup(text + start, cursor - start);
	self->completion_start = start;
	self->completion_end = cursor;
	for (i = 0; i < ai_completion_result_get_n_items(self->files) && n < COMPLETION_MAX - 10; i++)
	{
		const AiCompletionItem *file = ai_completion_result_get_item(self->files, i);
		Completion *item;

		if (!g_str_has_prefix(file->text, fragment))
			continue;
		item = completion_add(self, _("Files"), file->is_directory ? "folder-symbolic" : "text-x-generic-symbolic",
			file->display, NULL, file->text);
		if (item != NULL)
			item->is_directory = file->is_directory;
		n++;
	}
}

static void
composer_update_completion(AiGuiComposer *self)
{
	g_autofree gchar *text = NULL;
	g_autofree gchar *query = NULL;
	g_autoptr(AiCompletionResult) library = NULL;
	AiCompletionContext *context;
	guint cursor;
	guint start = 0;
	gchar trigger;
	GList *at;

	if (self->session == NULL || self->updating)
		return;
	g_ptr_array_set_size(self->completions, 0);
	cursor = composer_cursor_bytes(self, &text);
	trigger = ai_gui_draft_trigger(text, cursor, &start, &query);
	self->completion_start = start;
	self->completion_end = cursor;
	if (trigger != '@')
		composer_drop_files(self);

	if (trigger == '#')
	{
		composer_want_requests(self);
		for (at = self->requests; at != NULL; at = at->next)
		{
			AiForgeRequest *request = at->data;
			g_autofree gchar *number = g_strdup_printf("#%u", ai_forge_request_get_number(request));
			g_autofree gchar *insert = g_strdup_printf("%s (%s)", number, ai_forge_request_get_url(request));

			if (matches(query, number + 1, ai_forge_request_get_title(request)))
				completion_add(self, _("Pull requests"), "emblem-shared-symbolic", number,
					ai_forge_request_get_title(request), insert);
		}
		for (at = self->issues; at != NULL; at = at->next)
		{
			const gchar *key = ai_issue_get_key(at->data);
			const gchar *title = ai_issue_get_title(at->data);
			g_autofree gchar *shown = g_ascii_isdigit(key[0]) ? g_strconcat("#", key, NULL) : g_strdup(key);
			g_autofree gchar *insert = g_strdup_printf("%s (%s)", shown, ai_issue_get_url(at->data));

			if (matches(query, key, title))
				completion_add(self, _("Issues"), "checkbox-symbolic", shown, title, insert);
		}
		composer_show_completions(self);
		return;
	}

	context = ai_gui_session_get_completion(self->session);
	/* A command is looked up in memory; a path is a directory to read. */
	if (context != NULL && text[0] == '/')
		library = ai_completion_context_query(context, text, cursor);
	else if (context != NULL && trigger == '@')
	{
		composer_want_files(self, text, cursor);
		composer_add_files(self, text, cursor);
	}
	if (library != NULL && ai_completion_result_get_kind(library) != AI_COMPLETION_NONE)
	{
		guint n = MIN(ai_completion_result_get_n_items(library), COMPLETION_MAX - 10);
		guint i;

		self->completion_start = ai_completion_result_get_start(library);
		self->completion_end = ai_completion_result_get_end(library);
		for (i = 0; i < n; i++)
		{
			const gchar *insert = NULL;
			const gchar *display = NULL;
			const gchar *detail = NULL;
			const gchar *origin = NULL;
			Completion *item;

			if (!ai_completion_result_get_item_fields(library, i, &insert, &display, &detail, &origin, NULL))
				continue;
			item = completion_add(self, _("Commands"), "utilities-terminal-symbolic", display, detail, insert);
			if (item != NULL)
				item->origin = g_strdup(origin);
		}
	}
	if (trigger == '@' && strchr(query, '/') == NULL)
	{
		AiBrigade *brigade = ai_conversation_get_brigade(ai_gui_session_get_conversation(self->session));
		guint n = 0;

		self->completion_start = start;
		self->completion_end = cursor;
		if (brigade != NULL)
		{
			g_autoptr(GList) agents = ai_brigade_list(brigade);

			for (at = agents; at != NULL; at = at->next)
			{
				const gchar *id = ai_agent_get_id(at->data);

				if (matches(query, id, ai_agent_get_description(at->data)))
					completion_add(self, _("Agents"), "system-users-symbolic", id,
						ai_agent_get_description(at->data), id);
			}
		}
		composer_want_threads(self);
		for (at = self->threads; at != NULL && n < 8; at = at->next)
		{
			AiThread *thread = at->data;
			g_autofree gchar *title = NULL;
			g_autofree gchar *when = NULL;
			g_autofree gchar *insert = NULL;
			Completion *item;

			g_object_get(thread, "title", &title, NULL);
			if (title == NULL || *title == '\0' || !matches(query, title, NULL) ||
			    g_strcmp0(ai_thread_get_id(thread), ai_gui_session_get_id(self->session)) == 0)
				continue;
			when = ai_view_format_time(ai_thread_get_updated(thread), 0);
			insert = g_strdup_printf("the conversation \"%s\" (attached)", title);
			item = completion_add(self, _("Conversations"), "chat-message-new-symbolic", title, when, insert);
			if (item != NULL)
				item->thread = g_strdup(ai_thread_get_id(thread));
			n++;
		}
	}
	composer_show_completions(self);
}

static void
composer_move_selection(
	AiGuiComposer *self,
	gint           delta
){
	GtkListBox *list = GTK_LIST_BOX(self->popover_list);
	GtkListBoxRow *selected = gtk_list_box_get_selected_row(list);
	gint n = (gint)self->completions->len;
	gint index = selected != NULL ? gtk_list_box_row_get_index(selected) : 0;
	GtkListBoxRow *next = gtk_list_box_get_row_at_index(list, (index + delta + n) % n);
	GtkAdjustment *adjustment = gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(self->popover_scroller));
	graphene_rect_t bounds;

	if (next == NULL)
		return;
	gtk_list_box_select_row(list, next);

	/* Kept on screen by hand: a list only scrolls for a focus that it
	 * does not have, since the caret stays in the message. */
	if (gtk_widget_compute_bounds(GTK_WIDGET(next), self->popover_list, &bounds))
		gtk_adjustment_clamp_page(adjustment, bounds.origin.y - 24.0, bounds.origin.y + bounds.size.height);
}

/* ================================================================
 * The ghost: what could be said next
 * ================================================================ */

static void
composer_sync_ghost(AiGuiComposer *self)
{
	const gchar *next = NULL;
	gboolean empty = gtk_text_buffer_get_char_count(composer_buffer(self)) == 0 &&
		(self->preedit == NULL || *self->preedit == '\0');

	if (self->session != NULL && !self->busy && !self->ghost_dismissed)
		next = ai_conversation_get_suggested_prompt(ai_gui_session_get_conversation(self->session));
	self->ghost_is_prompt = next != NULL && *next != '\0';
	if (self->ghost_is_prompt)
	{
		g_autofree gchar *line = g_strdup_printf(_("%s   (Tab)"), next);

		g_strdelimit(line, "\r\n", ' ');
		gtk_label_set_text(GTK_LABEL(self->ghost), line);
	}
	else
	{
		gtk_label_set_text(GTK_LABEL(self->ghost), self->busy ? _("Add to this turn, or queue what comes next")
			: _("Message, @ for context, / for commands"));
	}
	gtk_widget_set_visible(self->ghost, empty);
}

static gboolean
composer_take_ghost(AiGuiComposer *self)
{
	const gchar *next;

	if (!self->ghost_is_prompt || !gtk_widget_get_visible(self->ghost))
		return FALSE;
	next = ai_conversation_get_suggested_prompt(ai_gui_session_get_conversation(self->session));
	if (next == NULL)
		return FALSE;
	ai_gui_composer_set_text(self, next);
	return TRUE;
}

/* ================================================================
 * Keys
 * ================================================================ */

static void
composer_history_step(
	AiGuiComposer *self,
	gint           delta
){
	g_autofree gchar *draft = ai_gui_composer_get_text(self);
	g_autofree gchar *text = g_strdup(ai_gui_history_step(self->history, delta, draft));

	if (text != NULL)
		ai_gui_composer_set_text(self, text);
}

/* A new line that goes on with what the last one was. */
static void
composer_new_line(AiGuiComposer *self)
{
	GtkTextBuffer *buffer = composer_buffer(self);
	GtkTextIter start;
	GtkTextIter cursor;
	g_autofree gchar *all = NULL;
	g_autofree gchar *line = NULL;
	g_autofree gchar *next = NULL;
	guint remove = 0;
	guint offset = composer_cursor_bytes(self, &all);

	gtk_text_buffer_get_iter_at_mark(buffer, &cursor, gtk_text_buffer_get_insert(buffer));
	gtk_text_buffer_begin_user_action(buffer);
	if (gtk_text_iter_ends_line(&cursor) && !gtk_text_buffer_get_has_selection(buffer) &&
	    !ai_gui_draft_in_fence(all, offset))
	{
		start = cursor;
		gtk_text_iter_set_line_offset(&start, 0);
		line = gtk_text_buffer_get_text(buffer, &start, &cursor, FALSE);
		next = ai_gui_draft_continue_line(line, &remove);
	}
	if (remove > 0)
	{
		start = cursor;
		gtk_text_iter_backward_chars(&start, (gint)g_utf8_strlen(line, remove));
		gtk_text_buffer_delete(buffer, &start, &cursor);
	}
	else
	{
		gtk_text_buffer_delete_selection(buffer, TRUE, TRUE);
		gtk_text_buffer_insert_at_cursor(buffer, "\n", 1);
		if (next != NULL)
			gtk_text_buffer_insert_at_cursor(buffer, next, -1);
	}
	gtk_text_buffer_end_user_action(buffer);
	gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(self->view), gtk_text_buffer_get_insert(buffer));
}

static void
on_preedit_changed(
	GtkTextView *view,
	const gchar *preedit,
	gpointer     user_data
){
	AiGuiComposer *self = user_data;

	g_set_str(&self->preedit, preedit);
	composer_sync_ghost(self);
}

static gboolean
on_key_pressed(
	GtkEventControllerKey *controller,
	guint                  keyval,
	guint                  keycode,
	GdkModifierType        state,
	gpointer               user_data
){
	AiGuiComposer *self = user_data;
	gboolean shift = (state & GDK_SHIFT_MASK) != 0;
	gboolean control = (state & GDK_CONTROL_MASK) != 0;
	gboolean alt = (state & GDK_ALT_MASK) != 0;
	gboolean empty = gtk_text_buffer_get_char_count(composer_buffer(self)) == 0;
	GtkTextIter cursor;

	/* A half-written character belongs to the input method. */
	if (self->preedit != NULL && *self->preedit != '\0')
		return GDK_EVENT_PROPAGATE;

	if (composer_completion_visible(self))
	{
		switch (keyval)
		{
			case GDK_KEY_Escape:
				composer_hide_completion(self);
				return GDK_EVENT_STOP;
			case GDK_KEY_Down:
				composer_move_selection(self, 1);
				return GDK_EVENT_STOP;
			case GDK_KEY_Up:
				composer_move_selection(self, -1);
				return GDK_EVENT_STOP;
			case GDK_KEY_Tab:
			case GDK_KEY_Return:
			case GDK_KEY_KP_Enter:
			{
				GtkListBoxRow *selected = gtk_list_box_get_selected_row(GTK_LIST_BOX(self->popover_list));

				if (shift || control || alt)
					break;
				composer_accept_completion(self, selected != NULL ? (guint)gtk_list_box_row_get_index(selected) : 0);
				return GDK_EVENT_STOP;
			}
			default:
				break;
		}
	}
	switch (keyval)
	{
		case GDK_KEY_Tab:
			if (shift || control || alt)
				return GDK_EVENT_PROPAGATE;
			if (empty && composer_take_ghost(self))
				return GDK_EVENT_STOP;
			composer_update_completion(self);
			return composer_completion_visible(self);
		case GDK_KEY_Right:
			return empty && !shift && !control && !alt && composer_take_ghost(self);
		case GDK_KEY_Return:
		case GDK_KEY_KP_Enter:
		{
			g_autofree gchar *text = NULL;
			guint offset;

			if (control)
			{
				ai_gui_composer_send(self, FALSE);
				return GDK_EVENT_STOP;
			}
			if (alt)
			{
				ai_gui_composer_send(self, TRUE);
				return GDK_EVENT_STOP;
			}
			offset = composer_cursor_bytes(self, &text);

			/* In a fence that is open, a line is what is meant. */
			if (shift || ai_gui_draft_in_fence(text, offset))
				composer_new_line(self);
			else
				ai_gui_composer_send(self, FALSE);
			return GDK_EVENT_STOP;
		}
		case GDK_KEY_Up:
		case GDK_KEY_Down:
			gtk_text_buffer_get_iter_at_mark(composer_buffer(self), &cursor,
				gtk_text_buffer_get_insert(composer_buffer(self)));
			/* The newest in the queue first: it was the last thing said. */
			if (keyval == GDK_KEY_Up && empty && !control && !shift && !alt && self->session != NULL &&
			    ai_prompt_queue_get_length(ai_gui_session_get_queue(self->session)) > 0)
			{
				g_signal_emit_by_name(self->strip, "edit",
					ai_prompt_queue_get_length(ai_gui_session_get_queue(self->session)) - 1);
				return GDK_EVENT_STOP;
			}
			if (control || (!shift && !alt && ((keyval == GDK_KEY_Up && empty) ||
				(ai_gui_history_step(self->history, 0, NULL) != NULL &&
				 (keyval == GDK_KEY_Up ? gtk_text_iter_get_line(&cursor) == 0 : gtk_text_iter_is_end(&cursor))))))
			{
				composer_history_step(self, keyval == GDK_KEY_Up ? -1 : 1);
				return GDK_EVENT_STOP;
			}
			return GDK_EVENT_PROPAGATE;
		case GDK_KEY_Escape:
			if (ai_gui_composer_quit(self))
				return GDK_EVENT_STOP;
			return GDK_EVENT_PROPAGATE;
		default:
			return GDK_EVENT_PROPAGATE;
	}
}

gboolean
ai_gui_composer_quit(AiGuiComposer *self)
{
	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), FALSE);

	if (ai_gui_dictation_cancel(AI_GUI_DICTATION(self->dictation)))
		return TRUE;
	if (composer_completion_visible(self))
	{
		composer_hide_completion(self);
		return TRUE;
	}
	if (self->long_paste != NULL)
	{
		composer_drop_long(self);
		composer_notice(self, "%s", _("The long text was not attached."));
		return TRUE;
	}
	if (self->ghost_is_prompt && gtk_widget_get_visible(self->ghost))
	{
		self->ghost_dismissed = TRUE;
		composer_sync_ghost(self);
		return TRUE;
	}
	return FALSE;
}

static void
on_buffer_changed(
	GtkTextBuffer *buffer,
	gpointer       user_data
){
	AiGuiComposer *self = user_data;

	composer_sync_ghost(self);
	composer_queue_highlight(self);
	composer_sync_button(self);
	if (gtk_widget_get_visible(self->secret_bar))
		composer_check_secrets(self);
	if (!self->updating)
	{
		ai_gui_history_reset(self->history);
		composer_update_completion(self);
	}
	g_signal_emit(self, signals[SIGNAL_DRAFT_CHANGED], 0);
}

/* ================================================================
 * Files: choosing and dropping
 * ================================================================ */

static void
on_files_chosen(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;
	g_autoptr(GListModel) files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(source), result, NULL);
	guint i;

	for (i = 0; files != NULL && i < g_list_model_get_n_items(files); i++)
	{
		g_autoptr(GFile) file = g_list_model_get_item(files, i);

		ai_gui_composer_attach_file(self, file);
	}
}

static void
composer_choose_files(AiGuiComposer *self)
{
	g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));

	gtk_file_dialog_set_title(dialog, _("Attach files"));
	if (self->session != NULL)
	{
		g_autoptr(GFile) directory = g_file_new_for_path(ai_gui_session_get_working_directory(self->session));

		gtk_file_dialog_set_initial_folder(dialog, directory);
	}
	gtk_file_dialog_open_multiple(dialog, GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, NULL,
		on_files_chosen, g_object_ref(self));
}

static void
on_captured(
	GBytes       *png,
	const GError *error,
	gpointer      user_data
){
	g_autoptr(AiGuiComposer) self = user_data;

	if (png != NULL)
		ai_gui_composer_attach_bytes(self, png, "window.png");
	else if (error != NULL)
		composer_notice(self, "%s", error->message);
}

static void
on_attach_row(
	GtkButton *button,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;
	const gchar *what = g_object_get_data(G_OBJECT(button), "ai-what");
	GtkWidget *popover = gtk_widget_get_ancestor(GTK_WIDGET(button), GTK_TYPE_POPOVER);
	GtkRoot *root = gtk_widget_get_root(GTK_WIDGET(self));

	gtk_popover_popdown(GTK_POPOVER(popover));
	if (g_strcmp0(what, "files") == 0)
		composer_choose_files(self);
	else if (g_strcmp0(what, "clipboard") == 0)
		ai_gui_composer_paste_image(self);
	else
		ai_gui_capture_window(GTK_IS_WINDOW(root) ? GTK_WINDOW(root) : NULL, on_captured, g_object_ref(self));
}

static gboolean
on_drop(
	GtkDropTarget *target,
	const GValue  *value,
	gdouble        x,
	gdouble        y,
	gpointer       user_data
){
	AiGuiComposer *self = user_data;

	if (G_VALUE_HOLDS(value, GDK_TYPE_FILE_LIST))
	{
		GSList *files;

		for (files = g_value_get_boxed(value); files != NULL; files = files->next)
			ai_gui_composer_attach_file(self, files->data);
		return TRUE;
	}
	if (G_VALUE_HOLDS(value, G_TYPE_FILE))
	{
		ai_gui_composer_attach_file(self, g_value_get_object(value));
		return TRUE;
	}
	if (G_VALUE_HOLDS(value, GDK_TYPE_TEXTURE))
	{
		g_autoptr(GTask) task = g_task_new(self, NULL, on_paste_encoded, NULL);

		if (!composer_may_attach(self))
			return FALSE;
		self->loading++;
		composer_rebuild_chips(self);
		g_task_set_task_data(task, g_value_dup_object(value), g_object_unref);
		g_task_run_in_thread(task, encode_thread);
		return TRUE;
	}
	if (G_VALUE_HOLDS(value, G_TYPE_STRING))
	{
		ai_gui_composer_insert(self, g_value_get_string(value));
		composer_check_secrets(self);
		return TRUE;
	}
	return FALSE;
}

/* ================================================================
 * Provider and model, per question
 * ================================================================ */

/*
 * The pickers choose where the *next* question goes.
 *
 * Nothing is switched while they are being used: a provider switch mid
 * turn would move the conversation out from under a reply that is still
 * arriving. The window applies the selection immediately before it
 * sends, which is what makes "per question" true rather than
 * approximately true.
 */

static guint
composer_string_position(
	GtkStringList *list,
	const gchar   *text
){
	guint n = g_list_model_get_n_items(G_LIST_MODEL(list));
	guint i;

	if (text == NULL)
		return GTK_INVALID_LIST_POSITION;

	for (i = 0; i < n; i++)
	{
		if (g_strcmp0(gtk_string_list_get_string(list, i), text) == 0)
			return i;
	}

	return GTK_INVALID_LIST_POSITION;
}

const gchar *
ai_gui_composer_get_selected_provider(AiGuiComposer *self)
{
	guint selected;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);

	selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(self->provider_drop));

	if (selected == GTK_INVALID_LIST_POSITION)
		return NULL;

	return gtk_string_list_get_string(self->providers, selected);
}

const gchar *
ai_gui_composer_get_selected_model(AiGuiComposer *self)
{
	guint selected;

	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);

	selected = gtk_drop_down_get_selected(GTK_DROP_DOWN(self->model_drop));

	if (selected == GTK_INVALID_LIST_POSITION)
		return NULL;

	return gtk_string_list_get_string(self->models, selected);
}

/* Replace the whole list rather than splice: the previous provider's
 * models must not survive into the next provider's menu even for the
 * moment before the answer arrives. */
static void
composer_set_models(
	AiGuiComposer      *self,
	const gchar *const *names,
	const gchar        *selected
){
	guint position;

	self->syncing = TRUE;
	gtk_string_list_splice(self->models, 0,
		g_list_model_get_n_items(G_LIST_MODEL(self->models)), names);

	/*
	 * A model the provider does not advertise is still the model this
	 * session is on -- `--set model=...`, or a list that simply does not
	 * include it. Dropping it would silently move the next question to
	 * whatever happened to be first.
	 */
	if (selected != NULL && *selected != '\0' &&
	    composer_string_position(self->models, selected) ==
		    GTK_INVALID_LIST_POSITION)
	{
		gtk_string_list_append(self->models, selected);
	}

	position = composer_string_position(self->models, selected);
	gtk_drop_down_set_selected(GTK_DROP_DOWN(self->model_drop),
		position != GTK_INVALID_LIST_POSITION ? position : 0);
	self->syncing = FALSE;

	gtk_widget_set_sensitive(self->model_drop,
		g_list_model_get_n_items(G_LIST_MODEL(self->models)) > 0);
}

static void
on_models_ready(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	AiGuiComposer *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autofree gchar *wanted = g_strdup(self->pending_model);
	GList *models;
	GList *iter;

	models = ai_provider_list_models_finish(AI_PROVIDER(source), result,
	                                        &error);

	if (error != NULL)
	{
		/*
		 * g_debug: a provider that cannot list models is an absent CLI,
		 * a missing key or no network -- none of them this program's
		 * bug, and the picker still offers the current model.
		 */
		g_debug("ai-gui: cannot list models: %s", error->message);
	}

	for (iter = models; iter != NULL; iter = iter->next)
		g_ptr_array_add(names, g_strdup(iter->data));

	g_list_free_full(models, g_free);
	g_ptr_array_add(names, NULL);

	composer_set_models(self, (const gchar * const *)names->pdata, wanted);
	g_object_unref(self);
}

static void
composer_load_models(AiGuiComposer *self)
{
	g_autoptr(AiConfig) config = NULL;
	g_autoptr(GError) error = NULL;
	GObject *provider;
	const gchar *name = ai_gui_composer_get_selected_provider(self);
	const gchar *current[] = { NULL };

	g_cancellable_cancel(self->models_cancellable);
	g_clear_object(&self->models_cancellable);
	self->models_cancellable = g_cancellable_new();

	if (name == NULL)
		return;

	/*
	 * A throwaway provider object, because the session has not switched
	 * yet and must not be switched merely to populate a menu.
	 */
	config = ai_config_new();
	provider = ai_provider_factory_new_from_string(name, config, &error);

	if (provider == NULL)
	{
		g_debug("ai-gui: cannot build %s to list its models: %s", name,
		        error != NULL ? error->message : "unknown");
		composer_set_models(self, current, self->pending_model);
		return;
	}

	/*
	 * Not every provider implements the listing vfunc -- claude-tmux
	 * does not -- and ai_provider_list_models_async() answers a missing
	 * one with a critical, which is fatal under fatal-warnings. Asking
	 * the interface first is the check.
	 */
	if (AI_PROVIDER_GET_IFACE(AI_PROVIDER(provider))->list_models_async == NULL)
	{
		composer_set_models(self, current, self->pending_model);
		g_object_unref(provider);
		return;
	}

	ai_provider_list_models_async(AI_PROVIDER(provider),
	                              self->models_cancellable, on_models_ready,
	                              g_object_ref(self));
	g_object_unref(provider);
}

static void
on_provider_selected(
	GObject    *drop,
	GParamSpec *pspec,
	gpointer    user_data
){
	AiGuiComposer *self = user_data;

	if (self->syncing)
		return;

	/* The session's model is meaningless on another provider, so the
	 * menu starts from that provider's own default. */
	g_clear_pointer(&self->pending_model, g_free);
	composer_load_models(self);
}

void
ai_gui_composer_sync_model(AiGuiComposer *self)
{
	const gchar *provider;
	guint position;

	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	if (self->session == NULL)
		return;

	provider = ai_gui_session_get_provider_id(self->session);
	position = composer_string_position(self->providers, provider);

	self->syncing = TRUE;
	gtk_drop_down_set_selected(GTK_DROP_DOWN(self->provider_drop),
		position != GTK_INVALID_LIST_POSITION ? position : 0);
	self->syncing = FALSE;

	g_clear_pointer(&self->pending_model, g_free);
	self->pending_model = g_strdup(ai_gui_session_get_model(self->session));
	composer_load_models(self);
}

/* What the button says: the model, and the provider when it is another
 * than the session's. */
static void
composer_sync_model_label(AiGuiComposer *self)
{
	const gchar *provider = ai_gui_composer_get_selected_provider(self);
	const gchar *model = ai_gui_composer_get_selected_model(self);
	g_autofree gchar *tip = NULL;
	const gchar *effort = self->session != NULL ? ai_gui_session_get_effort(self->session) : NULL;

	gtk_label_set_text(GTK_LABEL(self->model_label),
		model != NULL && *model != '\0' ? model : provider != NULL ? provider : _("Model"));
	tip = g_strdup_printf("%s%s%s%s%s", provider != NULL ? provider : "",
		model != NULL ? " \xc2\xb7 " : "", model != NULL ? model : "",
		effort != NULL ? " \xc2\xb7 effort " : "", effort != NULL ? effort : "");
	gtk_widget_set_tooltip_text(self->model_button, tip);
}

static void
on_model_selected(
	GObject    *drop,
	GParamSpec *pspec,
	gpointer    user_data
){
	composer_sync_model_label(user_data);
}

static void
on_effort_toggled(
	GtkToggleButton *button,
	gpointer         user_data
){
	AiGuiComposer *self = user_data;

	if (self->syncing || self->session == NULL || !gtk_toggle_button_get_active(button))
		return;
	{
		g_autoptr(GError) error = NULL;

		if (!ai_gui_session_set_effort(self->session, gtk_button_get_label(GTK_BUTTON(button)), &error))
			composer_notice(self, "%s", error != NULL ? error->message : _("This provider does not take that effort."));
	}
	composer_sync_model_label(self);
}

static void
on_model_open(
	GtkWidget *popover,
	gpointer   user_data
){
	AiGuiComposer *self = user_data;
	const gchar *effort = self->session != NULL ? ai_gui_session_get_effort(self->session) : NULL;
	GtkWidget *child;

	self->syncing = TRUE;
	for (child = gtk_widget_get_first_child(self->effort_box); child != NULL; child = gtk_widget_get_next_sibling(child))
		gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(child),
			g_strcmp0(gtk_button_get_label(GTK_BUTTON(child)), effort) == 0);
	self->syncing = FALSE;
}

/* ================================================================
 * The queue above the box
 * ================================================================ */

static void
on_queue_edit(
	AiGuiQueueStrip *strip,
	guint            index,
	gpointer         user_data
){
	AiGuiComposer *self = user_data;
	AiPromptQueue *queue = ai_gui_session_get_queue(self->session);
	GList *images = NULL;
	g_autofree gchar *text = g_strdup(ai_prompt_queue_get(queue, index, &images));

	if (text == NULL)
		return;
	if (ai_gui_composer_stash(self))
		composer_notice(self, _("Your draft is put aside: it comes back with the stash."));
	ai_gui_composer_attach_blocks(self, images);
	ai_prompt_queue_remove(queue, index);
	composer_rebuild_chips(self);
	ai_gui_composer_set_text(self, text);
	gtk_widget_grab_focus(self->view);
}

static void
on_queue_send_now(
	AiGuiQueueStrip *strip,
	guint            index,
	gpointer         user_data
){
	AiGuiComposer *self = user_data;
	AiPromptQueue *queue = ai_gui_session_get_queue(self->session);
	GList *images = NULL;
	g_autofree gchar *text = g_strdup(ai_prompt_queue_get(queue, index, &images));

	if (text == NULL)
		return;
	if (self->busy && images == NULL && *text != '/' && ai_gui_session_can_steer(self->session))
	{
		ai_prompt_queue_remove(queue, index);
		ai_gui_composer_steer(self, text);
		return;
	}
	/* It cannot go into this turn: then it is the next one. */
	ai_gui_queue_move(queue, index, 0);
	if (self->busy)
		composer_notice(self, _("It is next: this turn cannot take it."));
	else
		ai_gui_session_resume_queue(self->session);
}

/* ================================================================
 * Session binding
 * ================================================================ */

static void
on_busy_notify(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	ai_gui_composer_set_busy(user_data, ai_gui_session_get_busy(AI_GUI_SESSION(object)));
}

static void
on_suggestion(
	GObject    *object,
	GParamSpec *pspec,
	gpointer    user_data
){
	AiGuiComposer *self = user_data;

	self->ghost_dismissed = FALSE;
	composer_sync_ghost(self);
}

/* The prompts of the conversation, so the arrow works after a restart. */
static void
composer_fill_history(AiGuiComposer *self)
{
	AiTranscript *transcript = ai_gui_session_get_transcript(self->session);
	guint i;

	g_clear_pointer(&self->history, ai_gui_history_free);
	self->history = ai_gui_history_new();
	for (i = 0; i < ai_transcript_get_n_blocks(transcript); i++)
	{
		AiViewBlock *block = ai_transcript_get_block(transcript, i);

		if (AI_IS_VIEW_TURN_BLOCK(block))
			ai_gui_history_add(self->history, ai_view_turn_block_get_text(AI_VIEW_TURN_BLOCK(block)));
	}
}

static void
composer_unbind(AiGuiComposer *self)
{
	AiConversation *conversation;

	if (self->session == NULL)
		return;
	conversation = ai_gui_session_get_conversation(self->session);
	g_clear_signal_handler(&self->busy_id, self->session);
	g_clear_signal_handler(&self->queue_id, ai_gui_session_get_queue(self->session));
	g_clear_signal_handler(&self->suggest_id, conversation);
}

static void
attachments_free(gpointer data)
{
	g_ptr_array_unref(data);
}

void
ai_gui_composer_set_session(
	AiGuiComposer *self,
	AiGuiSession  *session
){
	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	if (self->session == session)
		return;

	/* The draft and its files belong to the conversation they were meant
	 * for. */
	if (self->session != NULL)
	{
		composer_unbind(self);
		g_object_set_data_full(G_OBJECT(self->session), "ai-gui-draft", ai_gui_composer_get_text(self), g_free);
		g_object_set_data_full(G_OBJECT(self->session), "ai-gui-draft-files",
			g_steal_pointer(&self->attachments), attachments_free);
		self->attachments = g_ptr_array_new_with_free_func(g_object_unref);
	}
	composer_hide_completion(self);
	composer_drop_long(self);
	g_set_object(&self->session, session);
	composer_drop_files(self);
	self->ghost_dismissed = FALSE;
	if (session != NULL)
	{
		g_autofree gchar *draft = g_strdup(g_object_get_data(G_OBJECT(session), "ai-gui-draft"));
		GPtrArray *files = g_object_steal_data(G_OBJECT(session), "ai-gui-draft-files");

		if (files != NULL)
		{
			g_ptr_array_unref(self->attachments);
			self->attachments = files;
		}
		ai_gui_waiting_watch_session(ai_gui_waiting_get_default(), session);
		if (ai_conversation_get_executor(ai_gui_session_get_conversation(session)) != NULL)
			ai_gui_html_watch(ai_conversation_get_executor(ai_gui_session_get_conversation(session)));
		composer_fill_history(self);
		ai_gui_composer_set_text(self, draft);
		self->busy_id = g_signal_connect(session, "notify::busy", G_CALLBACK(on_busy_notify), self);
		self->queue_id = g_signal_connect_swapped(ai_gui_session_get_queue(session), "notify",
			G_CALLBACK(composer_sync_button), self);
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(ai_gui_session_get_conversation(session)), "suggested-prompt") != NULL)
			self->suggest_id = g_signal_connect(ai_gui_session_get_conversation(session), "notify::suggested-prompt",
				G_CALLBACK(on_suggestion), self);
		ai_gui_composer_set_busy(self, ai_gui_session_get_busy(session));
	}
	else
	{
		ai_gui_composer_set_text(self, "");
		ai_gui_composer_set_busy(self, FALSE);
	}
	ai_gui_interaction_dock_set_owner(AI_GUI_INTERACTION_DOCK(self->dock), (GObject *)session);
	ai_gui_queue_strip_set_session(AI_GUI_QUEUE_STRIP(self->strip), session);
	ai_gui_control_set_session(self->mode_button, session);
	ai_gui_control_set_session(self->meter, session);
	composer_rebuild_chips(self);
	ai_gui_composer_sync_model(self);
	composer_sync_model_label(self);
}

AiGuiSession *
ai_gui_composer_get_session(AiGuiComposer *self)
{
	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);
	return self->session;
}

void
ai_gui_composer_set_busy(
	AiGuiComposer *self,
	gboolean       busy
){
	g_return_if_fail(AI_GUI_IS_COMPOSER(self));

	self->busy = busy;
	composer_sync_button(self);
	composer_sync_ghost(self);
}

GtkWidget *
ai_gui_composer_get_dock(AiGuiComposer *self)
{
	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);
	return self->dock;
}

GtkWidget *
ai_gui_composer_get_dictation(AiGuiComposer *self)
{
	g_return_val_if_fail(AI_GUI_IS_COMPOSER(self), NULL);
	return self->dictation;
}

static void
on_child_notice(
	GtkWidget   *child,
	const gchar *text,
	gpointer     user_data
){
	g_signal_emit(user_data, signals[SIGNAL_NOTICE], 0, text);
}

static void
on_dictated(
	AiGuiDictation *dictation,
	const gchar    *text,
	gpointer        user_data
){
	ai_gui_composer_insert(user_data, text);
}

/* ================================================================
 * GObject
 * ================================================================ */

const gchar *
ai_gui_composer_css(void)
{
	return
	".ai-composer { padding: 0 2px 4px 2px; }\n"
	".ai-pill { background-color: @card_bg_color; color: @card_fg_color; border: 1px solid alpha(@window_fg_color, 0.12);"
	" border-radius: 22px; padding: 4px; box-shadow: 0 1px 3px alpha(black, 0.08); transition: border-color 150ms; }\n"
	".ai-pill:focus-within { border-color: alpha(@accent_bg_color, 0.65); }\n"
	".ai-pill:drop(active) { border-color: @accent_bg_color; box-shadow: inset 0 0 0 1px @accent_bg_color; }\n"
	".ai-pill textview, .ai-pill textview > text { background: none; }\n"
	".ai-ghost { color: alpha(@window_fg_color, 0.5); padding: 9px 14px 0 14px; }\n"
	".ai-control { min-height: 28px; padding: 0; }\n"
	".ai-control > button { min-height: 28px; min-width: 20px; padding: 0 8px; border-radius: 999px; font-weight: normal;"
	" color: alpha(@window_fg_color, 0.75); }\n"
	".ai-control-label { font-size: 0.88em; }\n"
	".ai-control-loose > button { color: @error_color; font-weight: bold;"
	"  box-shadow: inset 0 0 0 1px alpha(@error_color, 0.65); background: alpha(@error_color, 0.12); }\n"
	".ai-control-near > button { color: @warning_color; }\n"
	".ai-control-plan > button { color: @accent_color; }\n"
	".ai-control-details { font-size: 0.92em; padding: 2px 4px 6px 4px; }\n"
	".ai-menu-row { font-weight: normal; padding: 6px 8px; }\n"
	".ai-send { background-color: @accent_bg_color; color: @accent_fg_color; border-radius: 999px; min-width: 16px;"
	" min-height: 34px; padding: 0 9px; margin: 1px; }\n"
	".ai-send label { font-size: 0.92em; margin-left: 4px; margin-right: 3px; }\n"
	".ai-send:disabled { background-color: alpha(@window_fg_color, 0.10); color: alpha(@window_fg_color, 0.5); }\n"
	".ai-send-stop { background-color: alpha(@window_fg_color, 0.14); color: @window_fg_color; }\n"
	".ai-chips { padding: 4px 6px 0 6px; }\n"
	".ai-chip { background-color: alpha(@window_fg_color, 0.06); border: 1px solid alpha(@window_fg_color, 0.08);"
	" border-radius: 10px; }\n"
	".ai-chip button { padding: 2px 6px; min-height: 28px; font-weight: normal; font-size: 0.92em; border-radius: 9px; }\n"
	".ai-thumbnail { border-radius: 6px; }\n"
	".ai-thumbnail-button { padding: 0; border-radius: 10px; }\n"
	".ai-secret { background-color: alpha(@warning_bg_color, 0.16); border: 1px solid alpha(@warning_bg_color, 0.5);"
	" border-radius: 14px; padding: 6px 8px 6px 14px; margin-bottom: 6px; }\n"
	".ai-secret-held { border-color: @warning_bg_color; box-shadow: 0 0 0 2px alpha(@warning_bg_color, 0.35); }\n"
	".ai-completion-category { font-size: 0.78em; font-weight: bold; color: alpha(@window_fg_color, 0.55); padding: 6px 8px 2px 8px; }\n"
	".ai-completion list, .ai-completion row { background: none; }\n"
	".ai-completion row { border-radius: 8px; padding: 5px 8px; }\n"
	".ai-completion row:selected { background-color: alpha(@accent_bg_color, 0.26); color: @window_fg_color; }\n";
}

GtkWidget *
ai_gui_composer_new(void)
{
	return g_object_new(AI_GUI_TYPE_COMPOSER, NULL);
}

static void
ai_gui_composer_dispose(GObject *object)
{
	AiGuiComposer *self = AI_GUI_COMPOSER(object);

	composer_unbind(self);
	g_cancellable_cancel(self->cancellable);
	g_cancellable_cancel(self->models_cancellable);
	g_clear_object(&self->models_cancellable);
	if (self->highlight_id != 0)
		gtk_widget_remove_tick_callback(GTK_WIDGET(self), self->highlight_id);
	self->highlight_id = 0;
	g_clear_pointer(&self->popover, gtk_widget_unparent);
	g_clear_pointer(&self->clamp, gtk_widget_unparent);
	g_clear_object(&self->providers);
	g_clear_object(&self->models);
	g_clear_object(&self->session);
	g_clear_object(&self->store);
	G_OBJECT_CLASS(ai_gui_composer_parent_class)->dispose(object);
}

static void
ai_gui_composer_finalize(GObject *object)
{
	AiGuiComposer *self = AI_GUI_COMPOSER(object);

	g_clear_object(&self->cancellable);
	g_ptr_array_unref(self->attachments);
	g_ptr_array_unref(self->completions);
	g_list_free_full(self->blocks, g_object_unref);
	g_list_free_full(self->threads, g_object_unref);
	g_list_free_full(self->requests, g_object_unref);
	g_list_free_full(self->issues, g_object_unref);
	g_clear_object(&self->files);
	g_free(self->files_text);
	g_free(self->files_wanted);
	ai_gui_history_free(self->history);
	g_free(self->blocks_text);
	g_free(self->secret_passed);
	g_clear_pointer(&self->long_paste, ai_secret_wipe);
	g_free(self->long_redacted);
	g_free(self->requests_directory);
	g_free(self->pending_model);
	g_free(self->preedit);
	G_OBJECT_CLASS(ai_gui_composer_parent_class)->finalize(object);
}

static void
ai_gui_composer_class_init(AiGuiComposerClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	GtkWidgetClass *widget_class = GTK_WIDGET_CLASS(klass);

	object_class->dispose = ai_gui_composer_dispose;
	object_class->finalize = ai_gui_composer_finalize;
	gtk_widget_class_set_layout_manager_type(widget_class, GTK_TYPE_BIN_LAYOUT);
	gtk_widget_class_set_css_name(widget_class, "aicomposer");

	/* ::submit: send what is here. The window takes it with
	 * ai_gui_composer_take_text() and _take_images(). */
	signals[SIGNAL_SUBMIT] = g_signal_new("submit", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/* ::stop: end the turn that runs. */
	signals[SIGNAL_STOP] = g_signal_new("stop", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/* ::notice (text): something the person should be told. */
	signals[SIGNAL_NOTICE] = g_signal_new("notice", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 1, G_TYPE_STRING);

	/* ::draft-changed: for whoever keeps the draft. */
	signals[SIGNAL_DRAFT_CHANGED] = g_signal_new("draft-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);

	/* ::stashes-changed: the same for what was put aside. */
	signals[SIGNAL_STASHES_CHANGED] = g_signal_new("stashes-changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static GtkWidget *
caption_new(const gchar *words)
{
	GtkWidget *label = gtk_label_new(words);

	gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
	gtk_widget_add_css_class(label, "ai-caption");
	return label;
}

static GtkWidget *
attach_menu_new(AiGuiComposer *self)
{
	static const struct { const gchar *what; const gchar *icon; const gchar *words; } ROWS[] = {
		{ "files",     "mail-attachment-symbolic",  N_("Files") },
		{ "clipboard", "edit-paste-symbolic",       N_("The picture on the clipboard") },
		{ "window",    "camera-photo-symbolic",     N_("A picture of a window") }
	};
	GtkWidget *button = gtk_menu_button_new();
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	guint i;

	for (i = 0; i < G_N_ELEMENTS(ROWS); i++)
	{
		GtkWidget *row = gtk_button_new();
		GtkWidget *content = adw_button_content_new();

		adw_button_content_set_icon_name(ADW_BUTTON_CONTENT(content), ROWS[i].icon);
		adw_button_content_set_label(ADW_BUTTON_CONTENT(content), _(ROWS[i].words));
		gtk_widget_set_halign(content, GTK_ALIGN_START);
		gtk_button_set_child(GTK_BUTTON(row), content);
		gtk_widget_add_css_class(row, "flat");
		gtk_widget_add_css_class(row, "ai-menu-row");
		g_object_set_data(G_OBJECT(row), "ai-what", (gpointer)ROWS[i].what);
		g_signal_connect(row, "clicked", G_CALLBACK(on_attach_row), self);
		gtk_box_append(GTK_BOX(box), row);
	}
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(button), popover);
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(button), GTK_ARROW_UP);
	gtk_menu_button_set_icon_name(GTK_MENU_BUTTON(button), "list-add-symbolic");
	gtk_widget_add_css_class(button, "flat");
	gtk_widget_add_css_class(button, "ai-control");
	gtk_widget_set_tooltip_text(button, _("Attach something"));
	return button;
}

static GtkWidget *
model_button_new(AiGuiComposer *self)
{
	static const gchar *const EFFORTS[] = { "low", "medium", "high", "xhigh", "max" };
	GtkWidget *popover = gtk_popover_new();
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
	GtkWidget *first = NULL;
	guint i;

	self->model_button = gtk_menu_button_new();
	self->model_label = gtk_label_new(_("Model"));
	gtk_label_set_ellipsize(GTK_LABEL(self->model_label), PANGO_ELLIPSIZE_MIDDLE);
	gtk_label_set_max_width_chars(GTK_LABEL(self->model_label), 22);
	gtk_widget_add_css_class(self->model_label, "ai-control-label");
	gtk_menu_button_set_child(GTK_MENU_BUTTON(self->model_button), self->model_label);
	gtk_menu_button_set_popover(GTK_MENU_BUTTON(self->model_button), popover);
	gtk_menu_button_set_direction(GTK_MENU_BUTTON(self->model_button), GTK_ARROW_UP);
	gtk_widget_add_css_class(self->model_button, "flat");
	gtk_widget_add_css_class(self->model_button, "ai-control");
	g_signal_connect(popover, "show", G_CALLBACK(on_model_open), self);

	{
		/* Off the enumeration, so a provider the library gains is here
		 * without an edit. */
		GEnumClass *klass = g_type_class_ref(AI_TYPE_PROVIDER_TYPE);

		self->providers = gtk_string_list_new(NULL);
		for (i = 0; i < klass->n_values; i++)
			gtk_string_list_append(self->providers, klass->values[i].value_nick);
		g_type_class_unref(klass);
	}
	self->models = gtk_string_list_new(NULL);

	gtk_box_append(GTK_BOX(box), caption_new(_("Provider of the next message")));
	self->provider_drop = gtk_drop_down_new(G_LIST_MODEL(g_object_ref(self->providers)), NULL);
	{
		g_autoptr(GtkExpression) words = gtk_property_expression_new(GTK_TYPE_STRING_OBJECT, NULL, "string");

		gtk_drop_down_set_expression(GTK_DROP_DOWN(self->provider_drop), words);
	}
	gtk_drop_down_set_enable_search(GTK_DROP_DOWN(self->provider_drop), TRUE);
	g_signal_connect(self->provider_drop, "notify::selected", G_CALLBACK(on_provider_selected), self);
	g_signal_connect(self->provider_drop, "notify::selected", G_CALLBACK(on_model_selected), self);
	gtk_box_append(GTK_BOX(box), self->provider_drop);

	gtk_box_append(GTK_BOX(box), caption_new(_("Model")));
	self->model_drop = gtk_drop_down_new(G_LIST_MODEL(g_object_ref(self->models)), NULL);
	{
		g_autoptr(GtkExpression) words = gtk_property_expression_new(GTK_TYPE_STRING_OBJECT, NULL, "string");

		gtk_drop_down_set_expression(GTK_DROP_DOWN(self->model_drop), words);
	}
	gtk_drop_down_set_enable_search(GTK_DROP_DOWN(self->model_drop), TRUE);
	gtk_widget_set_sensitive(self->model_drop, FALSE);
	g_signal_connect(self->model_drop, "notify::selected", G_CALLBACK(on_model_selected), self);
	gtk_box_append(GTK_BOX(box), self->model_drop);

	gtk_box_append(GTK_BOX(box), caption_new(_("Effort")));
	self->effort_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	gtk_widget_add_css_class(self->effort_box, "linked");
	for (i = 0; i < G_N_ELEMENTS(EFFORTS); i++)
	{
		GtkWidget *button = gtk_toggle_button_new_with_label(EFFORTS[i]);

		if (first == NULL)
			first = button;
		else
			gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(button), GTK_TOGGLE_BUTTON(first));
		gtk_widget_add_css_class(button, "ai-row-button");
		g_signal_connect(button, "toggled", G_CALLBACK(on_effort_toggled), self);
		gtk_box_append(GTK_BOX(self->effort_box), button);
	}
	gtk_box_append(GTK_BOX(box), self->effort_box);
	gtk_popover_set_child(GTK_POPOVER(popover), box);
	return self->model_button;
}

static GtkWidget *
secret_bar_new(AiGuiComposer *self)
{
	static const struct { const gchar *words; const gchar *tip; GCallback clicked; } BUTTONS[] = {
		{ N_("Secure"), N_("Put it in a file only you can read, and name the file instead"), G_CALLBACK(on_secret_secure) },
		{ N_("Redact"), N_("Take it out of the message"), G_CALLBACK(on_secret_redact) },
		{ N_("Keep as it is"), N_("Send it with the message"), G_CALLBACK(on_secret_keep) }
	};
	GtkWidget *bar = adw_wrap_box_new();
	guint i;

	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(bar), 6);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(bar), 4);
	gtk_widget_add_css_class(bar, "ai-secret");
	gtk_accessible_update_property(GTK_ACCESSIBLE(bar), GTK_ACCESSIBLE_PROPERTY_LABEL, _("A secret in the message"), -1);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), gtk_image_new_from_icon_name("dialog-password-symbolic"));
	self->secret_label = gtk_label_new(NULL);
	gtk_label_set_ellipsize(GTK_LABEL(self->secret_label), PANGO_ELLIPSIZE_END);
	gtk_label_set_xalign(GTK_LABEL(self->secret_label), 0.0f);
	adw_wrap_box_append(ADW_WRAP_BOX(bar), self->secret_label);
	for (i = 0; i < G_N_ELEMENTS(BUTTONS); i++)
	{
		GtkWidget *button = gtk_button_new_with_label(_(BUTTONS[i].words));

		gtk_widget_set_tooltip_text(button, _(BUTTONS[i].tip));
		gtk_widget_add_css_class(button, "ai-row-button");
		g_signal_connect(button, "clicked", BUTTONS[i].clicked, self);
		adw_wrap_box_append(ADW_WRAP_BOX(bar), button);
	}
	gtk_widget_set_visible(bar, FALSE);
	return bar;
}

static void
ai_gui_composer_init(AiGuiComposer *self)
{
	GtkWidget *column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *overlay = gtk_overlay_new();
	GtkWidget *toolbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
	GtkWidget *space = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *line = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkEventController *keys = gtk_event_controller_key_new();
	GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_INVALID, GDK_ACTION_COPY);
	GType types[4];

	self->cancellable = g_cancellable_new();
	self->attachments = g_ptr_array_new_with_free_func(g_object_unref);
	self->completions = g_ptr_array_new_with_free_func(completion_free);
	self->history = ai_gui_history_new();

	self->clamp = adw_clamp_new();
	adw_clamp_set_maximum_size(ADW_CLAMP(self->clamp), 860);
	adw_clamp_set_tightening_threshold(ADW_CLAMP(self->clamp), 760);
	gtk_widget_set_parent(self->clamp, GTK_WIDGET(self));
	gtk_widget_add_css_class(column, "ai-composer");
	adw_clamp_set_child(ADW_CLAMP(self->clamp), column);

	self->dock = ai_gui_interaction_dock_new(ai_gui_waiting_get_default());
	g_signal_connect(self->dock, "notice", G_CALLBACK(on_child_notice), self);
	gtk_box_append(GTK_BOX(column), self->dock);

	self->strip = ai_gui_queue_strip_new();
	g_signal_connect(self->strip, "edit", G_CALLBACK(on_queue_edit), self);
	g_signal_connect(self->strip, "send-now", G_CALLBACK(on_queue_send_now), self);
	gtk_box_append(GTK_BOX(column), self->strip);

	self->secret_bar = secret_bar_new(self);
	gtk_box_append(GTK_BOX(column), self->secret_bar);

	self->dictation = ai_gui_dictation_new();
	g_signal_connect(self->dictation, "text", G_CALLBACK(on_dictated), self);
	g_signal_connect(self->dictation, "notice", G_CALLBACK(on_child_notice), self);
	gtk_box_append(GTK_BOX(column), ai_gui_dictation_get_bar(AI_GUI_DICTATION(self->dictation)));

	/* ---- the pill ---- */
	self->pill = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	gtk_widget_add_css_class(self->pill, "ai-pill");
	gtk_box_append(GTK_BOX(column), self->pill);

	self->chips = adw_wrap_box_new();
	adw_wrap_box_set_child_spacing(ADW_WRAP_BOX(self->chips), 6);
	adw_wrap_box_set_line_spacing(ADW_WRAP_BOX(self->chips), 6);
	gtk_widget_add_css_class(self->chips, "ai-chips");
	gtk_widget_set_visible(self->chips, FALSE);
	gtk_box_append(GTK_BOX(self->pill), self->chips);

	self->view = gtk_text_view_new();
	gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(self->view), GTK_WRAP_WORD_CHAR);
	gtk_text_view_set_top_margin(GTK_TEXT_VIEW(self->view), 9);
	gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(self->view), 6);
	gtk_text_view_set_left_margin(GTK_TEXT_VIEW(self->view), 14);
	gtk_text_view_set_right_margin(GTK_TEXT_VIEW(self->view), 14);
	gtk_text_view_set_accepts_tab(GTK_TEXT_VIEW(self->view), FALSE);
	gtk_accessible_update_property(GTK_ACCESSIBLE(self->view), GTK_ACCESSIBLE_PROPERTY_LABEL, _("Message"), -1);
	g_signal_connect(self->view, "paste-clipboard", G_CALLBACK(on_paste_clipboard), self);
	g_signal_connect(self->view, "preedit-changed", G_CALLBACK(on_preedit_changed), self);
	g_signal_connect(composer_buffer(self), "changed", G_CALLBACK(on_buffer_changed), self);
	self->scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(self->scroller), 260);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(self->scroller), TRUE);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->scroller), self->view);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), self->scroller);
	self->ghost = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(self->ghost), 0.0f);
	gtk_label_set_ellipsize(GTK_LABEL(self->ghost), PANGO_ELLIPSIZE_END);
	gtk_widget_set_valign(self->ghost, GTK_ALIGN_START);
	gtk_widget_set_can_target(self->ghost, FALSE);
	gtk_widget_add_css_class(self->ghost, "ai-ghost");
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), self->ghost);
	gtk_box_append(GTK_BOX(self->pill), overlay);

	gtk_event_controller_set_propagation_phase(keys, GTK_PHASE_CAPTURE);
	g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), self);
	gtk_widget_add_controller(self->view, keys);

	types[0] = GDK_TYPE_FILE_LIST;
	types[1] = G_TYPE_FILE;
	types[2] = GDK_TYPE_TEXTURE;
	types[3] = G_TYPE_STRING;
	gtk_drop_target_set_gtypes(drop, types, G_N_ELEMENTS(types));
	g_signal_connect(drop, "drop", G_CALLBACK(on_drop), self);
	gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drop), GTK_PHASE_CAPTURE);
	gtk_widget_add_controller(self->pill, GTK_EVENT_CONTROLLER(drop));

	/* ---- its controls ---- */
	gtk_box_append(GTK_BOX(toolbar), attach_menu_new(self));
	self->mode_button = ai_gui_mode_button_new();
	gtk_box_append(GTK_BOX(toolbar), self->mode_button);
	gtk_box_append(GTK_BOX(toolbar), model_button_new(self));
	gtk_widget_set_hexpand(space, TRUE);
	gtk_box_append(GTK_BOX(toolbar), space);
	self->meter = ai_gui_meter_new();
	gtk_box_append(GTK_BOX(toolbar), self->meter);
	gtk_box_append(GTK_BOX(toolbar), self->dictation);

	self->send_icon = gtk_image_new();
	self->send_label = gtk_label_new(NULL);
	gtk_box_append(GTK_BOX(line), self->send_icon);
	gtk_box_append(GTK_BOX(line), self->send_label);
	gtk_widget_set_halign(line, GTK_ALIGN_CENTER);
	self->send_button = gtk_button_new();
	gtk_button_set_child(GTK_BUTTON(self->send_button), line);
	gtk_widget_add_css_class(self->send_button, "ai-send");
	g_signal_connect(self->send_button, "clicked", G_CALLBACK(on_send_clicked), self);
	gtk_box_append(GTK_BOX(toolbar), self->send_button);
	gtk_box_append(GTK_BOX(self->pill), toolbar);

	/* ---- completion ---- */
	self->popover = gtk_popover_new();
	gtk_popover_set_autohide(GTK_POPOVER(self->popover), FALSE);
	gtk_popover_set_has_arrow(GTK_POPOVER(self->popover), FALSE);
	gtk_popover_set_position(GTK_POPOVER(self->popover), GTK_POS_TOP);
	gtk_widget_set_halign(self->popover, GTK_ALIGN_START);
	gtk_widget_add_css_class(self->popover, "ai-completion");
	gtk_widget_set_parent(self->popover, GTK_WIDGET(self));
	self->popover_scroller = gtk_scrolled_window_new();
	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(self->popover_scroller), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_scrolled_window_set_propagate_natural_height(GTK_SCROLLED_WINDOW(self->popover_scroller), TRUE);
	gtk_scrolled_window_set_max_content_height(GTK_SCROLLED_WINDOW(self->popover_scroller), 320);
	self->popover_list = gtk_list_box_new();
	gtk_list_box_set_selection_mode(GTK_LIST_BOX(self->popover_list), GTK_SELECTION_SINGLE);
	gtk_list_box_set_header_func(GTK_LIST_BOX(self->popover_list), on_completion_header, NULL, NULL);
	g_signal_connect(self->popover_list, "row-activated", G_CALLBACK(on_candidate_activated), self);
	gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(self->popover_scroller), self->popover_list);
	gtk_popover_set_child(GTK_POPOVER(self->popover), self->popover_scroller);

	composer_sync_button(self);
	composer_sync_ghost(self);
}
