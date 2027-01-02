/*
 * ai-model-catalog.c - Every model this library knows about, and what it
 *                      can do
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Layers, each able to add a model or to correct a field of one below it:
 *
 *   1. data/models.yaml, compiled in (or the installed copy, if later)
 *   2. /etc/ai-glib/models.yaml, then ~/.config/ai-glib/models.yaml
 *   3. what each provider lists, kept in ~/.cache/ai-glib/models.json
 *
 * The third never corrects: a provider's list says which models there are,
 * and fills in what nothing above stated.  See docs/models.org.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <yaml-glib.h>

#include "core/ai-build-info.h"
#include "core/ai-client.h"
#include "core/ai-cli-client.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-model-catalog.h"
#include "core/ai-model-info-private.h"

/* static const gchar ai_models_yaml[]: data/models.yaml, made by make. */
#include "ai-models-data.h"

#define CATALOG_MAX_BYTES (4 * 1024 * 1024)
#define CATALOG_MAX_MODELS (20000)
#define CATALOG_LIST_TIMEOUT_MS (30000)

/* A million tokens, which is what Claude Code's "[1m]" asks for. */
#define ONE_MILLION (G_GINT64_CONSTANT(1000000))

/* One provider's own list, as it was last read. */
typedef struct
{
	gchar     *identity;    /* which endpoint or account it came from */
	gint64     read_at;     /* unix seconds */
	gboolean   complete;    /* a model it lacks is one the provider lacks */
	GPtrArray *models;
} LiveList;

struct _AiModelCatalog
{
	GObject parent_instance;

	gchar      *installed_file;
	gchar      *admin_file;
	gchar      *user_file;
	gchar      *cache_file;

	gchar      *updated;
	GPtrArray  *shipped;
	GPtrArray  *user;
	GHashTable *live;       /* provider -> LiveList */

	/* The layers put together; in order, and by "provider\nid". */
	GPtrArray  *models;
	GHashTable *index;
};

/**
 * AiModelCatalog:
 *
 * The models of every provider.
 */
G_DEFINE_TYPE(AiModelCatalog, ai_model_catalog, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_INSTALLED_FILE,
	PROP_ADMIN_FILE,
	PROP_USER_FILE,
	PROP_CACHE_FILE,
	N_PROPS
};

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static GParamSpec *properties[N_PROPS];
static guint signals[N_SIGNALS];

static GPtrArray *
new_models(void)
{
	return g_ptr_array_new_with_free_func((GDestroyNotify)ai_model_info_unref);
}

static void
live_list_free(gpointer data)
{
	LiveList *live = data;

	g_free(live->identity);
	g_ptr_array_unref(live->models);
	g_free(live);
}

/* ── Reading the YAML ────────────────────────────────────────────── */

/*
 * Nodes are walked here rather than turned into JSON: yaml-glib types a
 * scalar by its text whatever its quoting, so a model called "1.5" would
 * arrive as a number (see ai-benchmark-suite.c).
 */
static YamlNode *
yaml_member(YamlNode *node, const gchar *name)
{
	if (node == NULL || yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return NULL;

	return yaml_mapping_get_member(yaml_node_get_mapping(node), name);
}

static const gchar *
yaml_text(YamlNode *node, const gchar *name)
{
	YamlNode *member = yaml_member(node, name);
	const gchar *text;

	if (member == NULL || yaml_node_get_node_type(member) != YAML_NODE_SCALAR)
		return NULL;
	text = yaml_node_get_scalar(member);

	return text != NULL && text[0] != '\0' ? text : NULL;
}

/* A list of words, NULL when it is absent. */
static gchar **
yaml_words(YamlNode *node, const gchar *name)
{
	YamlNode *member = yaml_member(node, name);
	YamlSequence *list;
	GPtrArray *words;
	guint i;

	if (member == NULL || yaml_node_get_node_type(member) != YAML_NODE_SEQUENCE)
		return NULL;
	list = yaml_node_get_sequence(member);
	words = g_ptr_array_new();
	for (i = 0; i < yaml_sequence_get_length(list); i++)
	{
		YamlNode *item = yaml_sequence_get_element(list, i);

		if (item != NULL && yaml_node_get_node_type(item) == YAML_NODE_SCALAR &&
		    yaml_node_get_scalar(item) != NULL)
			g_ptr_array_add(words, g_strdup(yaml_node_get_scalar(item)));
	}
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

static gint64
yaml_tokens(YamlNode *node, const gchar *name)
{
	const gchar *text = yaml_text(node, name);
	guint64 value;

	if (text == NULL ||
	    !g_ascii_string_to_unsigned(text, 10, 1, G_MAXINT64, &value, NULL))
		return 0;

	return (gint64)value;
}

static AiModelStatus
status_from_text(const gchar *text)
{
	gint i;

	for (i = AI_MODEL_STATUS_CURRENT; i <= AI_MODEL_STATUS_RETIRED; i++)
		if (g_strcmp0(text, ai_model_status_to_string((AiModelStatus)i)) == 0)
			return (AiModelStatus)i;

	return AI_MODEL_STATUS_UNKNOWN;
}

/* The providers that are an HTTP API rather than a program. */
static gboolean
is_http_provider(const gchar *provider)
{
	static const gchar * const names[] = {
		"claude", "openai", "gemini", "grok", "ollama",
		"openai-compatible", NULL
	};

	return g_strv_contains(names, provider);
}

/* @first and @second in one list; NULL when both are. */
static gchar **
join_words(gchar **first, gchar **second)
{
	GPtrArray *words;
	guint i;

	if (first == NULL && second == NULL)
		return NULL;
	words = g_ptr_array_new();
	for (i = 0; first != NULL && first[i] != NULL; i++)
		g_ptr_array_add(words, g_strdup(first[i]));
	for (i = 0; second != NULL && second[i] != NULL; i++)
		g_ptr_array_add(words, g_strdup(second[i]));
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

/*
 * One entry, as one model for each provider it names.  What is wrong with
 * it is said and skipped: a typo in one model must not lose the others.
 */
static void
read_model(
	YamlNode      *node,
	guint          position,
	YamlNode      *sources,
	AiModelOrigin  origin,
	GPtrArray     *models
){
	static const gchar * const known[] = {
		"id", "providers", "name", "aliases", "cli-aliases", "context-window",
		"max-output", "input", "output", "efforts", "default-effort", "status",
		"replacement", "default-for", "source", NULL
	};
	const gchar *id = yaml_text(node, "id");
	const gchar *status = yaml_text(node, "status");
	const gchar *source = yaml_text(node, "source");
	g_auto(GStrv) providers = yaml_words(node, "providers");
	g_auto(GStrv) aliases = yaml_words(node, "aliases");
	g_auto(GStrv) cli_aliases = yaml_words(node, "cli-aliases");
	g_auto(GStrv) default_for = yaml_words(node, "default-for");
	g_autoptr(GList) keys = NULL;
	GList *key;
	guint i;

	if (id == NULL || providers == NULL || providers[0] == NULL)
	{
		g_message("models: entry %u needs an id and providers; skipped", position);
		return;
	}
	keys = yaml_mapping_get_members(yaml_node_get_mapping(node));
	for (key = keys; key != NULL; key = key->next)
		if (!g_strv_contains(known, key->data))
			g_message("models: %s: unknown key '%s'", id, (const gchar *)key->data);
	if (status != NULL && status_from_text(status) == AI_MODEL_STATUS_UNKNOWN)
		g_message("models: %s: unknown status '%s'", id, status);
	if (yaml_member(node, "context-window") != NULL &&
	    yaml_tokens(node, "context-window") == 0)
		g_message("models: %s: context-window is not a number of tokens", id);

	for (i = 0; providers[i] != NULL; i++)
	{
		AiModelInfo *info =
			ai_model_info_new_internal(providers[i], id, origin);

		info->name = g_strdup(yaml_text(node, "name"));
		info->aliases = join_words(aliases,
			is_http_provider(providers[i]) ? NULL : cli_aliases);
		info->context_window = yaml_tokens(node, "context-window");
		info->max_output = yaml_tokens(node, "max-output");
		info->input = yaml_words(node, "input");
		info->output = yaml_words(node, "output");
		info->efforts = yaml_words(node, "efforts");
		info->default_effort = g_strdup(yaml_text(node, "default-effort"));
		info->status = status_from_text(status);
		info->replacement = g_strdup(yaml_text(node, "replacement"));
		/* A name from the `sources` table, or the source itself. */
		if (source != NULL)
			info->source = g_strdup(yaml_text(sources, source) != NULL
				? yaml_text(sources, source) : source);
		info->is_default = default_for != NULL &&
			g_strv_contains((const gchar * const *)default_for, providers[i]);
		g_ptr_array_add(models, info);
	}
}

/*
 * A catalog document.  @out_updated (optional) gets its date.  NULL with
 * @error set when the document as a whole is not one.
 */
static GPtrArray *
read_document(
	const gchar    *text,
	gsize           length,
	AiModelOrigin   origin,
	gchar         **out_updated,
	GError        **error
){
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GPtrArray) models = new_models();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	YamlNode *list;
	guint i;

	if (length > CATALOG_MAX_BYTES || memchr(text, '\0', length) != NULL ||
	    !g_utf8_validate(text, (gssize)length, NULL))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "models: not a text file of a usable size");
		return NULL;
	}
	if (!yaml_parser_load_from_data(parser, text, (gssize)length, &local))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "models: not valid YAML: %s", local->message);
		return NULL;
	}
	root = yaml_parser_get_root(parser);
	/* An empty file, or one of nothing but comments, adds nothing. */
	if (root == NULL || yaml_node_get_node_type(root) == YAML_NODE_NULL)
		return (GPtrArray *)g_steal_pointer(&models);
	list = yaml_member(root, "models");
	if (list == NULL || yaml_node_get_node_type(list) != YAML_NODE_SEQUENCE)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		                    "models: the file needs a list called 'models'");
		return NULL;
	}

	for (i = 0; i < yaml_sequence_get_length(yaml_node_get_sequence(list)) &&
	            models->len < CATALOG_MAX_MODELS; i++)
		read_model(yaml_sequence_get_element(yaml_node_get_sequence(list), i),
		           i + 1, yaml_member(root, "sources"), origin, models);
	if (out_updated != NULL)
		*out_updated = g_strdup(yaml_text(root, "updated"));

	return (GPtrArray *)g_steal_pointer(&models);
}

/*
 * A regular file of a bounded size.  The descriptor is checked, not the
 * name: a fifo put there in between would block for ever.
 */
static gchar *
read_file(const gchar *path, gsize *length, GError **error)
{
	g_autofree gchar *text = NULL;
	struct stat info;
	gsize used = 0;
	gint fd = g_open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC, 0);

	if (fd < 0)
	{
		gint saved = errno;

		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved),
		            "%s: %s", path, g_strerror(saved));
		return NULL;
	}
	if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
	    info.st_size > CATALOG_MAX_BYTES)
	{
		(void)close(fd);
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "%s is not a regular file of a usable size", path);
		return NULL;
	}
	text = g_malloc((gsize)info.st_size + 1);
	while (used < (gsize)info.st_size)
	{
		gssize got = read(fd, text + used, (gsize)info.st_size - used);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		used += (gsize)got;
	}
	(void)close(fd);
	text[used] = '\0';
	*length = used;

	return (gchar *)g_steal_pointer(&text);
}

/* ── The cache of live lists ─────────────────────────────────────── */

static void
add_words(JsonBuilder *builder, const gchar *name, gchar **words)
{
	guint i;

	if (words == NULL)
		return;
	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);
	for (i = 0; words[i] != NULL; i++)
		json_builder_add_string_value(builder, words[i]);
	json_builder_end_array(builder);
}

static void
add_text(JsonBuilder *builder, const gchar *name, const gchar *text)
{
	if (text == NULL)
		return;
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, text);
}

static gchar *
cache_to_json(GHashTable *lists)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	GHashTableIter iter;
	gpointer provider;
	gpointer value;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "version");
	json_builder_add_int_value(builder, 1);
	json_builder_set_member_name(builder, "providers");
	json_builder_begin_object(builder);
	g_hash_table_iter_init(&iter, lists);
	while (g_hash_table_iter_next(&iter, &provider, &value))
	{
		LiveList *live = value;
		guint i;

		json_builder_set_member_name(builder, provider);
		json_builder_begin_object(builder);
		add_text(builder, "identity", live->identity);
		json_builder_set_member_name(builder, "read-at");
		json_builder_add_int_value(builder, live->read_at);
		json_builder_set_member_name(builder, "complete");
		json_builder_add_boolean_value(builder, live->complete);
		json_builder_set_member_name(builder, "models");
		json_builder_begin_array(builder);
		for (i = 0; i < live->models->len; i++)
		{
			AiModelInfo *info = g_ptr_array_index(live->models, i);

			json_builder_begin_object(builder);
			add_text(builder, "id", info->id);
			add_text(builder, "name", info->name);
			add_words(builder, "input", info->input);
			add_words(builder, "efforts", info->efforts);
			add_text(builder, "default-effort", info->default_effort);
			add_text(builder, "replacement", info->replacement);
			json_builder_set_member_name(builder, "context-window");
			json_builder_add_int_value(builder, info->context_window);
			json_builder_set_member_name(builder, "max-output");
			json_builder_add_int_value(builder, info->max_output);
			json_builder_set_member_name(builder, "default");
			json_builder_add_boolean_value(builder, info->is_default);
			json_builder_end_object(builder);
		}
		json_builder_end_array(builder);
		json_builder_end_object(builder);
	}
	json_builder_end_object(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);

	return json_to_string(root, FALSE);
}

static gchar **
json_words(JsonObject *obj, const gchar *name)
{
	JsonArray *array = ai_json_get_array(obj, name);
	GPtrArray *words;
	guint i;

	if (array == NULL)
		return NULL;
	words = g_ptr_array_new();
	for (i = 0; i < json_array_get_length(array); i++)
	{
		const gchar *word = ai_json_array_get_string(array, i, NULL);

		if (word != NULL)
			g_ptr_array_add(words, g_strdup(word));
	}
	g_ptr_array_add(words, NULL);

	return (gchar **)g_ptr_array_free(words, FALSE);
}

static GHashTable *
new_live_table(void)
{
	return g_hash_table_new_full(g_str_hash, g_str_equal, g_free, live_list_free);
}

/* A cache nobody can read is an empty one. */
static GHashTable *
cache_from_json(const gchar *text, gsize length)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	GHashTable *lists = new_live_table();
	JsonObject *providers;
	JsonObjectIter iter;
	const gchar *provider;
	JsonNode *node;

	if (!json_parser_load_from_data(parser, text, (gssize)length, NULL))
		return lists;
	providers = ai_json_get_object(ai_json_root_object(parser), "providers");
	if (providers == NULL)
		return lists;

	json_object_iter_init(&iter, providers);
	while (json_object_iter_next(&iter, &provider, &node))
	{
		JsonObject *from = ai_json_get_object(providers, provider);
		JsonArray *models = ai_json_get_array(from, "models");
		LiveList *live;
		guint i;

		if (models == NULL)
			continue;
		live = g_new0(LiveList, 1);
		live->identity = g_strdup(ai_json_get_string(from, "identity", ""));
		live->read_at = ai_json_get_int(from, "read-at", 0);
		live->complete = ai_json_get_boolean(from, "complete", FALSE);
		live->models = new_models();
		for (i = 0; i < json_array_get_length(models) &&
		            i < CATALOG_MAX_MODELS; i++)
		{
			JsonObject *entry = ai_json_array_get_object(models, i);
			const gchar *id = ai_json_get_string(entry, "id", NULL);
			AiModelInfo *info;

			if (id == NULL)
				continue;
			info = ai_model_info_new_internal(provider, id, AI_MODEL_ORIGIN_LIVE);
			info->name = g_strdup(ai_json_get_string(entry, "name", NULL));
			info->input = json_words(entry, "input");
			info->efforts = json_words(entry, "efforts");
			info->default_effort =
				g_strdup(ai_json_get_string(entry, "default-effort", NULL));
			info->replacement =
				g_strdup(ai_json_get_string(entry, "replacement", NULL));
			info->context_window = MAX(0, ai_json_get_int(entry, "context-window", 0));
			info->max_output = MAX(0, ai_json_get_int(entry, "max-output", 0));
			info->is_default = ai_json_get_boolean(entry, "default", FALSE);
			g_ptr_array_add(live->models, info);
		}
		g_hash_table_insert(lists, g_strdup(provider), live);
	}

	return lists;
}

typedef struct
{
	gchar *path;
	gchar *text;
} CacheWrite;

static void
cache_write_free(gpointer data)
{
	CacheWrite *write_job = data;

	g_free(write_job->path);
	g_free(write_job->text);
	g_free(write_job);
}

static void
cache_write_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	CacheWrite *job = data;
	g_autofree gchar *directory = g_path_get_dirname(job->path);
	g_autoptr(GError) error = NULL;

	(void)source;
	(void)cancellable;

	/* Losing it costs one more list next time, and nothing else. */
	if (g_mkdir_with_parents(directory, 0700) != 0 ||
	    !g_file_set_contents_full(job->path, job->text, -1,
	                              G_FILE_SET_CONTENTS_CONSISTENT, 0600, &error))
		g_debug("models: could not write %s: %s", job->path,
		        error != NULL ? error->message : g_strerror(errno));
	g_task_return_boolean(task, TRUE);
}

static void
catalog_save_cache(AiModelCatalog *self)
{
	g_autoptr(GTask) task = NULL;
	CacheWrite *job;

	if (self->cache_file == NULL)
		return;
	job = g_new0(CacheWrite, 1);
	job->path = g_strdup(self->cache_file);
	job->text = cache_to_json(self->live);
	task = g_task_new(NULL, NULL, NULL, NULL);
	g_task_set_task_data(task, job, cache_write_free);
	g_task_run_in_thread(task, cache_write_thread);
}

/* ── Putting the layers together ─────────────────────────────────── */

static gchar *
model_key(const gchar *provider, const gchar *id)
{
	return g_strdup_printf("%s\n%s", provider, id);
}

/* Takes @info. */
static void
put_model(AiModelCatalog *self, AiModelInfo *info)
{
	g_autofree gchar *key = model_key(info->provider, info->id);
	gpointer at;

	if (g_hash_table_lookup_extended(self->index, key, NULL, &at))
	{
		guint position = GPOINTER_TO_UINT(at);

		ai_model_info_unref(g_ptr_array_index(self->models, position));
		g_ptr_array_index(self->models, position) = info;
		return;
	}
	g_hash_table_insert(self->index, g_steal_pointer(&key),
	                    GUINT_TO_POINTER(self->models->len));
	g_ptr_array_add(self->models, info);
}

static AiModelInfo *
find_exact(AiModelCatalog *self, const gchar *provider, const gchar *id)
{
	g_autofree gchar *key = model_key(provider, id);
	gpointer at;

	if (!g_hash_table_lookup_extended(self->index, key, NULL, &at))
		return NULL;

	return g_ptr_array_index(self->models, GPOINTER_TO_UINT(at));
}

/* The provider's list: which of its models there are, and what is new. */
static void
apply_live(AiModelCatalog *self, const gchar *provider, LiveList *live)
{
	guint i;

	for (i = 0; live->complete && i < self->models->len; i++)
	{
		AiModelInfo *info = g_ptr_array_index(self->models, i);

		if (g_str_equal(info->provider, provider))
		{
			AiModelInfo *copy = ai_model_info_copy_internal(info);

			copy->listed = AI_TRI_FALSE;
			put_model(self, copy);
		}
	}

	for (i = 0; i < live->models->len; i++)
	{
		AiModelInfo *from = g_ptr_array_index(live->models, i);
		AiModelInfo *known = find_exact(self, provider, from->id);
		AiModelInfo *info;

		/* What a table states about a model wins over what its list does. */
		if (known == NULL)
			info = ai_model_info_copy_internal(from);
		else
		{
			info = ai_model_info_merge_internal(from, known);
			info->origin = known->origin;
			info->is_default = known->is_default;
		}
		info->listed = AI_TRI_TRUE;
		put_model(self, info);
	}
}

static void
catalog_rebuild(AiModelCatalog *self)
{
	g_autoptr(GList) providers = NULL;
	GList *item;
	guint i;

	g_ptr_array_set_size(self->models, 0);
	g_hash_table_remove_all(self->index);

	for (i = 0; i < self->shipped->len; i++)
		put_model(self, ai_model_info_ref(g_ptr_array_index(self->shipped, i)));
	for (i = 0; i < self->user->len; i++)
	{
		AiModelInfo *over = g_ptr_array_index(self->user, i);
		AiModelInfo *base = find_exact(self, over->provider, over->id);

		put_model(self, base != NULL ? ai_model_info_merge_internal(base, over)
		                             : ai_model_info_ref(over));
	}

	providers = g_list_sort(g_hash_table_get_keys(self->live), (GCompareFunc)strcmp);
	for (item = providers; item != NULL; item = item->next)
		apply_live(self, item->data, g_hash_table_lookup(self->live, item->data));
}

static void
catalog_changed(AiModelCatalog *self)
{
	catalog_rebuild(self);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/* ── GObject ─────────────────────────────────────────────────────── */

static gchar **
file_slot(AiModelCatalog *self, guint prop_id)
{
	switch (prop_id)
	{
		case PROP_INSTALLED_FILE: return &self->installed_file;
		case PROP_ADMIN_FILE:     return &self->admin_file;
		case PROP_USER_FILE:      return &self->user_file;
		case PROP_CACHE_FILE:     return &self->cache_file;
		default:                  return NULL;
	}
}

static void
ai_model_catalog_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	gchar **slot = file_slot(AI_MODEL_CATALOG(object), prop_id);

	if (slot != NULL)
		g_value_set_string(value, *slot);
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

static void
ai_model_catalog_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	gchar **slot = file_slot(AI_MODEL_CATALOG(object), prop_id);

	if (slot != NULL)
	{
		g_free(*slot);
		*slot = g_value_dup_string(value);
	}
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
}

static void
ai_model_catalog_finalize(GObject *object)
{
	AiModelCatalog *self = AI_MODEL_CATALOG(object);

	g_free(self->installed_file);
	g_free(self->admin_file);
	g_free(self->user_file);
	g_free(self->cache_file);
	g_free(self->updated);
	g_ptr_array_unref(self->shipped);
	g_ptr_array_unref(self->user);
	g_hash_table_unref(self->live);
	g_hash_table_unref(self->index);
	g_ptr_array_unref(self->models);

	G_OBJECT_CLASS(ai_model_catalog_parent_class)->finalize(object);
}

static void
ai_model_catalog_class_init(AiModelCatalogClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_model_catalog_get_property;
	object_class->set_property = ai_model_catalog_set_property;
	object_class->finalize = ai_model_catalog_finalize;

	/**
	 * AiModelCatalog:installed-file:
	 *
	 * The installed copy of the shipped table, used instead of the one
	 * compiled in when its date is later.  %NULL for none.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_INSTALLED_FILE] = g_param_spec_string("installed-file",
		"Installed File", "The installed models.yaml", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiModelCatalog:admin-file:
	 *
	 * The machine's additions.  %NULL for none.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_ADMIN_FILE] = g_param_spec_string("admin-file",
		"Admin File", "The machine's models.yaml", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiModelCatalog:user-file:
	 *
	 * The user's additions, which win over the machine's.  %NULL for none.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_USER_FILE] = g_param_spec_string("user-file",
		"User File", "The user's models.yaml", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiModelCatalog:cache-file:
	 *
	 * Where the providers' own lists are kept between runs.  %NULL keeps
	 * them in memory only.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_CACHE_FILE] = g_param_spec_string("cache-file",
		"Cache File", "Where live lists are kept", NULL,
		G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiModelCatalog::changed:
	 * @self: the catalog
	 *
	 * A file was loaded or a provider's list arrived.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_model_catalog_init(AiModelCatalog *self)
{
	g_autoptr(GError) error = NULL;

	self->installed_file = g_build_filename(ai_build_info_get_prefix(), "share",
		"ai-glib", AI_MODEL_CATALOG_FILENAME, NULL);
	self->admin_file = g_strdup(AI_CONFIG_ADMIN_DIR "/" AI_MODEL_CATALOG_FILENAME);
	self->user_file = g_build_filename(g_get_user_config_dir(), "ai-glib",
		AI_MODEL_CATALOG_FILENAME, NULL);
	self->cache_file = g_build_filename(g_get_user_cache_dir(), "ai-glib",
		"models.json", NULL);

	self->models = new_models();
	self->index = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	self->user = new_models();
	self->live = new_live_table();
	self->shipped = read_document(ai_models_yaml, sizeof ai_models_yaml - 1,
	                              AI_MODEL_ORIGIN_SHIPPED, &self->updated, &error);
	if (self->shipped == NULL)
	{
		g_critical("the shipped model table: %s", error->message);
		self->shipped = new_models();
	}
	catalog_rebuild(self);
}

/**
 * ai_model_catalog_new:
 *
 * A catalog of the models ai-glib ships with.  It reads no file: call
 * ai_model_catalog_load_async() for the user's additions and the lists kept
 * from earlier runs.
 *
 * Returns: (transfer full): a new #AiModelCatalog
 *
 * Since: 0.32.0
 */
AiModelCatalog *
ai_model_catalog_new(void)
{
	return g_object_new(AI_TYPE_MODEL_CATALOG, NULL);
}

/* ── Loading ─────────────────────────────────────────────────────── */

typedef struct
{
	gchar      *paths[4];      /* installed, admin, user, cache */
	gchar      *built_in_date;
	GPtrArray  *shipped;       /* NULL: keep the compiled-in one */
	gchar      *updated;
	GPtrArray  *user;
	GHashTable *live;
	GError     *problem;       /* the first file that could not be used */
} LoadJob;

static void
load_job_free(gpointer data)
{
	LoadJob *job = data;
	guint i;

	for (i = 0; i < G_N_ELEMENTS(job->paths); i++)
		g_free(job->paths[i]);
	g_free(job->built_in_date);
	g_clear_pointer(&job->shipped, g_ptr_array_unref);
	g_free(job->updated);
	g_clear_pointer(&job->user, g_ptr_array_unref);
	g_clear_pointer(&job->live, g_hash_table_unref);
	g_clear_error(&job->problem);
	g_free(job);
}

/* A file that is not there is no problem; any other trouble is kept. */
static GPtrArray *
load_one(LoadJob *job, const gchar *path, AiModelOrigin origin, gchar **updated)
{
	g_autoptr(GError) error = NULL;
	g_autofree gchar *text = NULL;
	GPtrArray *models = NULL;
	gsize length = 0;

	if (path == NULL)
		return NULL;
	text = read_file(path, &length, &error);
	if (text != NULL)
		models = read_document(text, length, origin, updated, &error);
	if (error != NULL && job->problem == NULL &&
	    !g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT))
	{
		g_propagate_error(&job->problem, g_steal_pointer(&error));
		if (job->problem->domain == AI_ERROR && strstr(job->problem->message, path) == NULL)
			g_prefix_error(&job->problem, "%s: ", path);
	}

	return models;
}

static void
load_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	LoadJob *job = data;
	g_autofree gchar *cache = NULL;
	gsize length = 0;
	guint i;

	(void)source;
	(void)cancellable;

	job->shipped = load_one(job, job->paths[0], AI_MODEL_ORIGIN_SHIPPED, &job->updated);
	/* ISO dates compare as text. */
	if (job->shipped != NULL &&
	    (job->updated == NULL || job->shipped->len == 0 ||
	     g_strcmp0(job->updated, job->built_in_date) <= 0))
		g_clear_pointer(&job->shipped, g_ptr_array_unref);

	job->user = new_models();
	for (i = 1; i <= 2; i++)
	{
		g_autoptr(GPtrArray) more =
			load_one(job, job->paths[i], AI_MODEL_ORIGIN_USER, NULL);
		guint j;

		for (j = 0; more != NULL && j < more->len; j++)
			g_ptr_array_add(job->user,
			                ai_model_info_ref(g_ptr_array_index(more, j)));
	}

	if (job->paths[3] != NULL)
		cache = read_file(job->paths[3], &length, NULL);
	job->live = cache != NULL ? cache_from_json(cache, length) : new_live_table();
	g_task_return_boolean(task, TRUE);
}

/**
 * ai_model_catalog_load_async:
 * @self: an #AiModelCatalog
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the files have been read
 * @user_data: data for @callback
 *
 * Reads #AiModelCatalog:installed-file, #AiModelCatalog:admin-file,
 * #AiModelCatalog:user-file and #AiModelCatalog:cache-file on a worker
 * thread, replacing what an earlier call read.  A file that does not exist
 * is not an error.
 *
 * Since: 0.32.0
 */
void
ai_model_catalog_load_async(
	AiModelCatalog      *self,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	LoadJob *job;

	g_return_if_fail(AI_IS_MODEL_CATALOG(self));

	job = g_new0(LoadJob, 1);
	job->paths[0] = g_strdup(self->installed_file);
	job->paths[1] = g_strdup(self->admin_file);
	job->paths[2] = g_strdup(self->user_file);
	job->paths[3] = g_strdup(self->cache_file);
	job->built_in_date = g_strdup(self->updated);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_model_catalog_load_async);
	g_task_set_task_data(task, job, load_job_free);
	g_task_run_in_thread(task, load_thread);
}

/**
 * ai_model_catalog_load_finish:
 * @self: an #AiModelCatalog
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Applies what was read and emits #AiModelCatalog::changed.  When one file
 * was unusable the others are applied all the same, and the error names it.
 *
 * Returns: %TRUE when every file that exists was used
 *
 * Since: 0.32.0
 */
gboolean
ai_model_catalog_load_finish(
	AiModelCatalog  *self,
	GAsyncResult    *result,
	GError         **error
){
	LoadJob *job;
	GHashTableIter iter;
	gpointer provider;
	gpointer live;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	if (!g_task_propagate_boolean(G_TASK(result), error))
		return FALSE;

	job = g_task_get_task_data(G_TASK(result));
	if (job->shipped != NULL)
	{
		g_ptr_array_unref(self->shipped);
		self->shipped = g_steal_pointer(&job->shipped);
		g_free(self->updated);
		self->updated = g_steal_pointer(&job->updated);
	}
	g_ptr_array_unref(self->user);
	self->user = g_steal_pointer(&job->user);

	/* A list read while the files were being read is newer than the cache. */
	g_hash_table_iter_init(&iter, job->live);
	while (g_hash_table_iter_next(&iter, &provider, &live))
	{
		LiveList *have = g_hash_table_lookup(self->live, provider);

		if (have == NULL || have->read_at < ((LiveList *)live)->read_at)
		{
			g_hash_table_iter_steal(&iter);
			g_hash_table_insert(self->live, provider, live);
		}
	}
	catalog_changed(self);

	if (job->problem != NULL)
	{
		g_propagate_error(error, g_steal_pointer(&job->problem));
		return FALSE;
	}

	return TRUE;
}

/**
 * ai_model_catalog_add_data:
 * @self: an #AiModelCatalog
 * @yaml: a catalog document, as models.yaml
 * @length: its length in bytes, or -1 when it is NUL-terminated
 * @error: return location for a #GError
 *
 * Adds a document over what is there: its models are new ones, or
 * corrections of the fields they state.  A malformed model is skipped with
 * a message and costs the others nothing.
 *
 * Returns: %TRUE when the document was one
 *
 * Since: 0.32.0
 */
gboolean
ai_model_catalog_add_data(
	AiModelCatalog  *self,
	const gchar     *yaml,
	gssize           length,
	GError         **error
){
	g_autoptr(GPtrArray) models = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), FALSE);
	g_return_val_if_fail(yaml != NULL, FALSE);

	models = read_document(yaml, length < 0 ? strlen(yaml) : (gsize)length,
	                       AI_MODEL_ORIGIN_USER, NULL, error);
	if (models == NULL)
		return FALSE;
	for (i = 0; i < models->len; i++)
		g_ptr_array_add(self->user, ai_model_info_ref(g_ptr_array_index(models, i)));
	catalog_changed(self);

	return TRUE;
}

/* ── Looking things up ───────────────────────────────────────────── */

/**
 * ai_model_catalog_get_updated:
 * @self: an #AiModelCatalog
 *
 * Returns: (transfer none) (nullable): the date (YYYY-MM-DD) the shipped
 *   table's facts were checked
 *
 * Since: 0.32.0
 */
const gchar *
ai_model_catalog_get_updated(AiModelCatalog *self)
{
	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), NULL);

	return self->updated;
}

/**
 * ai_model_catalog_list_providers:
 * @self: an #AiModelCatalog
 *
 * Returns: (transfer full) (element-type utf8): the providers it has models
 *   of, in the order it has them
 *
 * Since: 0.32.0
 */
GList *
ai_model_catalog_list_providers(AiModelCatalog *self)
{
	GList *providers = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), NULL);

	for (i = 0; i < self->models->len; i++)
	{
		AiModelInfo *info = g_ptr_array_index(self->models, i);

		if (g_list_find_custom(providers, info->provider, (GCompareFunc)strcmp) == NULL)
			providers = g_list_append(providers, g_strdup(info->provider));
	}

	return providers;
}

/**
 * ai_model_catalog_list:
 * @self: an #AiModelCatalog
 * @provider: (nullable): a provider's canonical name, or %NULL for all
 * @include_retired: whether to include models requests to which fail
 *
 * The models of a provider: the shipped table's order, the newest and
 * largest first, then what only the provider's own list names.
 *
 * Returns: (transfer full) (element-type AiModelInfo): the models
 *
 * Since: 0.32.0
 */
GList *
ai_model_catalog_list(
	AiModelCatalog *self,
	const gchar    *provider,
	gboolean        include_retired
){
	GList *models = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), NULL);

	for (i = self->models->len; i > 0; i--)
	{
		AiModelInfo *info = g_ptr_array_index(self->models, i - 1);

		if (provider != NULL && !g_str_equal(info->provider, provider))
			continue;
		if (!include_retired && info->status == AI_MODEL_STATUS_RETIRED)
			continue;
		models = g_list_prepend(models, ai_model_info_ref(info));
	}

	return models;
}

/* By id, then by alias; for any provider when @provider is NULL. */
static AiModelInfo *
find_model(AiModelCatalog *self, const gchar *provider, const gchar *name)
{
	AiModelInfo *alias = NULL;
	guint i;

	if (provider != NULL)
	{
		AiModelInfo *exact = find_exact(self, provider, name);

		if (exact != NULL)
			return exact;
	}

	for (i = 0; i < self->models->len; i++)
	{
		AiModelInfo *info = g_ptr_array_index(self->models, i);

		if (provider != NULL && !g_str_equal(info->provider, provider))
			continue;
		if (g_str_equal(info->id, name))
			return info;
		if (alias == NULL && info->aliases != NULL &&
		    g_strv_contains((const gchar * const *)info->aliases, name))
			alias = info;
	}

	return alias;
}

/* "-20260217" at the end of a dated id. */
static gboolean
has_date_suffix(const gchar *name)
{
	gsize length = strlen(name);
	guint i;

	if (length < 10 || name[length - 9] != '-')
		return FALSE;
	for (i = 1; i <= 8; i++)
		if (!g_ascii_isdigit(name[length - i]))
			return FALSE;

	return TRUE;
}

/*
 * The HTTP provider behind a "vendor/model" id, which is how opencode and
 * pi write one.  Only the makers' own APIs: a reseller may give the same
 * model a smaller window.
 */
static const gchar *
vendor_provider(const gchar *name, const gchar **rest)
{
	static const struct { const gchar *vendor; const gchar *provider; } vendors[] = {
		{ "anthropic/", "claude" },
		{ "openai/", "openai" },
		{ "google/", "gemini" },
		{ "xai/", "grok" },
		{ "ollama/", "ollama" }
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(vendors); i++)
		if (g_str_has_prefix(name, vendors[i].vendor))
		{
			*rest = name + strlen(vendors[i].vendor);
			return vendors[i].provider;
		}

	return NULL;
}

/**
 * ai_model_catalog_lookup:
 * @self: an #AiModelCatalog
 * @provider: (nullable): a provider's canonical name, or %NULL for any
 * @model: (nullable): what the provider is given: an id, an alias, a dated
 *   id, `vendor/id`, or `id[1m]`; %NULL or `default` for the provider's
 *   default
 *
 * Finds a model however it is written.  For `vendor/id` the facts are those
 * of the vendor's own API where the provider's list states none.  Nothing
 * is guessed from a name that only resembles one: an unknown model is %NULL.
 *
 * Returns: (transfer full) (nullable): the model, or %NULL
 *
 * Since: 0.32.0
 */
AiModelInfo *
ai_model_catalog_lookup(
	AiModelCatalog *self,
	const gchar    *provider,
	const gchar    *model
){
	g_autofree gchar *name = NULL;
	const gchar *vendor;
	const gchar *rest = NULL;
	AiModelInfo *found;
	AiModelInfo *copy;
	gboolean million = FALSE;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), NULL);

	if (model == NULL || model[0] == '\0' || g_str_equal(model, "default"))
		return provider != NULL ? ai_model_catalog_get_default(self, provider) : NULL;

	name = g_strdup(model);
	if (g_str_has_suffix(name, "[1m]"))
	{
		million = TRUE;
		name[strlen(name) - 4] = '\0';
	}

	found = find_model(self, provider, name);
	if (found == NULL && has_date_suffix(name))
	{
		name[strlen(name) - 9] = '\0';
		found = find_model(self, provider, name);
	}

	vendor = vendor_provider(name, &rest);
	if (vendor != NULL && (found == NULL || found->context_window == 0))
	{
		AiModelInfo *original = find_model(self, vendor, rest);

		if (original != NULL && found == NULL)
			found = original;
		else if (original != NULL)
		{
			/* The listed entry, with the vendor's facts where it has none. */
			copy = ai_model_info_merge_internal(original, found);
			g_free(copy->provider);
			copy->provider = g_strdup(found->provider);
			g_free(copy->id);
			copy->id = g_strdup(found->id);
			copy->origin = found->origin;
			copy->is_default = found->is_default;
			return copy;
		}
	}
	if (found == NULL)
		return NULL;
	if (!million || found->context_window >= ONE_MILLION)
		return ai_model_info_ref(found);

	copy = ai_model_info_copy_internal(found);
	copy->context_window = ONE_MILLION;

	return copy;
}

/**
 * ai_model_catalog_get_default:
 * @self: an #AiModelCatalog
 * @provider: a provider's canonical name
 *
 * Returns: (transfer full) (nullable): the model the provider is used with
 *   when none is named, or %NULL when nothing says
 *
 * Since: 0.32.0
 */
AiModelInfo *
ai_model_catalog_get_default(AiModelCatalog *self, const gchar *provider)
{
	AiModelInfo *from_list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), NULL);
	g_return_val_if_fail(provider != NULL, NULL);

	for (i = 0; i < self->models->len; i++)
	{
		AiModelInfo *info = g_ptr_array_index(self->models, i);

		if (!info->is_default || !g_str_equal(info->provider, provider))
			continue;
		/* A table's answer wins over the provider's own. */
		if (info->origin != AI_MODEL_ORIGIN_LIVE)
			return ai_model_info_ref(info);
		if (from_list == NULL)
			from_list = info;
	}

	return from_list != NULL ? ai_model_info_ref(from_list) : NULL;
}

/**
 * ai_model_catalog_get_context_window:
 * @self: an #AiModelCatalog
 * @provider: (nullable): as for ai_model_catalog_lookup()
 * @model: (nullable): as for ai_model_catalog_lookup()
 *
 * Returns: how many tokens the model can have in context, or 0 when that
 *   is not known
 *
 * Since: 0.32.0
 */
gint64
ai_model_catalog_get_context_window(
	AiModelCatalog *self,
	const gchar    *provider,
	const gchar    *model
){
	g_autoptr(AiModelInfo) info = ai_model_catalog_lookup(self, provider, model);

	return info != NULL ? info->context_window : 0;
}

/* ── Reading a provider's own list ───────────────────────────────── */

/*
 * Which endpoint or account a list is of, as a digest: a list of one
 * server's models says nothing about another's.  The API key is not part
 * of it, so two keys of one service share a list.
 */
static gchar *
provider_identity(AiProvider *provider)
{
	g_autofree gchar *text = NULL;

	if (AI_IS_CLIENT(provider))
		text = g_strdup(ai_config_get_base_url(
			ai_client_get_config(AI_CLIENT(provider)),
			ai_provider_get_provider_type(provider)));
	else if (AI_IS_CLI_CLIENT(provider))
	{
		const gchar *directory =
			ai_cli_client_get_config_dir(AI_CLI_CLIENT(provider));
		const gchar *home =
			ai_cli_client_lookup_env(AI_CLI_CLIENT(provider), "HOME");

		text = g_strconcat(directory != NULL ? directory : "", "\n",
		                   home != NULL ? home : "", NULL);
	}

	return g_compute_checksum_for_string(G_CHECKSUM_SHA256,
	                                     text != NULL ? text : "", -1);
}

/*
 * Whether list_models asks the provider.  The others return a list written
 * into their client, which cannot say that a model is gone.
 */
static gboolean
lists_live(AiProviderType type)
{
	switch (type)
	{
		case AI_PROVIDER_CLAUDE:
		case AI_PROVIDER_OPENAI:
		case AI_PROVIDER_OPENAI_COMPATIBLE:
		case AI_PROVIDER_GEMINI:
		case AI_PROVIDER_GROK:
		case AI_PROVIDER_OLLAMA:
		case AI_PROVIDER_OPENCODE:
			return TRUE;
		default:
			return FALSE;
	}
}

typedef struct
{
	gchar        *provider;
	gchar        *identity;
	gboolean      complete;
	GCancellable *stop;
	GCancellable *outer;
	gulong        relay;
	GSource      *deadline;
	gboolean      expired;
} Refresh;

static void
refresh_free(gpointer data)
{
	Refresh *refresh = data;

	if (refresh->deadline != NULL)
	{
		g_source_destroy(refresh->deadline);
		g_source_unref(refresh->deadline);
	}
	if (refresh->relay != 0)
		g_cancellable_disconnect(refresh->outer, refresh->relay);
	g_clear_object(&refresh->outer);
	g_clear_object(&refresh->stop);
	g_free(refresh->provider);
	g_free(refresh->identity);
	g_free(refresh);
}

static gboolean
on_refresh_deadline(gpointer user_data)
{
	Refresh *refresh = user_data;

	refresh->expired = TRUE;
	g_cancellable_cancel(refresh->stop);

	return G_SOURCE_REMOVE;
}

static void
on_refresh_cancelled(GCancellable *outer, gpointer stop)
{
	(void)outer;
	g_cancellable_cancel(G_CANCELLABLE(stop));
}

/* Takes @models (may be NULL) and @error. */
static void
refresh_done(GTask *task, GPtrArray *models, GError *error)
{
	AiModelCatalog *self = g_task_get_source_object(task);
	Refresh *refresh = g_task_get_task_data(task);
	LiveList *live;

	if (error != NULL)
	{
		if (refresh->expired)
		{
			g_error_free(error);
			error = g_error_new(AI_ERROR, AI_ERROR_TIMEOUT,
			                    "%s did not list its models in %d seconds",
			                    refresh->provider, CATALOG_LIST_TIMEOUT_MS / 1000);
		}
		g_task_return_error(task, error);
		return;
	}

	live = g_new0(LiveList, 1);
	live->identity = g_strdup(refresh->identity);
	live->read_at = g_get_real_time() / G_USEC_PER_SEC;
	live->complete = refresh->complete;
	live->models = models;
	g_hash_table_insert(self->live, g_strdup(refresh->provider), live);
	catalog_save_cache(self);
	catalog_changed(self);
	g_task_return_boolean(task, TRUE);
}

static void
on_live_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	GError *error = NULL;
	GPtrArray *models =
		ai_model_live_list_finish(AI_CLI_CLIENT(source), result, &error);

	refresh_done(task, models, error);
}

static void
on_provider_listed(GObject *source, GAsyncResult *result, gpointer user_data)
{
	g_autoptr(GTask) task = user_data;
	Refresh *refresh = g_task_get_task_data(task);
	GError *error = NULL;
	GList *ids = ai_provider_list_models_finish(AI_PROVIDER(source), result, &error);
	GPtrArray *models = NULL;
	GList *item;

	if (error == NULL)
	{
		models = new_models();
		for (item = ids; item != NULL; item = item->next)
			if (item->data != NULL && ((const gchar *)item->data)[0] != '\0')
				g_ptr_array_add(models, ai_model_info_new_internal(
					refresh->provider, item->data, AI_MODEL_ORIGIN_LIVE));
	}
	g_list_free_full(ids, g_free);
	refresh_done(task, models, error);
}

/**
 * ai_model_catalog_refresh_async:
 * @self: an #AiModelCatalog
 * @provider: the provider to ask
 * @max_age: how old, in seconds, a list already held may be; 0 always asks
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when the list is there
 * @user_data: data for @callback
 *
 * Asks a provider which models it has, and adds the answer.  This may use
 * the network or start the provider's program; it never runs a model.  It
 * is given thirty seconds.
 *
 * Codex is asked over `codex app-server` (`model/list`), Grok Build with
 * `grok models` and Pi with `pi --list-models`; every other provider through ai_provider_list_models_async().
 * Some of those answer from a list of their own, which adds models and does
 * not say that one is gone: ai_model_info_get_listed() stays unknown for
 * what it lacks.
 *
 * Since: 0.32.0
 */
void
ai_model_catalog_refresh_async(
	AiModelCatalog      *self,
	AiProvider          *provider,
	guint                max_age,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	AiProviderType type;
	Refresh *refresh;
	LiveList *have;
	gint64 age;

	g_return_if_fail(AI_IS_MODEL_CATALOG(self));
	g_return_if_fail(AI_IS_PROVIDER(provider));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_model_catalog_refresh_async);
	type = ai_provider_get_provider_type(provider);

	refresh = g_new0(Refresh, 1);
	refresh->provider = g_strdup(ai_provider_type_to_string(type));
	refresh->identity = provider_identity(provider);
	refresh->stop = g_cancellable_new();
	g_task_set_task_data(task, refresh, refresh_free);

	have = g_hash_table_lookup(self->live, refresh->provider);
	age = ai_model_catalog_get_age(self, refresh->provider);
	if (have != NULL && g_strcmp0(have->identity, refresh->identity) == 0 &&
	    age >= 0 && age < (gint64)max_age)
	{
		g_task_return_boolean(task, TRUE);
		return;
	}
	if (AI_PROVIDER_GET_IFACE(provider)->list_models_async == NULL)
	{
		g_task_return_new_error(task, AI_ERROR, AI_ERROR_NOT_SUPPORTED,
		                        "%s cannot list its models", refresh->provider);
		return;
	}

	refresh->deadline = g_timeout_source_new(CATALOG_LIST_TIMEOUT_MS);
	g_source_set_callback(refresh->deadline, on_refresh_deadline, refresh, NULL);
	g_source_attach(refresh->deadline, g_main_context_get_thread_default());
	if (cancellable != NULL)
	{
		refresh->outer = g_object_ref(cancellable);
		refresh->relay = g_cancellable_connect(cancellable,
			G_CALLBACK(on_refresh_cancelled), g_object_ref(refresh->stop),
			g_object_unref);
	}

	if (AI_IS_CLI_CLIENT(provider) && ai_model_live_supported(AI_CLI_CLIENT(provider)))
	{
		refresh->complete = TRUE;
		ai_model_live_list_async(AI_CLI_CLIENT(provider), CATALOG_LIST_TIMEOUT_MS,
		                         refresh->stop, on_live_listed,
		                         g_steal_pointer(&task));
	}
	else
	{
		refresh->complete = lists_live(type);
		ai_provider_list_models_async(provider, refresh->stop, on_provider_listed,
		                              g_steal_pointer(&task));
	}
}

/**
 * ai_model_catalog_refresh_finish:
 * @self: an #AiModelCatalog
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when the list is there; on %FALSE the catalog is as it was
 *
 * Since: 0.32.0
 */
gboolean
ai_model_catalog_refresh_finish(
	AiModelCatalog  *self,
	GAsyncResult    *result,
	GError         **error
){
	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

/**
 * ai_model_catalog_get_age:
 * @self: an #AiModelCatalog
 * @provider: a provider's canonical name
 *
 * Returns: how many seconds ago the provider's own list was read, or -1
 *   when it never was
 *
 * Since: 0.32.0
 */
gint64
ai_model_catalog_get_age(AiModelCatalog *self, const gchar *provider)
{
	LiveList *live;

	g_return_val_if_fail(AI_IS_MODEL_CATALOG(self), -1);
	g_return_val_if_fail(provider != NULL, -1);

	live = g_hash_table_lookup(self->live, provider);
	if (live == NULL)
		return -1;

	return MAX(0, g_get_real_time() / G_USEC_PER_SEC - live->read_at);
}
