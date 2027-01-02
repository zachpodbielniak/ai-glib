/*
 * ai-project-file.c - What a repository says about working in it
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * .ai-glib.yaml at the top of a worktree, in docs/vcs-project-file.org:
 *
 *   version: 1
 *   scripts:
 *     setup: { run: [npm, ci], run-on-worktree-create: true }
 *     dev:   { run: "npm run dev", stop-on-settle: true }
 *   worktree: { base: origin/main, submodules: true, sparse: [src] }
 *   repositories: { ignore: [vendor/x] }
 *   defaults: { provider: claude-code, model: opus, permission-mode: plan }
 *   preview: { url: "http://localhost:3000" }
 *
 * Whoever can push to the repository can write this file, so nothing in it
 * is trusted:
 *
 *  - A script runs only after the person approved exactly that command. The
 *    approval is a hash of its arguments, its directory, when it would run
 *    by itself, and the contents of any file of the repository it names. A
 *    change to any of these asks again.
 *  - `run` is an argument vector. A string is split the way a shell splits
 *    words, and no shell ever sees it.
 *  - The permission mode can only make a session stricter.
 *  - The preview URL is on this machine.
 *  - Every key is checked, as in a benchmark suite: a misspelled one is an
 *    error and not a setting that silently does nothing.
 */

#include "vcs/ai-project-file.h"
#include "vcs/ai-vcs-private.h"

#include "core/ai-json-util.h"
#include "core/ai-subprocess-util.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml-glib.h>

#define MAX_BYTES (256 * 1024)
#define MAX_NODES (10000)
#define MAX_DEPTH (16)
#define MAX_SCRIPTS (64)
#define MAX_ARGS (256)

/* ================================================================
 * AiProjectScript
 * ================================================================ */

struct _AiProjectScript
{
	GObject    parent_instance;
	gchar     *name;
	gchar    **argv;
	gchar     *directory;
	gboolean   on_create;
	gboolean   on_settle;
	gboolean   stop_on_settle;
	gboolean   approved;
	gchar     *hash;       /* of what was read, which is what is shown */
};
/**
 * AiProjectScript:
 *
 * One script in it.
 */
G_DEFINE_TYPE(AiProjectScript, ai_project_script, G_TYPE_OBJECT)

static void
ai_project_script_finalize(GObject *object)
{
	AiProjectScript *self = AI_PROJECT_SCRIPT(object);

	g_free(self->name);
	g_strfreev(self->argv);
	g_free(self->directory);
	g_free(self->hash);
	G_OBJECT_CLASS(ai_project_script_parent_class)->finalize(object);
}

static void
ai_project_script_class_init(AiProjectScriptClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_project_script_finalize;
}

static void
ai_project_script_init(AiProjectScript *self)
{
	(void)self;
}

/**
 * ai_project_script_get_name:
 * @self: a script
 *
 * Returns: (transfer none): its name
 */
const gchar *
ai_project_script_get_name(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), NULL);
	return self->name;
}

/**
 * ai_project_script_get_argv:
 * @self: a script
 *
 * Returns: (transfer none) (array zero-terminated=1): the program and its
 *   arguments
 */
const gchar * const *
ai_project_script_get_argv(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), NULL);
	return (const gchar * const *)self->argv;
}

/**
 * ai_project_script_dup_command_line:
 * @self: a script
 *
 * Returns: (transfer full): the command as it must be shown to the person
 *   who is asked to approve it, every argument quoted that needs it and
 *   control characters spelled out
 */
gchar *
ai_project_script_dup_command_line(AiProjectScript *self)
{
	g_autoptr(GString) text = g_string_new(NULL);
	gsize i;

	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), NULL);
	for (i = 0; self->argv[i] != NULL; i++)
	{
		const gchar *p;
		g_autofree gchar *quoted = NULL;

		for (p = self->argv[i]; *p != '\0'; p++)
			if (!g_ascii_isalnum(*p) && strchr("-_./:=,+@%", *p) == NULL)
				break;
		if (*p != '\0' || *self->argv[i] == '\0')
			quoted = g_shell_quote(self->argv[i]);
		g_string_append_printf(text, "%s%s", i > 0 ? " " : "", quoted != NULL ? quoted : self->argv[i]);
	}
	return ai_vcs_display_path(text->str);
}

/**
 * ai_project_script_get_directory:
 * @self: a script
 *
 * Returns: (transfer none) (nullable) (type filename): where it runs, from
 *   the top of the worktree; %NULL for the top itself
 */
const gchar *
ai_project_script_get_directory(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), NULL);
	return self->directory;
}

/**
 * ai_project_script_get_run_on_worktree_create:
 * @self: a script
 *
 * Returns: whether it is meant to run in every new worktree
 */
gboolean
ai_project_script_get_run_on_worktree_create(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), FALSE);
	return self->on_create;
}

/**
 * ai_project_script_get_run_on_settle:
 * @self: a script
 *
 * Returns: whether it is meant to run when a session is settled
 */
gboolean
ai_project_script_get_run_on_settle(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), FALSE);
	return self->on_settle;
}

/**
 * ai_project_script_get_stop_on_settle:
 * @self: a script
 *
 * Returns: whether it is meant to be stopped when a session is settled
 */
gboolean
ai_project_script_get_stop_on_settle(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), FALSE);
	return self->stop_on_settle;
}

/**
 * ai_project_script_get_is_approved:
 * @self: a script
 *
 * Returns: whether the person had approved exactly this command when the
 *   file was read or ai_project_file_approve() was called. It is looked at
 *   again before the script runs.
 */
gboolean
ai_project_script_get_is_approved(AiProjectScript *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(self), FALSE);
	return self->approved;
}

/* ================================================================
 * AiProjectFile
 * ================================================================ */

struct _AiProjectFile
{
	GObject      parent_instance;
	gchar       *root;
	gchar       *project;      /* what approvals are kept under */
	GPtrArray   *scripts;
	gchar       *base;
	gboolean     submodules;
	gchar      **sparse;
	gchar      **ignored;
	gchar       *provider;
	gchar       *model;
	gchar       *mode;
	gchar       *url;
};
/**
 * AiProjectFile:
 *
 * A parsed `.ai-glib.yaml`.
 */
G_DEFINE_TYPE(AiProjectFile, ai_project_file, G_TYPE_OBJECT)

static void
ai_project_file_finalize(GObject *object)
{
	AiProjectFile *self = AI_PROJECT_FILE(object);

	g_free(self->root);
	g_free(self->project);
	g_ptr_array_unref(self->scripts);
	g_free(self->base);
	g_strfreev(self->sparse);
	g_strfreev(self->ignored);
	g_free(self->provider);
	g_free(self->model);
	g_free(self->mode);
	g_free(self->url);
	G_OBJECT_CLASS(ai_project_file_parent_class)->finalize(object);
}

static void
ai_project_file_class_init(AiProjectFileClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_project_file_finalize;
}

static void
ai_project_file_init(AiProjectFile *self)
{
	self->scripts = g_ptr_array_new_with_free_func(g_object_unref);
	self->ignored = g_new0(gchar *, 1);
}

/* ---- reading YAML ------------------------------------------------------- */

static gboolean
fail(GError **error, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

static gboolean
fail(GError **error, const gchar *format, ...)
{
	g_autofree gchar *message = NULL;
	va_list args;

	va_start(args, format);
	message = g_strdup_vprintf(format, args);
	va_end(args);
	g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s: %s", AI_PROJECT_FILE_NAME, message);
	return FALSE;
}

/* Checked once over the whole tree, so later walks need no guard. */
static gboolean
check_shape(YamlNode *node, guint depth, guint *count, GError **error)
{
	guint i;

	if (++(*count) > MAX_NODES || depth > MAX_DEPTH)
		return fail(error, "too large or nested too deeply");
	if (yaml_node_get_node_type(node) == YAML_NODE_MAPPING)
	{
		YamlMapping *mapping = yaml_node_get_mapping(node);
		g_autoptr(GList) names = yaml_mapping_get_members(mapping);
		GList *l;

		for (l = names; l != NULL; l = l->next)
			if (!check_shape(yaml_mapping_get_member(mapping, l->data), depth + 1, count, error))
				return FALSE;
	}
	else if (yaml_node_get_node_type(node) == YAML_NODE_SEQUENCE)
	{
		YamlSequence *sequence = yaml_node_get_sequence(node);

		for (i = 0; i < yaml_sequence_get_length(sequence); i++)
			if (!check_shape(yaml_sequence_get_element(sequence, i), depth + 1, count, error))
				return FALSE;
	}
	return TRUE;
}

/* A mapping with none but the @known keys, NULL-terminated. */
static gboolean
check_mapping(YamlNode *node, const gchar *where, const gchar *const *known, GError **error)
{
	g_autoptr(GList) names = NULL;
	GList *l;

	if (yaml_node_get_node_type(node) != YAML_NODE_MAPPING)
		return fail(error, "'%s' must be a mapping", where);
	names = yaml_mapping_get_members(yaml_node_get_mapping(node));
	for (l = names; known != NULL && l != NULL; l = l->next)
		if (!g_strv_contains(known, l->data))
			return fail(error, "unknown key '%s' in %s", (const gchar *)l->data, where);
	return TRUE;
}

static YamlNode *
member(YamlNode *node, const gchar *name)
{
	YamlNode *child = yaml_mapping_get_member(yaml_node_get_mapping(node), name);

	return child != NULL && yaml_node_get_node_type(child) != YAML_NODE_NULL ? child : NULL;
}

static gboolean
read_text(YamlNode *node, const gchar *name, const gchar *where, gchar **out, GError **error)
{
	YamlNode *child = member(node, name);
	const gchar *text;

	if (child == NULL)
		return TRUE;
	text = yaml_node_get_node_type(child) == YAML_NODE_SCALAR ? yaml_node_get_scalar(child) : NULL;
	if (text == NULL || *text == '\0' || strchr(text, '\n') != NULL)
		return fail(error, "'%s' in %s must be one line of text", name, where);
	*out = g_strdup(text);
	return TRUE;
}

/* YAML 1.2: only an unquoted true or false. */
static gboolean
read_flag(YamlNode *node, const gchar *name, const gchar *where, gboolean *out, GError **error)
{
	YamlNode *child = member(node, name);
	const gchar *text;
	YamlScalarStyle style;

	if (child == NULL)
		return TRUE;
	text = yaml_node_get_node_type(child) == YAML_NODE_SCALAR ? yaml_node_get_scalar(child) : NULL;
	style = text != NULL ? yaml_node_get_scalar_style(child) : YAML_SCALAR_STYLE_ANY;
	if (text == NULL || (style != YAML_SCALAR_STYLE_PLAIN && style != YAML_SCALAR_STYLE_ANY) ||
	    (!g_str_equal(text, "true") && !g_str_equal(text, "false")))
		return fail(error, "'%s' in %s must be true or false", name, where);
	*out = g_str_equal(text, "true");
	return TRUE;
}

static gboolean
read_list(YamlNode *child, const gchar *name, const gchar *where, gchar ***out, GError **error)
{
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
	YamlSequence *sequence;
	guint i;

	if (child == NULL)
		return TRUE;
	if (yaml_node_get_node_type(child) != YAML_NODE_SEQUENCE)
		return fail(error, "'%s' in %s must be a list", name, where);
	sequence = yaml_node_get_sequence(child);
	if (yaml_sequence_get_length(sequence) > MAX_ARGS)
		return fail(error, "'%s' in %s is too long", name, where);
	for (i = 0; i < yaml_sequence_get_length(sequence); i++)
	{
		YamlNode *item = yaml_sequence_get_element(sequence, i);
		const gchar *text = yaml_node_get_node_type(item) == YAML_NODE_SCALAR ? yaml_node_get_scalar(item) : NULL;

		if (text == NULL)
			return fail(error, "'%s' in %s must be a list of text", name, where);
		g_ptr_array_add(items, g_strdup(text));
	}
	g_ptr_array_add(items, NULL);
	g_strfreev(*out);
	*out = (gchar **)g_ptr_array_free(g_steal_pointer(&items), FALSE);
	return TRUE;
}

static gboolean
read_script(AiProjectFile *self, const gchar *name, YamlNode *node, GError **error)
{
	static const gchar *const known[] = {
		"run", "directory", "run-on-worktree-create", "run-on-settle", "stop-on-settle", NULL
	};
	g_autoptr(AiProjectScript) script = g_object_new(AI_TYPE_PROJECT_SCRIPT, NULL);
	g_autofree gchar *where = g_strdup_printf("script '%s'", name);
	YamlNode *run;
	const gchar *p;

	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && *p != '-' && *p != '_')
			break;
	if (*p != '\0' || p == name || p - name > 64)
		return fail(error, "a script's name is letters, digits, '-' and '_'");
	if (!check_mapping(node, where, known, error))
		return FALSE;
	script->name = g_strdup(name);
	run = member(node, "run");
	if (run == NULL)
		return fail(error, "%s has no 'run'", where);
	if (yaml_node_get_node_type(run) == YAML_NODE_SCALAR)
	{
		g_autoptr(GError) local = NULL;

		if (!g_shell_parse_argv(yaml_node_get_scalar(run), NULL, &script->argv, &local))
			return fail(error, "'run' in %s: %s", where, local->message);
	}
	else if (!read_list(run, "run", where, &script->argv, error))
		return FALSE;
	if (script->argv == NULL || script->argv[0] == NULL || *script->argv[0] == '\0')
		return fail(error, "'run' in %s is empty", where);
	if (!read_text(node, "directory", where, &script->directory, error) ||
	    !read_flag(node, "run-on-worktree-create", where, &script->on_create, error) ||
	    !read_flag(node, "run-on-settle", where, &script->on_settle, error) ||
	    !read_flag(node, "stop-on-settle", where, &script->stop_on_settle, error))
		return FALSE;
	if (script->directory != NULL && !ai_vcs_path_is_safe(script->directory))
		return fail(error, "'directory' in %s must be inside the repository", where);
	g_ptr_array_add(self->scripts, g_steal_pointer(&script));
	return TRUE;
}

/* From the one that lets a session do least. */
static const gchar *const permission_modes[] = {
	"plan", "supervised", "accept-edits", "auto", "full-access", NULL
};

static gint
mode_rank(const gchar *mode)
{
	gint i;

	for (i = 0; permission_modes[i] != NULL; i++)
		if (g_strcmp0(permission_modes[i], mode) == 0)
			return i;
	return -1;
}

static gboolean
url_is_local(const gchar *text)
{
	g_autoptr(GUri) uri = g_uri_parse(text, G_URI_FLAGS_NONE, NULL);
	g_autoptr(GInetAddress) address = NULL;
	const gchar *host = uri != NULL ? g_uri_get_host(uri) : NULL;

	if (host == NULL || g_uri_get_userinfo(uri) != NULL ||
	    (g_strcmp0(g_uri_get_scheme(uri), "http") != 0 && g_strcmp0(g_uri_get_scheme(uri), "https") != 0))
		return FALSE;
	address = g_inet_address_new_from_string(host);
	if (address != NULL)
		return g_inet_address_get_is_loopback(address);
	return g_ascii_strcasecmp(host, "localhost") == 0 || g_str_has_suffix(host, ".localhost");
}

static gboolean
read_document(AiProjectFile *self, YamlNode *root, GError **error)
{
	static const gchar *const top[] = {
		"version", "scripts", "worktree", "repositories", "defaults", "preview", NULL
	};
	static const gchar *const in_worktree[] = { "base", "submodules", "sparse", NULL };
	static const gchar *const in_repositories[] = { "ignore", NULL };
	static const gchar *const in_defaults[] = { "provider", "model", "permission-mode", NULL };
	static const gchar *const in_preview[] = { "url", NULL };
	g_autofree gchar *version = NULL;
	YamlNode *node;
	gsize i;

	if (!check_mapping(root, "the file", top, error) || !read_text(root, "version", "the file", &version, error))
		return FALSE;
	if (g_strcmp0(version, "1") != 0)
		return fail(error, "'version' must be 1");
	if ((node = member(root, "scripts")) != NULL)
	{
		g_autoptr(GList) names = NULL;
		GList *l;

		if (!check_mapping(node, "scripts", NULL, error))
			return FALSE;
		names = yaml_mapping_get_members(yaml_node_get_mapping(node));
		if (g_list_length(names) > MAX_SCRIPTS)
			return fail(error, "more than %d scripts", MAX_SCRIPTS);
		for (l = names; l != NULL; l = l->next)
			if (!read_script(self, l->data, yaml_mapping_get_member(yaml_node_get_mapping(node), l->data), error))
				return FALSE;
	}
	if ((node = member(root, "worktree")) != NULL)
	{
		if (!check_mapping(node, "worktree", in_worktree, error) ||
		    !read_text(node, "base", "worktree", &self->base, error) ||
		    !read_flag(node, "submodules", "worktree", &self->submodules, error) ||
		    !read_list(member(node, "sparse"), "sparse", "worktree", &self->sparse, error))
			return FALSE;
	}
	if ((node = member(root, "repositories")) != NULL)
	{
		if (!check_mapping(node, "repositories", in_repositories, error) ||
		    !read_list(member(node, "ignore"), "ignore", "repositories", &self->ignored, error))
			return FALSE;
		for (i = 0; self->ignored[i] != NULL; i++)
			if (!ai_vcs_path_is_safe(self->ignored[i]))
				return fail(error, "'ignore' in repositories names a directory inside the project");
	}
	if ((node = member(root, "defaults")) != NULL)
	{
		if (!check_mapping(node, "defaults", in_defaults, error) ||
		    !read_text(node, "provider", "defaults", &self->provider, error) ||
		    !read_text(node, "model", "defaults", &self->model, error) ||
		    !read_text(node, "permission-mode", "defaults", &self->mode, error))
			return FALSE;
		if (self->mode != NULL && mode_rank(self->mode) < 0)
			return fail(error, "there is no permission mode '%s'", self->mode);
	}
	if ((node = member(root, "preview")) != NULL)
	{
		if (!check_mapping(node, "preview", in_preview, error) ||
		    !read_text(node, "url", "preview", &self->url, error))
			return FALSE;
		if (self->url != NULL && !url_is_local(self->url))
			return fail(error, "'url' in preview must be an http address of this machine");
	}
	return TRUE;
}

/* ---- approvals ------------------------------------------------------------- */

static gchar *
approvals_path(AiProjectFile *self)
{
	g_autofree gchar *directory = ai_vcs_state_dir(NULL, "project-scripts");
	g_autofree gchar *hash = g_compute_checksum_for_string(G_CHECKSUM_SHA256, self->project, -1);
	g_autofree gchar *leaf = g_strconcat(hash, ".json", NULL);

	return g_build_filename(directory, leaf, NULL);
}

static void
hash_text(GChecksum *sum, const gchar *text)
{
	/* With its NUL, so that two arguments are not one. */
	g_checksum_update(sum, (const guchar *)text, (gssize)strlen(text) + 1);
}

/* A file's contents, of any size and through a symlink: what runs is what
 * is at the end of it. NULL when there is no such file. */
static gchar *
hash_file(const gchar *path)
{
	g_autoptr(GChecksum) sum = NULL;
	guchar buffer[65536];
	struct stat st;
	gssize n;
	gint fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);

	if (fd < 0)
		return NULL;
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
	{
		close(fd);
		return NULL;
	}
	sum = g_checksum_new(G_CHECKSUM_SHA256);
	while ((n = read(fd, buffer, sizeof buffer)) > 0 || (n < 0 && errno == EINTR))
		if (n > 0)
			g_checksum_update(sum, buffer, n);
	close(fd);
	return n == 0 ? g_strdup(g_checksum_get_string(sum)) : NULL;
}

/*
 * What an approval is of. An argument that is a file of the repository,
 * from where the script runs or from the top, counts with its contents:
 * approving ./setup.sh is approving what it says today.
 */
static gchar *
script_hash(AiProjectFile *self, AiProjectScript *script)
{
	g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
	gsize i;

	hash_text(sum, "1");
	hash_text(sum, script->name);
	hash_text(sum, script->directory != NULL ? script->directory : "");
	hash_text(sum, script->on_create ? "create" : "");
	hash_text(sum, script->on_settle ? "settle" : "");
	for (i = 0; script->argv[i] != NULL; i++)
	{
		const gchar *arg = script->argv[i];
		const gchar *bases[2];
		gsize k;

		hash_text(sum, arg);
		while (g_str_has_prefix(arg, "./"))
			arg += 2;
		bases[0] = script->directory;
		bases[1] = "";
		for (k = 0; k < 2; k++)
		{
			g_autofree gchar *path = NULL;
			g_autofree gchar *contents = NULL;

			if (bases[k] == NULL || *arg == '\0')
				continue;
			path = g_path_is_absolute(arg) ? g_strdup(arg) : g_build_filename(self->root, bases[k], arg, NULL);
			if (!g_path_is_absolute(arg) || g_str_has_prefix(arg, self->root))
				contents = hash_file(path);
			if (contents != NULL)
				hash_text(sum, contents);
		}
	}
	return g_strdup(g_checksum_get_string(sum));
}

/* The approved hashes. A file that is not understood approves nothing. */
static GHashTable *
approvals_read(AiProjectFile *self)
{
	GHashTable *hashes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	g_autofree gchar *path = approvals_path(self);
	g_autoptr(GBytes) bytes = ai_vcs_read_regular(AT_FDCWD, path, 1024 * 1024, NULL);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = bytes != NULL ? ai_vcs_bytes_text(bytes) : NULL;
	JsonObject *object;
	JsonArray *array;
	guint i;

	if (text == NULL || !json_parser_load_from_data(parser, text, -1, NULL) ||
	    (object = ai_json_root_object(parser)) == NULL ||
	    g_strcmp0(ai_json_get_string(object, "project", NULL), self->project) != 0)
		return hashes;
	array = ai_json_get_array(object, "approved");
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		const gchar *hash = ai_json_array_get_string(array, i, NULL);

		if (hash != NULL)
			g_hash_table_add(hashes, g_strdup(hash));
	}
	return hashes;
}

static gboolean
approvals_write(AiProjectFile *self, GHashTable *hashes, GError **error)
{
	g_autofree gchar *path = approvals_path(self);
	g_autofree gchar *directory = g_path_get_dirname(path);
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	GHashTableIter iter;
	gpointer hash;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "project");
	json_builder_add_string_value(builder, self->project);
	json_builder_set_member_name(builder, "approved");
	json_builder_begin_array(builder);
	g_hash_table_iter_init(&iter, hashes);
	while (g_hash_table_iter_next(&iter, &hash, NULL))
		json_builder_add_string_value(builder, hash);
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	json_generator_set_root(generator, root);
	text = json_generator_to_data(generator, NULL);
	if (g_mkdir_with_parents(directory, 0700) != 0)
	{
		g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Cannot create %s", directory);
		return FALSE;
	}
	return g_file_set_contents_full(path, text, -1, G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

static void
read_approvals_into(AiProjectFile *self)
{
	g_autoptr(GHashTable) hashes = approvals_read(self);
	guint i;

	for (i = 0; i < self->scripts->len; i++)
	{
		AiProjectScript *script = g_ptr_array_index(self->scripts, i);

		script->hash = script_hash(self, script);
		script->approved = g_hash_table_contains(hashes, script->hash);
	}
}

/* ---- loading ------------------------------------------------------------------ */

static AiProjectFile *
parse(const gchar *data, gsize length, const gchar *root_dir, const gchar *project, GError **error)
{
	g_autoptr(AiProjectFile) self = g_object_new(AI_TYPE_PROJECT_FILE, NULL);
	g_autoptr(YamlParser) parser = yaml_parser_new();
	g_autoptr(GError) local = NULL;
	YamlNode *root;
	guint count = 0;

	self->root = g_strdup(root_dir);
	self->project = ai_vcs_escape_path(project);
	if (length > MAX_BYTES || memchr(data, '\0', length) != NULL || !g_utf8_validate(data, (gssize)length, NULL))
	{
		fail(error, "not UTF-8 text of at most %d bytes", MAX_BYTES);
		return NULL;
	}
	if (!yaml_parser_load_from_data(parser, data, (gssize)length, &local))
	{
		fail(error, "not valid YAML: %s", local->message);
		return NULL;
	}
	if (yaml_parser_get_n_documents(parser) != 1 || (root = yaml_parser_get_root(parser)) == NULL)
	{
		fail(error, "expected one document");
		return NULL;
	}
	if (!check_shape(root, 0, &count, error) || !read_document(self, root, error))
		return NULL;
	return g_steal_pointer(&self);
}

/**
 * ai_project_file_new_from_data:
 * @data: (array length=length) (element-type guint8): the file's contents
 * @length: its length in bytes, or -1 when it is NUL-terminated
 * @root: (type filename): the directory it is for, which scripts run in
 * @error: return location for an error
 *
 * Parses without reading anything from disk, so no script is approved yet.
 *
 * Returns: (transfer full) (nullable): the file, or %NULL with an error
 *   that names the key
 */
AiProjectFile *
ai_project_file_new_from_data(const gchar *data, gssize length, const gchar *root, GError **error)
{
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(data != NULL, NULL);
	g_return_val_if_fail(root != NULL, NULL);
	path = g_canonicalize_filename(root, NULL);
	return parse(data, length < 0 ? strlen(data) : (gsize)length, path, path, error);
}

/**
 * ai_project_file_load:
 * @directory: (type filename): a directory of a worktree
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Reads .ai-glib.yaml at the top of the worktree that holds @directory, or
 * in @directory itself outside a repository. Blocks.
 *
 * Returns: (transfer full) (nullable): the file; %NULL with
 *   %G_IO_ERROR_NOT_FOUND when there is none, which is not a problem
 */
AiProjectFile *
ai_project_file_load(const gchar *directory, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(AiProjectFile) self = NULL;
	g_autoptr(GBytes) bytes = NULL;
	g_autofree gchar *root = NULL;
	g_autofree gchar *path = NULL;
	gsize length;
	const gchar *data;

	g_return_val_if_fail(directory != NULL, NULL);
	repo = ai_vcs_repo_open(directory, cancellable, NULL);
	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	root = repo != NULL ? g_strdup(repo->root) : g_canonicalize_filename(directory, NULL);
	path = g_build_filename(root, AI_PROJECT_FILE_NAME, NULL);
	bytes = ai_vcs_read_regular(AT_FDCWD, path, MAX_BYTES, error);
	if (bytes == NULL)
		return NULL;
	data = g_bytes_get_data(bytes, &length);
	self = parse(data != NULL ? data : "", length, root, repo != NULL ? repo->common_dir : root, error);
	if (self != NULL)
		read_approvals_into(self);
	return g_steal_pointer(&self);
}

static gpointer
do_load(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	(void)source;
	return ai_project_file_load(data, cancellable, error);
}

/**
 * ai_project_file_load_async:
 * @directory: (type filename): a directory of a worktree
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_project_file_load() on a worker.
 */
void
ai_project_file_load_async(const gchar *directory, GCancellable *cancellable, GAsyncReadyCallback callback,
                           gpointer user_data)
{
	g_return_if_fail(directory != NULL);
	ai_vcs_run_async(NULL, ai_project_file_load_async, do_load, g_strdup(directory), g_free, g_object_unref,
	                 cancellable, callback, user_data);
}

/**
 * ai_project_file_load_finish:
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the file
 */
AiProjectFile *
ai_project_file_load_finish(GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(NULL, ai_project_file_load_async, result, error);
}

/* ---- what it says ---------------------------------------------------------------- */

/**
 * ai_project_file_get_root:
 * @self: a project file
 *
 * Returns: (transfer none) (type filename): the directory it is for
 */
const gchar *
ai_project_file_get_root(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return self->root;
}

/**
 * ai_project_file_get_n_scripts:
 * @self: a project file
 *
 * Returns: how many scripts it has
 */
guint
ai_project_file_get_n_scripts(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), 0);
	return self->scripts->len;
}

/**
 * ai_project_file_get_script:
 * @self: a project file
 * @index_: which one
 *
 * Returns: (transfer none) (nullable): that script
 */
AiProjectScript *
ai_project_file_get_script(AiProjectFile *self, guint index_)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return index_ < self->scripts->len ? g_ptr_array_index(self->scripts, index_) : NULL;
}

/**
 * ai_project_file_find_script:
 * @self: a project file
 * @name: a name, such as `setup`
 *
 * Returns: (transfer none) (nullable): the script with that name
 */
AiProjectScript *
ai_project_file_find_script(AiProjectFile *self, const gchar *name)
{
	guint i;

	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	for (i = 0; i < self->scripts->len; i++)
		if (g_strcmp0(((AiProjectScript *)g_ptr_array_index(self->scripts, i))->name, name) == 0)
			return g_ptr_array_index(self->scripts, i);
	return NULL;
}

/**
 * ai_project_file_apply_worktree_defaults:
 * @self: a project file
 * @options: options for a new worktree
 *
 * Fills in the base, submodules and sparse patterns the file gives, where
 * @options does not already say something.
 */
void
ai_project_file_apply_worktree_defaults(AiProjectFile *self, AiWorktreeOptions *options)
{
	g_autofree gchar *base = NULL;
	g_auto(GStrv) sparse = NULL;

	g_return_if_fail(AI_IS_PROJECT_FILE(self));
	g_return_if_fail(AI_IS_WORKTREE_OPTIONS(options));
	g_object_get(options, "base", &base, "sparse", &sparse, NULL);
	if (base == NULL && self->base != NULL)
		g_object_set(options, "base", self->base, NULL);
	if (sparse == NULL && self->sparse != NULL)
		g_object_set(options, "sparse", self->sparse, NULL);
	if (self->submodules)
		g_object_set(options, "submodules", TRUE, NULL);
}

/**
 * ai_project_file_get_ignored_repositories:
 * @self: a project file
 *
 * Returns: (transfer none) (array zero-terminated=1): directories that are
 *   repositories but not part of the project
 */
const gchar * const *
ai_project_file_get_ignored_repositories(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return (const gchar * const *)self->ignored;
}

/**
 * ai_project_file_get_provider:
 * @self: a project file
 *
 * Returns: (transfer none) (nullable): the provider to start with
 */
const gchar *
ai_project_file_get_provider(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return self->provider;
}

/**
 * ai_project_file_get_model:
 * @self: a project file
 *
 * Returns: (transfer none) (nullable): the model to start with
 */
const gchar *
ai_project_file_get_model(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return self->model;
}

/**
 * ai_project_file_get_permission_mode:
 * @self: a project file
 *
 * What the file asks for. Never use it by itself: see
 * ai_project_file_limit_permission_mode().
 *
 * Returns: (transfer none) (nullable): plan, supervised, accept-edits, auto
 *   or full-access
 */
const gchar *
ai_project_file_get_permission_mode(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return self->mode;
}

/**
 * ai_project_file_limit_permission_mode:
 * @self: a project file
 * @mode: the mode the person has chosen
 *
 * The stricter of the two. A file that is checked in can take permissions
 * away and never give any.
 *
 * Returns: (transfer none): the mode to use; @mode itself when it is not
 *   one that is known here
 */
const gchar *
ai_project_file_limit_permission_mode(AiProjectFile *self, const gchar *mode)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), mode);
	if (self->mode == NULL || mode_rank(mode) < 0 || mode_rank(mode) <= mode_rank(self->mode))
		return mode;
	return self->mode;
}

/**
 * ai_project_file_get_preview_url:
 * @self: a project file
 *
 * Returns: (transfer none) (nullable): where the dev server answers, always
 *   on this machine
 */
const gchar *
ai_project_file_get_preview_url(AiProjectFile *self)
{
	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	return self->url;
}

/* ---- approving and running --------------------------------------------------------- */

typedef struct
{
	AiProjectScript   *script;
	GSubprocessFlags   flags;
} ScriptJob;

static void
script_job_free(gpointer data)
{
	ScriptJob *job = data;

	g_object_unref(job->script);
	g_free(job);
}

static gpointer
do_approve(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	AiProjectFile *self = source;
	ScriptJob *job = data;
	g_autoptr(GHashTable) hashes = NULL;

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	hashes = approvals_read(self);
	/* What was approved is what was shown, not what the files say by now. */
	g_hash_table_add(hashes, job->script->hash != NULL ? g_strdup(job->script->hash) : script_hash(self, job->script));
	return GINT_TO_POINTER(approvals_write(self, hashes, error));
}

/**
 * ai_project_file_approve:
 * @self: a project file
 * @script: one of its scripts
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Records that the person, having been shown
 * ai_project_script_dup_command_line(), allows it. It holds for every
 * worktree of the repository, until the command changes. Call it for
 * nothing but a person's own answer. Blocks.
 *
 * Returns: whether it was recorded
 */
gboolean
ai_project_file_approve(AiProjectFile *self, AiProjectScript *script, GCancellable *cancellable, GError **error)
{
	ScriptJob job = { 0 };

	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), FALSE);
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(script), FALSE);
	job.script = script;
	if (do_approve(self, &job, cancellable, error) == NULL)
		return FALSE;
	script->approved = TRUE;
	return TRUE;
}

/**
 * ai_project_file_approve_async:
 * @self: a project file
 * @script: one of its scripts
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_project_file_approve() on a worker.
 */
void
ai_project_file_approve_async(AiProjectFile *self, AiProjectScript *script, GCancellable *cancellable,
                              GAsyncReadyCallback callback, gpointer user_data)
{
	ScriptJob *job;

	g_return_if_fail(AI_IS_PROJECT_FILE(self));
	g_return_if_fail(AI_IS_PROJECT_SCRIPT(script));
	job = g_new0(ScriptJob, 1);
	job->script = g_object_ref(script);
	ai_vcs_run_async(self, ai_project_file_approve_async, do_approve, job, script_job_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_project_file_approve_finish:
 * @self: a project file
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was recorded
 */
gboolean
ai_project_file_approve_finish(AiProjectFile *self, GAsyncResult *result, GError **error)
{
	if (ai_vcs_run_finish(self, ai_project_file_approve_async, result, error) == NULL)
		return FALSE;
	((ScriptJob *)ai_vcs_result_data(result))->script->approved = TRUE;
	return TRUE;
}

static gpointer
do_spawn(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	AiProjectFile *self = source;
	ScriptJob *job = data;
	g_autoptr(GHashTable) hashes = NULL;
	g_autoptr(GSubprocessLauncher) launcher = NULL;
	g_autofree gchar *hash = NULL;
	g_autofree gchar *wanted = NULL;
	g_autofree gchar *real = NULL;
	g_autofree gchar *real_root = NULL;
	gchar *resolved;

	if (g_cancellable_set_error_if_cancelled(cancellable, error))
		return NULL;
	hashes = approvals_read(self);
	hash = script_hash(self, job->script);
	if (!g_hash_table_contains(hashes, hash))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
		            "The script '%s' has not been approved as it is now", job->script->name);
		return NULL;
	}
	/* The directory may be a symlink by now. It stays inside all the same. */
	wanted = g_build_filename(self->root, job->script->directory != NULL ? job->script->directory : ".", NULL);
	resolved = realpath(wanted, NULL);
	real = g_strdup(resolved);
	free(resolved);
	resolved = realpath(self->root, NULL);
	real_root = g_strdup(resolved);
	free(resolved);
	if (real == NULL || real_root == NULL || !g_str_has_prefix(real, real_root) ||
	    (real[strlen(real_root)] != '/' && real[strlen(real_root)] != '\0'))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "The directory of '%s' is not inside the project",
		            job->script->name);
		return NULL;
	}
	launcher = g_subprocess_launcher_new(job->flags);
	g_subprocess_launcher_set_cwd(launcher, real);
	g_subprocess_launcher_setenv(launcher, "AI_GLIB_WORKTREE", self->root, TRUE);
	/* A group of its own, so that stopping it stops what it started. */
	g_subprocess_launcher_set_child_setup(launcher, ai_subprocess_child_setup_own_group, NULL, NULL);
	return g_subprocess_launcher_spawnv(launcher, (const gchar *const *)job->script->argv, error);
}

/**
 * ai_project_file_spawn:
 * @self: a project file
 * @script: one of its scripts
 * @flags: what to do with its standard streams
 * @cancellable: (nullable): cancellation, until it is started
 * @error: return location for an error
 *
 * Starts a script, with no shell, if it is still exactly what was approved.
 * `AI_GLIB_WORKTREE` is set to the worktree. Blocks while it reads the
 * files the approval covers, not while the script runs.
 *
 * Returns: (transfer full) (nullable): the running script;
 *   %G_IO_ERROR_PERMISSION_DENIED when the person has to be asked
 */
GSubprocess *
ai_project_file_spawn(AiProjectFile *self, AiProjectScript *script, GSubprocessFlags flags, GCancellable *cancellable,
                      GError **error)
{
	ScriptJob job = { 0 };

	g_return_val_if_fail(AI_IS_PROJECT_FILE(self), NULL);
	g_return_val_if_fail(AI_IS_PROJECT_SCRIPT(script), NULL);
	job.script = script;
	job.flags = flags;
	return do_spawn(self, &job, cancellable, error);
}

/**
 * ai_project_file_spawn_async:
 * @self: a project file
 * @script: one of its scripts
 * @flags: what to do with its standard streams
 * @cancellable: (nullable): cancellation, until it is started
 * @callback: (scope async): called when it is started
 * @user_data: data for @callback
 *
 * ai_project_file_spawn() on a worker.
 */
void
ai_project_file_spawn_async(AiProjectFile *self, AiProjectScript *script, GSubprocessFlags flags,
                            GCancellable *cancellable, GAsyncReadyCallback callback, gpointer user_data)
{
	ScriptJob *job;

	g_return_if_fail(AI_IS_PROJECT_FILE(self));
	g_return_if_fail(AI_IS_PROJECT_SCRIPT(script));
	job = g_new0(ScriptJob, 1);
	job->script = g_object_ref(script);
	job->flags = flags;
	ai_vcs_run_async(self, ai_project_file_spawn_async, do_spawn, job, script_job_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_project_file_spawn_finish:
 * @self: a project file
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the running script
 */
GSubprocess *
ai_project_file_spawn_finish(AiProjectFile *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_project_file_spawn_async, result, error);
}
