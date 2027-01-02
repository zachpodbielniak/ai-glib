/*
 * ai-approval-store.c - Approvals somebody gave for good
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A rule is the thing the person saw and nothing around it: one command
 * line, character for character, in the directory it was to run in; one
 * tool on one file; one tool by its definition.  There are no patterns and no
 * prefixes.  "git status" does not cover "git status && rm -rf ~", and it
 * does not cover "git stash" either.
 *
 * A command line a shell would take apart is never a rule and never
 * matches one: what it runs depends on variables, globs and other
 * commands, none of which is the text somebody read.
 *
 * Everything that goes wrong here -- a file that cannot be read, is not
 * ours, or does not parse -- means "no rule", so the person is asked.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>
#include <json-glib/json-glib.h>

#include "core/ai-approval-store.h"
#include "core/ai-error.h"
#include "core/ai-interaction-private.h"
#include "core/ai-json-util.h"

#define APPROVAL_FILE_MAX    (4 * 1024 * 1024)
#define APPROVAL_RULES_MAX   (5000)
#define APPROVAL_FILE_FORMAT (1)

struct _AiApprovalRule
{
	GObject             parent_instance;

	gchar              *id;
	gchar              *project;
	gchar              *provider;
	gchar              *tool;
	AiApprovalRuleKind  kind;
	gchar              *value;
	gchar              *cwd;       /* a command's directory */
	gchar              *definition; /* a whole tool's: its digest */
	gchar              *real;      /* where the file, or a command's directory,
	                                * led when it was asked about */
	gint64              created;
};

G_DEFINE_TYPE(AiApprovalRule, ai_approval_rule, G_TYPE_OBJECT)

struct _AiApprovalStore
{
	GObject    parent_instance;

	gchar     *path;     /* NULL: in memory */
	GMutex     lock;     /* covers @memory */
	GPtrArray *memory;   /* AiApprovalRule */
};

G_DEFINE_TYPE(AiApprovalStore, ai_approval_store, G_TYPE_OBJECT)

GType
ai_approval_rule_kind_get_type(void)
{
	static GType kind_type = 0;

	if (g_once_init_enter(&kind_type))
	{
		static const GEnumValue values[] = {
			{ AI_APPROVAL_RULE_COMMAND, "AI_APPROVAL_RULE_COMMAND",
			  "command" },
			{ AI_APPROVAL_RULE_PATH, "AI_APPROVAL_RULE_PATH", "path" },
			{ AI_APPROVAL_RULE_TOOL, "AI_APPROVAL_RULE_TOOL", "tool" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiApprovalRuleKind", values);

		g_once_init_leave(&kind_type, type);
	}

	return kind_type;
}

/* ================================================================
 * Rules
 * ================================================================ */

static void
ai_approval_rule_finalize(GObject *object)
{
	AiApprovalRule *self = AI_APPROVAL_RULE(object);

	g_free(self->id);
	g_free(self->project);
	g_free(self->provider);
	g_free(self->tool);
	g_free(self->value);
	g_free(self->cwd);
	g_free(self->real);
	g_free(self->definition);

	G_OBJECT_CLASS(ai_approval_rule_parent_class)->finalize(object);
}

static void
ai_approval_rule_class_init(AiApprovalRuleClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_approval_rule_finalize;
}

static void
ai_approval_rule_init(AiApprovalRule *self)
{
	(void)self;
}

/*
 * approval_command_is_plain:
 *
 * Whether a shell would run exactly this text: one command, no variable,
 * substitution, redirection, glob, comment, escape or second line.  Quotes
 * do not excuse a character: `sh -c "a; b"` is two commands however it is
 * quoted.  Refusing too much only costs a question.
 */
static gboolean
approval_command_is_plain(const gchar *command)
{
	const gchar *p;

	if (command == NULL || *command == '\0')
		return FALSE;
	for (p = command; *p != '\0'; p++)
	{
		if (g_ascii_iscntrl(*p) || strchr(";&|<>`$(){}[]*?~#!\\", *p) != NULL)
			return FALSE;
	}
	return TRUE;
}

/* One absolute path on one line, with nothing left to fold. */
static gboolean
approval_path_is_plain(const gchar *path)
{
	g_autofree gchar *folded = NULL;
	const gchar *p;

	if (path == NULL || !g_path_is_absolute(path))
		return FALSE;
	for (p = path; *p != '\0'; p++)
		if (g_ascii_iscntrl(*p))
			return FALSE;
	folded = g_canonicalize_filename(path, NULL);
	return g_str_equal(folded, path);
}

/**
 * ai_approval_rule_new_for_interaction:
 * @interaction: a request for permission
 * @project: (nullable): which project the rule is for; %NULL for the
 *   request's own directory
 *
 * The narrowest rule that would have answered @interaction: what an
 * "always" on it may remember.
 *
 * Returns: (transfer full) (nullable): the rule, or %NULL when nothing may
 *   be remembered: a compound command line, several files, a request that
 *   grants more than it shows, or anything that is not a permission
 *
 * Since: 0.33.0
 */
AiApprovalRule *
ai_approval_rule_new_for_interaction(
	AiInteraction *interaction,
	const gchar   *project
){
	const gchar *tool;
	const gchar *command;
	const gchar *target;
	const gchar *cwd;
	AiApprovalRule *self;
	AiApprovalRuleKind kind;
	const gchar *value;

	g_return_val_if_fail(AI_IS_INTERACTION(interaction), NULL);

	tool = ai_interaction_get_tool(interaction);
	command = ai_interaction_get_command(interaction);
	target = ai_interaction_get_target(interaction);
	cwd = ai_interaction_get_cwd(interaction);
	if (project == NULL)
		project = cwd;

	if (ai_interaction_get_kind(interaction) != AI_INTERACTION_PERMISSION ||
	    ai_interaction_is_unrepeatable_internal(interaction) ||
	    tool == NULL || project == NULL)
		return NULL;

	if (command != NULL)
	{
		/* Where it runs is part of what it does. */
		if (!approval_command_is_plain(command) || cwd == NULL)
			return NULL;
		kind = AI_APPROVAL_RULE_COMMAND;
		value = command;
	}
	else if (target != NULL)
	{
		if (!approval_path_is_plain(target))
			return NULL;
		kind = AI_APPROVAL_RULE_PATH;
		value = target;
	}
	else if (ai_interaction_definition_internal(interaction) != NULL)
	{
		/*
		 * Only where the definition is known.  An MCP server can change
		 * what a name does, and a tool a CLI runs by itself is a name to
		 * us and no more, so "always" is not offered for it.
		 */
		kind = AI_APPROVAL_RULE_TOOL;
		value = tool;
	}
	else
	{
		/* A shell that did not say what it would run, or a tool whose
		 * arguments nobody was shown. */
		return NULL;
	}

	self = g_object_new(AI_TYPE_APPROVAL_RULE, NULL);
	self->id = g_uuid_string_random();
	self->project = g_strdup(project);
	self->provider = g_strdup(ai_interaction_get_source(interaction) != NULL
	                          ? ai_interaction_get_source(interaction) : "");
	self->tool = g_strdup(tool);
	self->kind = kind;
	self->value = g_strdup(value);
	self->cwd = kind == AI_APPROVAL_RULE_COMMAND ? g_strdup(cwd) : NULL;
	/* As it was looked up for the question, if it has been: what a link
	 * points to by the time of the answer is not what was asked about. */
	self->real = g_strdup(ai_interaction_real_internal(interaction));
	self->definition = kind == AI_APPROVAL_RULE_TOOL
		? g_strdup(ai_interaction_definition_internal(interaction)) : NULL;
	self->created = g_get_real_time() / G_USEC_PER_SEC;
	return self;
}

/**
 * ai_approval_rule_get_id:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none): what ai_approval_store_revoke() takes
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_id(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->id;
}

/**
 * ai_approval_rule_get_project:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none): the project it is for
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_project(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->project;
}

/**
 * ai_approval_rule_get_provider:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none): the provider it is for
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_provider(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->provider;
}

/**
 * ai_approval_rule_get_tool:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none): the tool it is for
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_tool(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->tool;
}

/**
 * ai_approval_rule_get_kind:
 * @self: an #AiApprovalRule
 *
 * Returns: what it covers
 *
 * Since: 0.33.0
 */
AiApprovalRuleKind
ai_approval_rule_get_kind(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), AI_APPROVAL_RULE_COMMAND);

	return self->kind;
}

/**
 * ai_approval_rule_get_value:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none): the command line, the file, or the tool
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_value(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->value;
}

/**
 * ai_approval_rule_get_cwd:
 * @self: an #AiApprovalRule
 *
 * Returns: (transfer none) (nullable): the directory a command was allowed
 *   in
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_rule_get_cwd(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	return self->cwd;
}

/**
 * ai_approval_rule_get_created_at:
 * @self: an #AiApprovalRule
 *
 * Returns: when it was allowed, in seconds since 1970
 *
 * Since: 0.33.0
 */
gint64
ai_approval_rule_get_created_at(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), 0);

	return self->created;
}

/**
 * ai_approval_rule_dup_description:
 * @self: an #AiApprovalRule
 *
 * What it allows, as the end of a sentence: "`make test` in /src/app".
 * Every frontend says it in these words, on the button and in the list.
 *
 * Returns: (transfer full): the text
 *
 * Since: 0.33.0
 */
gchar *
ai_approval_rule_dup_description(AiApprovalRule *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(self), NULL);

	switch (self->kind)
	{
		case AI_APPROVAL_RULE_COMMAND:
			return g_strdup_printf("`%s` in %s", self->value, self->cwd);
		case AI_APPROVAL_RULE_PATH:
			return g_strdup_printf("%s on %s", self->tool, self->value);
		case AI_APPROVAL_RULE_TOOL:
		default:
			return g_strdup_printf("every use of %s in this project",
			                       self->value);
	}
}

/*
 * approval_real_path:
 *
 * Where @path leads today: the deepest part that exists, resolved through
 * its links, and the rest as it is.  Blocking.
 */
static gchar *
approval_real_path(const gchar *path)
{
	g_autofree gchar *head = g_strdup(path);
	g_autoptr(GString) tail = g_string_new(NULL);

	for (;;)
	{
		gchar *real = realpath(head, NULL);
		g_autofree gchar *base = NULL;
		gchar *up;
		struct stat st;

		if (real != NULL)
		{
			gchar *whole = tail->len > 0
				? g_build_filename(real, tail->str, NULL) : g_strdup(real);

			free(real);
			return whole;
		}
		/* A link to nowhere exists and leads somewhere: not "the rest". */
		if (lstat(head, &st) == 0 || g_str_equal(head, "/"))
			return NULL;

		base = g_path_get_basename(head);
		if (tail->len > 0)
			g_string_prepend_c(tail, '/');
		g_string_prepend(tail, base);
		up = g_path_get_dirname(head);
		g_free(head);
		head = up;
	}
}

gboolean
ai_approval_path_is_beneath_internal(
	const gchar *path,
	const gchar *directory
){
	g_autofree gchar *folded = g_canonicalize_filename(path, directory);
	g_autofree gchar *real = approval_real_path(folded);
	g_autofree gchar *root = approval_real_path(directory);
	gsize length = root != NULL ? strlen(root) : 0;
	g_auto(GStrv) parts = real != NULL ? g_strsplit(real, "/", -1) : NULL;
	guint i;

	/* What git runs by itself, or reads what to run from. */
	for (i = 0; parts != NULL && parts[i] != NULL; i++)
		if (g_ascii_strcasecmp(parts[i], ".git") == 0)
			return FALSE;

	return real != NULL && root != NULL && length > 1 &&
	       strncmp(real, root, length) == 0 && real[length] == '/';
}

/* The place a rule depends on: its file, or the directory it runs in. */
static const gchar *
approval_rule_place(AiApprovalRule *rule)
{
	return rule->kind == AI_APPROVAL_RULE_PATH ? rule->value : rule->cwd;
}

/* Whether @held was given for what @asked is, which has just been derived. */
static gboolean
approval_rule_covers(AiApprovalRule *held, AiApprovalRule *asked)
{
	return held->kind == asked->kind &&
	       g_strcmp0(held->project, asked->project) == 0 &&
	       g_strcmp0(held->provider, asked->provider) == 0 &&
	       g_strcmp0(held->tool, asked->tool) == 0 &&
	       g_strcmp0(held->value, asked->value) == 0 &&
	       g_strcmp0(held->cwd, asked->cwd) == 0 &&
	       (held->kind != AI_APPROVAL_RULE_TOOL || held->definition != NULL) &&
	       g_strcmp0(held->definition, asked->definition) == 0 &&
	       (held->kind == AI_APPROVAL_RULE_TOOL ||
	        (held->real != NULL && asked->real != NULL &&
	         g_str_equal(held->real, asked->real)));
}

/* ================================================================
 * The file
 * ================================================================ */

static gboolean
approval_io_error(GError **error, const gchar *what, const gchar *path)
{
	gint code = errno;

	g_set_error(error, G_IO_ERROR, g_io_error_from_errno(code),
	            "could not %s %s: %s", what, path, g_strerror(code));
	return FALSE;
}

static const gchar *
approval_kind_name(AiApprovalRuleKind kind)
{
	return kind == AI_APPROVAL_RULE_COMMAND ? "command"
	       : kind == AI_APPROVAL_RULE_PATH ? "path" : "tool";
}

/* A rule as it is on disk, or NULL: one bad record costs only itself. */
static AiApprovalRule *
approval_rule_from_json(JsonObject *object)
{
	AiApprovalRule *self;
	const gchar *kind = ai_json_get_string(object, "kind", "");
	const gchar *id = ai_json_get_string(object, "id", NULL);
	const gchar *project = ai_json_get_string(object, "project", NULL);
	const gchar *provider = ai_json_get_string(object, "provider", NULL);
	const gchar *tool = ai_json_get_string(object, "tool", NULL);
	const gchar *value = ai_json_get_string(object, "value", NULL);
	AiApprovalRuleKind what;

	if (g_str_equal(kind, "command"))
		what = AI_APPROVAL_RULE_COMMAND;
	else if (g_str_equal(kind, "path"))
		what = AI_APPROVAL_RULE_PATH;
	else if (g_str_equal(kind, "tool"))
		what = AI_APPROVAL_RULE_TOOL;
	else
		return NULL;
	if (id == NULL || project == NULL || provider == NULL || tool == NULL ||
	    value == NULL)
		return NULL;

	self = g_object_new(AI_TYPE_APPROVAL_RULE, NULL);
	self->id = g_strdup(id);
	self->project = g_strdup(project);
	self->provider = g_strdup(provider);
	self->tool = g_strdup(tool);
	self->kind = what;
	self->value = g_strdup(value);
	self->cwd = g_strdup(ai_json_get_string(object, "cwd", NULL));
	self->real = g_strdup(ai_json_get_string(object, "real", NULL));
	self->definition = g_strdup(ai_json_get_string(object, "definition", NULL));
	self->created = ai_json_get_int(object, "created", 0);
	return self;
}

/*
 * approval_read:
 *
 * Every rule in the file.  Opened, checked on the descriptor, then read:
 * it must be a regular file of ours that nobody else can write, because
 * whoever can write it can approve things.  No file is no rules.
 */
static GPtrArray *
approval_read(const gchar *path, GError **error)
{
	g_autoptr(GPtrArray) rules = g_ptr_array_new_with_free_func(g_object_unref);
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	JsonObject *root;
	JsonArray *list;
	struct stat st;
	gsize done = 0;
	guint i;
	gint fd;

	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (fd < 0)
	{
		if (errno == ENOENT)
			return g_steal_pointer(&rules);
		approval_io_error(error, "open", path);
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
	    st.st_uid != geteuid() || (st.st_mode & 022) != 0 ||
	    st.st_size > APPROVAL_FILE_MAX)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "%s was not used: it has to be a file of your own, no "
		            "larger than 4 MiB, that nobody else can write", path);
		close(fd);
		return NULL;
	}
	text = g_malloc0((gsize)st.st_size + 1);
	while (done < (gsize)st.st_size)
	{
		gssize got = read(fd, text + done, (gsize)st.st_size - done);

		if (got < 0 && errno == EINTR)
			continue;
		if (got <= 0)
			break;
		done += (gsize)got;
	}
	close(fd);

	if (!json_parser_load_from_data(parser, text, (gssize)done, NULL) ||
	    (root = ai_json_root_object(parser)) == NULL ||
	    ai_json_get_int(root, "format", 0) != APPROVAL_FILE_FORMAT)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "%s is not an approvals file this version can read", path);
		return NULL;
	}
	list = ai_json_get_array(root, "rules");
	for (i = 0; list != NULL && i < json_array_get_length(list) &&
	     i < APPROVAL_RULES_MAX; i++)
	{
		JsonObject *object = ai_json_array_get_object(list, i);
		AiApprovalRule *rule = object != NULL
			? approval_rule_from_json(object) : NULL;

		if (rule != NULL)
			g_ptr_array_add(rules, rule);
		else
			g_debug("approvals: record %u of %s skipped", i, path);
	}
	return g_steal_pointer(&rules);
}

static void
approval_add_member(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	if (value == NULL)
		return;
	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

/* Replaces the file, 0600, by rename. */
static gboolean
approval_write(const gchar *path, GPtrArray *rules, GError **error)
{
	g_autoptr(JsonBuilder) builder = json_builder_new();
	g_autoptr(JsonNode) root = NULL;
	g_autofree gchar *text = NULL;
	guint i;

	json_builder_begin_object(builder);
	json_builder_set_member_name(builder, "format");
	json_builder_add_int_value(builder, APPROVAL_FILE_FORMAT);
	json_builder_set_member_name(builder, "rules");
	json_builder_begin_array(builder);
	for (i = 0; i < rules->len; i++)
	{
		AiApprovalRule *rule = g_ptr_array_index(rules, i);

		json_builder_begin_object(builder);
		approval_add_member(builder, "id", rule->id);
		approval_add_member(builder, "kind", approval_kind_name(rule->kind));
		approval_add_member(builder, "project", rule->project);
		approval_add_member(builder, "provider", rule->provider);
		approval_add_member(builder, "tool", rule->tool);
		approval_add_member(builder, "value", rule->value);
		approval_add_member(builder, "cwd", rule->cwd);
		approval_add_member(builder, "real", rule->real);
		approval_add_member(builder, "definition", rule->definition);
		json_builder_set_member_name(builder, "created");
		json_builder_add_int_value(builder, rule->created);
		json_builder_end_object(builder);
	}
	json_builder_end_array(builder);
	json_builder_end_object(builder);
	root = json_builder_get_root(builder);
	text = json_to_string(root, TRUE);

	return g_file_set_contents_full(path, text, -1,
		G_FILE_SET_CONTENTS_CONSISTENT | G_FILE_SET_CONTENTS_DURABLE,
		0600, error);
}

/* Takes the lock two programs share; the descriptor to close, or -1. */
static gint
approval_lock(const gchar *path, GError **error)
{
	g_autofree gchar *name = g_strconcat(path, ".lock", NULL);
	g_autofree gchar *dir = g_path_get_dirname(path);
	gint fd;

	if (g_mkdir_with_parents(dir, 0700) != 0)
	{
		approval_io_error(error, "create", dir);
		return -1;
	}
	fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
	{
		approval_io_error(error, "open", name);
		return -1;
	}
	while (flock(fd, LOCK_EX) != 0)
	{
		if (errno == EINTR)
			continue;
		approval_io_error(error, "lock", name);
		close(fd);
		return -1;
	}
	return fd;
}

/* ================================================================
 * The store
 * ================================================================ */

static void
ai_approval_store_finalize(GObject *object)
{
	AiApprovalStore *self = AI_APPROVAL_STORE(object);

	g_free(self->path);
	g_ptr_array_unref(self->memory);
	g_mutex_clear(&self->lock);

	G_OBJECT_CLASS(ai_approval_store_parent_class)->finalize(object);
}

static void
ai_approval_store_class_init(AiApprovalStoreClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_approval_store_finalize;
}

static void
ai_approval_store_init(AiApprovalStore *self)
{
	self->memory = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_init(&self->lock);
}

/**
 * ai_approval_store_new:
 * @path: (nullable): the file; %NULL for
 *   `$XDG_STATE_HOME/ai-glib/approvals.json`, which ai, ai-tui and ai-gui
 *   share
 *
 * Opens a store on a file.  Nothing is read until it is asked something,
 * and then each time, so a rule revoked in one program is gone in all.
 *
 * Returns: (transfer full): a new #AiApprovalStore
 *
 * Since: 0.33.0
 */
AiApprovalStore *
ai_approval_store_new(const gchar *path)
{
	AiApprovalStore *self = g_object_new(AI_TYPE_APPROVAL_STORE, NULL);

	self->path = path != NULL ? g_strdup(path)
		: g_build_filename(g_get_user_state_dir(), "ai-glib",
		                   "approvals.json", NULL);
	return self;
}

/**
 * ai_approval_store_new_in_memory:
 *
 * A store that lasts as long as the object: what "for this session"
 * answers go in.
 *
 * Returns: (transfer full): a new #AiApprovalStore
 *
 * Since: 0.33.0
 */
AiApprovalStore *
ai_approval_store_new_in_memory(void)
{
	return g_object_new(AI_TYPE_APPROVAL_STORE, NULL);
}

/**
 * ai_approval_store_get_path:
 * @self: an #AiApprovalStore
 *
 * Returns: (transfer none) (nullable): the file, or %NULL for one in memory
 *
 * Since: 0.33.0
 */
const gchar *
ai_approval_store_get_path(AiApprovalStore *self)
{
	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), NULL);

	return self->path;
}

/* A copy of the rules as they are now. */
static GPtrArray *
approval_snapshot(AiApprovalStore *self, GError **error)
{
	GPtrArray *rules;
	guint i;

	if (self->path != NULL)
		return approval_read(self->path, error);

	rules = g_ptr_array_new_with_free_func(g_object_unref);
	g_mutex_lock(&self->lock);
	for (i = 0; i < self->memory->len; i++)
		g_ptr_array_add(rules, g_object_ref(g_ptr_array_index(self->memory, i)));
	g_mutex_unlock(&self->lock);
	return rules;
}

/**
 * ai_approval_store_add:
 * @self: an #AiApprovalStore
 * @rule: a rule from ai_approval_rule_new_for_interaction()
 * @error: return location
 *
 * Remembers @rule.  Blocking: it writes a file and may wait for another
 * program to finish doing so.
 *
 * Returns: whether it is remembered now
 *
 * Since: 0.33.0
 */
gboolean
ai_approval_store_add(
	AiApprovalStore  *self,
	AiApprovalRule   *rule,
	GError          **error
){
	g_autoptr(GPtrArray) rules = NULL;
	gboolean ok;
	guint i;
	gint fd;

	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), FALSE);
	g_return_val_if_fail(AI_IS_APPROVAL_RULE(rule), FALSE);

	if (rule->kind != AI_APPROVAL_RULE_TOOL && rule->real == NULL)
		rule->real = approval_real_path(approval_rule_place(rule));
	if (rule->kind != AI_APPROVAL_RULE_TOOL &&
	    (rule->real == NULL || *rule->real == '\0'))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s was not remembered: it is a link to nowhere",
		            approval_rule_place(rule));
		return FALSE;
	}

	if (self->path == NULL)
	{
		g_mutex_lock(&self->lock);
		if (self->memory->len < APPROVAL_RULES_MAX)
			g_ptr_array_add(self->memory, g_object_ref(rule));
		g_mutex_unlock(&self->lock);
		return TRUE;
	}

	fd = approval_lock(self->path, error);
	if (fd < 0)
		return FALSE;
	rules = approval_read(self->path, error);
	ok = rules != NULL;
	for (i = 0; ok && i < rules->len; i++)
	{
		if (approval_rule_covers(g_ptr_array_index(rules, i), rule))
		{
			close(fd);
			return TRUE;
		}
	}
	if (ok && rules->len >= APPROVAL_RULES_MAX)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is full; revoke some approvals first", self->path);
		ok = FALSE;
	}
	if (ok)
	{
		g_ptr_array_add(rules, g_object_ref(rule));
		ok = approval_write(self->path, rules, error);
	}
	close(fd);
	return ok;
}

/**
 * ai_approval_store_match:
 * @self: an #AiApprovalStore
 * @interaction: a request for permission
 * @project: (nullable): the project, as given to
 *   ai_approval_rule_new_for_interaction()
 * @error: return location
 *
 * Whether @interaction was allowed for good.  Blocking.
 *
 * Returns: (transfer full) (nullable): the rule that allows it; %NULL with
 *   no error when none does, and with one when the file could not be read,
 *   which means "ask"
 *
 * Since: 0.33.0
 */
AiApprovalRule *
ai_approval_store_match(
	AiApprovalStore  *self,
	AiInteraction    *interaction,
	const gchar      *project,
	GError          **error
){
	g_autoptr(AiApprovalRule) asked = NULL;
	g_autoptr(GPtrArray) rules = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), NULL);
	g_return_val_if_fail(AI_IS_INTERACTION(interaction), NULL);

	/* What may not be remembered is not looked up either. */
	asked = ai_approval_rule_new_for_interaction(interaction, project);
	if (asked == NULL)
		return NULL;
	if (asked->kind != AI_APPROVAL_RULE_TOOL)
	{
		g_free(asked->real);
		asked->real = approval_real_path(approval_rule_place(asked));
		ai_interaction_set_real_internal(interaction, asked->real);
	}

	rules = approval_snapshot(self, error);
	for (i = 0; rules != NULL && i < rules->len; i++)
	{
		AiApprovalRule *held = g_ptr_array_index(rules, i);

		if (approval_rule_covers(held, asked))
			return g_object_ref(held);
	}
	return NULL;
}

typedef struct
{
	AiApprovalRule *rule;
	AiInteraction  *interaction;
	gchar          *project;
} ApprovalJob;

static void
approval_job_free(gpointer data)
{
	ApprovalJob *job = data;

	g_clear_object(&job->rule);
	g_clear_object(&job->interaction);
	g_free(job->project);
	g_free(job);
}

static void
approval_add_worker(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ApprovalJob *job = data;
	GError *error = NULL;

	(void)cancellable;
	if (ai_approval_store_add(source, job->rule, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/**
 * ai_approval_store_add_async:
 * @self: an #AiApprovalStore
 * @rule: the rule
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * ai_approval_store_add() off the main loop.
 *
 * Since: 0.33.0
 */
void
ai_approval_store_add_async(
	AiApprovalStore     *self,
	AiApprovalRule      *rule,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	ApprovalJob *job;

	g_return_if_fail(AI_IS_APPROVAL_STORE(self));
	g_return_if_fail(AI_IS_APPROVAL_RULE(rule));

	job = g_new0(ApprovalJob, 1);
	job->rule = g_object_ref(rule);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_approval_store_add_async);
	g_task_set_task_data(task, job, approval_job_free);
	g_task_run_in_thread(task, approval_add_worker);
}

/**
 * ai_approval_store_add_finish:
 * @self: an #AiApprovalStore
 * @result: the result
 * @error: return location
 *
 * Returns: whether the rule is remembered
 *
 * Since: 0.33.0
 */
gboolean
ai_approval_store_add_finish(
	AiApprovalStore  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}

static void
approval_match_worker(
	GTask        *task,
	gpointer      source,
	gpointer      data,
	GCancellable *cancellable
){
	ApprovalJob *job = data;
	GError *error = NULL;
	AiApprovalRule *rule;

	(void)cancellable;
	rule = ai_approval_store_match(source, job->interaction, job->project,
	                               &error);
	if (error != NULL)
		g_task_return_error(task, error);
	else
		g_task_return_pointer(task, rule, g_object_unref);
}

/**
 * ai_approval_store_match_async:
 * @self: an #AiApprovalStore
 * @interaction: a request for permission
 * @project: (nullable): the project
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is known
 * @user_data: data for @callback
 *
 * ai_approval_store_match() off the main loop.
 *
 * Since: 0.33.0
 */
void
ai_approval_store_match_async(
	AiApprovalStore     *self,
	AiInteraction       *interaction,
	const gchar         *project,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	ApprovalJob *job;

	g_return_if_fail(AI_IS_APPROVAL_STORE(self));
	g_return_if_fail(AI_IS_INTERACTION(interaction));

	job = g_new0(ApprovalJob, 1);
	job->interaction = g_object_ref(interaction);
	job->project = g_strdup(project);
	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_approval_store_match_async);
	g_task_set_task_data(task, job, approval_job_free);
	g_task_run_in_thread(task, approval_match_worker);
}

/**
 * ai_approval_store_match_finish:
 * @self: an #AiApprovalStore
 * @result: the result
 * @error: return location
 *
 * Returns: (transfer full) (nullable): the rule that allows it, or %NULL
 *
 * Since: 0.33.0
 */
AiApprovalRule *
ai_approval_store_match_finish(
	AiApprovalStore  *self,
	GAsyncResult     *result,
	GError          **error
){
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_approval_store_list:
 * @self: an #AiApprovalStore
 * @project: (nullable): only this project's; %NULL for all
 * @error: return location
 *
 * What is allowed for good, oldest first.  Blocking.
 *
 * Returns: (transfer full) (element-type AiApprovalRule) (nullable): the
 *   rules; %NULL is none, unless @error is set
 *
 * Since: 0.33.0
 */
GList *
ai_approval_store_list(
	AiApprovalStore  *self,
	const gchar      *project,
	GError          **error
){
	g_autoptr(GPtrArray) rules = NULL;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), NULL);

	rules = approval_snapshot(self, error);
	for (i = 0; rules != NULL && i < rules->len; i++)
	{
		AiApprovalRule *rule = g_ptr_array_index(rules, i);

		if (project == NULL || g_strcmp0(rule->project, project) == 0)
			list = g_list_prepend(list, g_object_ref(rule));
	}
	return g_list_reverse(list);
}

/* Drops the rules with @id, or of @project, or all when both are NULL. */
static gboolean
approval_remove(
	AiApprovalStore  *self,
	const gchar      *id,
	const gchar      *project,
	guint            *n_removed,
	GError          **error
){
	g_autoptr(GPtrArray) read = NULL;
	GPtrArray *rules;
	gboolean ok = TRUE;
	gint fd = -1;
	guint i;

	*n_removed = 0;
	if (self->path != NULL)
	{
		fd = approval_lock(self->path, error);
		if (fd < 0)
			return FALSE;
		/* Everything goes, so what it says does not matter: this is the
		 * way out of a file that no longer reads. */
		if (id == NULL && project == NULL)
		{
			read = g_ptr_array_new_with_free_func(g_object_unref);
			/* A replacement takes the old file's mode, which may be
			 * what was wrong with it. */
			g_unlink(self->path);
		}
		else
			read = approval_read(self->path, error);
		if (read == NULL)
		{
			close(fd);
			return FALSE;
		}
		rules = read;
	}
	else
	{
		g_mutex_lock(&self->lock);
		rules = self->memory;
	}

	for (i = rules->len; i > 0; i--)
	{
		AiApprovalRule *rule = g_ptr_array_index(rules, i - 1);

		if ((id != NULL && g_strcmp0(rule->id, id) != 0) ||
		    (project != NULL && g_strcmp0(rule->project, project) != 0))
			continue;
		g_ptr_array_remove_index(rules, i - 1);
		(*n_removed)++;
	}

	if (self->path != NULL)
	{
		if (*n_removed > 0 || (id == NULL && project == NULL))
			ok = approval_write(self->path, rules, error);
		close(fd);
	}
	else
	{
		g_mutex_unlock(&self->lock);
	}
	return ok;
}

/**
 * ai_approval_store_revoke:
 * @self: an #AiApprovalStore
 * @id: a rule's id
 * @error: return location
 *
 * Takes one approval back.  Blocking.  The next request it would have
 * answered is asked about again.
 *
 * Returns: whether it was there and is gone
 *
 * Since: 0.33.0
 */
gboolean
ai_approval_store_revoke(
	AiApprovalStore  *self,
	const gchar      *id,
	GError          **error
){
	guint removed;

	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), FALSE);
	g_return_val_if_fail(id != NULL, FALSE);

	if (!approval_remove(self, id, NULL, &removed, error))
		return FALSE;
	if (removed == 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "there is no approval %s", id);
		return FALSE;
	}
	return TRUE;
}

/**
 * ai_approval_store_clear:
 * @self: an #AiApprovalStore
 * @project: (nullable): only this project's; %NULL for all
 * @error: return location
 *
 * Takes every approval back.  Blocking.  With @project %NULL it also
 * repairs a file that cannot be read.
 *
 * Returns: whether they are gone
 *
 * Since: 0.33.0
 */
gboolean
ai_approval_store_clear(
	AiApprovalStore  *self,
	const gchar      *project,
	GError          **error
){
	guint removed;

	g_return_val_if_fail(AI_IS_APPROVAL_STORE(self), FALSE);

	return approval_remove(self, NULL, project, &removed, error);
}
