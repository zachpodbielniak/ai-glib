/*
 * ai-file-agent-store.c - Agent records in a directory
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * One JSON file per agent, in a directory per session.  The directory is
 * 0700 and the files 0600, since an agent's history holds whatever it
 * read.  A write is atomic, so a crash leaves the old record or the new
 * one.  A file that cannot be read costs itself: it is not listed as
 * broken, moved or deleted, and the others load.
 *
 * The directory is claimed with flock() by the process that writes it.
 * Without that, opening a session in a second terminal would find the
 * first one's running agents and declare them interrupted.
 */

#include "agent/ai-file-agent-store.h"

#include "core/ai-cli-client.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define RECORD_MAX_BYTES (16 * 1024 * 1024)
#define RECORDS_MAX      (1000)
#define ID_MAX_BYTES     (120)
#define RECORD_SUFFIX    ".json"
#define VALUE_DEPTH_MAX  (8)

struct _AiFileAgentStore
{
	GObject parent_instance;

	gchar *directory;
	gint   lock_fd;             /* -1 until claimed */
};

static void store_iface_init(AiAgentStoreInterface *iface);

/**
 * AiFileAgentStore:
 *
 * Records as files in a directory, one a session.
 */
G_DEFINE_TYPE_WITH_CODE(AiFileAgentStore, ai_file_agent_store, G_TYPE_OBJECT,
                        G_IMPLEMENT_INTERFACE(AI_TYPE_AGENT_STORE,
                                              store_iface_init))

static void
ai_file_agent_store_finalize(GObject *object)
{
	AiFileAgentStore *self = AI_FILE_AGENT_STORE(object);

	/* Closing the descriptor is what releases the claim. */
	if (self->lock_fd >= 0) close(self->lock_fd);
	g_free(self->directory);

	G_OBJECT_CLASS(ai_file_agent_store_parent_class)->finalize(object);
}

static void
ai_file_agent_store_class_init(AiFileAgentStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_file_agent_store_finalize;
}

static void
ai_file_agent_store_init(AiFileAgentStore *self)
{
	self->lock_fd = -1;
}

/**
 * ai_file_agent_store_new:
 * @directory: where the records are, created when first written to
 *
 * Creates a store over @directory.
 *
 * Returns: (transfer full): a new #AiFileAgentStore
 */
AiFileAgentStore *
ai_file_agent_store_new(const gchar *directory)
{
	AiFileAgentStore *self;

	g_return_val_if_fail(directory != NULL && directory[0] != '\0', NULL);

	self = g_object_new(AI_TYPE_FILE_AGENT_STORE, NULL);
	self->directory = g_strdup(directory);
	return self;
}

/**
 * ai_file_agent_store_new_for_session:
 * @session_id: the session the agents belong to, a plain identifier
 *
 * Creates a store over `$XDG_STATE_HOME/ai-glib/agents/<session_id>`.
 *
 * Returns: (transfer full) (nullable): a new #AiFileAgentStore, or %NULL
 *   when @session_id could not be the name of a directory
 */
AiFileAgentStore *
ai_file_agent_store_new_for_session(const gchar *session_id)
{
	g_autofree gchar *directory = NULL;

	if (session_id == NULL || session_id[0] == '.' ||
	    !ai_cli_session_id_is_valid(session_id))
		return NULL;

	directory = g_build_filename(g_get_user_state_dir(), "ai-glib", "agents",
	                             session_id, NULL);
	return ai_file_agent_store_new(directory);
}

/**
 * ai_file_agent_store_get_directory:
 * @self: an #AiFileAgentStore
 *
 * Returns: (transfer none): where the records are
 */
const gchar *
ai_file_agent_store_get_directory(AiFileAgentStore *self)
{
	g_return_val_if_fail(AI_IS_FILE_AGENT_STORE(self), NULL);
	return self->directory;
}

/* ================================================================
 * Names
 * ================================================================ */

/*
 * An agent is named after its definition, which may be "code/reviewer" or
 * anything else a file is called.  Percent-encoding makes one path
 * component of it and can be read back, which is how a listing knows ids
 * without opening every file.  A leading dot is encoded too: it would
 * hide the record, and "." is not a file.
 */
static gchar *
path_for(AiFileAgentStore *self, const gchar *id, GError **error)
{
	g_autofree gchar *escaped = NULL;
	g_autofree gchar *leaf = NULL;

	if (id == NULL || id[0] == '\0' || strlen(id) > ID_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "an agent id must be 1 to %d bytes to be saved",
		            ID_MAX_BYTES);
		return NULL;
	}

	escaped = g_uri_escape_string(id, NULL, FALSE);
	leaf = escaped[0] == '.'
		? g_strconcat("%2E", escaped + 1, RECORD_SUFFIX, NULL)
		: g_strconcat(escaped, RECORD_SUFFIX, NULL);

	/* Three bytes for one is the worst case, and some file systems stop
	 * at 143 (eCryptfs); most at 255. */
	if (strlen(leaf) > 250)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "the agent id '%s' is too long to be a file name", id);
		return NULL;
	}

	return g_build_filename(self->directory, leaf, NULL);
}

static gchar *
id_from_leaf(const gchar *leaf)
{
	g_autofree gchar *stem = NULL;

	if (leaf[0] == '.' || !g_str_has_suffix(leaf, RECORD_SUFFIX)) return NULL;

	stem = g_strndup(leaf, strlen(leaf) - strlen(RECORD_SUFFIX));
	return g_uri_unescape_string(stem, NULL);
}

/* ================================================================
 * Claiming
 * ================================================================ */

static gboolean
store_claim(AiAgentStore *store, GError **error)
{
	AiFileAgentStore *self = AI_FILE_AGENT_STORE(store);
	g_autofree gchar *path = NULL;
	struct stat       info;
	gint              fd;

	if (self->lock_fd >= 0) return TRUE;

	if (g_mkdir_with_parents(self->directory, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "cannot create %s: %s", self->directory,
		            g_strerror(errno));
		return FALSE;
	}

	path = g_build_filename(self->directory, ".lock", NULL);

	/* O_NONBLOCK: a fifo of that name must not hold the writer up. */
	fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
	            0600);

	if (fd < 0 || fstat(fd, &info) != 0 || !S_ISREG(info.st_mode))
	{
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
		            "cannot lock %s: %s", self->directory,
		            fd < 0 ? g_strerror(errno) : "not a regular file");
		if (fd >= 0) close(fd);
		return FALSE;
	}

	if (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		close(fd);
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
		            "another running session already owns the agents in %s",
		            self->directory);
		return FALSE;
	}

	self->lock_fd = fd;
	return TRUE;
}

/* ================================================================
 * GVariant to JSON and back
 * ================================================================ */

static JsonNode *
variant_to_node(GVariant *value, guint depth)
{
	JsonNode *node;

	if (depth > VALUE_DEPTH_MAX) return NULL;

	if (g_variant_is_of_type(value, G_VARIANT_TYPE_VARIANT))
	{
		g_autoptr(GVariant) inner = g_variant_get_variant(value);

		return variant_to_node(inner, depth + 1);
	}

	if (g_variant_is_of_type(value, G_VARIANT_TYPE_VARDICT))
	{
		JsonObject   *object = json_object_new();
		GVariantIter  iter;
		const gchar  *key;
		GVariant     *member;

		node = json_node_new(JSON_NODE_OBJECT);
		json_node_take_object(node, object);

		g_variant_iter_init(&iter, value);
		while (g_variant_iter_next(&iter, "{&sv}", &key, &member))
		{
			JsonNode *below = variant_to_node(member, depth + 1);

			g_variant_unref(member);
			if (below == NULL)
			{
				json_node_unref(node);
				return NULL;
			}
			json_object_set_member(object, key, below);
		}
		return node;
	}

	if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING_ARRAY))
	{
		JsonArray *array = json_array_new();
		gsize      i;

		for (i = 0; i < g_variant_n_children(value); i++)
		{
			const gchar *text;

			g_variant_get_child(value, i, "&s", &text);
			json_array_add_string_element(array, text);
		}

		node = json_node_new(JSON_NODE_ARRAY);
		json_node_take_array(node, array);
		return node;
	}

	node = json_node_new(JSON_NODE_VALUE);

	if (g_variant_is_of_type(value, G_VARIANT_TYPE_STRING))
		json_node_set_string(node, g_variant_get_string(value, NULL));
	else if (g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN))
		json_node_set_boolean(node, g_variant_get_boolean(value));
	else if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT64))
		json_node_set_int(node, g_variant_get_int64(value));
	else if (g_variant_is_of_type(value, G_VARIANT_TYPE_INT32))
		json_node_set_int(node, g_variant_get_int32(value));
	else if (g_variant_is_of_type(value, G_VARIANT_TYPE_UINT32))
		json_node_set_int(node, g_variant_get_uint32(value));
	else if (g_variant_is_of_type(value, G_VARIANT_TYPE_DOUBLE))
		json_node_set_double(node, g_variant_get_double(value));
	else
	{
		json_node_unref(node);
		return NULL;
	}

	return node;
}

/* NULL for a value no record has; the member is then left out. */
static GVariant *
node_to_variant(JsonNode *node, guint depth)
{
	if (depth > VALUE_DEPTH_MAX) return NULL;

	if (JSON_NODE_HOLDS_OBJECT(node))
	{
		GVariantBuilder  builder;
		JsonObjectIter   iter;
		const gchar     *key;
		JsonNode        *member;

		g_variant_builder_init(&builder, G_VARIANT_TYPE_VARDICT);
		json_object_iter_init(&iter, json_node_get_object(node));
		while (json_object_iter_next(&iter, &key, &member))
		{
			GVariant *value = node_to_variant(member, depth + 1);

			if (value != NULL)
				g_variant_builder_add(&builder, "{sv}", key, value);
		}
		return g_variant_builder_end(&builder);
	}

	if (JSON_NODE_HOLDS_ARRAY(node))
	{
		GVariantBuilder  builder;
		JsonArray       *array = json_node_get_array(node);
		guint            i;

		g_variant_builder_init(&builder, G_VARIANT_TYPE_STRING_ARRAY);
		for (i = 0; i < json_array_get_length(array); i++)
		{
			const gchar *text = ai_json_array_get_string(array, i, NULL);

			if (text != NULL) g_variant_builder_add(&builder, "s", text);
		}
		return g_variant_builder_end(&builder);
	}

	if (!JSON_NODE_HOLDS_VALUE(node)) return NULL;

	switch (json_node_get_value_type(node))
	{
		case G_TYPE_STRING:
			return g_variant_new_string(json_node_get_string(node));
		case G_TYPE_BOOLEAN:
			return g_variant_new_boolean(json_node_get_boolean(node));
		case G_TYPE_INT64:
			return g_variant_new_int64(json_node_get_int(node));
		case G_TYPE_DOUBLE:
			return g_variant_new_double(json_node_get_double(node));
		default:
			return NULL;
	}
}

/* ================================================================
 * AiAgentStore
 * ================================================================ */

static gboolean
store_save(
	AiAgentStore  *store,
	const gchar   *id,
	GVariant      *record,
	GError       **error
){
	AiFileAgentStore   *self = AI_FILE_AGENT_STORE(store);
	g_autofree gchar   *path = NULL;
	g_autofree gchar   *text = NULL;
	g_autoptr(JsonNode) node = NULL;

	path = path_for(self, id, error);
	if (path == NULL || !store_claim(store, error)) return FALSE;

	node = g_variant_is_of_type(record, G_VARIANT_TYPE_VARDICT)
		? variant_to_node(record, 0) : NULL;

	if (node == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "the record of agent '%s' holds a type this store cannot "
		            "write", id);
		return FALSE;
	}

	text = json_to_string(node, TRUE);

	if (strlen(text) > RECORD_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "the record of agent '%s' is larger than %d MiB", id,
		            RECORD_MAX_BYTES / (1024 * 1024));
		return FALSE;
	}

	return g_file_set_contents_full(path, text, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600,
	                                error);
}

/*
 * The file is opened, checked on the descriptor and then read, so what
 * was checked is what is read.
 */
static gchar *
read_bounded(const gchar *path, GError **error)
{
	struct stat         info;
	g_autoptr(GString)  text = NULL;
	gchar               chunk[16 * 1024];
	gssize              got = 0;
	gint                fd;

	fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);

	if (fd < 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "cannot open %s: %s", path, g_strerror(errno));
		return NULL;
	}

	if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
	    info.st_size > RECORD_MAX_BYTES)
	{
		close(fd);
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_INVAL,
		            "%s is not a regular file of at most %d MiB", path,
		            RECORD_MAX_BYTES / (1024 * 1024));
		return NULL;
	}

	text = g_string_sized_new((gsize)info.st_size + 1);

	while (text->len <= RECORD_MAX_BYTES)
	{
		got = read(fd, chunk, sizeof chunk);
		if (got < 0 && errno == EINTR) continue;
		if (got <= 0) break;
		g_string_append_len(text, chunk, got);
	}

	close(fd);

	if (got < 0 || text->len > RECORD_MAX_BYTES ||
	    !g_utf8_validate(text->str, (gssize)text->len, NULL))
	{
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
		            "%s could not be read as text", path);
		return NULL;
	}

	return g_string_free((GString *)g_steal_pointer(&text), FALSE);
}

static GVariant *
store_load(AiAgentStore *store, const gchar *id, GError **error)
{
	AiFileAgentStore     *self = AI_FILE_AGENT_STORE(store);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar     *path = path_for(self, id, error);
	g_autofree gchar     *text = NULL;
	g_autoptr(GVariant)   record = NULL;
	const gchar          *inside = NULL;
	JsonNode             *root;

	if (path == NULL) return NULL;

	text = read_bounded(path, error);
	if (text == NULL) return NULL;

	if (!json_parser_load_from_data(parser, text, -1, error)) return NULL;

	root = json_parser_get_root(parser);
	if (root == NULL || !JSON_NODE_HOLDS_OBJECT(root))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s does not hold an agent", path);
		return NULL;
	}

	record = g_variant_ref_sink(node_to_variant(root, 0));

	/* A file copied under another name is not that agent. */
	if (g_variant_lookup(record, "id", "&s", &inside) &&
	    g_strcmp0(inside, id) != 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s holds agent '%s'", path, inside);
		return NULL;
	}

	return (GVariant *)g_steal_pointer(&record);
}

static gchar **
store_list(AiAgentStore *store, GError **error)
{
	AiFileAgentStore       *self = AI_FILE_AGENT_STORE(store);
	g_autoptr(GDir)         dir = NULL;
	g_autoptr(GError)       local = NULL;
	g_autoptr(GStrvBuilder) ids = g_strv_builder_new();
	const gchar            *leaf;
	guint                   n = 0;

	dir = g_dir_open(self->directory, 0, &local);

	if (dir == NULL)
	{
		/* No directory is a session that never started an agent. */
		if (g_error_matches(local, G_FILE_ERROR, G_FILE_ERROR_NOENT))
			return g_strv_builder_end(ids);

		g_propagate_error(error, (GError *)g_steal_pointer(&local));
		return NULL;
	}

	while (n < RECORDS_MAX && (leaf = g_dir_read_name(dir)) != NULL)
	{
		g_autofree gchar *id = id_from_leaf(leaf);

		if (id == NULL) continue;
		g_strv_builder_add(ids, id);
		n++;
	}

	return g_strv_builder_end(ids);
}

static gboolean
store_remove(AiAgentStore *store, const gchar *id, GError **error)
{
	AiFileAgentStore *self = AI_FILE_AGENT_STORE(store);
	g_autofree gchar *path = path_for(self, id, error);

	if (path == NULL || !store_claim(store, error)) return FALSE;

	if (g_unlink(path) == 0) return TRUE;

	if (errno != ENOENT)
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "cannot remove %s: %s", path, g_strerror(errno));
	return FALSE;
}

static void
store_iface_init(AiAgentStoreInterface *iface)
{
	iface->save = store_save;
	iface->load = store_load;
	iface->list = store_list;
	iface->remove = store_remove;
	iface->claim = store_claim;

	/* watch stays NULL: the claim makes this process the only writer. */
}
