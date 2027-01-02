/*
 * ai-config.c - Configuration management for ai-glib
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "agent/ai-ssh-worker.h"
#include "core/ai-config.h"
#include "core/ai-error.h"
#include "core/ai-update-status.h"
#include "core/ai-yaml-edit-private.h"
#include "keys/ai-keymap.h"
#include "providers/ai-acp-preset.h"

#include <yaml-glib.h>
#include <glib/gstdio.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <yaml.h>

/* libyaml retains quoted empty/null strings that yaml-glib currently loses. */
static void
config_yaml_free(yaml_document_t *document)
{
	yaml_document_delete(document);
	g_free(document);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(yaml_document_t, config_yaml_free)

static gboolean config_yaml_validate(yaml_document_t *document, gchar **why);

/* A file with nothing in it, or nothing but comments, says nothing: it is an
 * empty configuration and not a broken one. */
static gboolean
config_yaml_is_empty(yaml_document_t *document)
{
	yaml_node_t *root = yaml_document_get_root_node(document);

	return root == NULL || (root->type == YAML_SCALAR_NODE && root->data.scalar.length == 0 &&
	                        root->data.scalar.style == YAML_PLAIN_SCALAR_STYLE);
}

/* Require a single mapping and consume the entire stream before any write. */
static yaml_document_t *
config_yaml_parse(const gchar *data, gsize length, GError **error)
{
	yaml_parser_t parser;
	yaml_document_t extra;
	g_autoptr(yaml_document_t) document = g_new0(yaml_document_t, 1);
	g_autofree gchar *why = NULL;
	yaml_node_t *root;
	gboolean valid = FALSE;

	if (!yaml_parser_initialize(&parser))
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Cannot initialize YAML parser");
		return NULL;
	}
	yaml_parser_set_input_string(&parser, (const unsigned char *)data, length);
	if (!yaml_parser_load(&parser, document))
		goto done;
	root = yaml_document_get_root_node(document);
	/* the stream ended: loading once more would be past its end */
	if (root == NULL)
	{
		valid = TRUE;
		goto done;
	}
	if (root->type != YAML_MAPPING_NODE && !config_yaml_is_empty(document))
		goto done;
	if (!yaml_parser_load(&parser, &extra))
		goto done;
	if (yaml_document_get_root_node(&extra) != NULL)
		why = g_strdup("it holds more than one document");
	else
		valid = config_yaml_is_empty(document) || config_yaml_validate(document, &why);
	yaml_document_delete(&extra);
done:
	if (!valid && parser.problem != NULL)
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "The configuration cannot be used: line %" G_GSIZE_FORMAT ": %s",
		            parser.problem_mark.line + 1, parser.problem);
	else if (!valid)
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "The configuration cannot be used: %s",
		            why != NULL ? why : "it is a list or a single value");
	yaml_parser_delete(&parser);
	return valid ? (yaml_document_t *)g_steal_pointer(&document) : NULL;
}

/*
 * The name to store for a provider: that of an #AiProviderType, or the id of
 * an #AiAcpPreset.  NULL for a name that is neither; the enum parser's
 * fallback to Claude must not hide invalid configuration.
 */
static gchar *
config_canonical_provider(const gchar *name)
{
	g_autoptr(AiAcpPreset) preset = NULL;
	AiProviderType provider;

	if (name == NULL || name[0] == '\0')
		return NULL;
	provider = ai_provider_type_from_string(name);
	if (provider != AI_PROVIDER_CLAUDE ||
	    g_ascii_strcasecmp(name, "claude") == 0 ||
	    g_ascii_strcasecmp(name, "anthropic") == 0)
		return g_strdup(ai_provider_type_to_string(provider));
	preset = ai_acp_presets_lookup(name);
	return preset != NULL ? g_strdup(ai_acp_preset_get_id(preset)) : NULL;
}

/* The type of a provider: for a preset that is ACP, which is what it runs. */
static AiProviderType
config_parse_provider(const gchar *name)
{
	g_autofree gchar *canonical = config_canonical_provider(name);
	AiProviderType provider;

	if (canonical == NULL)
		return (AiProviderType)-1;
	provider = ai_provider_type_from_string(canonical);
	return provider != AI_PROVIDER_CLAUDE || g_str_equal(canonical, "claude")
		? provider : AI_PROVIDER_ACP;
}

/* Return node ids, which remain valid when libyaml reallocates its node array. */
static gint
config_yaml_member(yaml_document_t *document, gint mapping, const gchar *name)
{
	yaml_node_t *node;
	yaml_node_pair_t *pair;

	if (mapping == 0)
		return 0;
	node = yaml_document_get_node(document, mapping);
	if (node == NULL || node->type != YAML_MAPPING_NODE)
		return 0;
	for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
	{
		yaml_node_t *key = yaml_document_get_node(document, pair->key);
		if (key->type == YAML_SCALAR_NODE &&
		    g_str_equal((const gchar *)key->data.scalar.value, name))
			return pair->value;
	}
	return 0;
}

/* Keep quoted null strings literal while empty and YAML null models mean native. */
static const gchar *
config_yaml_model(yaml_node_t *node)
{
	const gchar *value = (const gchar *)node->data.scalar.value;

	if (g_str_equal((const gchar *)node->tag, YAML_NULL_TAG) ||
	    (node->data.scalar.style == YAML_PLAIN_SCALAR_STYLE &&
	     (g_ascii_strcasecmp(value, "null") == 0 || g_str_equal(value, "~"))))
		return "";
	return value;
}

/* Visit each node once; active nodes detect cycles, and the depth bound protects
 * both this walk and the recursive yaml-glib conversion that follows it. */
static gboolean
config_yaml_acyclic(yaml_document_t *document, gint id, guint8 *state, guint depth)
{
	yaml_node_t *node;
	yaml_node_pair_t *pair;
	yaml_node_item_t *item;

	if (depth > 128 || state[id] == 1)
		return FALSE;
	if (state[id] == 2)
		return TRUE;
	state[id] = 1;
	node = yaml_document_get_node(document, id);
	if (node->type == YAML_MAPPING_NODE)
	{
		for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
		{
			if (!config_yaml_acyclic(document, pair->key, state, depth + 1) ||
			    !config_yaml_acyclic(document, pair->value, state, depth + 1))
				return FALSE;
		}
	}
	else if (node->type == YAML_SEQUENCE_NODE)
	{
		for (item = node->data.sequence.items.start; item < node->data.sequence.items.top; item++)
		{
			if (!config_yaml_acyclic(document, *item, state, depth + 1))
				return FALSE;
		}
	}
	state[id] = 2;
	return TRUE;
}

/*
 * The applications that get a defaults scope of their own.
 *
 * One table rather than a comparison written out at each of the six
 * places that needed one. When `ai-gui` was added, five of those six
 * were found by grep and the sixth -- the YAML validator's own list --
 * was not, so a config naming the new app validated as an unknown key
 * and was rejected on load. The index into this table is the index into
 * app_providers and app_models, which is what keeps them in step.
 */
static const gchar *const AI_CONFIG_APPS[] = { "ai", "ai-tui", "ai-gui", "ai-call" };

static gint
config_app_index(const gchar *app)
{
	gsize i;

	if (app == NULL)
		return -1;

	for (i = 0; i < G_N_ELEMENTS(AI_CONFIG_APPS); i++)
	{
		if (g_str_equal(app, AI_CONFIG_APPS[i]))
			return (gint)i;
	}

	return -1;
}

/* ui.which-key-delay is at most a minute. */
#define CONFIG_WHICH_KEY_DELAY_MAX (60000)

typedef enum
{
	CONFIG_PROVIDER,      /* a provider's or a preset's name */
	CONFIG_TEXT,          /* any text; nothing and null mean unset */
	CONFIG_BOOLEAN,
	CONFIG_NUMBER,        /* @min to @max */
	CONFIG_SHARE,         /* a part of one: 0 to 1, with a point */
	CONFIG_WORD,          /* one of @words */
	CONFIG_NAME,          /* a theme's name: a word or a file's */
	CONFIG_DIRECTORY,     /* absolute, or from the home directory */
	CONFIG_REF,           /* the start of a branch's name */
	CONFIG_WORDS,         /* a list of @words, or `off` */
	CONFIG_ARGV,          /* a list: a program and its arguments */
	CONFIG_BINDINGS,      /* a list of SEQUENCE = ACTION */
	CONFIG_MACHINES       /* a section for each, by name; never saved */
} ConfigKind;

/* Kinds from here on hold a list. */
#define CONFIG_FIRST_LIST (CONFIG_WORDS)

/* One key: where it is, what it takes, and what it is when nobody says. */
typedef struct
{
	const gchar *name;          /* the keys down to it, with dots */
	ConfigKind   kind;
	gboolean     per_app;       /* apps.NAME may have its own */
	const gchar *words;         /* CONFIG_WORD and CONFIG_WORDS: "a|b|c" */
	guint        min;
	guint        max;
	const gchar *fallback;      /* NULL: unset */
} ConfigSetting;

/*
 * The registration.  The validator, the loader, the setters, the savers and
 * the getters all read a row; a new key is one.  providers:, voice:, timeout
 * and max_retries are older and are read by hand.
 *
 * A key that is not here is left alone, in case a newer version or another
 * program knows it.
 */
static const ConfigSetting CONFIG_SETTINGS[] = {
	{ "default_provider", CONFIG_PROVIDER, TRUE, NULL, 0, 0, NULL },
	{ "default_model", CONFIG_TEXT, TRUE, NULL, 0, 0, NULL },
	{ "open-dashboard-on-load", CONFIG_BOOLEAN, TRUE, NULL, 0, 0, "false" },

	{ "ui.keymap", CONFIG_WORD, TRUE, "none|doom|emacs|vim", 0, 0, "none" },
	{ "ui.which-key-delay", CONFIG_NUMBER, TRUE, NULL, 0, CONFIG_WHICH_KEY_DELAY_MAX, "0" },
	{ "ui.bindings", CONFIG_BINDINGS, TRUE, NULL, 0, 0, NULL },
	/* AiPermissionMode's words; unset is its default mode. */
	{ "ui.permission-mode", CONFIG_WORD, TRUE, "supervised|accept-edits|auto|full-access|plan", 0, 0, NULL },
	/* Only the form: a theme can be a file of the person's own. */
	{ "ui.theme", CONFIG_NAME, TRUE, NULL, 0, 0, NULL },
	/* What Enter does while a turn runs. */
	{ "ui.while-busy", CONFIG_WORD, TRUE, "queue|steer|interrupt", 0, 0, "queue" },

	{ "updates.check", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "false" },
	{ "updates.run-tests", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "false" },
	{ "updates.interval", CONFIG_NUMBER, FALSE, NULL, 0, G_MAXUINT, NULL },
	{ "updates.upstream", CONFIG_TEXT, FALSE, NULL, 0, 0, NULL },
	{ "updates.source-dir", CONFIG_TEXT, FALSE, NULL, 0, 0, NULL },

	/* The kinds are AiNotifyKind's. */
	{ "notifications.needs-you", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "true" },
	{ "notifications.finished", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "true" },
	{ "notifications.failed", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "true" },
	{ "notifications.limit-reset", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "true" },
	{ "notifications.pull-request", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "true" },
	{ "notifications.show-content", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "false" },
	{ "notifications.command", CONFIG_ARGV, FALSE, NULL, 0, 0, NULL },

	/* Kept as four items for each: name, host, directory, program. */
	{ "agents.machines", CONFIG_MACHINES, FALSE, NULL, 0, 0, NULL },

	/* Unset asks nobody: these requests cost money with most providers. */
	{ "text-generation.provider", CONFIG_PROVIDER, FALSE, NULL, 0, 0, NULL },
	{ "text-generation.model", CONFIG_TEXT, FALSE, NULL, 0, 0, NULL },
	{ "text-generation.timeout", CONFIG_NUMBER, FALSE, NULL, 1, 600, NULL },
	/* One more request after every turn, so a model for titles is not enough. */
	{ "text-generation.suggest-prompts", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "false" },

	/* AiConversation's properties. Both are requests nobody typed. */
	{ "context.compact-at", CONFIG_SHARE, FALSE, NULL, 0, 0, "0" },
	{ "context.compact-idle", CONFIG_BOOLEAN, FALSE, NULL, 0, 0, "false" },

	/* For one session; 0 keeps them for ever. */
	{ "checkpoints.keep", CONFIG_NUMBER, FALSE, NULL, 0, 1000000, "200" },
	{ "checkpoints.keep-days", CONFIG_NUMBER, FALSE, NULL, 0, 36500, "30" },

	{ "worktrees.location", CONFIG_DIRECTORY, FALSE, NULL, 0, 0, NULL },
	{ "worktrees.branch-prefix", CONFIG_REF, FALSE, NULL, 0, 0, "ai/" },
	/* AiWorktreePolicy's flags; none removes nothing. */
	{ "worktrees.cleanup", CONFIG_WORDS, FALSE, "merged|idle|settled", 0, 0, NULL },
	{ "worktrees.idle-days", CONFIG_NUMBER, FALSE, NULL, 0, 36500, "14" }
};

static const ConfigSetting *
config_setting_find(const gchar *name)
{
	guint i;

	for (i = 0; name != NULL && i < G_N_ELEMENTS(CONFIG_SETTINGS); i++)
		if (g_str_equal(CONFIG_SETTINGS[i].name, name))
			return &CONFIG_SETTINGS[i];
	return NULL;
}

static gboolean
config_say(gchar **why, const gchar *format, ...) G_GNUC_PRINTF(2, 3);

/* Says what is wrong, once, and is FALSE. */
static gboolean
config_say(gchar **why, const gchar *format, ...)
{
	va_list args;

	va_start(args, format);
	if (*why == NULL)
		*why = g_strdup_vprintf(format, args);
	va_end(args);
	return FALSE;
}

static gboolean
config_is_one_of(const gchar *words, const gchar *word)
{
	g_auto(GStrv) each = g_strsplit(words, "|", -1);

	return g_strv_contains((const gchar *const *)each, word);
}

/* What git takes at the start of a branch's name. */
static gboolean
config_is_ref(const gchar *text)
{
	const gchar *p;

	if (text[0] == '-' || text[0] == '/' || text[0] == '.' ||
	    strstr(text, "..") != NULL || strstr(text, "//") != NULL || strstr(text, "/.") != NULL)
		return FALSE;
	for (p = text; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("._/-", *p) == NULL)
			return FALSE;
	return TRUE;
}

/* Whether @setting takes @value, which is "" for a YAML null. */
static gboolean
config_check_value(const ConfigSetting *setting, const gchar *value, gchar **why)
{
	const gchar *name = setting->name;
	guint64 number;
	const gchar *p;

	if (!g_utf8_validate(value, -1, NULL))
		return config_say(why, "%s must be valid UTF-8", name);
	switch (setting->kind)
	{
		case CONFIG_PROVIDER:
		{
			g_autofree gchar *canonical = config_canonical_provider(value);

			/* Only the default has to be somebody. */
			if (canonical == NULL &&
			    (g_str_equal(name, "default_provider") || (value[0] != '\0' && !g_str_equal(value, "none"))))
				return config_say(why, "%s: '%s' is not a provider", name, value);
			return TRUE;
		}
		case CONFIG_BOOLEAN:
			return g_str_equal(value, "true") || g_str_equal(value, "false") ||
			       config_say(why, "%s is true or false, not '%s'", name, value);
		case CONFIG_NUMBER:
			return g_ascii_string_to_unsigned(value, 10, setting->min, setting->max, &number, NULL) ||
			       config_say(why, "%s is a number from %u to %u, not '%s'", name, setting->min, setting->max, value);
		case CONFIG_SHARE:
		{
			gchar *end = NULL;
			gdouble share = g_ascii_strtod(value, &end);

			/* Written the other way round, so that "nan" is refused. */
			return (g_ascii_isdigit(value[0]) && *end == '\0' && share >= 0.0 && share <= 1.0) ||
			       config_say(why, "%s is a share from 0 to 1 such as 0.8, not '%s'", name, value);
		}
		case CONFIG_WORD:
			if (!config_is_one_of(setting->words, value))
			{
				g_auto(GStrv) each = g_strsplit(setting->words, "|", -1);
				g_autofree gchar *listed = g_strjoinv(", ", each);

				return config_say(why, "%s is one of %s, not '%s'", name, listed, value);
			}
			return TRUE;
		case CONFIG_NAME:
			if (value[0] == '.' || strlen(value) > 128)
				return config_say(why, "%s is not a theme's name", name);
			for (p = value; *p != '\0'; p = g_utf8_next_char(p))
				if (*p == '/' || g_unichar_iscntrl(g_utf8_get_char(p)))
					return config_say(why, "%s is not a theme's name", name);
			return TRUE;
		case CONFIG_DIRECTORY:
			return value[0] == '\0' || g_path_is_absolute(value) || g_str_has_prefix(value, "~/") ||
			       config_say(why, "%s starts with / or ~/", name);
		case CONFIG_REF:
			return config_is_ref(value) ||
			       config_say(why, "%s: '%s' cannot begin a branch's name", name, value);
		case CONFIG_WORDS:
			return g_str_equal(value, "off") || value[0] == '\0' ||
			       config_say(why, "%s is a list, or off", name);
		case CONFIG_ARGV:
			return value[0] == '\0' ||
			       config_say(why, "%s is a list: the program, then each argument", name);
		case CONFIG_BINDINGS:
			return config_say(why, "%s is a list of SEQUENCE = ACTION", name);
		case CONFIG_MACHINES:
			return value[0] == '\0' || config_say(why, "%s has a section for each machine", name);
		case CONFIG_TEXT:
		default:
			return TRUE;
	}
}

static gboolean
config_check_list(const ConfigSetting *setting, const gchar *const *items, gchar **why)
{
	guint i;

	if (setting->kind < CONFIG_FIRST_LIST)
		return config_say(why, "%s is one value, not a list", setting->name);
	if (setting->kind == CONFIG_MACHINES)
		return config_say(why, "%s has a section for each machine; write it in the file", setting->name);
	for (i = 0; items[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (!g_utf8_validate(items[i], -1, NULL))
			return config_say(why, "%s must be valid UTF-8", setting->name);
		if (setting->kind == CONFIG_BINDINGS && !ai_keymap_binding_is_valid(items[i], &error))
			return config_say(why, "%s: %s", setting->name, error->message);
		if (setting->kind == CONFIG_WORDS && !config_is_one_of(setting->words, items[i]))
		{
			g_auto(GStrv) each = g_strsplit(setting->words, "|", -1);
			g_autofree gchar *listed = g_strjoinv(", ", each);

			return config_say(why, "%s has %s, not '%s'", setting->name, listed, items[i]);
		}
		if (setting->kind == CONFIG_ARGV && i == 0 && items[0][0] == '\0')
			return config_say(why, "%s names no program", setting->name);
	}
	return TRUE;
}

/* The mapping of scope @index: the root, or apps.NAME, or 0. */
static gint
config_yaml_scope(yaml_document_t *document, guint index)
{
	if (index == 0)
		return 1;
	return config_yaml_member(document, config_yaml_member(document, 1, "apps"), AI_CONFIG_APPS[index - 1]);
}

/* The node of @setting in a scope, or 0. */
static gint
config_yaml_setting(yaml_document_t *document, gint scope, const ConfigSetting *setting)
{
	g_auto(GStrv) keys = g_strsplit(setting->name, ".", -1);
	guint i;

	for (i = 0; keys[i] != NULL && scope != 0; i++)
		scope = config_yaml_member(document, scope, keys[i]);
	return scope;
}

/* The items of a sequence of scalars, or NULL for anything else. */
static gchar **
config_yaml_dup_items(yaml_document_t *document, gint id)
{
	yaml_node_t *node = yaml_document_get_node(document, id);
	g_autoptr(GPtrArray) items = NULL;
	yaml_node_item_t *item;

	if (node->type != YAML_SEQUENCE_NODE)
		return NULL;
	items = g_ptr_array_new_with_free_func(g_free);
	for (item = node->data.sequence.items.start; item < node->data.sequence.items.top; item++)
	{
		yaml_node_t *child = yaml_document_get_node(document, *item);

		if (child->type != YAML_SCALAR_NODE)
			return NULL;
		g_ptr_array_add(items, g_strdup((const gchar *)child->data.scalar.value));
	}
	g_ptr_array_add(items, NULL);
	return (gchar **)g_ptr_array_steal(items, NULL);
}

/* What ai_brigade_add_machine() takes, as a model is given these names. */
static gboolean
config_is_machine_name(const gchar *name)
{
	const gchar *p;

	if (!g_ascii_isalnum(name[0]) || strlen(name) > 64)
		return FALSE;
	for (p = name; *p != '\0'; p++)
		if (!g_ascii_isalnum(*p) && strchr("._-", *p) == NULL)
			return FALSE;
	return TRUE;
}

/*
 * agents.machines: a section for each, with host and perhaps directory and
 * program.  An address decides where a prompt goes, so a key that is not
 * known is a mistake here and not something for a later version.
 */
static gchar **
config_yaml_dup_machines(yaml_document_t *document, gint id, gchar **why)
{
	static const gchar *const members[] = { "host", "directory", "program" };
	yaml_node_t *node = yaml_document_get_node(document, id);
	g_autoptr(GPtrArray) items = g_ptr_array_new_with_free_func(g_free);
	yaml_node_pair_t *pair;
	yaml_node_pair_t *member;
	guint i;

	if (node->type == YAML_SCALAR_NODE && config_yaml_model(node)[0] == '\0')
		return g_new0(gchar *, 1);
	if (node->type != YAML_MAPPING_NODE)
	{
		config_say(why, "agents.machines has a section for each machine");
		return NULL;
	}
	for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
	{
		const gchar *name = (const gchar *)yaml_document_get_node(document, pair->key)->data.scalar.value;
		yaml_node_t *machine = yaml_document_get_node(document, pair->value);
		const gchar *values[G_N_ELEMENTS(members)] = { NULL, NULL, NULL };
		g_autoptr(AiSshWorker) worker = NULL;
		g_autoptr(GError) error = NULL;

		if (!config_is_machine_name(name))
			config_say(why, "agents.machines: '%s' is not a name of letters, digits, . _ and -", name);
		else if (machine->type != YAML_MAPPING_NODE)
			config_say(why, "agents.machines.%s is a section with a host", name);
		if (*why != NULL)
			return NULL;
		for (member = machine->data.mapping.pairs.start; member < machine->data.mapping.pairs.top; member++)
		{
			const gchar *key = (const gchar *)yaml_document_get_node(document, member->key)->data.scalar.value;
			yaml_node_t *value = yaml_document_get_node(document, member->value);

			for (i = 0; i < G_N_ELEMENTS(members) && !g_str_equal(members[i], key); i++)
				;
			if (i == G_N_ELEMENTS(members))
				config_say(why, "agents.machines.%s takes host, directory and program, not '%s'", name, key);
			else if (value->type != YAML_SCALAR_NODE)
				config_say(why, "agents.machines.%s.%s is one value", name, key);
			else
				values[i] = config_yaml_model(value);
			if (*why != NULL)
				return NULL;
		}
		/* The worker knows what ssh could take for an option. */
		worker = ai_ssh_worker_new(values[0], &error);
		if (values[0] == NULL || values[0][0] == '\0')
			config_say(why, "agents.machines.%s has no host", name);
		else if (worker == NULL)
			config_say(why, "agents.machines.%s: %s", name, error->message);
		else if (values[1] != NULL && values[1][0] != '\0' && !g_path_is_absolute(values[1]))
			config_say(why, "agents.machines.%s.directory starts with /", name);
		else if (values[2] != NULL && values[2][0] == '-')
			config_say(why, "agents.machines.%s.program is not a program", name);
		if (*why != NULL)
			return NULL;
		g_ptr_array_add(items, g_strdup(name));
		for (i = 0; i < G_N_ELEMENTS(members); i++)
			g_ptr_array_add(items, g_strdup(values[i] != NULL ? values[i] : ""));
	}
	g_ptr_array_add(items, NULL);
	return (gchar **)g_ptr_array_steal(items, NULL);
}

/*
 * One scope's settings.  Checked here with the rest of the file, so that a
 * typo rejects the whole config on load rather than being read as "no
 * preference".  Which action a binding names is not checked: the file is
 * shared, and the other frontend may have that action.
 */
static gboolean
config_yaml_validate_scope(yaml_document_t *document, gint scope, const gchar *where, gchar **why)
{
	static const gchar *const sections[] = {
		"ui", "updates", "notifications", "text-generation", "worktrees", "agents", "context", "checkpoints"
	};
	guint i;

	for (i = 0; i < G_N_ELEMENTS(sections); i++)
	{
		gint id = config_yaml_member(document, scope, sections[i]);
		yaml_node_t *node = id != 0 ? yaml_document_get_node(document, id) : NULL;

		/* With every key under it commented out, it is null. */
		if (node != NULL && node->type != YAML_MAPPING_NODE &&
		    !(node->type == YAML_SCALAR_NODE && config_yaml_model(node)[0] == '\0' &&
		      node->data.scalar.style == YAML_PLAIN_SCALAR_STYLE))
			return config_say(why, "%s%s is not a section", where, sections[i]);
	}
	for (i = 0; i < G_N_ELEMENTS(CONFIG_SETTINGS); i++)
	{
		const ConfigSetting *setting = &CONFIG_SETTINGS[i];
		gint id = config_yaml_setting(document, scope, setting);
		g_autofree gchar *problem = NULL;
		g_auto(GStrv) items = NULL;
		yaml_node_t *node;
		gboolean good;

		if (id == 0)
			continue;
		node = yaml_document_get_node(document, id);
		if (setting->kind == CONFIG_MACHINES)
			good = (items = config_yaml_dup_machines(document, id, &problem)) != NULL;
		else if (node->type == YAML_SCALAR_NODE)
			good = config_check_value(setting, config_yaml_model(node), &problem);
		else if ((items = config_yaml_dup_items(document, id)) != NULL)
			good = config_check_list(setting, (const gchar *const *)items, &problem);
		else
			good = config_say(&problem, "%s is not a single value or a list of them", setting->name);
		if (!good)
			return config_say(why, "%s%s", where, problem);
	}
	return TRUE;
}

/* Validate all scopes before either loading or rewriting any of their values. */
static gboolean
config_yaml_validate(yaml_document_t *document, gchar **why)
{
	yaml_node_t *node;
	gint id;
	guint i;
	g_autofree guint8 *state = g_new0(guint8, document->nodes.top - document->nodes.start + 1);

	if (!config_yaml_acyclic(document, 1, state, 0))
		return config_say(why, "it contains itself, or is nested too deep");
	for (node = document->nodes.start; node < document->nodes.top; node++)
	{
		yaml_node_pair_t *pair;
		g_autoptr(GHashTable) keys = NULL;

		/* Escaped NULs are legal YAML but cannot round-trip through C strings. */
		if (node->type == YAML_SCALAR_NODE &&
		    memchr(node->data.scalar.value, '\0', node->data.scalar.length) != NULL)
			return config_say(why, "line %" G_GSIZE_FORMAT " holds a NUL", node->start_mark.line + 1);
		if (node->type != YAML_MAPPING_NODE)
			continue;
		keys = g_hash_table_new(g_str_hash, g_str_equal);
		for (pair = node->data.mapping.pairs.start; pair < node->data.mapping.pairs.top; pair++)
		{
			yaml_node_t *key = yaml_document_get_node(document, pair->key);

			if (key->type != YAML_SCALAR_NODE)
				return config_say(why, "line %" G_GSIZE_FORMAT " has a key that is not a word",
				                  key->start_mark.line + 1);
			if (!g_hash_table_add(keys, key->data.scalar.value))
				return config_say(why, "'%s' is there twice, again on line %" G_GSIZE_FORMAT,
				                  (const gchar *)key->data.scalar.value, key->start_mark.line + 1);
		}
	}
	id = config_yaml_member(document, 1, "voice");
	if (id != 0)
	{
		yaml_node_t *voice = yaml_document_get_node(document, id);
		yaml_node_pair_t *pair;

		if (voice->type != YAML_MAPPING_NODE)
			return config_say(why, "voice is not a section");
		for (pair = voice->data.mapping.pairs.start; pair < voice->data.mapping.pairs.top; pair++)
			if (yaml_document_get_node(document, pair->value)->type != YAML_SCALAR_NODE)
				return config_say(why, "voice has a value that is not text");
	}
	id = config_yaml_member(document, 1, "apps");
	if (id != 0 && yaml_document_get_node(document, id)->type != YAML_MAPPING_NODE)
		return config_say(why, "apps is not a section");
	for (i = 0; i <= G_N_ELEMENTS(AI_CONFIG_APPS); i++)
	{
		g_autofree gchar *where = i == 0 ? g_strdup("")
			: g_strdup_printf("apps.%s.", AI_CONFIG_APPS[i - 1]);

		id = config_yaml_scope(document, i);
		if (id == 0)
			continue;
		if (yaml_document_get_node(document, id)->type != YAML_MAPPING_NODE)
			return config_say(why, "apps.%s is not a section", AI_CONFIG_APPS[i - 1]);
		if (!config_yaml_validate_scope(document, id, where, why))
			return FALSE;
	}
	return TRUE;
}

/*
 * Default base URLs for each provider.
 * These are used when no custom URL is configured.
 */
#define CLAUDE_BASE_URL "https://api.anthropic.com"
#define OPENAI_BASE_URL "https://api.openai.com"
#define GEMINI_BASE_URL "https://generativelanguage.googleapis.com"
#define GROK_BASE_URL   "https://api.x.ai"
#define OLLAMA_BASE_URL "http://localhost:11434"

/*
 * Environment variable names for API keys and configuration.
 * Primary env vars are checked first, then alternatives.
 */
#define ANTHROPIC_API_KEY_ENV "ANTHROPIC_API_KEY"
#define CLAUDE_API_KEY_ENV    "CLAUDE_API_KEY"       /* Alternative for Claude */
#define OPENAI_API_KEY_ENV    "OPENAI_API_KEY"
#define OPENAI_BASE_URL_ENV   "OPENAI_BASE_URL"
#define CLAUDE_BASE_URL_ENV   "ANTHROPIC_BASE_URL"
#define GEMINI_BASE_URL_ENV   "GEMINI_BASE_URL"
#define GROK_BASE_URL_ENV     "XAI_BASE_URL"
#define GEMINI_API_KEY_ENV    "GEMINI_API_KEY"
#define XAI_API_KEY_ENV       "XAI_API_KEY"
#define GROK_API_KEY_ENV      "GROK_API_KEY"         /* Alternative for Grok */
#define OLLAMA_API_KEY_ENV    "OLLAMA_API_KEY"       /* Optional Ollama auth */
#define OLLAMA_HOST_ENV       "OLLAMA_HOST"

/* Environment variables for default provider/model selection.
 * These override config file values but are overridden by programmatic set_*(). */
#define AI_GLIB_DEFAULT_PROVIDER_ENV "AI_GLIB_DEFAULT_PROVIDER"
#define AI_GLIB_DEFAULT_MODEL_ENV    "AI_GLIB_DEFAULT_MODEL"

/* The library's scope, and then one for each application. */
#define CONFIG_N_SCOPES (1 + G_N_ELEMENTS(AI_CONFIG_APPS))

/*
 * Private data structure for AiConfig.
 * Stores API keys, base URLs, and other configuration options.
 */
struct _AiConfig
{
    GObject parent_instance;

    /* API keys for each provider (overrides env vars) */
    gchar *claude_api_key;
    gchar *compatible_api_key;
    gchar *openai_api_key;
    gchar *gemini_api_key;
    gchar *grok_api_key;
    gchar *ollama_api_key;   /* Optional - Ollama may require auth in some setups */

    /*
     * Custom base URLs (override the defaults).
     *
     * Every provider gets one, not just the two whose vendors advertise
     * compatible gateways: pointing a client at a local address is how a
     * caller inspects what ai-glib actually sends, routes through a
     * corporate proxy, or stands a provider up against a mock in tests.
     * Leaving them hardcoded made those providers untestable offline.
     */
    gchar *claude_base_url;
    gchar *compatible_base_url;
    gchar *openai_base_url;
    gchar *gemini_base_url;
    gchar *grok_base_url;
    gchar *ollama_base_url;

    /* Request settings */
    guint timeout_seconds;
    guint max_retries;

    /* Default provider and model from config file */
    gchar         *default_provider;           /* a name; NULL: nothing was said */
    gboolean       default_provider_programmatic; /* TRUE if set via set_default_provider() */
    gchar         *default_model;
    gboolean       default_model_programmatic;  /* TRUE if set via set_default_model() */
	gchar *app_providers[G_N_ELEMENTS(AI_CONFIG_APPS)];
	gchar *app_models[G_N_ELEMENTS(AI_CONFIG_APPS)];

	/*
	 * Every other key of CONFIG_SETTINGS that was said, by its name: the
	 * text, or for a list its items.  What is not here has the default of
	 * its row, so a getter has nowhere to disagree with the table.
	 */
	GHashTable *values[CONFIG_N_SCOPES];
	GHashTable *lists[CONFIG_N_SCOPES];

	gchar *voice_values[4];
	gboolean voice_explicit[4];

	/*
	 * Set by ai_config_new_empty(): no file was read and no environment
	 * variable is consulted, so every value is either the caller's or a
	 * built-in default.  A host that owns its own configuration (and its
	 * own secret store) uses this so an exported OPENAI_API_KEY or a
	 * stray ~/.config/ai-glib/config.yaml cannot route its data somewhere
	 * it did not choose.
	 */
	gboolean hermetic;
};

G_DEFINE_TYPE(AiConfig, ai_config, G_TYPE_OBJECT)

/*
 * Property IDs for GObject properties.
 */
enum
{
    PROP_0,
    PROP_TIMEOUT,
    PROP_MAX_RETRIES,
    PROP_OPEN_DASHBOARD_ON_LOAD,
    PROP_UPDATE_CHECK,
    PROP_UPDATE_INTERVAL,
    PROP_UPDATE_UPSTREAM,
    PROP_UPDATE_SOURCE_DIR,
    PROP_UPDATE_RUN_TESTS,
    PROP_KEYMAP,
    PROP_BINDINGS,
    PROP_WHICH_KEY_DELAY,
    PROP_PERMISSION_MODE,
    PROP_THEME,
    PROP_VOICE_STT_URL,
    PROP_VOICE_TTS_URL,
    PROP_VOICE_LIVEKIT_URL,
    PROP_VOICE_IDENTITY_FILE,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];
static const gchar *voice_keys[] = {"stt_url", "tts_url", "livekit_url", "identity_file"};
static const gchar *voice_env[] = {"AI_VOICE_STT_URL", "AI_VOICE_TTS_URL", "AI_VOICE_LIVEKIT_URL", "AI_VOICE_IDENTITY_FILE"};
static const gchar *voice_props[] = {"voice-stt-url", "voice-tts-url", "voice-livekit-url", "voice-identity-file"};
static const gchar *voice_defaults[] = {"ws://localhost:8001/stt/stream", "http://localhost:8089/synthesize/stream", "ws://localhost:7880", NULL};

/* Singleton instance for get_default() */
static AiConfig *default_config = NULL;

/*
 * config_env:
 * @self: the config asking
 * @name: the environment variable
 *
 * g_getenv(), except that a hermetic config (ai_config_new_empty()) sees an
 * empty environment.  Every environment read in this file goes through here
 * so the rule cannot be missed by one getter.
 *
 * Returns: (transfer none) (nullable): the value, or %NULL
 */
static const gchar *
config_env(
    AiConfig    *self,
    const gchar *name
){
    if (self->hermetic)
        return NULL;
    return g_getenv(name);
}

/* A scalar as it is stored: NULL is unset. */
static void
config_put(AiConfig *self, guint scope, const gchar *name, const gchar *value)
{
	const ConfigSetting *setting = config_setting_find(name);

	/* the key is the table's: @name may not live as long */
	g_hash_table_insert(self->values[scope], (gpointer)setting->name, g_strdup(value));
}

static void
config_put_list(AiConfig *self, guint scope, const gchar *name, gchar **items)
{
	const ConfigSetting *setting = config_setting_find(name);

	g_hash_table_insert(self->lists[scope], (gpointer)setting->name,
	                    items != NULL ? g_strdupv(items) : g_new0(gchar *, 1));
}

/*
 * What is in force: the application's own where there is one, else the
 * shared one, else the row's default.  @app NULL, or one that is not known,
 * is the shared one.
 */
static const gchar *
config_get_text(AiConfig *self, const gchar *app, const gchar *name)
{
	const ConfigSetting *setting = config_setting_find(name);
	gint index = config_app_index(app);
	const gchar *value = NULL;

	if (index >= 0 && setting->per_app)
		value = g_hash_table_lookup(self->values[1 + index], name);
	if (value == NULL)
		value = g_hash_table_lookup(self->values[0], name);
	return value != NULL ? value : setting->fallback;
}

static gboolean
config_get_boolean(AiConfig *self, const gchar *name)
{
	return g_strcmp0(config_get_text(self, NULL, name), "true") == 0;
}

static guint
config_get_number(AiConfig *self, const gchar *app, const gchar *name)
{
	const gchar *text = config_get_text(self, app, name);

	/* The one default that is another header's to say. */
	if (text == NULL && g_str_equal(name, "updates.interval"))
		return AI_UPDATE_DEFAULT_INTERVAL_S;
	return text != NULL ? (guint)g_ascii_strtoull(text, NULL, 10) : 0;
}

static gchar **
config_dup_list(AiConfig *self, const gchar *name)
{
	gchar **items = g_hash_table_lookup(self->lists[0], name);

	return items != NULL ? g_strdupv(items) : g_new0(gchar *, 1);
}

/* A value that config_check_value() has passed, into its scope. */
static void
config_apply_value(AiConfig *self, guint scope, const ConfigSetting *setting, const gchar *value)
{
	if (g_str_equal(setting->name, "default_provider"))
	{
		gchar **target = scope == 0 ? &self->default_provider : &self->app_providers[scope - 1];

		g_free(*target);
		*target = config_canonical_provider(value);
	}
	else if (g_str_equal(setting->name, "default_model"))
	{
		gchar **target = scope == 0 ? &self->default_model : &self->app_models[scope - 1];

		g_free(*target);
		*target = value[0] != '\0' ? g_strdup(value) : NULL;
	}
	else if (setting->kind >= CONFIG_FIRST_LIST)
		config_put_list(self, scope, setting->name, NULL);   /* "off" */
	else if (setting->kind == CONFIG_PROVIDER)
	{
		g_autofree gchar *canonical = config_canonical_provider(value);

		config_put(self, scope, setting->name, canonical);   /* "none" is nobody */
	}
	else if (value[0] == '\0' && setting->kind != CONFIG_REF)
		config_put(self, scope, setting->name, NULL);
	else
		config_put(self, scope, setting->name, value);
}

static void
config_apply_node(AiConfig *self, guint scope, const ConfigSetting *setting, yaml_document_t *document, gint id)
{
	yaml_node_t *node = yaml_document_get_node(document, id);
	g_auto(GStrv) items = NULL;
	g_autofree gchar *why = NULL;

	if (setting->kind == CONFIG_MACHINES)
	{
		items = config_yaml_dup_machines(document, id, &why);
		config_put_list(self, scope, setting->name, items);
		return;
	}
	if (node->type == YAML_SCALAR_NODE)
	{
		const gchar *value = config_yaml_model(node);

		/* A branch may have no prefix; a null says nothing about it. */
		if (setting->kind == CONFIG_REF && value[0] == '\0' && node->data.scalar.style == YAML_PLAIN_SCALAR_STYLE)
			config_put(self, scope, setting->name, NULL);
		else
			config_apply_value(self, scope, setting, value);
		return;
	}
	items = config_yaml_dup_items(document, id);
	config_put_list(self, scope, setting->name, items);
}

/* The library's default provider by name: what a program set, the
 * environment, a file, and Claude, in that order. */
static const gchar *
config_default_provider(AiConfig *self)
{
	const gchar *env_val;

	if (self->default_provider_programmatic)
		return self->default_provider;
	env_val = config_env(self, AI_GLIB_DEFAULT_PROVIDER_ENV);
	if (env_val != NULL && env_val[0] != '\0')
		return env_val;
	return self->default_provider != NULL ? self->default_provider : "claude";
}

/*
 * ai_config_finalize:
 *
 * Releases all memory owned by the AiConfig instance.
 */
static void
ai_config_finalize(GObject *object)
{
    AiConfig *self = AI_CONFIG(object);

    g_clear_pointer(&self->claude_api_key, g_free);
    g_clear_pointer(&self->compatible_api_key, g_free);
    g_clear_pointer(&self->compatible_base_url, g_free);
    g_clear_pointer(&self->openai_api_key, g_free);
    g_clear_pointer(&self->gemini_api_key, g_free);
    g_clear_pointer(&self->grok_api_key, g_free);
    g_clear_pointer(&self->ollama_api_key, g_free);
    g_clear_pointer(&self->claude_base_url, g_free);
    g_clear_pointer(&self->openai_base_url, g_free);
    g_clear_pointer(&self->gemini_base_url, g_free);
    g_clear_pointer(&self->grok_base_url, g_free);
    g_clear_pointer(&self->ollama_base_url, g_free);
    g_clear_pointer(&self->default_provider, g_free);
    g_clear_pointer(&self->default_model, g_free);
	{ guint v; for (v = 0; v < G_N_ELEMENTS(self->voice_values); v++) g_free(self->voice_values[v]); }
	{
		gsize i;

		for (i = 0; i < G_N_ELEMENTS(self->app_models); i++)
		{
			g_free(self->app_providers[i]);
			g_free(self->app_models[i]);
		}
		for (i = 0; i < CONFIG_N_SCOPES; i++)
		{
			g_hash_table_unref(self->values[i]);
			g_hash_table_unref(self->lists[i]);
		}
	}

    G_OBJECT_CLASS(ai_config_parent_class)->finalize(object);
}

static void
ai_config_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiConfig *self = AI_CONFIG(object);

    if (prop_id >= PROP_VOICE_STT_URL && prop_id <= PROP_VOICE_IDENTITY_FILE) {
        guint i = prop_id - PROP_VOICE_STT_URL;
        const gchar *env = config_env(self, voice_env[i]);
        g_value_set_string(value, self->voice_explicit[i] ? self->voice_values[i] :
                           env != NULL && *env != '\0' ? env :
                           self->voice_values[i] != NULL ? self->voice_values[i] : voice_defaults[i]);
        return;
    }
    switch (prop_id)
    {
        case PROP_OPEN_DASHBOARD_ON_LOAD:
            /*
             * The property is ai-tui's slot, not a fourth answer.
             *
             * The preference is per application -- ai-tui and ai-gui each
             * have a dashboard and each may want a different default -- but
             * this property predates the second one and is documented as
             * ai-tui's. Keeping it as an alias for that slot means a host
             * reading it back still sees what it set.
             */
            g_value_set_boolean(value, ai_config_get_app_dashboard(self, "ai-tui"));
            break;
        case PROP_TIMEOUT:
            g_value_set_uint(value, self->timeout_seconds);
            break;
        case PROP_UPDATE_CHECK:
            g_value_set_boolean(value, config_get_boolean(self, "updates.check"));
            break;
        case PROP_UPDATE_INTERVAL:
            g_value_set_uint(value, config_get_number(self, NULL, "updates.interval"));
            break;
        case PROP_UPDATE_UPSTREAM:
            g_value_set_string(value, config_get_text(self, NULL, "updates.upstream"));
            break;
        case PROP_UPDATE_SOURCE_DIR:
            g_value_set_string(value, config_get_text(self, NULL, "updates.source-dir"));
            break;
        case PROP_UPDATE_RUN_TESTS:
            g_value_set_boolean(value, config_get_boolean(self, "updates.run-tests"));
            break;
        case PROP_KEYMAP:
            g_value_set_string(value, ai_config_get_keymap(self, NULL));
            break;
        case PROP_BINDINGS:
            g_value_take_boxed(value, ai_config_dup_bindings(self, NULL));
            break;
        case PROP_WHICH_KEY_DELAY:
            g_value_set_uint(value, ai_config_get_which_key_delay(self, NULL));
            break;
        case PROP_PERMISSION_MODE:
            g_value_set_string(value, ai_config_get_permission_mode(self, NULL));
            break;
        case PROP_THEME:
            g_value_set_string(value, ai_config_get_theme(self, NULL));
            break;
        case PROP_MAX_RETRIES:
            g_value_set_uint(value, self->max_retries);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_config_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiConfig *self = AI_CONFIG(object);

    if (prop_id >= PROP_VOICE_STT_URL && prop_id <= PROP_VOICE_IDENTITY_FILE) {
        guint i = prop_id - PROP_VOICE_STT_URL;
        g_free(self->voice_values[i]);
        self->voice_values[i] = g_value_dup_string(value);
        self->voice_explicit[i] = TRUE;
        return;
    }
    switch (prop_id)
    {
        case PROP_OPEN_DASHBOARD_ON_LOAD:
            config_put(self, 1 + (guint)config_app_index("ai-tui"), "open-dashboard-on-load",
                       g_value_get_boolean(value) ? "true" : "false");
            break;
        case PROP_TIMEOUT:
            self->timeout_seconds = g_value_get_uint(value);
            break;
        case PROP_UPDATE_CHECK:
            config_put(self, 0, "updates.check", g_value_get_boolean(value) ? "true" : "false");
            break;
        case PROP_UPDATE_INTERVAL:
        {
            g_autofree gchar *number = g_strdup_printf("%u", g_value_get_uint(value));

            config_put(self, 0, "updates.interval", number);
            break;
        }
        case PROP_UPDATE_UPSTREAM:
            config_put(self, 0, "updates.upstream", g_value_get_string(value));
            break;
        case PROP_UPDATE_SOURCE_DIR:
            config_put(self, 0, "updates.source-dir", g_value_get_string(value));
            break;
        case PROP_UPDATE_RUN_TESTS:
            config_put(self, 0, "updates.run-tests", g_value_get_boolean(value) ? "true" : "false");
            break;
        case PROP_KEYMAP:
            config_put(self, 0, "ui.keymap", ai_keymap_profile_to_string(
                ai_keymap_profile_from_string(g_value_get_string(value))));
            break;
        case PROP_BINDINGS:
            config_put_list(self, 0, "ui.bindings", g_value_get_boxed(value));
            break;
        case PROP_WHICH_KEY_DELAY:
        {
            g_autofree gchar *number = g_strdup_printf("%u", g_value_get_uint(value));

            config_put(self, 0, "ui.which-key-delay", number);
            break;
        }
        case PROP_PERMISSION_MODE:
        case PROP_THEME:
        {
            const gchar *name = prop_id == PROP_THEME ? "ui.theme" : "ui.permission-mode";
            const gchar *text = g_value_get_string(value);
            g_autoptr(GError) error = NULL;

            /* A property has no error to return: a bad value changes nothing. */
            if (text == NULL || text[0] == '\0')
                config_put(self, 0, name, NULL);
            else if (!ai_config_set_setting(self, NULL, name, text, &error))
                g_message("%s", error->message);
            break;
        }
        case PROP_MAX_RETRIES:
            self->max_retries = g_value_get_uint(value);
            break;
        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_config_class_init(AiConfigClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_config_finalize;
    object_class->get_property = ai_config_get_property;
    object_class->set_property = ai_config_set_property;

    /**
     * AiConfig:timeout:
     *
     * The timeout in seconds for API requests.
     */
    properties[PROP_TIMEOUT] =
        g_param_spec_uint("timeout",
                          "Timeout",
                          "Timeout in seconds for API requests",
                          0, G_MAXUINT, AI_CONFIG_DEFAULT_TIMEOUT,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:max-retries:
     *
     * The maximum number of retry attempts for failed requests.
     */
    properties[PROP_MAX_RETRIES] =
        g_param_spec_uint("max-retries",
                          "Max Retries",
                          "Maximum number of retry attempts",
                          0, G_MAXUINT, AI_CONFIG_DEFAULT_MAX_RETRIES,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:open-dashboard-on-load:
     *
     * Open the ai-tui project dashboard on an otherwise bare interactive launch.
     * Explicit prompts, continuation and native launch modes take precedence.
     */
    properties[PROP_OPEN_DASHBOARD_ON_LOAD] = g_param_spec_boolean(
        "open-dashboard-on-load", "Open dashboard on load", "Start ai-tui on its dashboard",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-check:
     *
     * Whether ai-tui and ai-gui check for a newer ai-glib in the background
     * (`updates.check`). Off unless the config says true: an immutable
     * install must not fetch or announce updates on its own. `ai --setup`
     * writes the key. `AI_GLIB_NO_UPDATE_CHECK` forces it off even then.
     * An explicit `ai --check-update` or `/update` still runs.
     */
    properties[PROP_UPDATE_CHECK] = g_param_spec_boolean(
        "update-check", "Update check", "Check for updates in the background",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-interval:
     *
     * Seconds between fetches of the upstream branch (`updates.interval`).
     * Values under five minutes are treated as five minutes.
     */
    properties[PROP_UPDATE_INTERVAL] = g_param_spec_uint(
        "update-interval", "Update interval", "Seconds between update fetches",
        0, G_MAXUINT, AI_UPDATE_DEFAULT_INTERVAL_S,
        G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-upstream:
     *
     * `REMOTE/BRANCH` to update from (`updates.upstream`). %NULL means the
     * checkout's own upstream, else `origin/master`.
     */
    properties[PROP_UPDATE_UPSTREAM] = g_param_spec_string(
        "update-upstream", "Update upstream", "REMOTE/BRANCH to update from",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-source-dir:
     *
     * The checkout to update from (`updates.source-dir`), overriding the
     * directory the binary was built in. `AI_GLIB_SOURCE_DIR` wins over it.
     */
    properties[PROP_UPDATE_SOURCE_DIR] = g_param_spec_string(
        "update-source-dir", "Update source directory", "Checkout to update from",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:update-run-tests:
     *
     * Run `make test` before installing an update (`updates.run-tests`).
     * A failure installs nothing.
     */
    properties[PROP_UPDATE_RUN_TESTS] = g_param_spec_boolean(
        "update-run-tests", "Run tests on update", "Run make test before installing",
        FALSE, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:keymap:
     *
     * The style of keys in every application (`ui.keymap`): `none`, `doom`,
     * `emacs` or `vim`. Anything else set here is `none`. An application's
     * own is ai_config_get_keymap().
     *
     * Since: 0.32.0
     */
    properties[PROP_KEYMAP] = g_param_spec_string(
        "keymap", "Keymap", "The style of keys: none, doom, emacs or vim",
        "none", G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:bindings:
     *
     * The user's own keys in every application (`ui.bindings`), as
     * ai_keymap_bind_from_string() takes them: "C-c t = next-theme".
     *
     * Since: 0.32.0
     */
    properties[PROP_BINDINGS] = g_param_spec_boxed(
        "bindings", "Bindings", "The user's own keys, SEQUENCE = ACTION",
        G_TYPE_STRV, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:which-key-delay:
     *
     * Milliseconds a half-typed key sequence waits before the keys that
     * may follow are listed (`ui.which-key-delay`).
     *
     * Since: 0.32.0
     */
    properties[PROP_WHICH_KEY_DELAY] = g_param_spec_uint(
        "which-key-delay", "Which-key delay", "Milliseconds before the keys that may follow are listed",
        0, CONFIG_WHICH_KEY_DELAY_MAX, 0, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:permission-mode:
     *
     * How much an agent may do without asking, in every application
     * (`ui.permission-mode`): `supervised`, `accept-edits`, `auto`,
     * `full-access` or `plan`; %NULL when nobody chose. Anything else set
     * here changes nothing. An application's own is
     * ai_config_get_permission_mode().
     *
     * Since: 0.32.0
     */
    properties[PROP_PERMISSION_MODE] = g_param_spec_string(
        "permission-mode", "Permission mode", "How much an agent may do without asking",
        NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiConfig:theme:
     *
     * The colours of every application (`ui.theme`), or %NULL when nobody
     * chose. An application's own is ai_config_get_theme().
     *
     * Since: 0.32.0
     */
    properties[PROP_THEME] = g_param_spec_string(
        "theme", "Theme", "The colours", NULL, G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    {
        guint i;
        for (i = 0; i < 4; i++)
            properties[PROP_VOICE_STT_URL + i] = g_param_spec_string(voice_props[i], voice_props[i],
                "Voice setting; environment overrides YAML", voice_defaults[i], G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);
    }
    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_config_init(AiConfig *self)
{
    self->timeout_seconds = AI_CONFIG_DEFAULT_TIMEOUT;
    self->max_retries = AI_CONFIG_DEFAULT_MAX_RETRIES;
	{
		guint i;

		for (i = 0; i < CONFIG_N_SCOPES; i++)
		{
			self->values[i] = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, g_free);
			self->lists[i] = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)g_strfreev);
		}
	}
}

/* Forward declaration for use in ai_config_new */
static void ai_config_load_files(AiConfig *self);

/**
 * ai_config_new:
 *
 * Creates a new #AiConfig instance with default settings.
 * Configuration files are loaded from the standard fallback chain:
 * /usr/share/ai-glib/config.yaml, /etc/ai-glib/config.yaml,
 * ~/.config/ai-glib/config.yaml (each overrides the previous).
 * Environment variables override file values at access time.
 *
 * Returns: (transfer full): a new #AiConfig
 */
AiConfig *
ai_config_new(void)
{
    g_autoptr(AiConfig) self = g_object_new(AI_TYPE_CONFIG, NULL);

    /* Load config files (lowest to highest priority) */
    ai_config_load_files(self);

    return (AiConfig *)g_steal_pointer(&self);
}

/**
 * ai_config_new_empty:
 *
 * Creates a hermetic #AiConfig: no configuration file is read, and no
 * environment variable is ever consulted -- not for API keys, base URLs,
 * the default provider or model, nor the voice endpoints.  Every value is
 * the built-in default until the caller sets it.
 *
 * Use this when the host application owns the configuration, for example
 * an application that keeps API keys in its own secret store and must not
 * pick up an exported `OPENAI_API_KEY` or an `OLLAMA_HOST` pointing at
 * another machine.
 *
 * |[<!-- language="C" -->
 * g_autoptr(AiConfig) config = ai_config_new_empty();
 *
 * ai_config_set_base_url(config, AI_PROVIDER_OLLAMA, "http://localhost:11434");
 * ]|
 *
 * Returns: (transfer full): a new hermetic #AiConfig
 *
 * Since: 0.19.0
 */
AiConfig *
ai_config_new_empty(void)
{
    AiConfig *self;

    self = g_object_new(AI_TYPE_CONFIG, NULL);
    self->hermetic = TRUE;
    return self;
}

/**
 * ai_config_is_hermetic:
 * @self: an #AiConfig
 *
 * Whether @self was made by ai_config_new_empty(), and so reads neither
 * files nor the environment.
 *
 * Returns: %TRUE for a hermetic config
 *
 * Since: 0.19.0
 */
gboolean
ai_config_is_hermetic(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
    return self->hermetic;
}

/**
 * ai_config_get_default:
 *
 * Gets the default shared #AiConfig instance.
 * This is a singleton that persists for the lifetime of the application.
 * The returned reference should not be freed.
 *
 * Returns: (transfer none): the default #AiConfig
 */
AiConfig *
ai_config_get_default(void)
{
    if (g_once_init_enter(&default_config))
    {
        AiConfig *config = ai_config_new();
        g_once_init_leave(&default_config, config);
    }

    return default_config;
}

/**
 * ai_config_get_api_key:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to get the key for
 *
 * Gets the API key for the specified provider.
 * First checks for an explicitly set key, then falls back to environment
 * variables. Environment variables checked (in order of precedence):
 * - Claude: ANTHROPIC_API_KEY, CLAUDE_API_KEY
 * - OpenAI: OPENAI_API_KEY
 * - Gemini: GEMINI_API_KEY
 * - Grok: XAI_API_KEY, GROK_API_KEY
 * - Ollama: OLLAMA_API_KEY (optional)
 *
 * Returns: (transfer none) (nullable): the API key, or %NULL if not set
 */
const gchar *
ai_config_get_api_key(
    AiConfig       *self,
    AiProviderType  provider
){
    const gchar *key = NULL;
    const gchar *env_key = NULL;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    /* Check for explicitly set key first, then env vars with fallbacks */
    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            key = self->claude_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            /* Check primary env var, then alternative */
            env_key = config_env(self, ANTHROPIC_API_KEY_ENV);
            if (env_key != NULL && env_key[0] != '\0')
            {
                return env_key;
            }
            return config_env(self, CLAUDE_API_KEY_ENV);

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            return self->compatible_api_key != NULL ? self->compatible_api_key :
                   config_env(self, "OPENAI_COMPATIBLE_API_KEY");
        case AI_PROVIDER_OPENAI:
            key = self->openai_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, OPENAI_API_KEY_ENV);

        case AI_PROVIDER_GEMINI:
            key = self->gemini_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, GEMINI_API_KEY_ENV);

        case AI_PROVIDER_GROK:
            key = self->grok_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            /* Check primary env var, then alternative */
            env_key = config_env(self, XAI_API_KEY_ENV);
            if (env_key != NULL && env_key[0] != '\0')
            {
                return env_key;
            }
            return config_env(self, GROK_API_KEY_ENV);

        case AI_PROVIDER_OLLAMA:
            /* Ollama API key is optional but supported */
            key = self->ollama_api_key;
            if (key != NULL && key[0] != '\0')
            {
                return key;
            }
            return config_env(self, OLLAMA_API_KEY_ENV);

        default:
            return NULL;
    }
}

/**
 * ai_config_set_api_key:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to set the key for
 * @api_key: (nullable): the API key to set, or %NULL to clear
 *
 * Sets the API key for the specified provider.
 * This overrides any environment variable setting.
 */
void
ai_config_set_api_key(
    AiConfig       *self,
    AiProviderType  provider,
    const gchar    *api_key
){
    gchar **target = NULL;

    g_return_if_fail(AI_IS_CONFIG(self));

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            target = &self->claude_api_key;
            break;
        case AI_PROVIDER_OPENAI_COMPATIBLE:
            target = &self->compatible_api_key;
            break;
        case AI_PROVIDER_OPENAI:
            target = &self->openai_api_key;
            break;
        case AI_PROVIDER_GEMINI:
            target = &self->gemini_api_key;
            break;
        case AI_PROVIDER_GROK:
            target = &self->grok_api_key;
            break;
        case AI_PROVIDER_OLLAMA:
            target = &self->ollama_api_key;
            break;
        default:
            return;
    }

    g_clear_pointer(target, g_free);
    *target = g_strdup(api_key);
}

/**
 * ai_config_get_base_url:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to get the URL for
 *
 * Gets the base URL for the specified provider.
 * Checks for explicit settings, then environment variables, then returns
 * the default URL.
 *
 * Returns: (transfer none) (nullable): the base URL; NULL if the
 *   OpenAI-compatible provider has no configured URL
 */
const gchar *
ai_config_get_base_url(
    AiConfig       *self,
    AiProviderType  provider
){
    const gchar *url = NULL;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            /* Explicit setting, then environment, then the default. */
            if (self->claude_base_url != NULL && self->claude_base_url[0] != '\0')
            {
                return self->claude_base_url;
            }
            url = config_env(self, CLAUDE_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return CLAUDE_BASE_URL;

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            return self->compatible_base_url != NULL ? self->compatible_base_url :
                   config_env(self, "OPENAI_COMPATIBLE_BASE_URL");
        case AI_PROVIDER_OPENAI:
            /* Check explicit setting first */
            if (self->openai_base_url != NULL && self->openai_base_url[0] != '\0')
            {
                return self->openai_base_url;
            }
            /* Check environment variable */
            url = config_env(self, OPENAI_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return OPENAI_BASE_URL;

        case AI_PROVIDER_GEMINI:
            if (self->gemini_base_url != NULL && self->gemini_base_url[0] != '\0')
            {
                return self->gemini_base_url;
            }
            url = config_env(self, GEMINI_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return GEMINI_BASE_URL;

        case AI_PROVIDER_GROK:
            if (self->grok_base_url != NULL && self->grok_base_url[0] != '\0')
            {
                return self->grok_base_url;
            }
            url = config_env(self, GROK_BASE_URL_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return GROK_BASE_URL;

        case AI_PROVIDER_OLLAMA:
            /* Check explicit setting first */
            if (self->ollama_base_url != NULL && self->ollama_base_url[0] != '\0')
            {
                return self->ollama_base_url;
            }
            /* Check environment variable */
            url = config_env(self, OLLAMA_HOST_ENV);
            if (url != NULL && url[0] != '\0')
            {
                return url;
            }
            return OLLAMA_BASE_URL;

        default:
            return NULL;
    }
}

/**
 * ai_config_set_base_url:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to set the URL for
 * @base_url: (nullable): the base URL to set, or %NULL to use default
 *
 * Sets the base URL for the specified provider, overriding both the
 * environment variable and the built-in default.
 *
 * Supported for every HTTP provider.  Pointing a client at a local
 * address is how a caller inspects the requests ai-glib actually sends,
 * routes through a proxy or a compatible gateway, or stands a provider up
 * against a mock server in tests.
 *
 * The CLI-backed providers spawn a subprocess rather than making HTTP
 * requests, so this does nothing for them.
 */
void
ai_config_set_base_url(
    AiConfig       *self,
    AiProviderType  provider,
    const gchar    *base_url
){
    g_return_if_fail(AI_IS_CONFIG(self));

    switch (provider)
    {
        case AI_PROVIDER_CLAUDE:
            g_clear_pointer(&self->claude_base_url, g_free);
            self->claude_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_OPENAI_COMPATIBLE:
            g_free(self->compatible_base_url);
            self->compatible_base_url = g_strdup(base_url);
            break;
        case AI_PROVIDER_OPENAI:
            g_clear_pointer(&self->openai_base_url, g_free);
            self->openai_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_GEMINI:
            g_clear_pointer(&self->gemini_base_url, g_free);
            self->gemini_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_GROK:
            g_clear_pointer(&self->grok_base_url, g_free);
            self->grok_base_url = g_strdup(base_url);
            break;

        case AI_PROVIDER_OLLAMA:
            g_clear_pointer(&self->ollama_base_url, g_free);
            self->ollama_base_url = g_strdup(base_url);
            break;

        default:
            /* CLI providers spawn a subprocess and have no base URL. */
            break;
    }
}

/**
 * ai_config_get_timeout:
 * @self: an #AiConfig
 *
 * Gets the timeout in seconds for API requests.
 *
 * Returns: the timeout in seconds
 */
guint
ai_config_get_timeout(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), AI_CONFIG_DEFAULT_TIMEOUT);

    return self->timeout_seconds;
}

/**
 * ai_config_set_timeout:
 * @self: an #AiConfig
 * @timeout_seconds: the timeout in seconds
 *
 * Sets the timeout for API requests.
 */
void
ai_config_set_timeout(
    AiConfig *self,
    guint     timeout_seconds
){
    g_return_if_fail(AI_IS_CONFIG(self));

    self->timeout_seconds = timeout_seconds;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_TIMEOUT]);
}

/**
 * ai_config_get_max_retries:
 * @self: an #AiConfig
 *
 * Gets the maximum number of retry attempts for failed requests.
 *
 * Returns: the maximum retry count
 */
guint
ai_config_get_max_retries(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), AI_CONFIG_DEFAULT_MAX_RETRIES);

    return self->max_retries;
}

/**
 * ai_config_set_max_retries:
 * @self: an #AiConfig
 * @max_retries: the maximum retry count
 *
 * Sets the maximum number of retry attempts for failed requests.
 */
void
ai_config_set_max_retries(
    AiConfig *self,
    guint     max_retries
){
    g_return_if_fail(AI_IS_CONFIG(self));

    self->max_retries = max_retries;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_RETRIES]);
}

/**
 * ai_config_validate:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to validate for
 * @error: (out) (optional): return location for a #GError
 *
 * Validates that the configuration is complete for the specified provider.
 * Checks that required settings (like API keys) are present.
 *
 * Note: Ollama does not require an API key, so validation always passes
 * for that provider. However, if OLLAMA_API_KEY is set, it will be used
 * for authentication with Ollama instances that require it.
 *
 * Returns: %TRUE if the configuration is valid, %FALSE otherwise
 */
gboolean
ai_config_validate(
    AiConfig        *self,
    AiProviderType   provider,
    GError         **error
){
    const gchar *api_key;
    const gchar *provider_name;

    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);

    /* Local and compatible servers may not require authentication. */
    if (provider == AI_PROVIDER_OLLAMA || provider == AI_PROVIDER_OPENAI_COMPATIBLE)
    {
        return TRUE;
    }

    api_key = ai_config_get_api_key(self, provider);
    provider_name = ai_provider_type_to_string(provider);

    if (api_key == NULL || api_key[0] == '\0')
    {
        g_set_error(error,
                    AI_ERROR,
                    AI_ERROR_INVALID_API_KEY,
                    "No API key configured for provider '%s'",
                    provider_name);
        return FALSE;
    }

    return TRUE;
}

/*
 * ai_config_apply_provider_mapping:
 * @self: an #AiConfig
 * @provider: the provider type to apply settings for
 * @provider_map: the YAML mapping for this provider's settings
 *
 * Extracts api_key and base_url from a provider's YAML mapping
 * and applies them to the config. Only sets values that are present
 * in the mapping — missing keys are silently skipped.
 */
static void
ai_config_apply_provider_mapping(
    AiConfig       *self,
    AiProviderType  provider,
    YamlMapping    *provider_map
){
    const gchar *val;

    /* Apply api_key if present */
    if (yaml_mapping_has_member(provider_map, "api_key"))
    {
        val = yaml_mapping_get_string_member(provider_map, "api_key");
        if (val != NULL && val[0] != '\0')
        {
            ai_config_set_api_key(self, provider, val);
        }
    }

    /* Apply base_url if present */
    if (yaml_mapping_has_member(provider_map, "base_url"))
    {
        val = yaml_mapping_get_string_member(provider_map, "base_url");
        if (val != NULL && val[0] != '\0')
        {
            ai_config_set_base_url(self, provider, val);
        }
    }
}

/*
 * Provider name to AiProviderType mapping table.
 * Used when parsing the "providers" section of config files.
 */
static const struct {
    const gchar    *name;
    AiProviderType  type;
} provider_name_map[] = {
    { "claude",      AI_PROVIDER_CLAUDE },
    { "openai",      AI_PROVIDER_OPENAI },
    { "openai-compatible", AI_PROVIDER_OPENAI_COMPATIBLE },
    { "gemini",      AI_PROVIDER_GEMINI },
    { "grok",        AI_PROVIDER_GROK },
    { "ollama",      AI_PROVIDER_OLLAMA },
    { "claude_code", AI_PROVIDER_CLAUDE_CODE },
    { "opencode",    AI_PROVIDER_OPENCODE },
    { "grok_build",  AI_PROVIDER_GROK_BUILD },
    { "antigravity", AI_PROVIDER_ANTIGRAVITY },
    { "agy",         AI_PROVIDER_ANTIGRAVITY },
    { "codex_cli",   AI_PROVIDER_CODEX_CLI },
    { "codex-cli",   AI_PROVIDER_CODEX_CLI },
    { "codex",       AI_PROVIDER_CODEX_CLI },
    { "cursor",      AI_PROVIDER_CURSOR },
    { "acp",         AI_PROVIDER_ACP },
    { "acp_agent",   AI_PROVIDER_ACP },
    { "pi",          AI_PROVIDER_PI },
    { NULL,          0 }
};

/**
 * ai_config_load_from_file:
 * @self: an #AiConfig
 * @path: path to a YAML config file
 * @error: (out) (optional): return location for a #GError
 *
 * Loads configuration from a YAML file. Values from the file are
 * applied to the config, overriding any previously loaded file values.
 * Programmatic set calls and environment variables still take priority
 * (env vars are checked at access time in the getter functions).
 * Empty or YAML null models clear the scoped file default; quoted `null`
 * remains a literal model name. Scalars containing embedded NULs, cyclic
 * aliases and nesting deeper than 128 edges are rejected. An empty file, or
 * one of comments only, is an empty configuration.
 *
 * Returns: %TRUE on success, %FALSE on parse error
 */
gboolean
ai_config_load_from_file(
    AiConfig     *self,
    const gchar  *path,
    GError      **error
){
    g_autoptr(YamlParser) parser = NULL;
    g_autoptr(yaml_document_t) document = NULL;
    g_autofree gchar *contents = NULL;
    gsize length;
    YamlNode              *root;
    YamlMapping           *root_map;
    guint                  i;

    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
    g_return_val_if_fail(path != NULL, FALSE);

    /* Check if file exists before attempting to parse */
    if (!g_file_test(path, G_FILE_TEST_EXISTS))
    {
        g_set_error(error,
                    G_FILE_ERROR,
                    G_FILE_ERROR_NOENT,
                    "Config file not found: %s", path);
        return FALSE;
    }

    parser = yaml_parser_new();

    if (!g_file_get_contents(path, &contents, &length, error))
        return FALSE;
    document = config_yaml_parse(contents, length, error);
    if (document == NULL)
        return FALSE;
    if (config_yaml_is_empty(document))
        return TRUE;
    if (!yaml_parser_load_from_data(parser, contents, length, error))
    {
        return FALSE;
    }

    root = yaml_parser_get_root(parser);
    if (root == NULL || yaml_node_get_node_type(root) != YAML_NODE_MAPPING)
    {
        g_set_error(error,
                    G_FILE_ERROR,
                    G_FILE_ERROR_FAILED,
                    "Config file root must be a YAML mapping: %s", path);
        return FALSE;
    }

    root_map = yaml_node_get_mapping(root);

	/* Every value has passed the table's checks; an application's scope is
	 * independent of the library's fields and of the environment. */
	for (i = 0; i < CONFIG_N_SCOPES; i++)
	{
		gint scope_id = config_yaml_scope(document, i);
		guint j;

		for (j = 0; scope_id != 0 && j < G_N_ELEMENTS(CONFIG_SETTINGS); j++)
		{
			gint value_id = config_yaml_setting(document, scope_id, &CONFIG_SETTINGS[j]);

			if (value_id != 0)
				config_apply_node(self, i, &CONFIG_SETTINGS[j], document, value_id);
		}
	}

    {
        gint voice = config_yaml_member(document, 1, "voice");
        for (i = 0; i < 4; i++) {
            gint entry = config_yaml_member(document, voice, voice_keys[i]);
            if (entry != 0 && !self->voice_explicit[i]) {
                yaml_node_t *node = yaml_document_get_node(document, entry);
                if (node->type != YAML_SCALAR_NODE) {
                    g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "voice.%s must be a string", voice_keys[i]);
                    return FALSE;
                }
                g_free(self->voice_values[i]);
                self->voice_values[i] = g_strdup((const gchar *)node->data.scalar.value);
            }
        }
    }

    /* timeout */
    if (yaml_mapping_has_member(root_map, "timeout"))
    {
        self->timeout_seconds = (guint)yaml_mapping_get_int_member(
            root_map, "timeout");
    }

    /* max_retries */
    if (yaml_mapping_has_member(root_map, "max_retries"))
    {
        self->max_retries = (guint)yaml_mapping_get_int_member(
            root_map, "max_retries");
    }

    /* providers section — per-provider api_key and base_url */
    if (yaml_mapping_has_member(root_map, "providers"))
    {
        YamlNode    *providers_node;
        YamlMapping *providers_map;

        providers_node = yaml_mapping_get_member(root_map, "providers");
        if (providers_node != NULL &&
            yaml_node_get_node_type(providers_node) == YAML_NODE_MAPPING)
        {
            providers_map = yaml_node_get_mapping(providers_node);

            for (i = 0; provider_name_map[i].name != NULL; i++)
            {
                if (yaml_mapping_has_member(providers_map,
                                            provider_name_map[i].name))
                {
                    YamlMapping *pmap;

                    pmap = yaml_mapping_get_mapping_member(
                        providers_map, provider_name_map[i].name);
                    if (pmap != NULL)
                    {
                        ai_config_apply_provider_mapping(
                            self, provider_name_map[i].type, pmap);
                    }
                }
            }
        }
    }

    return TRUE;
}

/*
 * Says that a whole file goes unused, where somebody sees it: one typo takes
 * every key with it. A program makes many configs, so each thing is said
 * once.
 */
static void
config_complain(const gchar *path, const gchar *why)
{
	static GMutex lock;
	static GHashTable *said = NULL;
	gchar *text = g_strdup_printf("Ignoring config file %s: %s", path, why);
	gboolean first;

	g_mutex_lock(&lock);
	if (said == NULL)
		said = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
	first = !g_hash_table_contains(said, text);
	if (first)
		g_hash_table_add(said, g_strdup(text));
	g_mutex_unlock(&lock);
	if (first)
		g_message("%s", text);
	g_free(text);
}

/*
 * ai_config_load_files:
 * @self: an #AiConfig
 *
 * Loads config files from the standard fallback chain.
 * Files are loaded in order from lowest to highest priority:
 * 1. /usr/share/ai-glib/config.yaml (distro/image defaults)
 * 2. /etc/ai-glib/config.yaml (system admin overrides)
 * 3. ~/.config/ai-glib/config.yaml (user preferences)
 *
 * Each file overlays the previous — later files override earlier ones.
 * Missing files are silently skipped (not an error).
 */
static void
ai_config_load_files(AiConfig *self)
{
    const gchar *paths[3];
    g_autofree gchar *user_path = NULL;
    guint i;

    user_path = g_build_filename(
        g_get_user_config_dir(), "ai-glib", AI_CONFIG_FILENAME, NULL);

    paths[0] = AI_CONFIG_SYSTEM_DIR "/" AI_CONFIG_FILENAME;
    paths[1] = AI_CONFIG_ADMIN_DIR "/" AI_CONFIG_FILENAME;
    paths[2] = user_path;

    for (i = 0; i < G_N_ELEMENTS(paths); i++)
    {
        if (g_file_test(paths[i], G_FILE_TEST_EXISTS))
        {
			g_autoptr(GError) error = NULL;

			if (!ai_config_load_from_file(self, paths[i], &error))
				config_complain(paths[i], error->message);
        }
    }
}

/**
 * ai_config_get_default_provider:
 * @self: an #AiConfig
 *
 * Gets the default provider type. Priority order:
 * 1. Programmatic — value set via ai_config_set_default_provider()
 * 2. Environment — `AI_GLIB_DEFAULT_PROVIDER` env var
 * 3. Config file — `default_provider` key from YAML
 * 4. Built-in default — %AI_PROVIDER_CLAUDE
 *
 * An #AiAcpPreset has no type of its own: when one is the default this is
 * %AI_PROVIDER_ACP, the client that runs it, and
 * ai_config_dup_default_provider_name() says which.
 *
 * Returns: the default #AiProviderType, or -1 if the effective environment
 *   override is not a recognized provider name
 */
AiProviderType
ai_config_get_default_provider(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), AI_PROVIDER_CLAUDE);

    return config_parse_provider(config_default_provider(self));
}

/**
 * ai_config_dup_default_provider_name:
 * @self: an #AiConfig
 *
 * ai_config_get_default_provider() as a name, which can be that of an
 * #AiAcpPreset (`copilot`): what ai_provider_factory_new_from_string() takes.
 *
 * Returns: (transfer full) (nullable): the canonical name, or %NULL if the
 *   effective environment override is not a provider
 *
 * Since: 0.32.0
 */
gchar *
ai_config_dup_default_provider_name(AiConfig *self)
{
    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    return config_canonical_provider(config_default_provider(self));
}

/**
 * ai_config_set_default_provider:
 * @self: an #AiConfig
 * @provider: the #AiProviderType to use as default
 *
 * Sets the default provider type programmatically. This takes the
 * highest priority, overriding both environment variables and
 * config file values.
 */
void
ai_config_set_default_provider(
    AiConfig       *self,
    AiProviderType  provider
){
    g_return_if_fail(AI_IS_CONFIG(self));

    g_free(self->default_provider);
    self->default_provider = g_strdup(ai_provider_type_to_string(provider));
    self->default_provider_programmatic = TRUE;
}

/**
 * ai_config_set_default_provider_name:
 * @self: an #AiConfig
 * @name: a provider's name, or an #AiAcpPreset's
 *
 * ai_config_set_default_provider() by name.
 *
 * Returns: %FALSE, and nothing changed, when @name is not a provider
 *
 * Since: 0.32.0
 */
gboolean
ai_config_set_default_provider_name(AiConfig *self, const gchar *name)
{
    gchar *canonical;

    g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);

    canonical = config_canonical_provider(name);
    if (canonical == NULL)
        return FALSE;
    g_free(self->default_provider);
    self->default_provider = canonical;
    self->default_provider_programmatic = TRUE;
    return TRUE;
}

/**
 * ai_config_get_default_model:
 * @self: an #AiConfig
 *
 * Gets the default model name. Priority order:
 * 1. Programmatic — value set via ai_config_set_default_model()
 * 2. Environment — `AI_GLIB_DEFAULT_MODEL` env var
 * 3. Config file — `default_model` key from YAML
 * 4. Built-in default — %NULL
 *
 * Returns: (transfer none) (nullable): the default model name
 */
const gchar *
ai_config_get_default_model(AiConfig *self)
{
    const gchar *env_val;

    g_return_val_if_fail(AI_IS_CONFIG(self), NULL);

    /* 1. Programmatic override takes highest priority */
    if (self->default_model_programmatic)
    {
        return self->default_model;
    }

    /* 2. Environment variable overrides config file */
    env_val = config_env(self, AI_GLIB_DEFAULT_MODEL_ENV);
    if (env_val != NULL && env_val[0] != '\0')
    {
        return env_val;
    }

    /* 3. Config file value (may be NULL) */
    return self->default_model;
}

/**
 * ai_config_set_default_model:
 * @self: an #AiConfig
 * @model: (nullable): the model name to use as default
 *
 * Sets the default model name programmatically. This takes the
 * highest priority, overriding both environment variables and
 * config file values.
 */
void
ai_config_set_default_model(
    AiConfig    *self,
    const gchar *model
){
    g_return_if_fail(AI_IS_CONFIG(self));

    g_clear_pointer(&self->default_model, g_free);
    self->default_model = g_strdup(model);
    self->default_model_programmatic = TRUE;
}

/**
 * ai_config_get_app_provider:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.default_provider, never library or environment defaults.
 *
 * Returns: the app provider, or %AI_PROVIDER_CLAUDE when absent;
 *   %AI_PROVIDER_ACP for an #AiAcpPreset, which
 *   ai_config_dup_app_provider_name() names
 */
AiProviderType
ai_config_get_app_provider(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), AI_PROVIDER_CLAUDE);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, AI_PROVIDER_CLAUDE);
	return self->app_providers[index] != NULL
		? config_parse_provider(self->app_providers[index]) : AI_PROVIDER_CLAUDE;
}

/**
 * ai_config_dup_app_provider_name:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * ai_config_get_app_provider() as a name, which can be that of an
 * #AiAcpPreset.
 *
 * Returns: (transfer full): the canonical name; `claude` when absent
 *
 * Since: 0.32.0
 */
gchar *
ai_config_dup_app_provider_name(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, NULL);
	return g_strdup(self->app_providers[index] != NULL ? self->app_providers[index] : "claude");
}

/**
 * ai_config_get_app_model:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.default_model, never library or environment defaults.
 *
 * Returns: (transfer none) (nullable): the saved app model, or %NULL for native defaults
 */
const gchar *
ai_config_get_app_model(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, NULL);
	return self->app_models[index];
}

/**
 * ai_config_get_app_dashboard:
 * @self: an #AiConfig
 * @app: application name: `ai`, `ai-tui`, `ai-gui` or `ai-call`
 *
 * Reads only apps.@app.open-dashboard-on-load.
 *
 * Returns: whether @app should open on its dashboard, %FALSE when absent
 */
gboolean
ai_config_get_app_dashboard(AiConfig *self, const gchar *app)
{
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	index = config_app_index(app);
	g_return_val_if_fail(index >= 0, FALSE);
	return g_strcmp0(g_hash_table_lookup(self->values[1 + index], "open-dashboard-on-load"), "true") == 0;
}

/* ── Saving ──────────────────────────────────────────────────────── */

/* A configuration is a page or two; a file past this is something else. */
#define CONFIG_MAX_BYTES (4 * 1024 * 1024)

/* One key to write: a value, or a list when that is NULL. */
typedef struct
{
	const ConfigSetting *setting;
	const gchar         *value;
	const gchar *const  *items;
} ConfigChange;

static gboolean
config_io_error(GError **error, const gchar *what, const gchar *path)
{
	gint saved_errno = errno;

	g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(saved_errno),
	            "Cannot %s %s: %s", what, path, g_strerror(saved_errno));
	return FALSE;
}

/*
 * The file that is really written.  A config.yaml that is a link, as one
 * kept with GNU Stow is, stays a link: what it leads to is changed.
 */
static gchar *
config_follow_links(const gchar *path, GError **error)
{
	gchar *current = g_strdup(path);
	guint i;

	for (i = 0; i < 40; i++)
	{
		g_autofree gchar *target = g_file_read_link(current, NULL);
		g_autofree gchar *directory = NULL;

		/* Not a link, or nothing there yet: reading it says which. */
		if (target == NULL)
			return current;
		directory = g_path_get_dirname(current);
		g_free(current);
		current = g_path_is_absolute(target) ? g_strdup(target)
			: g_build_filename(directory, target, NULL);
	}
	g_free(current);
	errno = ELOOP;
	config_io_error(error, "follow", path);
	return NULL;
}

/* The file's text; "" with *@missing when there is no file. */
static gchar *
config_read_user(const gchar *path, gboolean *missing, GError **error)
{
	g_autoptr(GString) text = g_string_new(NULL);
	gchar buffer[4096];
	struct stat st;
	gssize got = 0;
	gint fd;

	*missing = FALSE;
	/* a fifo of that name must not hold us up */
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0 && errno == ENOENT)
	{
		*missing = TRUE;
		return g_strdup("");
	}
	if (fd < 0)
	{
		config_io_error(error, "read", path);
		return NULL;
	}
	if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode))
	{
		close(fd);
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "%s is not a regular file", path);
		return NULL;
	}
	while (text->len <= CONFIG_MAX_BYTES && (got = read(fd, buffer, sizeof buffer)) != 0)
	{
		if (got < 0 && errno == EINTR)
			continue;
		if (got < 0)
			break;
		g_string_append_len(text, buffer, got);
	}
	if (got < 0)
		config_io_error(error, "read", path);
	close(fd);
	if (got < 0)
		return NULL;
	if (text->len > CONFIG_MAX_BYTES)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "%s is too large for a configuration", path);
		return NULL;
	}
	/* This also finds a NUL, and UTF-16, which libyaml would read. */
	if (!g_utf8_validate_len(text->str, text->len, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "%s is not UTF-8 text", path);
		return NULL;
	}
	return g_string_free((GString *)g_steal_pointer(&text), FALSE);
}

/* @text in place of the file, all of it or nothing, and private whatever the
 * old one was: g_file_set_contents_full() keeps an old mode. */
static gboolean
config_replace(const gchar *path, const gchar *text, GError **error)
{
	g_autofree gchar *temporary = g_strconcat(path, ".XXXXXX", NULL);
	gsize length = strlen(text);
	gsize done = 0;
	gint fd = g_mkstemp_full(temporary, O_WRONLY | O_CLOEXEC, 0600);

	if (fd < 0)
		return config_io_error(error, "write beside", path);
	while (done < length)
	{
		gssize wrote = write(fd, text + done, length - done);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote < 0)
			goto failed;
		done += (gsize)wrote;
	}
	if (fsync(fd) != 0)
		goto failed;
	if (close(fd) != 0)
	{
		fd = -1;
		goto failed;
	}
	fd = -1;
	if (g_rename(temporary, path) == 0)
		return TRUE;
failed:
	config_io_error(error, "write", path);
	if (fd >= 0)
		close(fd);
	g_unlink(temporary);
	return FALSE;
}

/* @text with @changes in the scope of @app; the same text when it says all of
 * that already. */
static gchar *
config_edit_text(const gchar *text, const gchar *app, const ConfigChange *changes, guint n, GError **error)
{
	static const gchar *const none[] = { NULL };
	g_autoptr(yaml_document_t) document = config_yaml_parse(text, strlen(text), error);
	g_autofree gchar *edited = NULL;
	guint i;

	if (document == NULL)
		return NULL;
	g_clear_pointer(&document, config_yaml_free);
	edited = g_strdup(text);
	for (i = 0; i < n; i++)
	{
		const ConfigSetting *setting = changes[i].setting;
		g_autofree gchar *full = app != NULL ? g_strdup_printf("apps.%s.%s", app, setting->name)
			: g_strdup(setting->name);
		g_auto(GStrv) path = g_strsplit(full, ".", -1);
		AiYamlValue value = { NULL, FALSE, NULL };
		gchar *next;

		value.scalar = changes[i].value;
		value.list = changes[i].items;
		/* A list that is off has no items, and nobody is a word. */
		if (value.scalar != NULL && setting->kind >= CONFIG_FIRST_LIST)
		{
			value.scalar = NULL;
			value.list = none;
		}
		else if (setting->kind == CONFIG_PROVIDER && value.scalar[0] == '\0')
			value.scalar = "none";
		value.literal = setting->kind == CONFIG_BOOLEAN || setting->kind == CONFIG_NUMBER ||
		                setting->kind == CONFIG_SHARE ||
		                setting->kind == CONFIG_WORD || setting->kind == CONFIG_WORDS;
		next = ai_yaml_edit_set(edited, (const gchar *const *)path, &value, error);
		if (next == NULL)
			return NULL;
		g_free(edited);
		edited = next;
	}
	/* What is written is what the next start reads. */
	document = config_yaml_parse(edited, strlen(edited), error);
	return document != NULL ? (gchar *)g_steal_pointer(&edited) : NULL;
}

/* The edit of the user's file, under a lock on its directory so that two
 * programs saving at once both get their key in. */
static gboolean
config_write_user(const gchar *app, const ConfigChange *changes, guint n, GError **error)
{
	g_autofree gchar *directory = g_build_filename(g_get_user_config_dir(), "ai-glib", NULL);
	g_autofree gchar *path = g_build_filename(directory, AI_CONFIG_FILENAME, NULL);
	g_autofree gchar *target = NULL;
	g_autofree gchar *home = NULL;
	g_autofree gchar *before = NULL;
	g_autofree gchar *after = NULL;
	gboolean missing = FALSE;
	gboolean good = FALSE;
	gint lock;

	if (g_mkdir_with_parents(directory, 0700) != 0)
		return config_io_error(error, "create config directory", directory);
	target = config_follow_links(path, error);
	if (target == NULL)
		return FALSE;
	home = g_path_get_dirname(target);
	/* Without a lock, on a file system that has none, this is as it was. */
	lock = open(home, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (lock >= 0)
		while (flock(lock, LOCK_EX) != 0 && errno == EINTR)
			;
	before = config_read_user(target, &missing, error);
	if (before != NULL)
		after = config_edit_text(before, app, changes, n, error);
	if (after != NULL)
		good = (!missing && g_str_equal(before, after)) || config_replace(target, after, error);
	if (lock >= 0)
		close(lock);
	return good;
}

/* Checks @changes, writes them together, and then has @self agree. */
static gboolean
config_save(AiConfig *self, const gchar *app, const ConfigChange *changes, guint n, GError **error)
{
	guint scope = (guint)(1 + config_app_index(app));
	guint i;

	if (app != NULL && scope == 0)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "Unknown app '%s'", app);
		return FALSE;
	}
	for (i = 0; i < n; i++)
	{
		const ConfigSetting *setting = changes[i].setting;
		g_autofree gchar *why = NULL;
		g_autoptr(AiAcpPreset) preset = NULL;

		if (app != NULL && !setting->per_app)
			config_say(&why, "%s is one setting for every application", setting->name);
		else if (changes[i].value != NULL)
			config_check_value(setting, changes[i].value, &why);
		else
			config_check_list(setting, changes[i].items, &why);
		if (why == NULL && setting->kind == CONFIG_PROVIDER)
			preset = ai_acp_presets_lookup(changes[i].value);
		/* One that was registered is known to this process only: the next
		 * start would refuse the whole file over its name. */
		if (preset != NULL && config_parse_provider(changes[i].value) == AI_PROVIDER_ACP &&
		    ai_acp_preset_get_source(preset) != AI_ACP_PRESET_SOURCE_BUILTIN)
			config_say(&why, "%s: '%s' is not one of the agents ai-glib ships with", setting->name,
			           changes[i].value);
		if (why != NULL)
		{
			g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, why);
			return FALSE;
		}
	}
	if (!config_write_user(app, changes, n, error))
		return FALSE;
	for (i = 0; i < n; i++)
	{
		if (changes[i].value == NULL)
			config_put_list(self, scope, changes[i].setting->name, (gchar **)changes[i].items);
		else
			config_apply_value(self, scope, changes[i].setting, changes[i].value);
		/* What was just chosen wins over an older AI_GLIB_DEFAULT_*. */
		if (scope == 0 && g_str_equal(changes[i].setting->name, "default_provider"))
			self->default_provider_programmatic = TRUE;
		if (scope == 0 && g_str_equal(changes[i].setting->name, "default_model"))
			self->default_model_programmatic = TRUE;
	}
	return TRUE;
}

/**
 * ai_config_save_settings:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the library's defaults and what every application shares
 * @settings: (array zero-terminated=1): each `NAME=VALUE`, with the keys down
 *   to it in the name: `ui.permission-mode=plan`
 * @error: (out) (optional): return location for a #GError
 *
 * Writes these keys, all or none, to `$XDG_CONFIG_HOME/ai-glib/config.yaml`.
 * docs/configuration.org has every name. With @app they go under
 * `apps.@app`; an empty value is how a text is unset.
 *
 * Nothing else in the file changes: comments, blank lines, order, quotes and
 * keys this version does not know stay as they were typed, and a file that
 * says all of it already is not written at all. A link is followed, so a
 * file kept elsewhere stays there. The file is replaced atomically with mode
 * 0600; a missing directory is created with mode 0700.
 *
 * A file that is malformed, or is written so that a key cannot be changed
 * alone (an anchor that is repeated elsewhere), is left as it is and @error
 * says what is in the way. It blocks on the disk: call it off the main loop,
 * or where that does not matter.
 *
 * Returns: %TRUE when they were written; @self then has the new values, and
 *   otherwise it is unchanged
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_settings(
	AiConfig             *self,
	const gchar          *app,
	const gchar * const  *settings,
	GError              **error
){
	g_autoptr(GArray) changes = NULL;
	g_autoptr(GPtrArray) names = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(settings != NULL, FALSE);

	changes = g_array_new(FALSE, TRUE, sizeof(ConfigChange));
	names = g_ptr_array_new_with_free_func(g_free);
	for (i = 0; settings[i] != NULL; i++)
	{
		const gchar *equals = strchr(settings[i], '=');
		ConfigChange change = { NULL, NULL, NULL };
		gchar *name = equals != NULL ? g_strndup(settings[i], (gsize)(equals - settings[i]))
			: g_strdup(settings[i]);

		g_ptr_array_add(names, name);
		change.setting = config_setting_find(name);
		if (change.setting == NULL || equals == NULL)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
			            change.setting == NULL ? "'%s' is not a setting" : "%s: no value", name);
			return FALSE;
		}
		change.value = equals + 1;
		g_array_append_val(changes, change);
	}
	return config_save(self, app, (const ConfigChange *)(gpointer)changes->data, changes->len, error);
}

/**
 * ai_config_save_setting_list:
 * @self: an #AiConfig
 * @app: (nullable): as for ai_config_save_settings()
 * @name: a setting that is a list: `ui.bindings`, `notifications.command` or
 *   `worktrees.cleanup`
 * @items: (nullable) (array zero-terminated=1): all of its items; %NULL for
 *   none
 * @error: (out) (optional): return location for a #GError
 *
 * ai_config_save_settings() for a list. Where the file has one item to a
 * line, the lines of those that stay are not touched.
 *
 * Returns: %TRUE when it was written
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_setting_list(
	AiConfig             *self,
	const gchar          *app,
	const gchar          *name,
	const gchar * const  *items,
	GError              **error
){
	static const gchar *const none[] = { NULL };
	ConfigChange change = { NULL, NULL, NULL };

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	change.setting = config_setting_find(name);
	change.items = items != NULL ? items : none;
	if (change.setting == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "'%s' is not a setting", name);
		return FALSE;
	}
	return config_save(self, app, &change, 1, error);
}

/**
 * ai_config_save_defaults:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for library defaults
 * @provider: the provider to save
 * @model: (nullable): model name, or %NULL for the provider's native default
 * @error: (out) (optional): return location for a #GError
 *
 * Updates only default_provider and default_model in
 * `$XDG_CONFIG_HOME/ai-glib/config.yaml` (using GLib's user config directory),
 * as ai_config_save_settings() does. With @app, only the apps.@app mapping is
 * updated; %NULL updates the top-level library keys. These scopes never
 * inherit from one another. A %NULL model is stored as an empty string to
 * mask lower-priority file models. Library saves set programmatic overrides;
 * app saves leave library values untouched. On failure, @self is unchanged.
 *
 * ai_config_save_default_provider() takes a name, which an #AiAcpPreset needs.
 *
 * Returns: %TRUE on success, %FALSE on validation or I/O failure
 */
gboolean
ai_config_save_defaults(
	AiConfig       *self,
	const gchar    *app,
	AiProviderType  provider,
	const gchar    *model,
	GError        **error
){
	const gchar *name = ai_provider_type_to_string(provider);

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);

	if (g_str_equal(name, "unknown"))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "Unknown provider type %d", (gint)provider);
		return FALSE;
	}
	return ai_config_save_default_provider(self, app, name, model, error);
}

/**
 * ai_config_save_default_provider:
 * @self: an #AiConfig
 * @app: (nullable): as for ai_config_save_defaults()
 * @provider: a provider's name, or that of an #AiAcpPreset ai-glib ships with
 * @model: (nullable): model name, or %NULL for the provider's native default
 * @error: (out) (optional): return location for a #GError
 *
 * ai_config_save_defaults() by name. A preset that a program registered is
 * refused: the next start would not know it.
 *
 * Returns: %TRUE on success, %FALSE on validation or I/O failure
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_default_provider(
	AiConfig     *self,
	const gchar  *app,
	const gchar  *provider,
	const gchar  *model,
	GError      **error
){
	g_autofree gchar *canonical = NULL;
	ConfigChange changes[2];

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(provider != NULL, FALSE);

	canonical = config_canonical_provider(provider);
	memset(changes, 0, sizeof changes);
	changes[0].setting = config_setting_find("default_provider");
	changes[0].value = canonical != NULL ? canonical : provider;
	changes[1].setting = config_setting_find("default_model");
	changes[1].value = model != NULL ? model : "";
	return config_save(self, app, changes, G_N_ELEMENTS(changes), error);
}

/**
 * ai_config_save_update_check:
 * @self: an #AiConfig
 * @enabled: whether ai-tui and ai-gui should check for updates in the background
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `updates.check`, as ai_config_save_settings() does.
 * Background checks stay off until this is true.
 *
 * Returns: %TRUE on success, %FALSE on validation or I/O failure
 */
gboolean
ai_config_save_update_check(
	AiConfig  *self,
	gboolean   enabled,
	GError   **error
){
	const gchar *settings[2] = { NULL, NULL };

	settings[0] = enabled ? "updates.check=true" : "updates.check=false";
	return ai_config_save_settings(self, NULL, settings, error);
}

/**
 * ai_config_save_keymap:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   every application
 * @keymap: `none`, `doom`, `emacs` or `vim`
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `ui.keymap` (or `apps.@app.ui.keymap`), as
 * ai_config_save_settings() does.
 *
 * Returns: %TRUE on success; @self then has the new value
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_keymap(
	AiConfig     *self,
	const gchar  *app,
	const gchar  *keymap,
	GError      **error
){
	ConfigChange change = { NULL, NULL, NULL };

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(keymap != NULL, FALSE);

	change.setting = config_setting_find("ui.keymap");
	change.value = keymap;
	return config_save(self, app, &change, 1, error);
}

/**
 * ai_config_save_bindings:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   every application
 * @bindings: (nullable) (array zero-terminated=1): the entries of that
 *   section, all of them: "C-c t = next-theme"
 * @error: (out) (optional): return location for a #GError
 *
 * Writes only `ui.bindings` (or `apps.@app.ui.bindings`), as
 * ai_config_save_setting_list() does. An entry that is not a binding is
 * refused and nothing is written.
 *
 * Returns: %TRUE on success; @self then has the new entries
 *
 * Since: 0.32.0
 */
gboolean
ai_config_save_bindings(
	AiConfig             *self,
	const gchar          *app,
	const gchar * const  *bindings,
	GError              **error
){
	return ai_config_save_setting_list(self, app, "ui.bindings", bindings, error);
}

/* ── Settings ────────────────────────────────────────────────────── */

/**
 * ai_config_set_setting:
 * @self: an #AiConfig
 * @app: (nullable): as for ai_config_save_settings()
 * @name: a setting's name, `ui.theme`
 * @value: the value; empty to unset a text
 * @error: (out) (optional): return location for a #GError
 *
 * Sets a value in memory, checked as it would be in a file, and writes
 * nothing: what a command-line option or a running program's menu does.
 *
 * Returns: %TRUE when @name takes @value
 *
 * Since: 0.32.0
 */
gboolean
ai_config_set_setting(
	AiConfig     *self,
	const gchar  *app,
	const gchar  *name,
	const gchar  *value,
	GError      **error
){
	const ConfigSetting *setting;
	g_autofree gchar *why = NULL;
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(name != NULL && value != NULL, FALSE);

	setting = config_setting_find(name);
	index = config_app_index(app);
	if (setting == NULL)
		config_say(&why, "'%s' is not a setting", name);
	else if (app != NULL && (index < 0 || !setting->per_app))
		config_say(&why, "%s is not a setting of '%s'", name, app);
	else
		config_check_value(setting, value, &why);
	if (why != NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, why);
		return FALSE;
	}
	config_apply_value(self, (guint)(index + 1), setting, value);
	if (index < 0 && g_str_equal(name, "default_provider"))
		self->default_provider_programmatic = TRUE;
	if (index < 0 && g_str_equal(name, "default_model"))
		self->default_model_programmatic = TRUE;
	return TRUE;
}

/**
 * ai_config_set_setting_list:
 * @self: an #AiConfig
 * @app: (nullable): as for ai_config_save_settings()
 * @name: a setting that is a list
 * @items: (nullable) (array zero-terminated=1): its items; %NULL for none
 * @error: (out) (optional): return location for a #GError
 *
 * ai_config_set_setting() for a list.
 *
 * Returns: %TRUE when @name takes @items
 *
 * Since: 0.32.0
 */
gboolean
ai_config_set_setting_list(
	AiConfig             *self,
	const gchar          *app,
	const gchar          *name,
	const gchar * const  *items,
	GError              **error
){
	const ConfigSetting *setting;
	g_autofree gchar *why = NULL;
	gint index;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);

	setting = config_setting_find(name);
	index = config_app_index(app);
	if (setting == NULL)
		config_say(&why, "'%s' is not a setting", name);
	else if (app != NULL && (index < 0 || !setting->per_app))
		config_say(&why, "%s is not a setting of '%s'", name, app);
	else if (setting->kind < CONFIG_FIRST_LIST)
		config_say(&why, "%s is one value, not a list", name);
	else if (items != NULL)
		config_check_list(setting, items, &why);
	if (why != NULL)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, why);
		return FALSE;
	}
	config_put_list(self, (guint)(index + 1), name, (gchar **)items);
	return TRUE;
}

/**
 * ai_config_get_keymap:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * The style of keys: `apps.@app.ui.keymap`, else `ui.keymap`. Unlike the
 * provider and the model, keys are one person's habit wherever they type,
 * so an application has the shared one unless it says otherwise.
 *
 * Returns: (transfer none): `none`, `doom`, `emacs` or `vim`; `none` when
 *   nothing says
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_keymap(AiConfig *self, const gchar *app)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), "none");
	return config_get_text(self, app, "ui.keymap");
}

/**
 * ai_config_dup_bindings:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the ones every application shares
 *
 * The user's own keys: `ui.bindings`, and after them `apps.@app.ui.bindings`,
 * so that an application's win (ai_keymap_set_user_bindings()).
 *
 * Returns: (transfer full) (array zero-terminated=1): the entries
 *
 * Since: 0.32.0
 */
gchar **
ai_config_dup_bindings(AiConfig *self, const gchar *app)
{
	GPtrArray *lines;
	gint index;
	gchar **own;
	gchar **shared;
	guint i;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	index = config_app_index(app);
	own = index >= 0 ? g_hash_table_lookup(self->lists[1 + index], "ui.bindings") : NULL;
	shared = g_hash_table_lookup(self->lists[0], "ui.bindings");
	lines = g_ptr_array_new();
	for (i = 0; shared != NULL && shared[i] != NULL; i++)
		g_ptr_array_add(lines, g_strdup(shared[i]));
	for (i = 0; own != NULL && own[i] != NULL; i++)
		g_ptr_array_add(lines, g_strdup(own[i]));
	g_ptr_array_add(lines, NULL);
	return (gchar **)g_ptr_array_free(lines, FALSE);
}

/**
 * ai_config_get_which_key_delay:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * `apps.@app.ui.which-key-delay`, else `ui.which-key-delay`.
 *
 * Returns: milliseconds (#AiMinibuffer:which-key-delay); 0 when nothing
 *   says
 *
 * Since: 0.32.0
 */
guint
ai_config_get_which_key_delay(AiConfig *self, const gchar *app)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), 0);
	return config_get_number(self, app, "ui.which-key-delay");
}

/**
 * ai_config_get_permission_mode:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * How much an agent may do without asking: `apps.@app.ui.permission-mode`,
 * else `ui.permission-mode`. The words are #AiPermissionMode's.
 *
 * Returns: (transfer none) (nullable): `supervised`, `accept-edits`, `auto`,
 *   `full-access` or `plan`; %NULL when nobody chose, and a provider's own
 *   settings decide
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_permission_mode(AiConfig *self, const gchar *app)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_get_text(self, app, "ui.permission-mode");
}

/**
 * ai_config_get_theme:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * The colours: `apps.@app.ui.theme`, else `ui.theme`. Only the form of the
 * name was checked: it may be a palette of this library, a theme file of the
 * person's, or neither, and then the frontend says so and uses its default.
 *
 * Returns: (transfer none) (nullable): the name, or %NULL when nobody chose
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_theme(AiConfig *self, const gchar *app)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_get_text(self, app, "ui.theme");
}

/**
 * ai_config_get_while_busy:
 * @self: an #AiConfig
 * @app: (nullable): `ai`, `ai-tui`, `ai-gui` or `ai-call`, or %NULL for
 *   the setting every application shares
 *
 * What sending does while a turn runs: `queue` sends it as the next turn,
 * `steer` puts it into the running one where the provider takes words
 * mid-turn, `interrupt` stops the turn and sends it. `apps.@app.ui.while-busy`,
 * else `ui.while-busy`, which every frontend reads.
 *
 * Returns: (transfer none): one of the three words, `queue` by default
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_while_busy(AiConfig *self, const gchar *app)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), "queue");
	return config_get_text(self, app, "ui.while-busy");
}

/**
 * ai_config_get_notify:
 * @self: an #AiConfig
 * @kind: what happened, as `notifications:` spells it: `needs-you`,
 *   `finished`, `failed`, `limit-reset` or `pull-request`
 *
 * Returns: whether a person wants to be told; %TRUE when nothing says, and
 *   %FALSE for a kind there is no setting for
 *
 * Since: 0.32.0
 */
gboolean
ai_config_get_notify(AiConfig *self, const gchar *kind)
{
	g_autofree gchar *name = NULL;
	const ConfigSetting *setting;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(kind != NULL, FALSE);
	name = g_strconcat("notifications.", kind, NULL);
	setting = config_setting_find(name);
	if (setting == NULL || setting->kind != CONFIG_BOOLEAN || g_str_equal(kind, "show-content"))
		return FALSE;
	return config_get_boolean(self, name);
}

/**
 * ai_config_get_notify_show_content:
 * @self: an #AiConfig
 *
 * `notifications.show-content`: whether a notification may show what was
 * said, where a lock screen or an onlooker can read it.
 *
 * Returns: %FALSE unless somebody said yes
 *
 * Since: 0.32.0
 */
gboolean
ai_config_get_notify_show_content(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	return config_get_boolean(self, "notifications.show-content");
}

/**
 * ai_config_dup_notify_command:
 * @self: an #AiConfig
 *
 * `notifications.command`: a program to run for each notification, as the
 * program and its arguments. It is never a line for a shell.
 *
 * Returns: (transfer full) (array zero-terminated=1): the words; empty when
 *   there is no such program
 *
 * Since: 0.32.0
 */
gchar **
ai_config_dup_notify_command(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_dup_list(self, "notifications.command");
}

/**
 * ai_config_list_machines:
 * @self: an #AiConfig
 *
 * `agents.machines`: the other machines an agent may work on, in the order
 * of the file. They come from a person's configuration only, never from a
 * project: an address is where a prompt is sent.
 * ai_ssh_machines_add() gives them to a brigade.
 *
 * Returns: (transfer full) (array zero-terminated=1): their names
 *
 * Since: 0.32.0
 */
gchar **
ai_config_list_machines(AiConfig *self)
{
	g_auto(GStrv) items = NULL;
	gchar **names;
	guint n;
	guint i;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	items = config_dup_list(self, "agents.machines");
	n = g_strv_length(items) / 4;
	names = g_new0(gchar *, n + 1);
	for (i = 0; i < n; i++)
		names[i] = g_strdup(items[4 * i]);
	return names;
}

/**
 * ai_config_get_machine:
 * @self: an #AiConfig
 * @name: one of ai_config_list_machines()
 * @host: (out) (optional) (transfer full): where it is, as ssh takes it
 * @directory: (out) (optional) (transfer full) (nullable): where an agent
 *   works there when it is not told
 * @program: (out) (optional) (transfer full) (nullable): `ai` there, when it
 *   is not on the path
 *
 * Returns: %FALSE when there is no such machine
 *
 * Since: 0.32.0
 */
gboolean
ai_config_get_machine(
	AiConfig     *self,
	const gchar  *name,
	gchar       **host,
	gchar       **directory,
	gchar       **program
){
	g_auto(GStrv) items = NULL;
	gchar **outs[3];
	guint i;
	guint j;

	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	g_return_val_if_fail(name != NULL, FALSE);
	outs[0] = host;
	outs[1] = directory;
	outs[2] = program;
	for (j = 0; j < 3; j++)
		if (outs[j] != NULL)
			*outs[j] = NULL;
	items = config_dup_list(self, "agents.machines");
	for (i = 0; items[i] != NULL; i += 4)
	{
		if (!g_str_equal(items[i], name))
			continue;
		for (j = 0; j < 3; j++)
			if (outs[j] != NULL && items[i + 1 + j][0] != '\0')
				*outs[j] = g_strdup(items[i + 1 + j]);
		return TRUE;
	}
	return FALSE;
}

/**
 * ai_config_get_text_generation_provider:
 * @self: an #AiConfig
 *
 * `text-generation.provider`: who writes titles, branch names and commit
 * messages.
 *
 * Returns: (transfer none) (nullable): a provider's or preset's name, or
 *   %NULL to ask nobody
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_text_generation_provider(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_get_text(self, NULL, "text-generation.provider");
}

/**
 * ai_config_get_text_generation_model:
 * @self: an #AiConfig
 *
 * Returns: (transfer none) (nullable): `text-generation.model`, or %NULL for
 *   the provider's own
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_text_generation_model(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_get_text(self, NULL, "text-generation.model");
}

/**
 * ai_config_dup_worktree_location:
 * @self: an #AiConfig
 *
 * `worktrees.location`: the directory new worktrees go in, with `~/` written
 * out.
 *
 * Returns: (transfer full) (nullable): an absolute path, or %NULL for the
 *   usual place beside the repository
 *
 * Since: 0.32.0
 */
gchar *
ai_config_dup_worktree_location(AiConfig *self)
{
	const gchar *text;

	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	text = config_get_text(self, NULL, "worktrees.location");
	if (text != NULL && g_str_has_prefix(text, "~/"))
		return g_build_filename(g_get_home_dir(), text + 2, NULL);
	return g_strdup(text);
}

/**
 * ai_config_get_worktree_branch_prefix:
 * @self: an #AiConfig
 *
 * Returns: (transfer none): `worktrees.branch-prefix`, how a new branch's
 *   name starts; `ai/` when nothing says
 *
 * Since: 0.32.0
 */
const gchar *
ai_config_get_worktree_branch_prefix(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), "ai/");
	return config_get_text(self, NULL, "worktrees.branch-prefix");
}

/**
 * ai_config_dup_worktree_cleanup:
 * @self: an #AiConfig
 *
 * `worktrees.cleanup`: which worktrees `ai worktree clean` removes when it is
 * not told: `merged`, `idle` and `settled`, #AiWorktreePolicy's flags.
 *
 * Returns: (transfer full) (array zero-terminated=1): the words; empty, which
 *   is off, unless somebody said otherwise
 *
 * Since: 0.32.0
 */
gchar **
ai_config_dup_worktree_cleanup(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), NULL);
	return config_dup_list(self, "worktrees.cleanup");
}

/**
 * ai_config_get_worktree_idle_days:
 * @self: an #AiConfig
 *
 * Returns: `worktrees.idle-days`, after how many days `idle` applies; 14
 *   when nothing says
 *
 * Since: 0.32.0
 */
guint
ai_config_get_worktree_idle_days(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), 14);
	return config_get_number(self, NULL, "worktrees.idle-days");
}

/**
 * ai_config_get_suggest_prompts:
 * @self: an #AiConfig
 *
 * `text-generation.suggest-prompts`: whether the model under
 * `text-generation:` is asked for a next prompt after every turn. Choosing a
 * model for titles does not switch this on: it is a request for each turn.
 *
 * Returns: %FALSE unless somebody said yes
 *
 * Since: 0.32.0
 */
gboolean
ai_config_get_suggest_prompts(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	return config_get_boolean(self, "text-generation.suggest-prompts");
}

/**
 * ai_config_get_compact_at:
 * @self: an #AiConfig
 *
 * `context.compact-at`, for #AiConversation:compact-at.
 * ai_conversation_apply_config() sets it.
 *
 * Returns: a share of the context window from 0 to 1; 0, which is never,
 *   unless somebody said otherwise
 *
 * Since: 0.32.0
 */
gdouble
ai_config_get_compact_at(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), 0.0);
	return g_ascii_strtod(config_get_text(self, NULL, "context.compact-at"), NULL);
}

/**
 * ai_config_get_compact_idle:
 * @self: an #AiConfig
 *
 * `context.compact-idle`, for #AiConversation:compact-idle.
 *
 * Returns: %FALSE unless somebody said yes
 *
 * Since: 0.32.0
 */
gboolean
ai_config_get_compact_idle(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), FALSE);
	return config_get_boolean(self, "context.compact-idle");
}

/**
 * ai_config_get_checkpoints_keep:
 * @self: an #AiConfig
 *
 * Returns: `checkpoints.keep`, how many checkpoints each session keeps; 0
 *   for all, 200 when nothing says
 *
 * Since: 0.32.0
 */
guint
ai_config_get_checkpoints_keep(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), 200);
	return config_get_number(self, NULL, "checkpoints.keep");
}

/**
 * ai_config_get_checkpoints_keep_days:
 * @self: an #AiConfig
 *
 * Returns: `checkpoints.keep-days`, after how many days a checkpoint goes; 0
 *   for never, 30 when nothing says
 *
 * Since: 0.32.0
 */
guint
ai_config_get_checkpoints_keep_days(AiConfig *self)
{
	g_return_val_if_fail(AI_IS_CONFIG(self), 30);
	return config_get_number(self, NULL, "checkpoints.keep-days");
}
