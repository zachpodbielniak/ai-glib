/* SPDX-License-Identifier: AGPL-3.0-or-later */
#include "config.h"
#include <string.h>
#include "view/ai-prompt-queue.h"
#include "core/ai-error.h"
#include "model/ai-document-content.h"
#include "model/ai-text-content.h"
#include "core/ai-json-util.h"
#include "store/ai-store-private.h"

typedef struct {
	gchar *id;	/* set once the entry has been serialised */
	gchar *text;
	GList *images;
	gboolean separate;
} Prompt;

struct _AiPromptQueue {
	GObject parent_instance;
	GQueue pending;
	guint limit;
	gboolean coalesce;
	gboolean paused;
};
G_DEFINE_TYPE(AiPromptQueue, ai_prompt_queue, G_TYPE_OBJECT)
enum { PROP_0, PROP_LENGTH, PROP_LIMIT, PROP_COALESCE, PROP_PAUSED, N_PROPS };
static GParamSpec *properties[N_PROPS];

static void
prompt_free(gpointer data)
{
	Prompt *prompt = data;
	g_free(prompt->id);
	g_free(prompt->text);
	g_list_free_full(prompt->images, g_object_unref);
	g_free(prompt);
}

static void
queue_finalize(GObject *object)
{
	g_queue_clear_full(&AI_PROMPT_QUEUE(object)->pending, prompt_free);
	G_OBJECT_CLASS(ai_prompt_queue_parent_class)->finalize(object);
}

static void
queue_get_property(GObject *object, guint id, GValue *value, GParamSpec *spec)
{
	AiPromptQueue *self = AI_PROMPT_QUEUE(object);
	switch (id) {
	case PROP_LENGTH: g_value_set_uint(value, self->pending.length); break;
	case PROP_LIMIT: g_value_set_uint(value, self->limit); break;
	case PROP_PAUSED: g_value_set_boolean(value, self->paused); break;
	case PROP_COALESCE: g_value_set_boolean(value, self->coalesce); break;
	default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}

static void
queue_set_property(GObject *object, guint id, const GValue *value, GParamSpec *spec)
{
	AiPromptQueue *self = AI_PROMPT_QUEUE(object);
	switch (id) {
	case PROP_LIMIT: self->limit = g_value_get_uint(value); break;
	case PROP_PAUSED: ai_prompt_queue_set_paused(self, g_value_get_boolean(value)); break;
	case PROP_COALESCE: self->coalesce = g_value_get_boolean(value); break;
	default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, spec);
	}
}

static void
ai_prompt_queue_class_init(AiPromptQueueClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	object_class->finalize = queue_finalize;
	object_class->get_property = queue_get_property;
	object_class->set_property = queue_set_property;
	properties[PROP_LENGTH] = g_param_spec_uint("length", "Length",
		"Number of pending submissions", 0, G_MAXUINT, 0,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	properties[PROP_LIMIT] = g_param_spec_uint("max-length", "Maximum length",
		"Maximum pending submissions; lowering does not discard existing entries",
		1, 4096, 32, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	properties[PROP_COALESCE] = g_param_spec_boolean("coalesce", "Coalesce",
		"Combine adjacent text-only prompts on pop", TRUE,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	properties[PROP_PAUSED] = g_param_spec_boolean("paused", "Paused",
		"Hold pending submissions while they are inspected or edited", FALSE,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_prompt_queue_init(AiPromptQueue *self)
{
	g_queue_init(&self->pending);
	self->limit = 32;
	self->coalesce = TRUE;
}

/**
 * ai_prompt_queue_new:
 *
 * Creates a bounded FIFO. Use from one main context. This object stores
 * submissions; the host decides when a turn has finished and pops a batch.
 *
 * Returns: (transfer full): a new queue
 */
AiPromptQueue *
ai_prompt_queue_new(void)
{
	g_autoptr(AiPromptQueue) self = g_object_new(AI_TYPE_PROMPT_QUEUE, NULL);
	return g_steal_pointer(&self);
}

/**
 * ai_prompt_queue_get_length:
 * @self: a queue
 * Returns: number of pending submissions, before coalescing
 */
guint
ai_prompt_queue_get_length(AiPromptQueue *self)
{
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), 0);
	return self->pending.length;
}

/**
 * ai_prompt_queue_push:
 * @self: a queue
 * @text: UTF-8 prompt text; may be empty with attachments
 * @images: (nullable) (element-type AiContentBlock) (transfer none): attachments
 * @separate: keep this submission separate, for example a slash command
 * @error: return location for an error
 *
 * Copies text and references attachments, which are what
 * ai_conversation_send_blocks_async() takes: #AiImageContent,
 * #AiDocumentContent and #AiTextContent. Rejection leaves the queue intact.
 * Attachments always form a separate batch, preserving their association.
 * Text is bounded to 1 MiB per submission.
 *
 * Returns: whether the submission was accepted
 */
gboolean
ai_prompt_queue_push(AiPromptQueue *self, const gchar *text, GList *images,
                     gboolean separate, GError **error)
{
	Prompt *prompt;
	GList *l;
	g_autofree gchar *trimmed = NULL;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), FALSE);
	if (text == NULL || !g_utf8_validate(text, -1, NULL) || strlen(text) > 1024 * 1024) {
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Invalid or oversized queued prompt");
		return FALSE;
	}
	trimmed = g_strdup(text);
	if (*g_strstrip(trimmed) == '\0' && images == NULL) {
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Nothing to queue");
		return FALSE;
	}
	for (l = images; l != NULL; l = l->next) {
		if (!AI_IS_IMAGE_CONTENT(l->data) && !AI_IS_DOCUMENT_CONTENT(l->data) &&
		    !AI_IS_TEXT_CONTENT(l->data)) {
			g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Invalid queued attachment");
			return FALSE;
		}
	}
	if (self->pending.length >= self->limit) {
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Send queue is full");
		return FALSE;
	}
	prompt = g_new0(Prompt, 1);
	prompt->text = g_strdup(text);
	for (l = images; l != NULL; l = l->next)
		prompt->images = g_list_append(prompt->images, g_object_ref(l->data));
	prompt->separate = separate || images != NULL;
	g_queue_push_tail(&self->pending, prompt);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LENGTH]);
	return TRUE;
}

/**
 * ai_prompt_queue_peek:
 * @self: a queue
 * @images: (out) (optional) (element-type AiContentBlock) (transfer none): attachments
 *
 * Inspects the oldest submission without removing or coalescing it. Use this
 * to validate attachments before taking a batch. Borrowed values remain valid
 * until the entry is edited, removed, popped, cleared or destroyed; do not modify the list.
 *
 * Returns: (transfer none) (nullable): oldest text, or NULL if empty
 */
const gchar *
ai_prompt_queue_peek(AiPromptQueue *self, GList **images)
{
	Prompt *prompt;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), NULL);
	prompt = g_queue_peek_head(&self->pending);
	if (images != NULL) *images = prompt != NULL ? prompt->images : NULL;
	return prompt != NULL ? prompt->text : NULL;
}

/**
 * ai_prompt_queue_pop:
 * @self: a queue
 * @images: (out) (optional) (element-type AiContentBlock) (transfer full): batch attachments
 *
 * Takes the oldest batch. With coalescing enabled, adjacent text-only entries
 * are joined with two newlines, up to 1 MiB. A separate entry is a barrier:
 * commands and attachments are never merged or reordered across it.
 *
 * Returns: (transfer full) (nullable): batch text, or NULL if empty
 */
gchar *
ai_prompt_queue_pop(AiPromptQueue *self, GList **images)
{
	Prompt *prompt;
	g_autoptr(GString) text = NULL;
	gboolean merge;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), NULL);
	if (images != NULL) *images = NULL;
	if (self->paused) return NULL;
	prompt = g_queue_pop_head(&self->pending);
	if (prompt == NULL) return NULL;
	text = g_string_new(prompt->text);
	merge = self->coalesce && !prompt->separate;
	if (images != NULL) *images = g_steal_pointer(&prompt->images);
	prompt_free(prompt);
	while (merge && (prompt = g_queue_peek_head(&self->pending)) != NULL &&
	       !prompt->separate && text->len + strlen(prompt->text) + 2 <= 1024 * 1024) {
		g_string_append(text, "\n\n");
		g_string_append(text, prompt->text);
		prompt_free(g_queue_pop_head(&self->pending));
	}
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LENGTH]);
	return g_string_free(g_steal_pointer(&text), FALSE);
}

/**
 * ai_prompt_queue_clear:
 * @self: a queue
 *
 * Discards all pending submissions, without affecting any in-flight turn.
 */
void
ai_prompt_queue_clear(AiPromptQueue *self)
{
	g_return_if_fail(AI_IS_PROMPT_QUEUE(self));
	if (g_queue_is_empty(&self->pending)) return;
	g_queue_clear_full(&self->pending, prompt_free);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LENGTH]);
}

/**
 * ai_prompt_queue_get:
 * @self: a queue
 * @index: zero-based submission index, before coalescing
 * @images: (out) (optional) (element-type AiContentBlock) (transfer none): attachments
 *
 * Borrowed data is valid until the entry is edited or removed. Pause the queue
 * while presenting an editor so indices cannot shift as a turn completes.
 * Returns: (transfer none) (nullable): text, or NULL for an invalid index
 */
const gchar *
ai_prompt_queue_get(AiPromptQueue *self, guint index, GList **images)
{
	Prompt *prompt;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), NULL);
	prompt = g_queue_peek_nth(&self->pending, index);
	if (images != NULL) *images = prompt != NULL ? prompt->images : NULL;
	return prompt != NULL ? prompt->text : NULL;
}

/**
 * ai_prompt_queue_replace:
 * @self: a queue
 * @index: zero-based submission index
 * @text: replacement UTF-8 text
 * @separate: whether this submission must remain a separate turn
 * @error: return location for an error
 *
 * Replaces text in place, preserving attachments and order. Failure changes
 * nothing. An image-only submission may have empty text.
 * Returns: whether the entry was replaced
 */
gboolean
ai_prompt_queue_replace(AiPromptQueue *self, guint index, const gchar *text,
                        gboolean separate, GError **error)
{
	Prompt *prompt;
	g_autoptr(AiPromptQueue) check = ai_prompt_queue_new();
	g_autofree gchar *copy = NULL;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), FALSE);
	prompt = g_queue_peek_nth(&self->pending, index);
	if (prompt == NULL) {
		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Queued message no longer exists");
		return FALSE;
	}
	if (!ai_prompt_queue_push(check, text, prompt->images, separate, error)) return FALSE;
	copy = g_strdup(text);
	/* Different words are a different entry: a saved queue merges by entry,
	 * and the old one must not come back beside the edit. */
	g_clear_pointer(&prompt->id, g_free);
	g_free(prompt->text);
	prompt->text = g_steal_pointer(&copy);
	prompt->separate = separate || prompt->images != NULL;
	return TRUE;
}

/**
 * ai_prompt_queue_remove:
 * @self: a queue
 * @index: zero-based submission index
 * Returns: whether an entry was removed, without coalescing its neighbours
 */
gboolean
ai_prompt_queue_remove(AiPromptQueue *self, guint index)
{
	Prompt *prompt;
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), FALSE);
	prompt = g_queue_pop_nth(&self->pending, index);
	if (prompt == NULL) return FALSE;
	prompt_free(prompt);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_LENGTH]);
	return TRUE;
}

/**
 * ai_prompt_queue_get_paused:
 * @self: a queue
 * Returns: whether popping submissions is paused
 */
gboolean
ai_prompt_queue_get_paused(AiPromptQueue *self)
{
	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), FALSE);
	return self->paused;
}

/**
 * ai_prompt_queue_set_paused:
 * @self: a queue
 * @paused: whether to hold pending submissions
 *
 * Pausing does not cancel the active turn or reject new submissions. While
 * paused, pop returns NULL. The host resumes dispatch after unpausing.
 */
void
ai_prompt_queue_set_paused(AiPromptQueue *self, gboolean paused)
{
	g_return_if_fail(AI_IS_PROMPT_QUEUE(self));
	if (self->paused == !!paused) return;
	self->paused = !!paused;
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PAUSED]);
}

/**
 * ai_prompt_queue_to_json:
 * @self: a queue
 * @out_files: (out) (optional) (transfer full) (element-type utf8 GLib.Bytes):
 *   the attachments' bytes, keyed by the name the JSON refers to them by
 *
 * What is pending, for a caller that outlives this process.
 *
 * Attachments are named, not embedded: the bytes come back in @out_files for
 * the caller to write beside its record, on a thread of its own. Nothing is
 * read or written here. An attachment over 20 MiB is marked omitted. Every
 * entry has an id that stays the same from one call to the next, so two
 * processes saving one queue can tell a sent entry from an unseen one.
 *
 * Returns: (transfer full): an object for ai_prompt_queue_load_json()
 */
JsonNode *
ai_prompt_queue_to_json(AiPromptQueue *self, GHashTable **out_files)
{
	g_autoptr(GHashTable) files = NULL;
	JsonObject *object;
	JsonArray *entries;
	JsonNode *node;
	GList *l;

	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), NULL);

	files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free,
		(GDestroyNotify)g_bytes_unref);
	entries = json_array_new();

	for (l = self->pending.head; l != NULL; l = l->next) {
		Prompt *prompt = l->data;
		JsonObject *entry = json_object_new();

		if (prompt->id == NULL)
			prompt->id = g_uuid_string_random();
		json_object_set_string_member(entry, "id", prompt->id);
		json_object_set_string_member(entry, "text", prompt->text);
		json_object_set_boolean_member(entry, "separate", prompt->separate);
		if (prompt->images != NULL)
			json_object_set_array_member(entry, "images",
				ai_store_images_to_json(prompt->images, files));
		json_array_add_object_element(entries, entry);
	}

	object = json_object_new();
	json_object_set_int_member(object, "version", 1);
	json_object_set_array_member(object, "entries", entries);
	node = json_node_new(JSON_NODE_OBJECT);
	json_node_take_object(node, object);
	if (out_files != NULL)
		*out_files = g_steal_pointer(&files);
	return node;
}

/**
 * ai_prompt_queue_load_json:
 * @self: a queue
 * @node: what ai_prompt_queue_to_json() returned
 * @files: (nullable) (element-type utf8 GLib.Bytes): the attachments' bytes
 *   by name
 *
 * Adds saved entries to the end of the queue, and pauses it.
 *
 * Paused, because the turn these were waiting for ended with the process
 * that held them: nobody has decided that they should be sent now. Show
 * them and call ai_prompt_queue_set_paused() when somebody says so.
 *
 * An entry that is not valid is skipped. An attachment with no bytes is
 * dropped, and the entry with it when it had no words.
 *
 * Returns: how many entries were added
 */
guint
ai_prompt_queue_load_json(AiPromptQueue *self, JsonNode *node, GHashTable *files)
{
	JsonArray *entries;
	guint added = 0;
	guint i;

	g_return_val_if_fail(AI_IS_PROMPT_QUEUE(self), 0);

	entries = ai_json_get_array(node != NULL && JSON_NODE_HOLDS_OBJECT(node)
		? json_node_get_object(node) : NULL, "entries");

	for (i = 0; entries != NULL && i < json_array_get_length(entries); i++) {
		JsonObject *entry = ai_json_array_get_object(entries, i);
		g_autoptr(GError) error = NULL;
		GList *images = ai_store_images_from_json(
			ai_json_get_array(entry, "images"), files);

		if (ai_prompt_queue_push(self, ai_json_get_string(entry, "text", NULL),
		    images, ai_json_get_boolean(entry, "separate", FALSE), &error)) {
			Prompt *prompt = g_queue_peek_tail(&self->pending);

			prompt->id = g_strdup(ai_json_get_string(entry, "id", NULL));
			added++;
		} else
			g_debug("prompt queue: skipping a saved entry: %s", error->message);
		g_list_free_full(images, g_object_unref);
	}

	if (added > 0)
		ai_prompt_queue_set_paused(self, TRUE);
	return added;
}
