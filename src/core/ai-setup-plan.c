/*
 * ai-setup-plan.c - The steps of a first run
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Data and rules, no drawing: which steps there are, what can be chosen in
 * each, what is wrong with a choice, and what gets written.  A terminal
 * wizard and a window show the same choices in the same order because
 * neither makes them.
 */

#include "config.h"

#include <string.h>

#include "convenience/ai-provider-factory.h"
#include "core/ai-error.h"
#include "core/ai-setup-plan.h"
#include "core/ai-theme.h"
#include "providers/ai-acp-preset.h"

struct _AiSetupChoice
{
	gchar         *value;
	gchar         *label;
	gchar         *detail;
	gchar         *fix_command;
	AiHealthState  state;
	gboolean       recommended;
	gboolean       selected;
};

struct _AiSetupPlan
{
	GObject parent_instance;

	AiModelCatalog *catalog;
	GList          *answers;                     /* AiProviderHealth */
	gchar          *choices[AI_SETUP_N_STEPS];   /* NULL: not chosen */
	AiSetupStep     step;
};

/* A fixed choice, for the steps whose answers never change. */
typedef struct
{
	const gchar *value;
	const gchar *label;
	const gchar *detail;
} FixedChoice;

/* The words AiPermissionMode uses; the first is what is recommended. */
static const FixedChoice PERMISSION_CHOICES[] = {
	{ "supervised", "Supervised", "Asks before it edits a file or runs a command." },
	{ "accept-edits", "Accept edits", "Edits files without asking; asks before a command." },
	{ "auto", "Auto", "The agent decides what is safe and asks about the rest, where it can." },
	{ "full-access", "Full access", "Never asks. Anything it runs, it runs as you." },
	{ "plan", "Plan", "Reads and proposes; changes nothing." }
};

static const FixedChoice KEYMAP_CHOICES[] = {
	{ "none", "Standard", "The usual shortcuts of a desktop program." },
	{ "doom", "Doom", "Space as the leader key, as in Doom Emacs." },
	{ "emacs", "Emacs", "C-x and M-x." },
	{ "vim", "Vim", "Modes, and : for commands." }
};

static const struct
{
	const gchar *title;
	const gchar *help;
} STEPS[AI_SETUP_N_STEPS] = {
	{ "Agents and services", "What was found on this machine, and how to fix what was not." },
	{ "Provider", "What answers when you do not say otherwise." },
	{ "Model", "The model it is used with." },
	{ "Permissions", "What an agent may do without asking you." },
	{ "Keys", "The key profile. Every action stays reachable by name in all of them." },
	{ "Theme", "The colours." },
	{ "Review", "What will be written to your configuration." }
};

/**
 * AiSetupChoice:
 *
 * One thing to choose in a step.
 */
G_DEFINE_BOXED_TYPE(AiSetupChoice, ai_setup_choice, ai_setup_choice_ref,
                    ai_setup_choice_unref)

/**
 * AiSetupPlan:
 *
 * The steps and rules of a first run, and saving the answers.
 */
G_DEFINE_TYPE(AiSetupPlan, ai_setup_plan, G_TYPE_OBJECT)

enum
{
	SIGNAL_CHANGED,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

GType
ai_setup_step_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ AI_SETUP_STEP_AGENTS, "AI_SETUP_STEP_AGENTS", "agents" },
			{ AI_SETUP_STEP_PROVIDER, "AI_SETUP_STEP_PROVIDER", "provider" },
			{ AI_SETUP_STEP_MODEL, "AI_SETUP_STEP_MODEL", "model" },
			{ AI_SETUP_STEP_PERMISSIONS, "AI_SETUP_STEP_PERMISSIONS", "permissions" },
			{ AI_SETUP_STEP_KEYMAP, "AI_SETUP_STEP_KEYMAP", "keymap" },
			{ AI_SETUP_STEP_THEME, "AI_SETUP_STEP_THEME", "theme" },
			{ AI_SETUP_STEP_REVIEW, "AI_SETUP_STEP_REVIEW", "review" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type, g_enum_register_static("AiSetupStep", values));
	}

	return type;
}

/* ── One choice ──────────────────────────────────────────────────── */

static AiSetupChoice *
choice_new(const gchar *value, const gchar *label, const gchar *detail)
{
	AiSetupChoice *self = g_atomic_rc_box_new0(AiSetupChoice);

	self->value = g_strdup(value);
	self->label = g_strdup(label);
	self->detail = g_strdup(detail);
	self->state = AI_HEALTH_OK;

	return self;
}

static void
choice_clear(gpointer data)
{
	AiSetupChoice *self = data;

	g_free(self->value);
	g_free(self->label);
	g_free(self->detail);
	g_free(self->fix_command);
}

/**
 * ai_setup_choice_ref:
 * @self: an #AiSetupChoice
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.32.0
 */
AiSetupChoice *
ai_setup_choice_ref(AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

/**
 * ai_setup_choice_unref:
 * @self: (transfer full): an #AiSetupChoice
 *
 * Since: 0.32.0
 */
void
ai_setup_choice_unref(AiSetupChoice *self)
{
	g_return_if_fail(self != NULL);

	g_atomic_rc_box_release_full(self, choice_clear);
}

/**
 * ai_setup_choice_get_value:
 * @self: an #AiSetupChoice
 *
 * Returns: (transfer none): what ai_setup_plan_choose() takes
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_choice_get_value(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->value;
}

/**
 * ai_setup_choice_get_label:
 * @self: an #AiSetupChoice
 *
 * Returns: (transfer none): what to show
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_choice_get_label(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->label;
}

/**
 * ai_setup_choice_get_detail:
 * @self: an #AiSetupChoice
 *
 * Returns: (transfer none) (nullable): a sentence about it
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_choice_get_detail(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->detail;
}

/**
 * ai_setup_choice_get_fix_command:
 * @self: an #AiSetupChoice
 *
 * Returns: (transfer none) (nullable): the command that makes it usable, for
 *   a person to run
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_choice_get_fix_command(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->fix_command;
}

/**
 * ai_setup_choice_get_state:
 * @self: an #AiSetupChoice
 *
 * Returns: whether it can be used now; %AI_HEALTH_OK for a choice that is
 *   not a provider
 *
 * Since: 0.32.0
 */
AiHealthState
ai_setup_choice_get_state(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, AI_HEALTH_UNKNOWN);
	return self->state;
}

/**
 * ai_setup_choice_get_recommended:
 * @self: an #AiSetupChoice
 *
 * Returns: whether it is the one to start on
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_choice_get_recommended(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->recommended;
}

/**
 * ai_setup_choice_get_selected:
 * @self: an #AiSetupChoice
 *
 * Returns: whether the plan has chosen it
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_choice_get_selected(const AiSetupChoice *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->selected;
}

/* ── The plan ────────────────────────────────────────────────────── */

static void
ai_setup_plan_finalize(GObject *object)
{
	AiSetupPlan *self = AI_SETUP_PLAN(object);
	guint i;

	for (i = 0; i < AI_SETUP_N_STEPS; i++)
		g_free(self->choices[i]);
	g_list_free_full(self->answers, (GDestroyNotify)ai_provider_health_unref);
	g_clear_object(&self->catalog);

	G_OBJECT_CLASS(ai_setup_plan_parent_class)->finalize(object);
}

static void
ai_setup_plan_class_init(AiSetupPlanClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_setup_plan_finalize;

	/**
	 * AiSetupPlan::changed:
	 * @self: the plan
	 *
	 * A choice, the step or what is known about the providers changed.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_CHANGED] = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_setup_plan_init(AiSetupPlan *self)
{
	self->choices[AI_SETUP_STEP_PERMISSIONS] = g_strdup(PERMISSION_CHOICES[0].value);
	self->choices[AI_SETUP_STEP_KEYMAP] = g_strdup(KEYMAP_CHOICES[0].value);
	self->choices[AI_SETUP_STEP_THEME] = g_strdup(ai_theme_get(0)->name);
}

/**
 * ai_setup_plan_new:
 * @catalog: (nullable): where the models come from, or %NULL for the shipped
 *   table
 *
 * Starts a plan with the recommended permissions, keys and theme, and no
 * provider: that is for ai_setup_plan_set_health() to recommend and for a
 * person to choose.
 *
 * Returns: (transfer full): a new #AiSetupPlan
 *
 * Since: 0.32.0
 */
AiSetupPlan *
ai_setup_plan_new(AiModelCatalog *catalog)
{
	AiSetupPlan *self;

	g_return_val_if_fail(catalog == NULL || AI_IS_MODEL_CATALOG(catalog), NULL);

	self = g_object_new(AI_TYPE_SETUP_PLAN, NULL);
	self->catalog = catalog != NULL ? g_object_ref(catalog) : ai_model_catalog_new();

	return self;
}

/* Ready first, then the ones that only might be; the factory's order within. */
static gint
compare_answers(gconstpointer a, gconstpointer b)
{
	static const gint rank[] = { 1, 0, 2, 3 };   /* unknown, ok, warning, error */
	const AiProviderHealth *one = a;
	const AiProviderHealth *two = b;
	gint difference = rank[ai_provider_health_get_state(one)] -
	                  rank[ai_provider_health_get_state(two)];

	if (difference != 0)
		return difference;

	/* An agent that is here before a service that would be billed. */
	return ai_provider_health_get_is_program(two) -
	       ai_provider_health_get_is_program(one);
}

static gpointer
copy_answer(gconstpointer answer, gpointer data)
{
	(void)data;
	return ai_provider_health_ref((AiProviderHealth *)answer);
}

/**
 * ai_setup_plan_set_health:
 * @self: an #AiSetupPlan
 * @answers: (element-type AiProviderHealth) (nullable): what
 *   ai_provider_health_monitor_list() returned
 *
 * Says what is installed.  Call it again as answers arrive.
 *
 * Since: 0.32.0
 */
void
ai_setup_plan_set_health(AiSetupPlan *self, GList *answers)
{
	GList *copy;

	g_return_if_fail(AI_IS_SETUP_PLAN(self));

	copy = g_list_copy_deep(answers, copy_answer, NULL);
	g_list_free_full(self->answers, (GDestroyNotify)ai_provider_health_unref);
	self->answers = g_list_sort(copy, compare_answers);
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);
}

static AiProviderHealth *
find_answer(AiSetupPlan *self, const gchar *provider)
{
	GList *item;

	for (item = self->answers; item != NULL; item = item->next)
		if (g_strcmp0(ai_provider_health_get_provider(item->data), provider) == 0)
			return item->data;

	return NULL;
}

/**
 * ai_setup_plan_get_step_title:
 * @self: an #AiSetupPlan
 * @step: an #AiSetupStep
 *
 * Returns: (transfer none): the step's heading
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_plan_get_step_title(AiSetupPlan *self, AiSetupStep step)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, NULL);

	return STEPS[step].title;
}

/**
 * ai_setup_plan_get_step_help:
 * @self: an #AiSetupPlan
 * @step: an #AiSetupStep
 *
 * Returns: (transfer none): a sentence under the heading
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_plan_get_step_help(AiSetupPlan *self, AiSetupStep step)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, NULL);

	return STEPS[step].help;
}

static GList *
list_fixed(const FixedChoice *fixed, guint n)
{
	GList *choices = NULL;
	guint i;

	for (i = n; i > 0; i--)
	{
		AiSetupChoice *choice = choice_new(fixed[i - 1].value, fixed[i - 1].label,
		                                   fixed[i - 1].detail);

		choice->recommended = i == 1;
		choices = g_list_prepend(choices, choice);
	}

	return choices;
}

static GList *
list_themes(void)
{
	GList *choices = NULL;
	guint i;

	for (i = ai_theme_count(); i > 0; i--)
	{
		const gchar *name = ai_theme_get(i - 1)->name;
		AiSetupChoice *choice = choice_new(name, name,
			g_str_equal(name, "terminal")
			? "The colours the terminal or desktop already uses."
			: g_str_equal(name, "monochrome") ? "No colours." : NULL);

		choice->recommended = i == 1;
		choices = g_list_prepend(choices, choice);
	}

	return choices;
}

static GList *
list_providers(AiSetupPlan *self)
{
	GList *choices = NULL;
	GList *item;
	gboolean recommended = FALSE;

	for (item = self->answers; item != NULL; item = item->next)
	{
		AiProviderHealth *health = item->data;
		AiSetupChoice *choice = choice_new(ai_provider_health_get_provider(health),
			ai_provider_health_get_name(health),
			ai_provider_health_get_message(health));

		choice->fix_command = g_strdup(ai_provider_health_get_fix_command(health));
		choice->state = ai_provider_health_get_state(health);
		/* The list is sorted: the first one that is ready. */
		if (!recommended && choice->state == AI_HEALTH_OK)
			choice->recommended = recommended = TRUE;
		choices = g_list_prepend(choices, choice);
	}

	return g_list_reverse(choices);
}

/* "1000000 tokens of context, effort low to max". */
static gchar *
model_detail(const AiModelInfo *info)
{
	GString *text = g_string_new(NULL);
	gint64 window = ai_model_info_get_context_window(info);

	if (window >= 1000000 && window % 1000000 == 0)
		g_string_append_printf(text, "%" G_GINT64_FORMAT "M tokens of context",
		                       window / 1000000);
	else if (window >= 1000)
		g_string_append_printf(text, "%" G_GINT64_FORMAT "K tokens of context",
		                       window / 1000);
	if (ai_model_info_get_status(info) == AI_MODEL_STATUS_DEPRECATED ||
	    ai_model_info_get_status(info) == AI_MODEL_STATUS_PREVIEW)
		g_string_append_printf(text, "%s%s", text->len > 0 ? ", " : "",
			ai_model_status_to_string(ai_model_info_get_status(info)));
	if (text->len == 0)
	{
		g_string_free(text, TRUE);
		return NULL;
	}

	return g_string_free(text, FALSE);
}

static GList *
list_models(AiSetupPlan *self)
{
	const gchar *provider = self->choices[AI_SETUP_STEP_PROVIDER];
	GList *models;
	GList *choices = NULL;
	GList *item;
	AiSetupChoice *native;

	if (provider == NULL)
		return NULL;

	native = choice_new("default", "The provider's own default",
	                    "Changes when the provider changes it.");
	native->recommended = TRUE;
	choices = g_list_prepend(NULL, native);

	models = ai_model_catalog_list(self->catalog, provider, FALSE);
	for (item = models; item != NULL; item = item->next)
	{
		AiSetupChoice *choice = choice_new(ai_model_info_get_id(item->data),
			ai_model_info_get_name(item->data), NULL);

		/* Its own list does not have it: choosing it would fail. */
		if (ai_model_info_get_listed(item->data) == AI_TRI_FALSE)
		{
			ai_setup_choice_unref(choice);
			continue;
		}
		choice->detail = model_detail(item->data);
		choices = g_list_prepend(choices, choice);
	}
	g_list_free_full(models, (GDestroyNotify)ai_model_info_unref);

	return g_list_reverse(choices);
}

/**
 * ai_setup_plan_list_choices:
 * @self: an #AiSetupPlan
 * @step: an #AiSetupStep
 *
 * What can be chosen in @step, in the order to show it.
 * %AI_SETUP_STEP_AGENTS lists the providers too, each with its state and
 * what to do about it, but nothing is chosen there.  %AI_SETUP_STEP_REVIEW
 * has none; see ai_setup_plan_dup_summary().
 *
 * Returns: (transfer full) (element-type AiSetupChoice): the choices
 *
 * Since: 0.32.0
 */
GList *
ai_setup_plan_list_choices(AiSetupPlan *self, AiSetupStep step)
{
	GList *choices = NULL;
	GList *item;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, NULL);

	switch (step)
	{
		case AI_SETUP_STEP_AGENTS:
		case AI_SETUP_STEP_PROVIDER:
			choices = list_providers(self);
			break;
		case AI_SETUP_STEP_MODEL:
			choices = list_models(self);
			break;
		case AI_SETUP_STEP_PERMISSIONS:
			choices = list_fixed(PERMISSION_CHOICES, G_N_ELEMENTS(PERMISSION_CHOICES));
			break;
		case AI_SETUP_STEP_KEYMAP:
			choices = list_fixed(KEYMAP_CHOICES, G_N_ELEMENTS(KEYMAP_CHOICES));
			break;
		case AI_SETUP_STEP_THEME:
			choices = list_themes();
			break;
		case AI_SETUP_STEP_REVIEW:
		default:
			break;
	}

	for (item = choices; item != NULL; item = item->next)
	{
		AiSetupChoice *choice = item->data;

		choice->selected =
			g_strcmp0(choice->value, self->choices[step]) == 0;
	}

	return choices;
}

static gboolean
is_provider(const gchar *name)
{
	GList *names = ai_provider_factory_list_names();
	gboolean found = g_list_find_custom(names, name, (GCompareFunc)strcmp) != NULL;

	g_list_free_full(names, g_free);

	return found;
}

static gboolean
is_offered(AiSetupPlan *self, AiSetupStep step, const gchar *value)
{
	GList *choices = ai_setup_plan_list_choices(self, step);
	gboolean found = FALSE;
	GList *item;

	for (item = choices; item != NULL && !found; item = item->next)
		found = g_str_equal(((AiSetupChoice *)item->data)->value, value);
	g_list_free_full(choices, (GDestroyNotify)ai_setup_choice_unref);

	return found;
}

/**
 * ai_setup_plan_choose:
 * @self: an #AiSetupPlan
 * @step: the step to answer
 * @value: an #AiSetupChoice's value; for %AI_SETUP_STEP_MODEL any model id,
 *   since a catalog does not know them all
 * @error: return location for a #GError
 *
 * Answers a step.  Choosing another provider puts the model back to its
 * default: a model belongs to a provider.  A provider that is not ready can
 * be chosen; ai_setup_plan_dup_problem() says what is missing.
 *
 * Returns: %TRUE when @value is one the step takes
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_plan_choose(
	AiSetupPlan  *self,
	AiSetupStep   step,
	const gchar  *value,
	GError      **error
){
	gboolean good;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), FALSE);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, FALSE);
	g_return_val_if_fail(value != NULL, FALSE);

	switch (step)
	{
		case AI_SETUP_STEP_PROVIDER:
			good = is_provider(value);
			break;
		case AI_SETUP_STEP_MODEL:
			good = value[0] != '\0' && g_utf8_validate(value, -1, NULL) &&
			       strpbrk(value, "\r\n") == NULL &&
			       self->choices[AI_SETUP_STEP_PROVIDER] != NULL;
			break;
		case AI_SETUP_STEP_AGENTS:
		case AI_SETUP_STEP_REVIEW:
			good = FALSE;
			break;
		default:
			good = is_offered(self, step, value);
			break;
	}
	if (!good)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' is not a choice for %s", value, STEPS[step].title);
		return FALSE;
	}

	if (step == AI_SETUP_STEP_PROVIDER &&
	    g_strcmp0(self->choices[step], value) != 0)
	{
		g_free(self->choices[AI_SETUP_STEP_MODEL]);
		self->choices[AI_SETUP_STEP_MODEL] = g_strdup("default");
	}
	/* @value may be the choice itself. */
	{
		gchar *copy = g_strdup(value);

		g_free(self->choices[step]);
		self->choices[step] = copy;
	}
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);

	return TRUE;
}

/**
 * ai_setup_plan_get_choice:
 * @self: an #AiSetupPlan
 * @step: an #AiSetupStep
 *
 * Returns: (transfer none) (nullable): what was chosen, or %NULL when
 *   nothing was
 *
 * Since: 0.32.0
 */
const gchar *
ai_setup_plan_get_choice(AiSetupPlan *self, AiSetupStep step)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, NULL);

	return self->choices[step];
}

/* A preset somebody registered is known to this process only, and the next
 * start could not read a configuration that names it. */
static gboolean
can_be_saved(const gchar *provider)
{
	g_autoptr(AiAcpPreset) preset = NULL;

	if (ai_provider_type_from_string(provider) != AI_PROVIDER_CLAUDE ||
	    g_str_equal(provider, "claude"))
		return TRUE;
	preset = ai_acp_presets_lookup(provider);
	return preset != NULL && ai_acp_preset_get_source(preset) == AI_ACP_PRESET_SOURCE_BUILTIN;
}

/**
 * ai_setup_plan_dup_problem:
 * @self: an #AiSetupPlan
 * @step: an #AiSetupStep
 *
 * What is wrong with a step's answer, as a sentence.  It stops nobody,
 * except a missing provider and one that cannot be saved as the default.
 *
 * Returns: (transfer full) (nullable): the sentence, or %NULL when nothing
 *   is wrong
 *
 * Since: 0.32.0
 */
gchar *
ai_setup_plan_dup_problem(AiSetupPlan *self, AiSetupStep step)
{
	const gchar *provider;
	const gchar *model;
	AiProviderHealth *health;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);
	g_return_val_if_fail((guint)step < AI_SETUP_N_STEPS, NULL);

	provider = self->choices[AI_SETUP_STEP_PROVIDER];
	model = self->choices[AI_SETUP_STEP_MODEL];

	if (step == AI_SETUP_STEP_PROVIDER || step == AI_SETUP_STEP_REVIEW)
	{
		if (provider == NULL)
			return g_strdup("Choose a provider.");
		if (!can_be_saved(provider))
			return g_strdup_printf("%s was added to this program only and cannot be the "
			                       "default. Use it with --provider %s.", provider, provider);
		health = find_answer(self, provider);
		if (health != NULL && ai_provider_health_get_state(health) >= AI_HEALTH_WARNING)
			return g_strdup(ai_provider_health_get_message(health));
	}
	if ((step == AI_SETUP_STEP_MODEL || step == AI_SETUP_STEP_REVIEW) &&
	    provider != NULL && model != NULL && !g_str_equal(model, "default"))
	{
		g_autoptr(AiModelInfo) info =
			ai_model_catalog_lookup(self->catalog, provider, model);

		if (info == NULL)
			return NULL;     /* not known is not wrong */
		if (ai_model_info_get_status(info) == AI_MODEL_STATUS_RETIRED)
			return ai_model_info_get_replacement(info) != NULL
				? g_strdup_printf("%s is no longer served. Use %s.", model,
				                  ai_model_info_get_replacement(info))
				: g_strdup_printf("%s is no longer served.", model);
		if (ai_model_info_get_listed(info) == AI_TRI_FALSE)
			return g_strdup_printf("%s does not list %s for you.", provider, model);
	}

	return NULL;
}

/**
 * ai_setup_plan_get_step:
 * @self: an #AiSetupPlan
 *
 * Returns: the step a person is on
 *
 * Since: 0.32.0
 */
AiSetupStep
ai_setup_plan_get_step(AiSetupPlan *self)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), AI_SETUP_STEP_AGENTS);

	return self->step;
}

/* The one thing that holds a person up. */
static gboolean
check_provider(AiSetupPlan *self, GError **error)
{
	const gchar *provider = self->choices[AI_SETUP_STEP_PROVIDER];

	if (provider == NULL || !can_be_saved(provider))
	{
		g_autofree gchar *why =
			ai_setup_plan_dup_problem(self, AI_SETUP_STEP_PROVIDER);

		g_set_error_literal(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, why);
		return FALSE;
	}

	return TRUE;
}

/**
 * ai_setup_plan_next:
 * @self: an #AiSetupPlan
 * @error: return location for a #GError
 *
 * Goes to the next step.  Only the provider step needs an answer first.
 *
 * Returns: %TRUE when the step changed; %FALSE with no error set on the last
 *   one
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_plan_next(AiSetupPlan *self, GError **error)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), FALSE);

	if (self->step == AI_SETUP_STEP_REVIEW)
		return FALSE;
	if (self->step == AI_SETUP_STEP_PROVIDER && !check_provider(self, error))
		return FALSE;
	self->step++;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);

	return TRUE;
}

/**
 * ai_setup_plan_back:
 * @self: an #AiSetupPlan
 *
 * Goes to the step before; the answers stay.
 *
 * Returns: %TRUE when the step changed
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_plan_back(AiSetupPlan *self)
{
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), FALSE);

	if (self->step == AI_SETUP_STEP_AGENTS)
		return FALSE;
	self->step--;
	g_signal_emit(self, signals[SIGNAL_CHANGED], 0);

	return TRUE;
}

/**
 * ai_setup_plan_dup_summary:
 * @self: an #AiSetupPlan
 *
 * Returns: (transfer full): every answer, a line each
 *
 * Since: 0.32.0
 */
gchar *
ai_setup_plan_dup_summary(AiSetupPlan *self)
{
	GString *text;
	guint i;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);

	text = g_string_new(NULL);
	for (i = AI_SETUP_STEP_PROVIDER; i < AI_SETUP_STEP_REVIEW; i++)
		g_string_append_printf(text, "%s: %s\n", STEPS[i].title,
			self->choices[i] != NULL ? self->choices[i] : "not chosen");

	return g_string_free(text, FALSE);
}

/**
 * ai_setup_plan_list_settings:
 * @self: an #AiSetupPlan
 *
 * Every answer as ai_config_save_settings() takes it: what
 * ai_setup_plan_save() writes, and what a host applies to what is running.
 *
 * Returns: (transfer full) (element-type utf8): `default_provider=...` and
 *   `default_model=...` when a provider was chosen, then
 *   `ui.permission-mode=...`, `ui.keymap=...` and `ui.theme=...`
 *
 * Since: 0.32.0
 */
GList *
ai_setup_plan_list_settings(AiSetupPlan *self)
{
	const gchar *provider;
	const gchar *model;
	GList *settings = NULL;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), NULL);

	provider = self->choices[AI_SETUP_STEP_PROVIDER];
	model = self->choices[AI_SETUP_STEP_MODEL];
	settings = g_list_prepend(settings,
		g_strconcat("ui.theme=", self->choices[AI_SETUP_STEP_THEME], NULL));
	settings = g_list_prepend(settings,
		g_strconcat("ui.keymap=", self->choices[AI_SETUP_STEP_KEYMAP], NULL));
	settings = g_list_prepend(settings, g_strconcat("ui.permission-mode=",
		self->choices[AI_SETUP_STEP_PERMISSIONS], NULL));
	if (provider != NULL)
	{
		settings = g_list_prepend(settings, g_strconcat("default_model=",
			model != NULL && !g_str_equal(model, "default") ? model : "", NULL));
		settings = g_list_prepend(settings, g_strconcat("default_provider=", provider, NULL));
	}

	return settings;
}

static gchar **
dup_settings(AiSetupPlan *self)
{
	GList *list = ai_setup_plan_list_settings(self);
	GPtrArray *settings = g_ptr_array_new();
	GList *item;

	for (item = list; item != NULL; item = item->next)
		g_ptr_array_add(settings, item->data);
	g_list_free(list);
	g_ptr_array_add(settings, NULL);

	return (gchar **)g_ptr_array_free(settings, FALSE);
}

/**
 * ai_setup_plan_save:
 * @self: an #AiSetupPlan
 * @config: the configuration to save with, which is updated too
 * @app: (nullable): the program whose settings these are, as for
 *   ai_config_save_settings(); %NULL for the library's default provider and
 *   what every application shares
 * @error: return location for a #GError
 *
 * Writes every answer with ai_config_save_settings(): all of them or none.
 * It writes a file and blocks: a program with a main loop uses
 * ai_setup_plan_save_async().
 *
 * Returns: %TRUE when they were saved
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_plan_save(
	AiSetupPlan  *self,
	AiConfig     *config,
	const gchar  *app,
	GError      **error
){
	g_auto(GStrv) settings = NULL;

	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), FALSE);
	g_return_val_if_fail(AI_IS_CONFIG(config), FALSE);

	if (!check_provider(self, error))
		return FALSE;
	settings = dup_settings(self);

	return ai_config_save_settings(config, app, (const gchar * const *)settings, error);
}

typedef struct
{
	gchar  *app;
	gchar **settings;
} SaveJob;

static void
save_job_free(gpointer data)
{
	SaveJob *job = data;

	g_free(job->app);
	g_strfreev(job->settings);
	g_free(job);
}

static void
save_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	/* An empty one of its own: a caller's belongs to the caller's thread. */
	g_autoptr(AiConfig) config = ai_config_new_empty();
	SaveJob *job = data;
	GError *error = NULL;

	(void)source;
	(void)cancellable;

	if (ai_config_save_settings(config, job->app, (const gchar * const *)job->settings, &error))
		g_task_return_boolean(task, TRUE);
	else
		g_task_return_error(task, error);
}

/**
 * ai_setup_plan_save_async:
 * @self: an #AiSetupPlan
 * @app: (nullable): as for ai_setup_plan_save()
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when they were saved
 * @user_data: data for @callback
 *
 * ai_setup_plan_save() on a worker thread.  No #AiConfig the caller holds
 * changes: make a new one to see what was saved.
 *
 * Since: 0.32.0
 */
void
ai_setup_plan_save_async(
	AiSetupPlan         *self,
	const gchar         *app,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	GError *error = NULL;
	SaveJob *job;

	g_return_if_fail(AI_IS_SETUP_PLAN(self));

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_setup_plan_save_async);
	if (!check_provider(self, &error))
	{
		g_task_return_error(task, error);
		return;
	}
	job = g_new0(SaveJob, 1);
	job->app = g_strdup(app);
	job->settings = dup_settings(self);
	g_task_set_task_data(task, job, save_job_free);
	g_task_run_in_thread(task, save_thread);
}

/**
 * ai_setup_plan_save_finish:
 * @self: an #AiSetupPlan
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: %TRUE when they were saved
 *
 * Since: 0.32.0
 */
gboolean
ai_setup_plan_save_finish(
	AiSetupPlan   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_return_val_if_fail(AI_IS_SETUP_PLAN(self), FALSE);
	g_return_val_if_fail(g_task_is_valid(result, self), FALSE);

	return g_task_propagate_boolean(G_TASK(result), error);
}
