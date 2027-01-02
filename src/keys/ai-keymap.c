/*
 * ai-keymap.c - Key sequences, profiles, which-key
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib. Ported from lattice's lattice-keymap.c
 * (same author, same licence).
 *
 * Key sequences as Emacs has them ("C-x C-f", "SPC b b", "M-x"), in
 * profiles (`ui.keymap`). The keys themselves are in one table, a row per
 * action (ai-action-table.c); this file turns its columns into bindings.
 *
 * A frontend gives each key, by its canonical name (ai-key.c), to
 * ai_keymap_feed() with whether the user is typing. A key that starts or
 * continues a sequence is the keymap's (PENDING): the frontend shows the
 * keys so far and ai_keymap_dup_continuations() (the which-key list). A
 * completed sequence gives its action (ACTION). A key that continues
 * nothing ends the sequence (UNDEFINED, "C-x C-z is undefined"); C-g and
 * ESC cancel it (QUIT). Any other key is the frontend's (PASS). There is
 * no timeout, as in Emacs. AiActions does all of this for a frontend that
 * does not want to (ai_actions_handle_key()).
 *
 * While typing, a key without Ctrl, Alt or Super never starts a
 * sequence: it is text.
 *
 * Three layers, the later winning: the profile's own keys, the
 * frontend's (ai_keymap_bind()), the user's (`ui.bindings`). A binding
 * hides what it makes unreachable below it, in both directions: binding
 * "C-f" to something hides a lower "C-f x", and binding "C-f x" hides a
 * lower "C-f". Without that a user's "C-c x = stop" would be dead
 * whenever the profile has a "C-c x c".
 */

#include "config.h"

#include "keys/ai-keymap.h"
#include "keys/ai-key.h"
#include "keys/ai-action-table.h"
#include "keys/ai-action-table-private.h"
#include "core/ai-error.h"

#include <string.h>

struct _AiKeyHint
{
	gchar         *key;
	gchar         *action;       /* NULL for a prefix */
	gchar         *description;
	gboolean       is_prefix;
	AiKeymapState  state;
};

G_DEFINE_BOXED_TYPE(AiKeyHint, ai_key_hint, ai_key_hint_copy, ai_key_hint_free)

typedef struct
{
	AiKeymapState  state;
	gchar         *sequence;
	gchar         *action;    /* an action and maybe its argument; "" unbinds */
} Binding;

enum
{
	LAYER_USER,
	LAYER_FRONTEND,
	LAYER_PROFILE,
	N_LAYERS
};

struct _AiKeymap
{
	GObject           parent_instance;

	AiKeymapProfile   profile;
	AiKeymapFrontend  frontend;
	GPtrArray        *layers[N_LAYERS];   /* Binding*, the strongest first */
	GHashTable       *labels;             /* the profile's: prefix -> "+file" */
	GHashTable       *own_labels;         /* the frontend's, over them */
	gchar            *pending;            /* the half-typed sequence, or NULL */
	gboolean          picker_g;           /* a picker's g, waiting for its second */
};

/**
 * AiKeymap:
 *
 * Turns keys into actions: a profile, a frontend's own keys and the user's
 * bindings, in layers.
 */
G_DEFINE_FINAL_TYPE(AiKeymap, ai_keymap, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_PROFILE,
	PROP_FRONTEND,
	N_PROPS
};

static GParamSpec *properties[N_PROPS];

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

/* ── enums and the hint ──────────────────────────────────────────────── */

GType
ai_keymap_profile_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_KEYMAP_PROFILE_NONE, "AI_KEYMAP_PROFILE_NONE", "none" },
		{ AI_KEYMAP_PROFILE_DOOM, "AI_KEYMAP_PROFILE_DOOM", "doom" },
		{ AI_KEYMAP_PROFILE_EMACS, "AI_KEYMAP_PROFILE_EMACS", "emacs" },
		{ AI_KEYMAP_PROFILE_VIM, "AI_KEYMAP_PROFILE_VIM", "vim" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiKeymapProfile"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

GType
ai_keymap_frontend_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_KEYMAP_FRONTEND_DESKTOP, "AI_KEYMAP_FRONTEND_DESKTOP", "desktop" },
		{ AI_KEYMAP_FRONTEND_TERMINAL, "AI_KEYMAP_FRONTEND_TERMINAL", "terminal" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiKeymapFrontend"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

GType
ai_keymap_state_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_KEYMAP_STATE_GLOBAL, "AI_KEYMAP_STATE_GLOBAL", "global" },
		{ AI_KEYMAP_STATE_NORMAL, "AI_KEYMAP_STATE_NORMAL", "normal" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiKeymapState"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

GType
ai_key_result_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_KEY_RESULT_PASS, "AI_KEY_RESULT_PASS", "pass" },
		{ AI_KEY_RESULT_PENDING, "AI_KEY_RESULT_PENDING", "pending" },
		{ AI_KEY_RESULT_ACTION, "AI_KEY_RESULT_ACTION", "action" },
		{ AI_KEY_RESULT_UNDEFINED, "AI_KEY_RESULT_UNDEFINED", "undefined" },
		{ AI_KEY_RESULT_QUIT, "AI_KEY_RESULT_QUIT", "quit" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiKeyResult"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

GType
ai_picker_move_get_type(void)
{
	static gsize type_id = 0;
	static const GEnumValue values[] = {
		{ AI_PICKER_MOVE_PASS, "AI_PICKER_MOVE_PASS", "pass" },
		{ AI_PICKER_MOVE_PENDING, "AI_PICKER_MOVE_PENDING", "pending" },
		{ AI_PICKER_MOVE_LEFT, "AI_PICKER_MOVE_LEFT", "left" },
		{ AI_PICKER_MOVE_RIGHT, "AI_PICKER_MOVE_RIGHT", "right" },
		{ AI_PICKER_MOVE_UP, "AI_PICKER_MOVE_UP", "up" },
		{ AI_PICKER_MOVE_DOWN, "AI_PICKER_MOVE_DOWN", "down" },
		{ AI_PICKER_MOVE_HALF_PAGE_UP, "AI_PICKER_MOVE_HALF_PAGE_UP", "half-page-up" },
		{ AI_PICKER_MOVE_HALF_PAGE_DOWN, "AI_PICKER_MOVE_HALF_PAGE_DOWN", "half-page-down" },
		{ AI_PICKER_MOVE_PAGE_UP, "AI_PICKER_MOVE_PAGE_UP", "page-up" },
		{ AI_PICKER_MOVE_PAGE_DOWN, "AI_PICKER_MOVE_PAGE_DOWN", "page-down" },
		{ AI_PICKER_MOVE_FIRST, "AI_PICKER_MOVE_FIRST", "first" },
		{ AI_PICKER_MOVE_LAST, "AI_PICKER_MOVE_LAST", "last" },
		{ AI_PICKER_MOVE_CHOOSE, "AI_PICKER_MOVE_CHOOSE", "choose" },
		{ AI_PICKER_MOVE_SEARCH, "AI_PICKER_MOVE_SEARCH", "search" },
		{ AI_PICKER_MOVE_BROWSE, "AI_PICKER_MOVE_BROWSE", "browse" },
		{ AI_PICKER_MOVE_CLOSE, "AI_PICKER_MOVE_CLOSE", "close" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type_id))
	{
		GType type = g_enum_register_static(g_intern_static_string("AiPickerMove"), values);

		g_once_init_leave(&type_id, type);
	}
	return type_id;
}

/**
 * ai_key_hint_new:
 * @key: the key ("C-f", "RET")
 * @action: (nullable): the action it runs, or %NULL for a prefix or a key
 *   that is no action's
 * @description: (nullable): what to show for it ("Attach a file", "+file")
 * @is_prefix: whether it starts a longer sequence
 *
 * Returns: (transfer full): a hint
 *
 * Since: 0.33.0
 */
AiKeyHint *
ai_key_hint_new(
	const gchar *key,
	const gchar *action,
	const gchar *description,
	gboolean     is_prefix
){
	AiKeyHint *hint;

	g_return_val_if_fail(key != NULL, NULL);
	hint = g_new0(AiKeyHint, 1);
	hint->key = g_strdup(key);
	hint->action = g_strdup(action);
	hint->description = g_strdup(description);
	hint->is_prefix = is_prefix;
	return hint;
}

/**
 * ai_key_hint_copy:
 * @self: an #AiKeyHint
 *
 * Returns: (transfer full): a copy
 *
 * Since: 0.33.0
 */
AiKeyHint *
ai_key_hint_copy(const AiKeyHint *self)
{
	AiKeyHint *copy;

	g_return_val_if_fail(self != NULL, NULL);
	copy = ai_key_hint_new(self->key, self->action, self->description, self->is_prefix);
	copy->state = self->state;
	return copy;
}

/**
 * ai_key_hint_free:
 * @self: (nullable): an #AiKeyHint
 *
 * Since: 0.33.0
 */
void
ai_key_hint_free(AiKeyHint *self)
{
	if (self == NULL)
		return;
	g_free(self->key);
	g_free(self->action);
	g_free(self->description);
	g_free(self);
}

/**
 * ai_key_hint_get_key:
 * @self: an #AiKeyHint
 *
 * Returns: the key that may follow ("C-f"), or a binding's whole sequence
 *
 * Since: 0.33.0
 */
const gchar *
ai_key_hint_get_key(const AiKeyHint *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->key;
}

/**
 * ai_key_hint_get_action:
 * @self: an #AiKeyHint
 *
 * Returns: (nullable): the action it runs ("find-file"), with its
 *   argument when the binding has one, or %NULL for a prefix
 *
 * Since: 0.33.0
 */
const gchar *
ai_key_hint_get_action(const AiKeyHint *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->action;
}

/**
 * ai_key_hint_get_description:
 * @self: an #AiKeyHint
 *
 * Returns: (nullable): what the key does, in words ("Attach a file"), or
 *   a prefix's label ("+file")
 *
 * Since: 0.33.0
 */
const gchar *
ai_key_hint_get_description(const AiKeyHint *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->description;
}

/**
 * ai_key_hint_get_is_prefix:
 * @self: an #AiKeyHint
 *
 * Returns: whether the key starts a longer sequence
 *
 * Since: 0.33.0
 */
gboolean
ai_key_hint_get_is_prefix(const AiKeyHint *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->is_prefix;
}

/**
 * ai_key_hint_get_state:
 * @self: an #AiKeyHint
 *
 * Returns: for a binding, when its keys work
 *
 * Since: 0.33.0
 */
AiKeymapState
ai_key_hint_get_state(const AiKeyHint *self)
{
	g_return_val_if_fail(self != NULL, AI_KEYMAP_STATE_GLOBAL);
	return self->state;
}

/* ── bindings ────────────────────────────────────────────────────────── */

static void
binding_free(gpointer data)
{
	Binding *b = data;

	g_free(b->sequence);
	g_free(b->action);
	g_free(b);
}

/* Sets (or replaces) a binding in @layer. */
static void
put(
	GPtrArray     *layer,
	AiKeymapState  state,
	const gchar   *sequence,
	const gchar   *action
){
	Binding *b;
	guint i;

	for (i = 0; i < layer->len; i++)
	{
		b = g_ptr_array_index(layer, i);
		if (b->state == state && strcmp(b->sequence, sequence) == 0)
		{
			g_free(b->action);
			b->action = g_strdup(action);
			return;
		}
	}
	b = g_new0(Binding, 1);
	b->state = state;
	b->sequence = g_strdup(sequence);
	b->action = g_strdup(action);
	g_ptr_array_add(layer, b);
}

/* Binds every sequence of a table column, each after @prefix. */
static void
put_column(
	AiKeymap      *self,
	AiKeymapState  state,
	const gchar   *prefix,
	const gchar   *column,
	const gchar   *action
){
	g_auto(GStrv) list = NULL;
	guint i;

	if (column == NULL)
		return;
	list = g_strsplit(column, "|", -1);
	for (i = 0; list[i] != NULL; i++)
	{
		g_autofree gchar *sequence = prefix != NULL ? g_strconcat(prefix, " ", list[i], NULL)
		                                            : g_strdup(list[i]);

		if (self->frontend == AI_KEYMAP_FRONTEND_TERMINAL && !ai_key_sequence_is_terminal_safe(sequence))
			continue;
		put(self->layers[LAYER_PROFILE], state, sequence, action);
	}
}

static void
label(
	AiKeymap    *self,
	const gchar *prefix,
	const gchar *key,
	const gchar *text
){
	gchar *full = key != NULL ? g_strconcat(prefix, " ", key, NULL) : g_strdup(prefix);

	g_hash_table_replace(self->labels, full, g_strdup(text));
}

/* A leader: the table's leader column after @prefix, and its labels. */
static void
put_leader(
	AiKeymap      *self,
	AiKeymapState  state,
	const gchar   *prefix,
	const gchar   *text
){
	const AiActionRow *rows;
	const AiActionGroupLabel *labels;
	gsize n;
	gsize i;

	rows = ai_action_table_rows(&n);
	for (i = 0; i < n; i++)
		put_column(self, state, prefix, rows[i].leader, rows[i].name);
	label(self, prefix, NULL, text);
	labels = ai_action_table_leader_labels(&n);
	for (i = 0; i < n; i++)
		label(self, prefix, labels[i].key, labels[i].label);
}

/* Doom's SPC g for git: the "v" group again, for fingers that know it. */
static void
mirror_git(
	AiKeymap      *self,
	AiKeymapState  state,
	const gchar   *leader
){
	GPtrArray *layer = self->layers[LAYER_PROFILE];
	g_autofree gchar *from = g_strconcat(leader, " v ", NULL);
	guint n = layer->len;
	guint i;

	for (i = 0; i < n; i++)
	{
		const Binding *b = g_ptr_array_index(layer, i);
		g_autofree gchar *sequence = NULL;

		if (b->state != state || !g_str_has_prefix(b->sequence, from))
			continue;
		sequence = g_strconcat(leader, " g ", b->sequence + strlen(from), NULL);
		put(layer, state, sequence, b->action);
	}
	label(self, leader, "g", "+git");
}

/* The profile's own bindings and prefix labels, from the action table. */
static void
load_profile(AiKeymap *self)
{
	const AiActionRow *rows;
	gboolean chords;
	gsize n;
	gsize i;

	g_ptr_array_set_size(self->layers[LAYER_PROFILE], 0);
	g_hash_table_remove_all(self->labels);
	chords = self->profile == AI_KEYMAP_PROFILE_DOOM || self->profile == AI_KEYMAP_PROFILE_EMACS;
	rows = ai_action_table_rows(&n);
	for (i = 0; i < n; i++)
	{
		/* the chord first: where-is shows the first it finds */
		if (chords)
			put_column(self, AI_KEYMAP_STATE_GLOBAL, NULL, rows[i].chord, rows[i].name);
		if (self->profile == AI_KEYMAP_PROFILE_NONE)
			put_column(self, AI_KEYMAP_STATE_GLOBAL, NULL,
			           self->frontend == AI_KEYMAP_FRONTEND_TERMINAL ? rows[i].terminal : rows[i].desktop,
			           rows[i].name);
		put_column(self, AI_KEYMAP_STATE_GLOBAL, NULL, rows[i].anywhere, rows[i].name);
		if (ai_keymap_profile_is_modal(self->profile))
			put_column(self, AI_KEYMAP_STATE_NORMAL, NULL, rows[i].normal, rows[i].name);
	}
	label(self, "C-x", NULL, "+ctl-x");
	label(self, "C-h", NULL, "+help");
	label(self, "Z", NULL, "+quit");
	label(self, "z", NULL, "+fold");
	if (chords)
		put_leader(self, AI_KEYMAP_STATE_GLOBAL, "C-c", "+leader");
	if (self->profile == AI_KEYMAP_PROFILE_DOOM)
	{
		put_leader(self, AI_KEYMAP_STATE_NORMAL, "SPC", "+leader");
		mirror_git(self, AI_KEYMAP_STATE_NORMAL, "SPC");
		put_leader(self, AI_KEYMAP_STATE_GLOBAL, "M-SPC", "+leader");
		mirror_git(self, AI_KEYMAP_STATE_GLOBAL, "M-SPC");
	}
	if (self->profile == AI_KEYMAP_PROFILE_VIM)
		put_leader(self, AI_KEYMAP_STATE_NORMAL, "g", "+leader");
}

/* Whether @a is @b, or begins it at a key's end. */
static gboolean
begins(
	const gchar *a,
	const gchar *b
){
	gsize len = strlen(a);

	return strncmp(a, b, len) == 0 && (b[len] == '\0' || b[len] == ' ');
}

/* What a walk over the bindings is for. */
typedef enum
{
	WALK_TYPING,   /* keys typed in the composer: global bindings only */
	WALK_NORMAL,   /* keys typed out of it: both states */
	WALK_ALL       /* a list: each state for itself */
} Walk;

/*
 * Whether @b, in a layer below @o, can never run because of @o. An
 * unbinding hides what it names and everything under it; a binding hides
 * that, and every shorter one it would make wait for a next key.
 */
static gboolean
hides(
	const Binding *o,
	const Binding *b,
	Walk           walk
){
	if (o->state == AI_KEYMAP_STATE_NORMAL && b->state == AI_KEYMAP_STATE_GLOBAL && walk != WALK_NORMAL)
		return FALSE;
	if (begins(o->sequence, b->sequence))
		return TRUE;
	return *o->action != '\0' && begins(b->sequence, o->sequence);
}

/* Calls @func for every binding in force, the strongest layer first. */
static void
foreach_binding(
	AiKeymap  *self,
	Walk       walk,
	void     (*func)(const Binding *b, gpointer data),
	gpointer   data
){
	guint l;
	guint i;
	guint above;
	guint j;

	for (l = 0; l < N_LAYERS; l++)
	{
		for (i = 0; i < self->layers[l]->len; i++)
		{
			const Binding *b = g_ptr_array_index(self->layers[l], i);
			gboolean hidden = *b->action == '\0' ||
			                  (walk == WALK_TYPING && b->state != AI_KEYMAP_STATE_GLOBAL);

			for (above = 0; above < l && !hidden; above++)
			{
				for (j = 0; j < self->layers[above]->len && !hidden; j++)
					hidden = hides(g_ptr_array_index(self->layers[above], j), b, walk);
			}
			if (!hidden)
				func(b, data);
		}
	}
}

/* ── object ──────────────────────────────────────────────────────────── */

static void
ai_keymap_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiKeymap *self = AI_KEYMAP(object);

	switch (prop_id)
	{
		case PROP_PROFILE:
			g_value_set_enum(value, self->profile);
			break;
		case PROP_FRONTEND:
			g_value_set_enum(value, self->frontend);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_keymap_set_property(
	GObject      *object,
	guint         prop_id,
	const GValue *value,
	GParamSpec   *pspec
){
	AiKeymap *self = AI_KEYMAP(object);

	switch (prop_id)
	{
		case PROP_PROFILE:
			ai_keymap_set_profile(self, g_value_get_enum(value));
			break;
		case PROP_FRONTEND:
			self->frontend = g_value_get_enum(value);
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

/* The profile is loaded once both construct properties are in. */
static void
ai_keymap_constructed(GObject *object)
{
	G_OBJECT_CLASS(ai_keymap_parent_class)->constructed(object);
	load_profile(AI_KEYMAP(object));
}

static void
ai_keymap_finalize(GObject *object)
{
	AiKeymap *self = AI_KEYMAP(object);
	guint l;

	for (l = 0; l < N_LAYERS; l++)
		g_ptr_array_unref(self->layers[l]);
	g_hash_table_unref(self->labels);
	g_hash_table_unref(self->own_labels);
	g_free(self->pending);
	G_OBJECT_CLASS(ai_keymap_parent_class)->finalize(object);
}

static void
ai_keymap_class_init(AiKeymapClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->constructed = ai_keymap_constructed;
	object_class->finalize = ai_keymap_finalize;
	object_class->get_property = ai_keymap_get_property;
	object_class->set_property = ai_keymap_set_property;

	/**
	 * AiKeymap:profile:
	 *
	 * The style of keys. Setting it swaps the profile's own bindings; the
	 * frontend's and the user's stay.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_PROFILE] = g_param_spec_enum(
		"profile", "Profile", "The style of keys",
		AI_TYPE_KEYMAP_PROFILE, AI_KEYMAP_PROFILE_NONE,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT | G_PARAM_STATIC_STRINGS | G_PARAM_EXPLICIT_NOTIFY);

	/**
	 * AiKeymap:frontend:
	 *
	 * Where the keys are typed: a terminal cannot send all of them.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_FRONTEND] = g_param_spec_enum(
		"frontend", "Frontend", "Where the keys are typed",
		AI_TYPE_KEYMAP_FRONTEND, AI_KEYMAP_FRONTEND_DESKTOP,
		G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiKeymap::changed:
	 * @self: the keymap
	 *
	 * A binding, or the profile, changed: menus that show keys beside
	 * their entries read them again.
	 *
	 * Since: 0.33.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST,
	                                       0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_keymap_init(AiKeymap *self)
{
	guint l;

	for (l = 0; l < N_LAYERS; l++)
		self->layers[l] = g_ptr_array_new_with_free_func(binding_free);
	self->labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
	self->own_labels = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
}

/**
 * ai_keymap_new:
 * @profile: the style of keys
 * @frontend: where they are typed
 *
 * Returns: (transfer full): a keymap with @profile's bindings
 *
 * Since: 0.33.0
 */
AiKeymap *
ai_keymap_new(
	AiKeymapProfile  profile,
	AiKeymapFrontend frontend
){
	return g_object_new(AI_TYPE_KEYMAP, "profile", profile, "frontend", frontend, NULL);
}

/**
 * ai_keymap_new_from_config:
 * @config: (nullable): the configuration; %NULL: profile none, no
 *   bindings of the user's
 * @app: (nullable): `ai-tui` or `ai-gui`, for its own settings over the
 *   shared ones, or %NULL for those alone
 * @frontend: where the keys are typed
 *
 * The keymap `ui.keymap` and `ui.bindings` describe. A binding that is
 * not one is skipped with a message in the log; the configuration was
 * checked when it was read, so there is one only when a program put it
 * there.
 *
 * Returns: (transfer full): a keymap
 *
 * Since: 0.33.0
 */
AiKeymap *
ai_keymap_new_from_config(
	AiConfig         *config,
	const gchar      *app,
	AiKeymapFrontend  frontend
){
	AiKeymap *self;
	g_auto(GStrv) lines = NULL;
	GList *problems;
	GList *l;

	if (config == NULL)
		return ai_keymap_new(AI_KEYMAP_PROFILE_NONE, frontend);
	self = ai_keymap_new(ai_keymap_profile_from_string(ai_config_get_keymap(config, app)), frontend);
	lines = ai_config_dup_bindings(config, app);
	problems = ai_keymap_set_user_bindings(self, (const gchar * const *)lines);
	for (l = problems; l != NULL; l = l->next)
		g_message("ui.bindings: %s", (const gchar *)l->data);
	g_list_free_full(problems, g_free);
	return self;
}

/**
 * ai_keymap_profile_from_string:
 * @value: (nullable): "none", "doom", "emacs" or "vim" (`ui.keymap`)
 *
 * Returns: the profile; none (the default) for anything else
 *
 * Since: 0.33.0
 */
AiKeymapProfile
ai_keymap_profile_from_string(const gchar *value)
{
	if (g_strcmp0(value, "doom") == 0)
		return AI_KEYMAP_PROFILE_DOOM;
	if (g_strcmp0(value, "emacs") == 0)
		return AI_KEYMAP_PROFILE_EMACS;
	if (g_strcmp0(value, "vim") == 0)
		return AI_KEYMAP_PROFILE_VIM;
	return AI_KEYMAP_PROFILE_NONE;
}

/**
 * ai_keymap_profile_to_string:
 * @profile: an #AiKeymapProfile
 *
 * Returns: its name, as `ui.keymap` spells it
 *
 * Since: 0.33.0
 */
const gchar *
ai_keymap_profile_to_string(AiKeymapProfile profile)
{
	switch (profile)
	{
		case AI_KEYMAP_PROFILE_DOOM:
			return "doom";
		case AI_KEYMAP_PROFILE_EMACS:
			return "emacs";
		case AI_KEYMAP_PROFILE_VIM:
			return "vim";
		case AI_KEYMAP_PROFILE_NONE:
		default:
			return "none";
	}
}

/**
 * ai_keymap_profile_is_modal:
 * @profile: an #AiKeymapProfile
 *
 * Whether the profile has a normal state out of the composer, where
 * letters are actions (j, k, SPC ...). Frontends ask this rather than
 * naming profiles.
 *
 * Returns: %TRUE for doom and vim
 *
 * Since: 0.33.0
 */
gboolean
ai_keymap_profile_is_modal(AiKeymapProfile profile)
{
	return profile == AI_KEYMAP_PROFILE_DOOM || profile == AI_KEYMAP_PROFILE_VIM;
}

/**
 * ai_keymap_is_modal:
 * @self: an #AiKeymap
 *
 * Returns: whether its profile is modal (ai_keymap_profile_is_modal())
 *
 * Since: 0.33.0
 */
gboolean
ai_keymap_is_modal(AiKeymap *self)
{
	g_return_val_if_fail(AI_IS_KEYMAP(self), FALSE);
	return ai_keymap_profile_is_modal(self->profile);
}

/**
 * ai_keymap_get_profile:
 * @self: an #AiKeymap
 *
 * Returns: the profile in use
 *
 * Since: 0.33.0
 */
AiKeymapProfile
ai_keymap_get_profile(AiKeymap *self)
{
	g_return_val_if_fail(AI_IS_KEYMAP(self), AI_KEYMAP_PROFILE_NONE);
	return self->profile;
}

/**
 * ai_keymap_set_profile:
 * @self: an #AiKeymap
 * @profile: the style of keys
 *
 * Swaps the profile's own bindings; the frontend's and the user's stay.
 *
 * Since: 0.33.0
 */
void
ai_keymap_set_profile(
	AiKeymap        *self,
	AiKeymapProfile  profile
){
	g_return_if_fail(AI_IS_KEYMAP(self));
	if (self->profile == profile)
		return;
	self->profile = profile;
	ai_keymap_reset(self);
	load_profile(self);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_PROFILE]);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

/**
 * ai_keymap_get_frontend:
 * @self: an #AiKeymap
 *
 * Returns: where its keys are typed
 *
 * Since: 0.33.0
 */
AiKeymapFrontend
ai_keymap_get_frontend(AiKeymap *self)
{
	g_return_val_if_fail(AI_IS_KEYMAP(self), AI_KEYMAP_FRONTEND_DESKTOP);
	return self->frontend;
}

/* Checks an action and its argument ("themes dracula"); "" is fine. */
static gboolean
check_action(
	const gchar  *action,
	GError      **error
){
	g_autofree gchar *name = NULL;
	const gchar *space;
	const gchar *p;

	if (action == NULL || *action == '\0')
		return TRUE;
	space = strchr(action, ' ');
	name = space != NULL ? g_strndup(action, (gsize)(space - action)) : g_strdup(action);
	if (!ai_action_name_is_valid(name) || !g_utf8_validate(action, -1, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "not an action's name: %s", name);
		return FALSE;
	}
	for (p = action; *p != '\0'; p = g_utf8_next_char(p))
	{
		if (g_unichar_iscntrl(g_utf8_get_char(p)))
		{
			g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
			            "a control character in the argument of %s", name);
			return FALSE;
		}
	}
	return TRUE;
}

static gboolean
bind_in(
	AiKeymap       *self,
	guint           layer,
	AiKeymapState   state,
	const gchar    *sequence,
	const gchar    *action,
	GError        **error
){
	g_autofree gchar *normal = ai_key_sequence_normalize(sequence);

	if (normal == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "not a key sequence: %s",
		            sequence != NULL ? sequence : "(none)");
		return FALSE;
	}
	if (!check_action(action, error))
		return FALSE;
	/* a check without a keymap to bind in */
	if (self != NULL)
		put(self->layers[layer], state, normal, action != NULL ? action : "");
	return TRUE;
}

/**
 * ai_keymap_bind:
 * @self: an #AiKeymap
 * @state: when the keys work
 * @sequence: the keys ("C-c t", "g g")
 * @action: (nullable): the action's name, and its argument after a space
 *   if it has one ("themes dracula"); %NULL or "" unbinds the sequence
 * @error: return location for a #GError
 *
 * A frontend's own key: over the profile, under the user's.
 *
 * Returns: %FALSE for a malformed sequence or action name
 *
 * Since: 0.33.0
 */
gboolean
ai_keymap_bind(
	AiKeymap       *self,
	AiKeymapState   state,
	const gchar    *sequence,
	const gchar    *action,
	GError        **error
){
	g_return_val_if_fail(AI_IS_KEYMAP(self), FALSE);
	if (!bind_in(self, LAYER_FRONTEND, state, sequence, action, error))
		return FALSE;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/* One `ui.bindings` line, into the user's layer, or only checked. */
static gboolean
bind_line(
	AiKeymap     *self,
	const gchar  *line,
	GError      **error
){
	AiKeymapState state = AI_KEYMAP_STATE_GLOBAL;
	g_autofree gchar *copy = g_strstrip(g_strdup(line != NULL ? line : ""));
	gchar *sequence = copy;
	gchar *action;
	gchar *eq;

	if (g_str_has_prefix(sequence, "normal:"))
	{
		state = AI_KEYMAP_STATE_NORMAL;
		sequence += strlen("normal:");
	}
	else if (g_str_has_prefix(sequence, "global:"))
		sequence += strlen("global:");
	/* " = " first: "C-= = zoom-in" has more than one '=' */
	eq = strstr(sequence, " = ");
	eq = eq != NULL ? eq + 1 : strrchr(sequence, '=');
	if (eq == NULL || eq == sequence)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR,
		            "expected SEQUENCE = ACTION: %s", line != NULL ? line : "");
		return FALSE;
	}
	*eq = '\0';
	action = g_strstrip(eq + 1);
	sequence = g_strstrip(sequence);
	if (*action == '\0')
	{
		g_set_error(error, AI_ERROR, AI_ERROR_CONFIGURATION_ERROR, "no action in: %s", line);
		return FALSE;
	}
	return bind_in(self, LAYER_USER, state, sequence, strcmp(action, "none") == 0 ? NULL : action, error);
}

/**
 * ai_keymap_binding_is_valid:
 * @line: (nullable): a `ui.bindings` entry
 * @error: return location for a #GError saying what is wrong
 *
 * Checks an entry without binding it: what a settings page does before it
 * saves one.
 *
 * Returns: whether ai_keymap_bind_from_string() would take it
 *
 * Since: 0.33.0
 */
gboolean
ai_keymap_binding_is_valid(
	const gchar  *line,
	GError      **error
){
	return bind_line(NULL, line, error);
}

/**
 * ai_keymap_bind_from_string:
 * @self: an #AiKeymap
 * @line: "SEQUENCE = ACTION", with an optional "normal:" or "global:"
 *   before it (one `ui.bindings` entry): "C-c t = next-theme",
 *   "normal: g r = retry", "C-c T = themes dracula", "C-x C-c = none"
 *   (unbinds it and everything that starts with it)
 * @error: return location for a #GError
 *
 * Adds one of the user's bindings, over everything else.
 *
 * Returns: %FALSE for a malformed line
 *
 * Since: 0.33.0
 */
gboolean
ai_keymap_bind_from_string(
	AiKeymap     *self,
	const gchar  *line,
	GError      **error
){
	g_return_val_if_fail(AI_IS_KEYMAP(self), FALSE);
	if (!bind_line(self, line, error))
		return FALSE;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return TRUE;
}

/**
 * ai_keymap_set_user_bindings:
 * @self: an #AiKeymap
 * @lines: (nullable) (array zero-terminated=1): `ui.bindings` entries, as
 *   for ai_keymap_bind_from_string(); a later one wins
 *
 * Replaces all of the user's bindings, as when the settings changed. An
 * entry that is not one is left out; the others still work.
 *
 * Returns: (transfer full) (element-type utf8): what was wrong, a
 *   sentence per entry left out; %NULL when nothing was
 *
 * Since: 0.33.0
 */
GList *
ai_keymap_set_user_bindings(
	AiKeymap            *self,
	const gchar * const *lines
){
	GList *problems = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	g_ptr_array_set_size(self->layers[LAYER_USER], 0);
	for (i = 0; lines != NULL && lines[i] != NULL; i++)
	{
		g_autoptr(GError) error = NULL;

		if (!bind_line(self, lines[i], &error))
			problems = g_list_prepend(problems, g_strdup(error->message));
	}
	ai_keymap_reset(self);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
	return g_list_reverse(problems);
}

/**
 * ai_keymap_set_prefix_label:
 * @self: an #AiKeymap
 * @prefix: a sequence that starts longer ones ("C-c", "SPC j")
 * @text: (nullable): what the which-key list says for it ("+jump"); %NULL
 *   for the profile's own
 *
 * Names a group of keys in the which-key list.
 *
 * Since: 0.33.0
 */
void
ai_keymap_set_prefix_label(
	AiKeymap    *self,
	const gchar *prefix,
	const gchar *text
){
	g_return_if_fail(AI_IS_KEYMAP(self));
	g_return_if_fail(prefix != NULL);
	if (text == NULL)
		g_hash_table_remove(self->own_labels, prefix);
	else
		g_hash_table_replace(self->own_labels, g_strdup(prefix), g_strdup(text));
}

/* ── looking keys up ─────────────────────────────────────────────────── */

typedef struct
{
	const gchar   *sequence;
	gboolean       longer;
	const Binding *normal;
	const Binding *global;
} Scan;

static void
scan_one(
	const Binding *b,
	gpointer       data
){
	Scan *s = data;

	if (strcmp(b->sequence, s->sequence) == 0)
	{
		if (b->state == AI_KEYMAP_STATE_NORMAL && s->normal == NULL)
			s->normal = b;
		if (b->state == AI_KEYMAP_STATE_GLOBAL && s->global == NULL)
			s->global = b;
	}
	else if (begins(s->sequence, b->sequence))
		s->longer = TRUE;
}

/**
 * ai_keymap_lookup:
 * @self: an #AiKeymap
 * @state: the state
 * @sequence: (nullable): the keys
 *
 * Returns: (transfer none) (nullable): the action bound to @sequence in
 *   @state, with its argument when the binding has one, or %NULL
 *
 * Since: 0.33.0
 */
const gchar *
ai_keymap_lookup(
	AiKeymap      *self,
	AiKeymapState  state,
	const gchar   *sequence
){
	g_autofree gchar *normal = NULL;
	Scan scan = { 0 };
	const Binding *found;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	normal = ai_key_sequence_normalize(sequence);
	if (normal == NULL)
		return NULL;
	scan.sequence = normal;
	foreach_binding(self, WALK_ALL, scan_one, &scan);
	found = state == AI_KEYMAP_STATE_NORMAL ? scan.normal : scan.global;
	return found != NULL ? found->action : NULL;
}

/* Whether @key may start a sequence while typing: it has Ctrl, Alt,
 * Super or a Shift of its own (S-TAB), or types nothing and moves no
 * cursor (F5). */
static gboolean
key_is_chord(const gchar *key)
{
	static const gchar *const editing[] = {
		"SPC", "RET", "TAB", "DEL", "ESC", "Left", "Right", "Up", "Down", "Home", "End", "Delete",
		"Page_Up", "Page_Down", "Insert"
	};
	gsize i;

	if (key[0] != '\0' && key[1] == '-' && key[2] != '\0')
		return TRUE;
	if (g_utf8_strlen(key, -1) <= 1)
		return FALSE;
	for (i = 0; i < G_N_ELEMENTS(editing); i++)
	{
		if (strcmp(key, editing[i]) == 0)
			return FALSE;
	}
	return TRUE;
}

/**
 * ai_keymap_feed:
 * @self: an #AiKeymap
 * @key: (nullable): the key's canonical name (ai_key_name())
 * @typing: whether the user is typing (the composer has the keyboard):
 *   only global bindings then, and only chords start them
 * @action: (out) (optional) (transfer full) (nullable): for
 *   %AI_KEY_RESULT_ACTION the action to run; for
 *   %AI_KEY_RESULT_UNDEFINED the keys that were typed
 *
 * What @key means to the keymap (see the top of this file).
 *
 * Returns: the outcome
 *
 * Since: 0.33.0
 */
AiKeyResult
ai_keymap_feed(
	AiKeymap     *self,
	const gchar  *key,
	gboolean      typing,
	gchar       **action
){
	g_autofree gchar *sequence = NULL;
	const Binding *found;
	Scan scan = { 0 };

	if (action != NULL)
		*action = NULL;
	g_return_val_if_fail(AI_IS_KEYMAP(self), AI_KEY_RESULT_PASS);
	if (key == NULL || *key == '\0')
		return AI_KEY_RESULT_PASS;
	if (self->pending == NULL && typing && !key_is_chord(key))
		return AI_KEY_RESULT_PASS;
	sequence = self->pending != NULL ? g_strconcat(self->pending, " ", key, NULL) : g_strdup(key);
	scan.sequence = sequence;
	foreach_binding(self, typing ? WALK_TYPING : WALK_NORMAL, scan_one, &scan);
	found = scan.normal != NULL ? scan.normal : scan.global;
	/* C-g and ESC leave a half-typed sequence, unless they continue it */
	if (self->pending != NULL && !scan.longer && found == NULL &&
	    (strcmp(key, "C-g") == 0 || strcmp(key, "ESC") == 0))
	{
		ai_keymap_reset(self);
		return AI_KEY_RESULT_QUIT;
	}
	if (scan.longer)
	{
		g_free(self->pending);
		self->pending = (gchar *)g_steal_pointer(&sequence);
		return AI_KEY_RESULT_PENDING;
	}
	if (found != NULL)
	{
		if (action != NULL)
			*action = g_strdup(found->action);
		ai_keymap_reset(self);
		return AI_KEY_RESULT_ACTION;
	}
	if (self->pending != NULL)
	{
		ai_keymap_reset(self);
		if (action != NULL)
			*action = (gchar *)g_steal_pointer(&sequence);
		return AI_KEY_RESULT_UNDEFINED;
	}
	return AI_KEY_RESULT_PASS;
}

/**
 * ai_keymap_get_pending:
 * @self: an #AiKeymap
 *
 * Returns: (transfer none) (nullable): the half-typed sequence ("C-x"),
 *   or %NULL
 *
 * Since: 0.33.0
 */
const gchar *
ai_keymap_get_pending(AiKeymap *self)
{
	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	return self->pending;
}

/**
 * ai_keymap_reset:
 * @self: an #AiKeymap
 *
 * Forgets a half-typed sequence (focus moved, a click, a dialog opened).
 *
 * Since: 0.33.0
 */
void
ai_keymap_reset(AiKeymap *self)
{
	g_return_if_fail(AI_IS_KEYMAP(self));
	g_clear_pointer(&self->pending, g_free);
	self->picker_g = FALSE;
}

/* What to call the action of a binding: the table's words, else its name. */
static const gchar *
describe_action(const gchar *action)
{
	const gchar *space = strchr(action, ' ');
	const gchar *description;

	/* with an argument, "themes dracula" says more than "Choose a theme" */
	if (space != NULL)
		return action;
	description = ai_action_get_description(action);
	return description != NULL ? description : action;
}

static const gchar *
find_label(
	AiKeymap    *self,
	const gchar *prefix
){
	const gchar *text = g_hash_table_lookup(self->own_labels, prefix);

	if (text == NULL)
		text = g_hash_table_lookup(self->labels, prefix);
	return text != NULL ? text : "+prefix";
}

typedef struct
{
	AiKeymap   *self;
	GHashTable *seen;   /* key -> AiKeyHint in out */
	GList      *out;
} Continue;

static void
continue_one(
	const Binding *b,
	gpointer       data
){
	Continue *c = data;
	gsize len = strlen(c->self->pending);
	g_autofree gchar *next = NULL;
	const gchar *rest;
	const gchar *space;
	AiKeyHint *seen;

	if (!begins(c->self->pending, b->sequence) || b->sequence[len] == '\0')
		return;
	rest = b->sequence + len + 1;
	space = strchr(rest, ' ');
	next = space != NULL ? g_strndup(rest, (gsize)(space - rest)) : g_strdup(rest);
	seen = g_hash_table_lookup(c->seen, next);
	if (seen == NULL)
	{
		seen = ai_key_hint_new(next, NULL, NULL, FALSE);
		c->out = g_list_prepend(c->out, seen);
		g_hash_table_insert(c->seen, seen->key, seen);
	}
	else if (seen->is_prefix || (space == NULL && seen->state == AI_KEYMAP_STATE_NORMAL))
		return;
	/* a key that is both: the longer sequences win, as in feed() */
	if (space != NULL)
	{
		g_autofree gchar *full = g_strconcat(c->self->pending, " ", next, NULL);

		g_clear_pointer(&seen->action, g_free);
		g_free(seen->description);
		seen->description = g_strdup(find_label(c->self, full));
		seen->is_prefix = TRUE;
		return;
	}
	g_free(seen->action);
	g_free(seen->description);
	seen->action = g_strdup(b->action);
	seen->description = g_strdup(describe_action(b->action));
	seen->state = b->state;
}

/* By key, ignoring case, the small letter before the capital. */
static gint
compare_hints(
	gconstpointer a,
	gconstpointer b
){
	const AiKeyHint *x = a;
	const AiKeyHint *y = b;
	gint order = g_ascii_strcasecmp(x->key, y->key);

	return order != 0 ? order : strcmp(y->key, x->key);
}

/**
 * ai_keymap_dup_continuations:
 * @self: an #AiKeymap
 * @typing: as for ai_keymap_feed()
 *
 * The which-key list: every key that may follow the half-typed sequence,
 * with the action it runs or, for a key that starts a longer sequence,
 * its label ("+file").
 *
 * Returns: (transfer full) (element-type AiKeyHint): the keys, by name;
 *   %NULL when nothing is pending
 *
 * Since: 0.33.0
 */
GList *
ai_keymap_dup_continuations(
	AiKeymap *self,
	gboolean  typing
){
	Continue c = { 0 };

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	if (self->pending == NULL)
		return NULL;
	c.self = self;
	c.seen = g_hash_table_new(g_str_hash, g_str_equal);
	foreach_binding(self, typing ? WALK_TYPING : WALK_NORMAL, continue_one, &c);
	g_hash_table_unref(c.seen);
	return g_list_sort(c.out, compare_hints);
}

static void
list_one(
	const Binding *b,
	gpointer       data
){
	GList **out = data;
	AiKeyHint *hint = ai_key_hint_new(b->sequence, b->action, describe_action(b->action), FALSE);

	hint->state = b->state;
	*out = g_list_prepend(*out, hint);
}

/**
 * ai_keymap_list_bindings:
 * @self: an #AiKeymap
 *
 * Every binding in force, the user's first, then the frontend's, then the
 * profile's in the action table's order (describe-bindings).
 *
 * Returns: (transfer full) (element-type AiKeyHint): the bindings: the
 *   key is the whole sequence
 *
 * Since: 0.33.0
 */
GList *
ai_keymap_list_bindings(AiKeymap *self)
{
	GList *out = NULL;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	foreach_binding(self, WALK_ALL, list_one, &out);
	return g_list_reverse(out);
}

/**
 * ai_keymap_dup_conflicts:
 * @self: an #AiKeymap
 *
 * Bindings that can never run although nothing replaced them: a sequence
 * that is also the beginning of another one in the same layer. The
 * built-in profiles have none (the test suite sees to it); a user's
 * `ui.bindings` may.
 *
 * Returns: (transfer full) (element-type utf8): a sentence each; %NULL
 *   when there are none
 *
 * Since: 0.33.0
 */
GList *
ai_keymap_dup_conflicts(AiKeymap *self)
{
	GList *out = NULL;
	guint l;
	guint i;
	guint j;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	for (l = 0; l < N_LAYERS; l++)
	{
		for (i = 0; i < self->layers[l]->len; i++)
		{
			const Binding *a = g_ptr_array_index(self->layers[l], i);

			for (j = 0; j < self->layers[l]->len && *a->action != '\0'; j++)
			{
				const Binding *b = g_ptr_array_index(self->layers[l], j);

				if (i == j || *b->action == '\0' || strcmp(a->sequence, b->sequence) == 0 ||
				    !begins(a->sequence, b->sequence))
					continue;
				out = g_list_prepend(out, g_strdup_printf("%s (%s) never runs: %s (%s) starts with it",
				                                          a->sequence, a->action, b->sequence, b->action));
				break;
			}
		}
	}
	return g_list_reverse(out);
}

typedef struct
{
	const gchar *action;
	GPtrArray   *global;
	GPtrArray   *normal;
} WhereIs;

static void
where_one(
	const Binding *b,
	gpointer       data
){
	WhereIs *w = data;

	if (strcmp(b->action, w->action) == 0)
		g_ptr_array_add(b->state == AI_KEYMAP_STATE_GLOBAL ? w->global : w->normal, g_strdup(b->sequence));
}

/**
 * ai_keymap_dup_keys:
 * @self: an #AiKeymap
 * @action: (nullable): an action's name
 *
 * Returns: (transfer full) (array zero-terminated=1): every sequence that
 *   runs @action, those that work while typing first
 *
 * Since: 0.33.0
 */
gchar **
ai_keymap_dup_keys(
	AiKeymap    *self,
	const gchar *action
){
	WhereIs w = { 0 };
	guint i;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	w.action = action != NULL ? action : "";
	w.global = g_ptr_array_new();
	w.normal = g_ptr_array_new();
	foreach_binding(self, WALK_ALL, where_one, &w);
	for (i = 0; i < w.normal->len; i++)
		g_ptr_array_add(w.global, g_ptr_array_index(w.normal, i));
	g_ptr_array_unref(w.normal);
	g_ptr_array_add(w.global, NULL);
	return (gchar **)g_ptr_array_free(w.global, FALSE);
}

/**
 * ai_keymap_dup_shown:
 * @self: an #AiKeymap
 * @sequence: a key sequence, "C-x C-f"
 *
 * How a sequence is written for the person who has this profile: as a
 * desktop writes it ("Ctrl+Shift+P") in %AI_KEYMAP_PROFILE_NONE, and as
 * Emacs does in the others.
 *
 * Returns: (transfer full): the text
 *
 * Since: 0.33.0
 */
gchar *
ai_keymap_dup_shown(
	AiKeymap    *self,
	const gchar *sequence
){
	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	g_return_val_if_fail(sequence != NULL, NULL);
	return ai_keymap_get_profile(self) == AI_KEYMAP_PROFILE_NONE
	       ? ai_key_sequence_describe(sequence) : g_strdup(sequence);
}

/**
 * ai_keymap_where_is:
 * @self: an #AiKeymap
 * @action: (nullable): an action's name
 *
 * Returns: (transfer full) (nullable): the sequence to show beside
 *   @action in a menu, one that works while typing if there is one, or
 *   %NULL when no key runs it
 *
 * Since: 0.33.0
 */
gchar *
ai_keymap_where_is(
	AiKeymap    *self,
	const gchar *action
){
	g_auto(GStrv) keys = NULL;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	keys = ai_keymap_dup_keys(self, action);
	return g_strdup(keys[0]);
}

/* ── pickers ─────────────────────────────────────────────────────────── */

/* the profiles a picker key belongs to, and when */
#define IN_NONE   (1 << AI_KEYMAP_PROFILE_NONE)
#define IN_DOOM   (1 << AI_KEYMAP_PROFILE_DOOM)
#define IN_EMACS  (1 << AI_KEYMAP_PROFILE_EMACS)
#define IN_VIM    (1 << AI_KEYMAP_PROFILE_VIM)
#define IN_MODAL  (IN_DOOM | IN_VIM)
#define IN_PLAIN  (IN_EMACS | IN_NONE)
#define IN_ALL    (IN_MODAL | IN_PLAIN)
#define BROWSING  (1)
#define TYPING    (2)
#define ALWAYS    (BROWSING | TYPING)

static const struct
{
	guint         profiles;
	guint         when;
	const gchar  *key;
	AiPickerMove  move;
} picker_keys[] = {
	/* every profile: the keys any list has */
	{ IN_ALL, ALWAYS, "Up", AI_PICKER_MOVE_UP },
	{ IN_ALL, ALWAYS, "Down", AI_PICKER_MOVE_DOWN },
	{ IN_ALL, ALWAYS, "Page_Up", AI_PICKER_MOVE_PAGE_UP },
	{ IN_ALL, ALWAYS, "Page_Down", AI_PICKER_MOVE_PAGE_DOWN },
	{ IN_ALL, ALWAYS, "Home", AI_PICKER_MOVE_FIRST },
	{ IN_ALL, ALWAYS, "End", AI_PICKER_MOVE_LAST },
	{ IN_ALL, ALWAYS, "RET", AI_PICKER_MOVE_CHOOSE },
	/* doom and vim edit the search with Left / Right */
	{ IN_PLAIN, ALWAYS, "Left", AI_PICKER_MOVE_LEFT },
	{ IN_PLAIN, ALWAYS, "Right", AI_PICKER_MOVE_RIGHT },
	{ IN_MODAL, BROWSING, "Left", AI_PICKER_MOVE_LEFT },
	{ IN_MODAL, BROWSING, "Right", AI_PICKER_MOVE_RIGHT },
	/* Escape leaves the search first, where there is a state to go to */
	{ IN_MODAL, TYPING, "ESC", AI_PICKER_MOVE_BROWSE },
	{ IN_MODAL, BROWSING, "ESC", AI_PICKER_MOVE_CLOSE },
	{ IN_PLAIN, ALWAYS, "ESC", AI_PICKER_MOVE_CLOSE },
	/* Emacs's motions */
	{ IN_DOOM | IN_EMACS, ALWAYS, "C-g", AI_PICKER_MOVE_CLOSE },
	{ IN_DOOM | IN_EMACS | IN_VIM, ALWAYS, "C-n", AI_PICKER_MOVE_DOWN },
	{ IN_DOOM | IN_EMACS | IN_VIM, ALWAYS, "C-p", AI_PICKER_MOVE_UP },
	{ IN_EMACS, ALWAYS, "C-f", AI_PICKER_MOVE_RIGHT },
	{ IN_EMACS, ALWAYS, "C-b", AI_PICKER_MOVE_LEFT },
	{ IN_DOOM | IN_EMACS, ALWAYS, "C-v", AI_PICKER_MOVE_PAGE_DOWN },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M-v", AI_PICKER_MOVE_PAGE_UP },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M-<", AI_PICKER_MOVE_FIRST },
	{ IN_DOOM | IN_EMACS, ALWAYS, "M->", AI_PICKER_MOVE_LAST },
	/* vim's; C-j / C-k also from the search, as Doom's vertico */
	{ IN_MODAL, ALWAYS, "C-j", AI_PICKER_MOVE_DOWN },
	{ IN_MODAL, ALWAYS, "C-k", AI_PICKER_MOVE_UP },
	{ IN_MODAL, BROWSING, "h", AI_PICKER_MOVE_LEFT },
	{ IN_MODAL, BROWSING, "j", AI_PICKER_MOVE_DOWN },
	{ IN_MODAL, BROWSING, "k", AI_PICKER_MOVE_UP },
	{ IN_MODAL, BROWSING, "l", AI_PICKER_MOVE_RIGHT },
	{ IN_MODAL, BROWSING, "G", AI_PICKER_MOVE_LAST },
	{ IN_MODAL, BROWSING, "C-d", AI_PICKER_MOVE_HALF_PAGE_DOWN },
	{ IN_MODAL, BROWSING, "C-u", AI_PICKER_MOVE_HALF_PAGE_UP },
	{ IN_MODAL, BROWSING, "C-f", AI_PICKER_MOVE_PAGE_DOWN },
	{ IN_MODAL, BROWSING, "C-b", AI_PICKER_MOVE_PAGE_UP },
	{ IN_MODAL, BROWSING, "/", AI_PICKER_MOVE_SEARCH },
	{ IN_MODAL, BROWSING, "i", AI_PICKER_MOVE_SEARCH },
	{ IN_MODAL, BROWSING, "q", AI_PICKER_MOVE_CLOSE }
};

/**
 * ai_keymap_feed_picker:
 * @self: an #AiKeymap
 * @key: (nullable): the key's canonical name (ai_key_name())
 * @typing: whether the picker's search has the keyboard
 *
 * What @key does in a list or grid of the frontend's own, in the
 * profile's style:
 *
 *   - none: the arrows, Page Up / Down, Home / End, Enter, Escape;
 *   - emacs: those, and C-n C-p C-f C-b, C-v M-v, M-< M->, C-g;
 *   - doom and vim: h j k l, g g / G, C-d / C-u, / or i to search, q to
 *     close; from the search C-j / C-k move and Escape goes back to the
 *     items (doom has Emacs's keys as well).
 *
 * In none and emacs the search always has the keyboard, so typing
 * filters; in doom and vim (ai_keymap_is_modal()) a picker opens on its
 * items. Anything else the picker does (d to delete) is the frontend's,
 * for a key that passes.
 *
 * Returns: what to do; %AI_PICKER_MOVE_PASS for a key that is not the
 *   picker's
 *
 * Since: 0.33.0
 */
AiPickerMove
ai_keymap_feed_picker(
	AiKeymap    *self,
	const gchar *key,
	gboolean     typing
){
	gboolean after_g;
	gsize i;

	g_return_val_if_fail(AI_IS_KEYMAP(self), AI_PICKER_MOVE_PASS);
	if (key == NULL)
		return AI_PICKER_MOVE_PASS;
	after_g = self->picker_g;
	self->picker_g = FALSE;
	if (!typing && ai_keymap_is_modal(self) && strcmp(key, "g") == 0)
	{
		if (after_g)
			return AI_PICKER_MOVE_FIRST;
		self->picker_g = TRUE;
		return AI_PICKER_MOVE_PENDING;
	}
	for (i = 0; i < G_N_ELEMENTS(picker_keys); i++)
	{
		if ((picker_keys[i].profiles & (1u << self->profile)) != 0 &&
		    (picker_keys[i].when & (typing ? TYPING : BROWSING)) != 0 && strcmp(picker_keys[i].key, key) == 0)
			return picker_keys[i].move;
	}
	return AI_PICKER_MOVE_PASS;
}

/**
 * ai_keymap_dup_picker_hints:
 * @self: an #AiKeymap
 * @typing: whether the picker's search has the keyboard
 *
 * The keys worth showing under a picker, in the profile's style.
 *
 * Returns: (transfer full) (element-type AiKeyHint): the hints
 *
 * Since: 0.33.0
 */
GList *
ai_keymap_dup_picker_hints(
	AiKeymap *self,
	gboolean  typing
){
	static const gchar *const browse[] = { "h j k l", "move", "g g / G", "first / last", "/", "search",
	                                       "RET", "choose", "q", "close", NULL };
	static const gchar *const search[] = { "C-j / C-k", "move", "RET", "choose", "ESC", "back to the list", NULL };
	static const gchar *const emacs[] = { "C-n / C-p", "move", "RET", "choose", "C-g", "close", NULL };
	static const gchar *const plain[] = { "Arrows", "move", "Enter", "choose", "Esc", "close", NULL };
	const gchar *const *list;
	GList *out = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_KEYMAP(self), NULL);
	if (ai_keymap_is_modal(self))
		list = typing ? search : browse;
	else
		list = self->profile == AI_KEYMAP_PROFILE_EMACS ? emacs : plain;
	for (i = 0; list[i] != NULL; i += 2)
		out = g_list_prepend(out, ai_key_hint_new(list[i], NULL, list[i + 1], FALSE));
	return g_list_reverse(out);
}
