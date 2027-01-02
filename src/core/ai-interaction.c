/*
 * ai-interaction.c - Something an agent is waiting for a person to answer
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The request is fixed before anybody sees it; the answer is given once.
 * Everything that is not an explicit "allow" is a refusal: closing it,
 * dropping the last reference, the turn ending, the process dying.  There
 * is no path here that turns silence into consent.
 *
 * It may be answered from any thread.  @lock guards the state and the
 * answer; the request needs no lock because it does not change.
 */

#include "config.h"

#include <string.h>

#include "core/ai-interaction-private.h"
#include "core/ai-json-util.h"
#include "core/ai-visible-text-private.h"

/* Bounds on what an engine can put in front of a person. */
#define INTERACTION_TEXT_MAX      (64 * 1024)
#define INTERACTION_DIFF_MAX      (512 * 1024)
#define INTERACTION_CHOICES_MAX   (64)
#define INTERACTION_ANSWER_MAX    (64 * 1024)

typedef struct
{
	AiInteractionChoice  choice;
	gchar               *label;
	gchar               *engine_id;
} InteractionOption;

typedef struct
{
	gchar *label;
	gchar *description;
} QuestionChoice;

typedef struct
{
	gchar      *id;
	gchar      *header;
	gchar      *text;
	gboolean    multiple;
	gboolean    free_text;
	gboolean    secret;
	GPtrArray  *choices;   /* QuestionChoice */
	gchar     **answer;    /* NULL until one is given */
} InteractionQuestion;

struct _AiInteraction
{
	GObject                parent_instance;

	/* The request */
	AiInteractionKind      kind;
	gchar                 *id;
	gchar                 *texts[AI_INTERACTION_N_TEXTS];
	GPtrArray             *options;
	GPtrArray             *questions;
	AiPlan                *plan;
	JsonNode              *schema;
	gboolean               unrepeatable;
	gchar                 *real;      /* under @lock; never changes once set */

	/* The answer, under @lock */
	GMutex                 lock;
	AiInteractionState     state;
	AiInteractionChoice    choice;
	gchar                 *feedback;
	JsonNode              *form;
	AiInteractionResolver  resolver;
	gpointer               resolver_data;
	GDestroyNotify         resolver_destroy;
};

enum
{
	PROP_0,
	PROP_KIND,
	PROP_ID,
	PROP_TITLE,
	PROP_STATE,
	N_PROPS
};

enum
{
	SIGNAL_RESOLVED,
	N_SIGNALS
};

static GParamSpec *properties[N_PROPS];
static guint signals[N_SIGNALS];

G_DEFINE_TYPE(AiInteraction, ai_interaction, G_TYPE_OBJECT)
/**
 * ai_interaction_error_quark:
 *
 * The domain of #AiInteractionError.
 *
 * Returns: the quark
 *
 * Since: 0.32.0
 */
G_DEFINE_QUARK(ai-interaction-error-quark, ai_interaction_error)

GType
ai_interaction_kind_get_type(void)
{
	static GType kind_type = 0;

	if (g_once_init_enter(&kind_type))
	{
		static const GEnumValue values[] = {
			{ AI_INTERACTION_PERMISSION, "AI_INTERACTION_PERMISSION",
			  "permission" },
			{ AI_INTERACTION_QUESTION, "AI_INTERACTION_QUESTION", "question" },
			{ AI_INTERACTION_PLAN, "AI_INTERACTION_PLAN", "plan" },
			{ AI_INTERACTION_ELICITATION, "AI_INTERACTION_ELICITATION",
			  "elicitation" },
			{ AI_INTERACTION_SECRET, "AI_INTERACTION_SECRET", "secret" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiInteractionKind", values);

		g_once_init_leave(&kind_type, type);
	}

	return kind_type;
}

GType
ai_interaction_choice_get_type(void)
{
	static GType choice_type = 0;

	if (g_once_init_enter(&choice_type))
	{
		static const GEnumValue values[] = {
			{ AI_INTERACTION_CHOICE_NONE,
			  "AI_INTERACTION_CHOICE_NONE", "none" },
			{ AI_INTERACTION_CHOICE_ALLOW_ONCE,
			  "AI_INTERACTION_CHOICE_ALLOW_ONCE", "allow-once" },
			{ AI_INTERACTION_CHOICE_ALLOW_SESSION,
			  "AI_INTERACTION_CHOICE_ALLOW_SESSION", "allow-session" },
			{ AI_INTERACTION_CHOICE_ALLOW_ALWAYS,
			  "AI_INTERACTION_CHOICE_ALLOW_ALWAYS", "allow-always" },
			{ AI_INTERACTION_CHOICE_DENY,
			  "AI_INTERACTION_CHOICE_DENY", "deny" },
			{ AI_INTERACTION_CHOICE_DENY_FEEDBACK,
			  "AI_INTERACTION_CHOICE_DENY_FEEDBACK", "deny-feedback" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiInteractionChoice", values);

		g_once_init_leave(&choice_type, type);
	}

	return choice_type;
}

GType
ai_interaction_state_get_type(void)
{
	static GType state_type = 0;

	if (g_once_init_enter(&state_type))
	{
		static const GEnumValue values[] = {
			{ AI_INTERACTION_PENDING, "AI_INTERACTION_PENDING", "pending" },
			{ AI_INTERACTION_ANSWERED, "AI_INTERACTION_ANSWERED", "answered" },
			{ AI_INTERACTION_CANCELLED, "AI_INTERACTION_CANCELLED",
			  "cancelled" },
			{ AI_INTERACTION_WITHDRAWN, "AI_INTERACTION_WITHDRAWN",
			  "withdrawn" },
			{ 0, NULL, NULL }
		};
		GType type = g_enum_register_static("AiInteractionState", values);

		g_once_init_leave(&state_type, type);
	}

	return state_type;
}

/* ================================================================
 * Object
 * ================================================================ */

/* Frees text that may be a secret, leaving nothing of it behind. */
static void
interaction_wipe(gchar *text)
{
	if (text == NULL)
		return;
	explicit_bzero(text, strlen(text));
	g_free(text);
}

static void
interaction_wipe_strv(gchar **values)
{
	guint i;

	for (i = 0; values != NULL && values[i] != NULL; i++)
		interaction_wipe(values[i]);
	g_free(values);
}

static void
interaction_option_free(gpointer data)
{
	InteractionOption *option = data;

	g_free(option->label);
	g_free(option->engine_id);
	g_free(option);
}

static void
question_choice_free(gpointer data)
{
	QuestionChoice *choice = data;

	g_free(choice->label);
	g_free(choice->description);
	g_free(choice);
}

static void
interaction_question_free(gpointer data)
{
	InteractionQuestion *question = data;

	g_free(question->id);
	g_free(question->header);
	g_free(question->text);
	g_ptr_array_unref(question->choices);
	interaction_wipe_strv(question->answer);
	g_free(question);
}

static void
ai_interaction_finalize(GObject *object)
{
	AiInteraction *self = AI_INTERACTION(object);
	guint i;

	if (self->resolver_destroy != NULL)
		self->resolver_destroy(self->resolver_data);

	g_free(self->id);
	g_free(self->real);
	for (i = 0; i < AI_INTERACTION_N_TEXTS; i++)
		g_free(self->texts[i]);
	g_ptr_array_unref(self->options);
	g_ptr_array_unref(self->questions);
	g_clear_object(&self->plan);
	g_clear_pointer(&self->schema, json_node_unref);
	g_clear_pointer(&self->form, json_node_unref);
	g_free(self->feedback);
	g_mutex_clear(&self->lock);

	G_OBJECT_CLASS(ai_interaction_parent_class)->finalize(object);
}

static void
ai_interaction_get_property(
	GObject    *object,
	guint       prop_id,
	GValue     *value,
	GParamSpec *pspec
){
	AiInteraction *self = AI_INTERACTION(object);

	switch (prop_id)
	{
		case PROP_KIND:
			g_value_set_enum(value, self->kind);
			break;
		case PROP_ID:
			g_value_set_string(value, self->id);
			break;
		case PROP_TITLE:
			g_value_set_string(value, ai_interaction_get_title(self));
			break;
		case PROP_STATE:
			g_value_set_enum(value, ai_interaction_get_state(self));
			break;
		default:
			G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
			break;
	}
}

static void
ai_interaction_class_init(AiInteractionClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->finalize = ai_interaction_finalize;
	object_class->get_property = ai_interaction_get_property;

	/**
	 * AiInteraction:kind:
	 *
	 * What is being asked.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_KIND] = g_param_spec_enum("kind", "Kind",
		"What is being asked", AI_TYPE_INTERACTION_KIND,
		AI_INTERACTION_PERMISSION,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiInteraction:id:
	 *
	 * A name for it, unique in this process.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_ID] = g_param_spec_string("id", "Id",
		"A name for it, unique in this process", NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiInteraction:title:
	 *
	 * What is asked, in one line.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_TITLE] = g_param_spec_string("title", "Title",
		"What is asked, in one line", NULL,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	/**
	 * AiInteraction:state:
	 *
	 * Whether it still waits for an answer.
	 *
	 * Since: 0.32.0
	 */
	properties[PROP_STATE] = g_param_spec_enum("state", "State",
		"Whether it still waits for an answer", AI_TYPE_INTERACTION_STATE,
		AI_INTERACTION_PENDING,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);

	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiInteraction::resolved:
	 * @self: the interaction
	 *
	 * It was answered, cancelled, or withdrawn.  Emitted once, on the
	 * thread that did so; #AiInteraction:state says which.  What is
	 * showing it takes it down.
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_RESOLVED] = g_signal_new("resolved",
		G_TYPE_FROM_CLASS(klass), G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL,
		G_TYPE_NONE, 0);
}

static void
ai_interaction_init(AiInteraction *self)
{
	self->id = g_uuid_string_random();
	self->options = g_ptr_array_new_with_free_func(interaction_option_free);
	self->questions = g_ptr_array_new_with_free_func(
		interaction_question_free);
	g_mutex_init(&self->lock);
}

/* ================================================================
 * Building one
 * ================================================================ */

AiInteraction *
ai_interaction_new_internal(AiInteractionKind kind)
{
	AiInteraction *self = g_object_new(AI_TYPE_INTERACTION, NULL);

	self->kind = kind;
	return self;
}

/* @text as it can be shown: valid, and with nothing in it that hides. */
static gchar *
interaction_visible(const gchar *text, AiVisibleFlags flags, gboolean *hidden)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);

	return ai_visible_text(valid, flags, hidden);
}

void
ai_interaction_set_text_internal(
	AiInteraction     *self,
	AiInteractionText  which,
	const gchar       *text
){
	gsize max = which == AI_INTERACTION_TEXT_DIFF ? INTERACTION_DIFF_MAX
	                                              : INTERACTION_TEXT_MAX;
	gboolean hidden = FALSE;

	g_return_if_fail(AI_IS_INTERACTION(self));
	g_return_if_fail(which < AI_INTERACTION_N_TEXTS);

	g_clear_pointer(&self->texts[which], g_free);
	if (text == NULL || *text == '\0')
		return;
	self->texts[which] = interaction_visible(text,
		which == AI_INTERACTION_TEXT_TITLE || which == AI_INTERACTION_TEXT_AGENT ||
		which == AI_INTERACTION_TEXT_TOOL ? AI_VISIBLE_LINE
		: which == AI_INTERACTION_TEXT_DETAIL || which == AI_INTERACTION_TEXT_DIFF
		? AI_VISIBLE_PROSE : AI_VISIBLE_COMMAND, &hidden);
	/* Spelled out it is not what will be asked for the next time. */
	if (hidden && which != AI_INTERACTION_TEXT_TITLE &&
	    which != AI_INTERACTION_TEXT_DETAIL && which != AI_INTERACTION_TEXT_DIFF)
		self->unrepeatable = TRUE;
	if (strlen(self->texts[which]) > max)
	{
		gchar *valid = self->texts[which];
		gchar *end = g_utf8_find_prev_char(valid, valid + max + 1);

		/*
		 * Somebody is about to decide on this text, so they are told it
		 * is not all of it, and a cut command is never remembered: the
		 * part they did not see could be anything.
		 */
		*(end != NULL ? end : valid) = '\0';
		self->texts[which] = g_strconcat(valid,
			"\n[... cut here: too long to show]", NULL);
		g_free(valid);
		self->unrepeatable = TRUE;
	}
}

void
ai_interaction_add_option_internal(
	AiInteraction       *self,
	AiInteractionChoice  choice,
	const gchar         *label,
	const gchar         *engine_id
){
	InteractionOption *option;
	guint at;

	g_return_if_fail(AI_IS_INTERACTION(self));

	/* The first of a kind is the one: an answer names a kind. */
	if (ai_interaction_has_option(self, choice))
		return;
	option = g_new0(InteractionOption, 1);
	option->choice = choice;
	option->label = interaction_visible(label, AI_VISIBLE_LINE, NULL);
	option->engine_id = g_strdup(engine_id);

	/* In the order of the enum, whoever adds what: yes before no. */
	for (at = 0; at < self->options->len; at++)
		if (((InteractionOption *)g_ptr_array_index(self->options, at))->choice > choice)
			break;
	g_ptr_array_insert(self->options, (gint)at, option);
}

const gchar *
ai_interaction_definition_internal(AiInteraction *self)
{
	return self->texts[AI_INTERACTION_TEXT_DEFINITION];
}

static InteractionOption *
interaction_find_option(AiInteraction *self, AiInteractionChoice choice)
{
	guint i;

	for (i = 0; i < self->options->len; i++)
	{
		InteractionOption *option = g_ptr_array_index(self->options, i);

		if (option->choice == choice)
			return option;
	}
	return NULL;
}

const gchar *
ai_interaction_option_id_internal(
	AiInteraction       *self,
	AiInteractionChoice  choice
){
	InteractionOption *option = interaction_find_option(self, choice);

	return option != NULL ? option->engine_id : NULL;
}

guint
ai_interaction_add_question_internal(
	AiInteraction *self,
	const gchar   *id,
	const gchar   *header,
	const gchar   *text,
	gboolean       multiple,
	gboolean       free_text,
	gboolean       secret
){
	InteractionQuestion *question;

	g_return_val_if_fail(AI_IS_INTERACTION(self), 0);

	question = g_new0(InteractionQuestion, 1);
	question->id = g_strdup(id);
	question->header = interaction_visible(header, AI_VISIBLE_LINE, NULL);
	question->text = interaction_visible(text, AI_VISIBLE_PROSE, NULL);
	question->multiple = multiple;
	question->free_text = free_text;
	question->secret = secret;
	question->choices = g_ptr_array_new_with_free_func(question_choice_free);
	g_ptr_array_add(self->questions, question);
	if (secret)
		self->kind = AI_INTERACTION_SECRET;
	return self->questions->len - 1;
}

static InteractionQuestion *
interaction_question(AiInteraction *self, guint index)
{
	return index < self->questions->len
	       ? g_ptr_array_index(self->questions, index) : NULL;
}

void
ai_interaction_add_question_choice_internal(
	AiInteraction *self,
	guint          index,
	const gchar   *label,
	const gchar   *description
){
	InteractionQuestion *question;
	QuestionChoice *choice;

	g_return_if_fail(AI_IS_INTERACTION(self));

	question = interaction_question(self, index);
	if (question == NULL || label == NULL || *label == '\0' ||
	    question->choices->len >= INTERACTION_CHOICES_MAX)
		return;
	choice = g_new0(QuestionChoice, 1);
	choice->label = g_strdup(label);
	choice->description = g_strdup(description != NULL ? description : "");
	g_ptr_array_add(question->choices, choice);
}

const gchar *
ai_interaction_question_id_internal(AiInteraction *self, guint index)
{
	InteractionQuestion *question = interaction_question(self, index);

	return question != NULL ? question->id : NULL;
}

const gchar * const *
ai_interaction_answer_internal(AiInteraction *self, guint index)
{
	InteractionQuestion *question = interaction_question(self, index);

	return question != NULL ? (const gchar * const *)question->answer : NULL;
}

void
ai_interaction_set_plan_internal(AiInteraction *self, AiPlan *plan)
{
	g_return_if_fail(AI_IS_INTERACTION(self));

	g_set_object(&self->plan, plan);
}

void
ai_interaction_set_schema_internal(AiInteraction *self, JsonNode *schema)
{
	g_return_if_fail(AI_IS_INTERACTION(self));

	g_clear_pointer(&self->schema, json_node_unref);
	if (schema != NULL)
		self->schema = json_node_copy(schema);
}

JsonNode *
ai_interaction_form_internal(AiInteraction *self)
{
	return self->form;
}

void
ai_interaction_set_unrepeatable_internal(AiInteraction *self)
{
	self->unrepeatable = TRUE;
}

gboolean
ai_interaction_is_unrepeatable_internal(AiInteraction *self)
{
	return self->unrepeatable;
}

void
ai_interaction_set_real_internal(AiInteraction *self, const gchar *real)
{
	g_mutex_lock(&self->lock);
	if (self->real == NULL)
		self->real = g_strdup(real != NULL ? real : "");
	g_mutex_unlock(&self->lock);
}

const gchar *
ai_interaction_real_internal(AiInteraction *self)
{
	const gchar *real;

	g_mutex_lock(&self->lock);
	real = self->real;
	g_mutex_unlock(&self->lock);
	return real;
}

void
ai_interaction_set_resolver_internal(
	AiInteraction         *self,
	AiInteractionResolver  resolver,
	gpointer               user_data,
	GDestroyNotify         destroy
){
	g_return_if_fail(AI_IS_INTERACTION(self));
	g_return_if_fail(self->resolver == NULL);

	self->resolver = resolver;
	self->resolver_data = user_data;
	self->resolver_destroy = destroy;
}

/* ================================================================
 * Settling one
 * ================================================================ */

static gboolean
interaction_invalid(GError **error, const gchar *message)
{
	g_set_error_literal(error, AI_INTERACTION_ERROR,
	                    AI_INTERACTION_ERROR_INVALID, message);
	return FALSE;
}

static gboolean
interaction_closed(AiInteraction *self, GError **error)
{
	const gchar *why = ai_interaction_get_state(self) ==
		AI_INTERACTION_WITHDRAWN
		? "the turn that asked this is over"
		: "this was answered already";

	g_set_error_literal(error, AI_INTERACTION_ERROR,
	                    AI_INTERACTION_ERROR_CLOSED, why);
	return FALSE;
}

/*
 * interaction_settle:
 *
 * The one way out of PENDING.  Whoever gets here first wins; everybody
 * after hears FALSE.  Takes @form.  The resolver runs without the lock.
 */
static gboolean
interaction_settle(
	AiInteraction       *self,
	AiInteractionState   state,
	AiInteractionChoice  choice,
	const gchar         *feedback,
	JsonNode            *form
){
	AiInteractionResolver resolver;
	GDestroyNotify destroy;
	gpointer data;

	g_mutex_lock(&self->lock);
	if (self->state != AI_INTERACTION_PENDING)
	{
		g_mutex_unlock(&self->lock);
		g_clear_pointer(&form, json_node_unref);
		return FALSE;
	}
	self->choice = choice;
	self->feedback = feedback != NULL && *feedback != '\0'
		? g_utf8_make_valid(feedback, -1) : NULL;
	self->form = form;
	self->state = state;
	resolver = self->resolver;
	destroy = self->resolver_destroy;
	data = self->resolver_data;
	self->resolver = NULL;
	self->resolver_destroy = NULL;
	self->resolver_data = NULL;
	g_mutex_unlock(&self->lock);

	g_object_ref(self);
	if (resolver != NULL && state != AI_INTERACTION_WITHDRAWN)
		resolver(self, data);
	if (destroy != NULL)
		destroy(data);
	g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_STATE]);
	g_signal_emit(self, signals[SIGNAL_RESOLVED], 0);
	g_object_unref(self);

	return TRUE;
}

gboolean
ai_interaction_withdraw_internal(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	return interaction_settle(self, AI_INTERACTION_WITHDRAWN,
	                          AI_INTERACTION_CHOICE_NONE, NULL, NULL);
}

/**
 * ai_interaction_allow:
 * @self: an #AiInteraction of kind permission or plan
 * @choice: one of the allowing choices it offers
 * @error: return location
 *
 * Says yes.  @choice has to be one this interaction lists: a frontend
 * cannot grant more than the engine and ai-glib put on offer.
 *
 * Returns: whether the answer was taken
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_allow(
	AiInteraction        *self,
	AiInteractionChoice   choice,
	GError              **error
){
	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (choice != AI_INTERACTION_CHOICE_ALLOW_ONCE &&
	    choice != AI_INTERACTION_CHOICE_ALLOW_SESSION &&
	    choice != AI_INTERACTION_CHOICE_ALLOW_ALWAYS)
		return interaction_invalid(error, "that is not a way to allow it");
	if (!ai_interaction_has_option(self, choice))
		return interaction_invalid(error,
			"that choice is not offered for this request");
	if (!interaction_settle(self, AI_INTERACTION_ANSWERED, choice, NULL, NULL))
		return interaction_closed(self, error);
	return TRUE;
}

/**
 * ai_interaction_deny:
 * @self: an #AiInteraction
 * @feedback: (nullable): what to tell the agent
 * @error: return location
 *
 * Says no.  @feedback reaches the agent when the interaction offers
 * %AI_INTERACTION_CHOICE_DENY_FEEDBACK; otherwise it is kept on the
 * interaction and goes no further.  A question, a form or a secret can be
 * denied too: the agent hears that the person declined.
 *
 * Returns: whether the answer was taken
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_deny(
	AiInteraction  *self,
	const gchar    *feedback,
	GError        **error
){
	gboolean said = feedback != NULL && *feedback != '\0';

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (!interaction_settle(self, AI_INTERACTION_ANSWERED,
	                        said ? AI_INTERACTION_CHOICE_DENY_FEEDBACK
	                             : AI_INTERACTION_CHOICE_DENY,
	                        feedback, NULL))
		return interaction_closed(self, error);
	return TRUE;
}

/**
 * ai_interaction_set_answer:
 * @self: an #AiInteraction with questions
 * @index: which question, from 0
 * @values: (nullable) (array zero-terminated=1): the choices' labels, or
 *   the person's own words where the question takes them; %NULL to clear
 * @error: return location
 *
 * Sets the answer to one question without sending anything.  A value that
 * is not one of the choices is taken only by a question with free text,
 * and more than one only by a question that takes several.
 *
 * Returns: whether @values fits the question
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_set_answer(
	AiInteraction        *self,
	guint                 index,
	const gchar * const  *values,
	GError              **error
){
	InteractionQuestion *question;
	gboolean open;
	guint i;
	guint j;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	question = interaction_question(self, index);
	if (question == NULL)
		return interaction_invalid(error, "there is no such question");
	if (values != NULL && values[0] != NULL && values[1] != NULL &&
	    !question->multiple)
		return interaction_invalid(error, "this question takes one answer");

	for (i = 0; values != NULL && values[i] != NULL; i++)
	{
		gboolean listed = FALSE;

		for (j = 0; j < question->choices->len && !listed; j++)
		{
			QuestionChoice *choice = g_ptr_array_index(question->choices, j);

			listed = g_str_equal(choice->label, values[i]);
		}
		if (!listed && !question->free_text)
			return interaction_invalid(error,
				"that is not one of this question's choices");
		if (!g_utf8_validate(values[i], -1, NULL) ||
		    strlen(values[i]) > INTERACTION_ANSWER_MAX)
			return interaction_invalid(error,
				"the answer is too long or is not text");
	}

	g_mutex_lock(&self->lock);
	open = self->state == AI_INTERACTION_PENDING;
	if (open)
	{
		interaction_wipe_strv(question->answer);
		question->answer = g_strdupv((gchar **)values);
	}
	g_mutex_unlock(&self->lock);

	return open ? TRUE : interaction_closed(self, error);
}

/**
 * ai_interaction_submit:
 * @self: an #AiInteraction with questions
 * @error: return location
 *
 * Sends the answers.  Every question needs one.
 *
 * Returns: whether they were taken; on %AI_INTERACTION_ERROR_INVALID it is
 *   still open
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_submit(
	AiInteraction  *self,
	GError        **error
){
	guint i;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (ai_interaction_get_state(self) != AI_INTERACTION_PENDING)
		return interaction_closed(self, error);
	if (self->questions->len == 0)
		return interaction_invalid(error, "this asks no questions");

	for (i = 0; i < self->questions->len; i++)
	{
		InteractionQuestion *question = interaction_question(self, i);

		if (question->answer == NULL || question->answer[0] == NULL)
		{
			g_set_error(error, AI_INTERACTION_ERROR,
			            AI_INTERACTION_ERROR_INVALID,
			            "not answered yet: %s",
			            *question->text != '\0' ? question->text
			                                    : question->header);
			return FALSE;
		}
	}
	if (!interaction_settle(self, AI_INTERACTION_ANSWERED,
	                        AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL, NULL))
		return interaction_closed(self, error);
	return TRUE;
}

/* Whether @value is one of @options (strings, or {const} objects). */
static gboolean
form_value_listed(JsonArray *options, const gchar *value)
{
	guint i;

	for (i = 0; i < json_array_get_length(options); i++)
	{
		JsonObject *titled = ai_json_array_get_object(options, i);
		const gchar *option = titled != NULL
			? ai_json_get_string(titled, "const", NULL)
			: ai_json_array_get_string(options, i, NULL);

		if (g_strcmp0(option, value) == 0)
			return TRUE;
	}
	return FALSE;
}

/* The list a string (or an array's items) has to come from, or NULL. */
static JsonArray *
form_choices(JsonObject *schema)
{
	JsonArray *listed = ai_json_get_array(schema, "enum");

	if (listed == NULL)
		listed = ai_json_get_array(schema, "oneOf");
	if (listed == NULL)
		listed = ai_json_get_array(schema, "anyOf");
	return listed;
}

/*
 * One member against its schema: the flat subset elicitation allows
 * (string, number, integer, boolean, an enum, an array of enum values).
 * A type this does not know is passed: the server checks its own form.
 */
static gboolean
form_member_fits(JsonObject *schema, JsonNode *value)
{
	const gchar *type = ai_json_get_string(schema, "type", "");
	GType held = JSON_NODE_HOLDS_VALUE(value)
		? json_node_get_value_type(value) : G_TYPE_INVALID;

	if (g_str_equal(type, "string"))
	{
		JsonArray *listed = form_choices(schema);

		return held == G_TYPE_STRING &&
		       (listed == NULL ||
		        form_value_listed(listed, json_node_get_string(value)));
	}
	if (g_str_equal(type, "boolean"))
		return held == G_TYPE_BOOLEAN;
	if (g_str_equal(type, "integer"))
		return held == G_TYPE_INT64;
	if (g_str_equal(type, "number"))
		return held == G_TYPE_INT64 || held == G_TYPE_DOUBLE;
	if (g_str_equal(type, "array"))
	{
		JsonObject *items = ai_json_get_object(schema, "items");
		JsonArray *listed = items != NULL ? form_choices(items) : NULL;
		JsonArray *given;
		guint i;

		if (!JSON_NODE_HOLDS_ARRAY(value))
			return FALSE;
		given = json_node_get_array(value);
		for (i = 0; i < json_array_get_length(given); i++)
		{
			const gchar *one = ai_json_array_get_string(given, i, NULL);

			if (one == NULL ||
			    (listed != NULL && !form_value_listed(listed, one)))
				return FALSE;
		}
	}
	return TRUE;
}

/* The whole form.  Names the member that is wrong. */
static gboolean
form_check(JsonObject *schema, JsonObject *form, GError **error)
{
	JsonArray *required = ai_json_get_array(schema, "required");
	JsonObject *known = ai_json_get_object(schema, "properties");
	g_autoptr(GList) names = json_object_get_members(form);
	GList *l;
	guint i;

	for (i = 0; required != NULL && i < json_array_get_length(required); i++)
	{
		const gchar *name = ai_json_array_get_string(required, i, NULL);

		if (name != NULL && ai_json_get_node(form, name) == NULL)
		{
			g_set_error(error, AI_INTERACTION_ERROR,
			            AI_INTERACTION_ERROR_INVALID,
			            "\"%s\" is required", name);
			return FALSE;
		}
	}
	for (l = names; l != NULL; l = l->next)
	{
		JsonObject *member = ai_json_get_object(known, l->data);
		JsonNode *value = ai_json_get_node(form, l->data);

		if (member == NULL || value == NULL || form_member_fits(member, value))
			continue;
		g_set_error(error, AI_INTERACTION_ERROR, AI_INTERACTION_ERROR_INVALID,
		            "\"%s\" is not what the form asks for",
		            (const gchar *)l->data);
		return FALSE;
	}
	return TRUE;
}

/**
 * ai_interaction_submit_form:
 * @self: an #AiInteraction of kind elicitation
 * @json: (nullable): the filled-in form, a JSON object; %NULL for a page
 *   that was opened and has no form
 * @error: return location
 *
 * Sends the form, checked against the schema: required members are there
 * and each has the type and, where the schema lists them, one of the
 * values it asks for.
 *
 * Returns: whether it was taken; on %AI_INTERACTION_ERROR_INVALID it is
 *   still open
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_submit_form(
	AiInteraction  *self,
	const gchar    *json,
	GError        **error
){
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autoptr(JsonNode) form = NULL;
	JsonObject *object;
	GError *parse_error = NULL;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (self->kind != AI_INTERACTION_ELICITATION)
		return interaction_invalid(error, "this is not a form");
	if (json == NULL && self->schema != NULL)
		return interaction_invalid(error, "the form is empty");
	if (json != NULL)
	{
		if (!json_parser_load_from_data(parser, json, -1, &parse_error))
		{
			g_set_error(error, AI_INTERACTION_ERROR,
			            AI_INTERACTION_ERROR_INVALID,
			            "the form is not JSON: %s", parse_error->message);
			g_error_free(parse_error);
			return FALSE;
		}
		object = ai_json_root_object(parser);
		if (object == NULL)
			return interaction_invalid(error, "the form is not an object");
		if (self->schema != NULL && JSON_NODE_HOLDS_OBJECT(self->schema) &&
		    !form_check(json_node_get_object(self->schema), object, error))
			return FALSE;
		form = json_node_copy(json_parser_get_root(parser));
	}
	if (!interaction_settle(self, AI_INTERACTION_ANSWERED,
	                        AI_INTERACTION_CHOICE_ALLOW_ONCE, NULL,
	                        g_steal_pointer(&form)))
		return interaction_closed(self, error);
	return TRUE;
}

/**
 * ai_interaction_cancel:
 * @self: an #AiInteraction
 * @error: return location
 *
 * Closes it without answering.  The engine hears its protocol's own
 * "cancelled", which for most of them stops the turn; to refuse this one
 * thing and let the agent go on, use ai_interaction_deny().
 *
 * Returns: whether it was still open
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_cancel(
	AiInteraction  *self,
	GError        **error
){
	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (!interaction_settle(self, AI_INTERACTION_CANCELLED,
	                        AI_INTERACTION_CHOICE_NONE, NULL, NULL))
		return interaction_closed(self, error);
	return TRUE;
}

/**
 * ai_interaction_dismiss:
 * @self: an #AiInteraction
 *
 * Nobody is here to answer: refuse it and let the agent go on.  For a
 * frontend that took an interaction and then lost its person.
 *
 * Returns: whether it was still open
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_dismiss(AiInteraction *self)
{
	return ai_interaction_deny(self, NULL, NULL);
}

/* ================================================================
 * Reading one
 * ================================================================ */

/**
 * ai_interaction_get_kind:
 * @self: an #AiInteraction
 *
 * Returns: what is being asked
 *
 * Since: 0.32.0
 */
AiInteractionKind
ai_interaction_get_kind(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), AI_INTERACTION_PERMISSION);

	return self->kind;
}

/**
 * ai_interaction_get_id:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none): a name for it, unique in this process
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_id(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->id;
}

/**
 * ai_interaction_get_title:
 * @self: an #AiInteraction
 *
 * What is asked, in one line.
 *
 * Returns: (transfer none): the line, never %NULL
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_title(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_TITLE] != NULL
	       ? self->texts[AI_INTERACTION_TEXT_TITLE]
	       : "The agent is waiting for an answer";
}

/**
 * ai_interaction_get_detail:
 * @self: an #AiInteraction
 *
 * What the engine said about why it asks, or about anything the request
 * grants beyond the command or file shown.  Show it.
 *
 * Returns: (transfer none) (nullable): the text
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_detail(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_DETAIL];
}

/**
 * ai_interaction_get_source:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the provider that asks, by its
 *   canonical name ("codex-cli", "claude-code"), or "local" for a tool
 *   ai-glib runs itself
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_source(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_SOURCE];
}

/**
 * ai_interaction_get_agent:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): which subagent asks; %NULL for the
 *   conversation's own
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_agent(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_AGENT];
}

/**
 * ai_interaction_get_tool:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the tool, as the engine names it
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_tool(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_TOOL];
}

/**
 * ai_interaction_get_tool_use_id:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the id of the tool call it is
 *   about, as its events carry it
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_tool_use_id(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_TOOL_USE_ID];
}

/**
 * ai_interaction_get_command:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the command line it wants to run,
 *   whole
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_command(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_COMMAND];
}

/**
 * ai_interaction_get_target:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the file, page or host it is about;
 *   one per line when there are several
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_target(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_TARGET];
}

/**
 * ai_interaction_get_cwd:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the directory it would run in
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_cwd(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_CWD];
}

/**
 * ai_interaction_get_diff:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): what it would change, as a unified
 *   diff or the nearest the engine gives
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_diff(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_DIFF];
}

/**
 * ai_interaction_get_url:
 * @self: an #AiInteraction
 *
 * The page an elicitation wants opened.  Show all of it and open it only
 * when the person says so; it came from an MCP server.
 *
 * Returns: (transfer none) (nullable): the address
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_url(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->texts[AI_INTERACTION_TEXT_URL];
}

/**
 * ai_interaction_get_plan:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): the plan put forward, for kind plan
 *
 * Since: 0.32.0
 */
AiPlan *
ai_interaction_get_plan(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->plan;
}

/**
 * ai_interaction_dup_schema:
 * @self: an #AiInteraction
 *
 * The form an elicitation wants filled in: a flat JSON Schema object whose
 * members are strings, numbers, booleans and lists of values.
 *
 * Returns: (transfer full) (nullable): the schema as JSON
 *
 * Since: 0.32.0
 */
gchar *
ai_interaction_dup_schema(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	return self->schema != NULL ? json_to_string(self->schema, FALSE) : NULL;
}

/**
 * ai_interaction_get_n_options:
 * @self: an #AiInteraction
 *
 * Returns: how many answers a permission or a plan offers
 *
 * Since: 0.32.0
 */
guint
ai_interaction_get_n_options(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), 0);

	return self->options->len;
}

/**
 * ai_interaction_get_option:
 * @self: an #AiInteraction
 * @index: which option, from 0
 * @choice: (out) (optional): what it means
 * @label: (out) (optional) (transfer none): what to write on the button;
 *   for a lasting answer it says exactly what will be remembered
 *
 * Returns: whether there is such an option
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_get_option(
	AiInteraction        *self,
	guint                 index,
	AiInteractionChoice  *choice,
	const gchar         **label
){
	InteractionOption *option;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	if (index >= self->options->len)
		return FALSE;
	option = g_ptr_array_index(self->options, index);
	if (choice != NULL)
		*choice = option->choice;
	if (label != NULL)
		*label = option->label;
	return TRUE;
}

/**
 * ai_interaction_has_option:
 * @self: an #AiInteraction
 * @choice: an #AiInteractionChoice
 *
 * Returns: whether @choice is on offer
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_has_option(
	AiInteraction       *self,
	AiInteractionChoice  choice
){
	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	return interaction_find_option(self, choice) != NULL;
}

/**
 * ai_interaction_get_n_questions:
 * @self: an #AiInteraction
 *
 * Returns: how many questions it asks
 *
 * Since: 0.32.0
 */
guint
ai_interaction_get_n_questions(AiInteraction *self)
{
	g_return_val_if_fail(AI_IS_INTERACTION(self), 0);

	return self->questions->len;
}

/**
 * ai_interaction_get_question:
 * @self: an #AiInteraction
 * @index: which question, from 0
 * @header: (out) (optional) (transfer none): a word or two for a tab
 * @text: (out) (optional) (transfer none): the question
 * @multiple: (out) (optional): whether several choices may be picked
 * @free_text: (out) (optional): whether the person's own words are taken
 * @secret: (out) (optional): whether what is typed must not be shown
 *
 * Returns: whether there is such a question
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_get_question(
	AiInteraction  *self,
	guint           index,
	const gchar   **header,
	const gchar   **text,
	gboolean       *multiple,
	gboolean       *free_text,
	gboolean       *secret
){
	InteractionQuestion *question;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	question = interaction_question(self, index);
	if (question == NULL)
		return FALSE;
	if (header != NULL)
		*header = question->header;
	if (text != NULL)
		*text = question->text;
	if (multiple != NULL)
		*multiple = question->multiple;
	if (free_text != NULL)
		*free_text = question->free_text;
	if (secret != NULL)
		*secret = question->secret;
	return TRUE;
}

/**
 * ai_interaction_get_n_question_choices:
 * @self: an #AiInteraction
 * @index: which question, from 0
 *
 * Returns: how many choices it lists
 *
 * Since: 0.32.0
 */
guint
ai_interaction_get_n_question_choices(
	AiInteraction *self,
	guint          index
){
	InteractionQuestion *question;

	g_return_val_if_fail(AI_IS_INTERACTION(self), 0);

	question = interaction_question(self, index);
	return question != NULL ? question->choices->len : 0;
}

/**
 * ai_interaction_get_question_choice:
 * @self: an #AiInteraction
 * @index: which question, from 0
 * @choice: which of its choices, from 0
 * @label: (out) (optional) (transfer none): the choice; this is the value
 *   ai_interaction_set_answer() takes
 * @description: (out) (optional) (transfer none): more about it
 *
 * Returns: whether there is such a choice
 *
 * Since: 0.32.0
 */
gboolean
ai_interaction_get_question_choice(
	AiInteraction  *self,
	guint           index,
	guint           choice,
	const gchar   **label,
	const gchar   **description
){
	InteractionQuestion *question;
	QuestionChoice *found;

	g_return_val_if_fail(AI_IS_INTERACTION(self), FALSE);

	question = interaction_question(self, index);
	if (question == NULL || choice >= question->choices->len)
		return FALSE;
	found = g_ptr_array_index(question->choices, choice);
	if (label != NULL)
		*label = found->label;
	if (description != NULL)
		*description = found->description;
	return TRUE;
}

/**
 * ai_interaction_get_state:
 * @self: an #AiInteraction
 *
 * Returns: whether it still waits, and if not, how it ended
 *
 * Since: 0.32.0
 */
AiInteractionState
ai_interaction_get_state(AiInteraction *self)
{
	AiInteractionState state;

	g_return_val_if_fail(AI_IS_INTERACTION(self), AI_INTERACTION_WITHDRAWN);

	g_mutex_lock(&self->lock);
	state = self->state;
	g_mutex_unlock(&self->lock);
	return state;
}

/**
 * ai_interaction_get_choice:
 * @self: an #AiInteraction
 *
 * Returns: what was chosen; %AI_INTERACTION_CHOICE_NONE while it waits and
 *   when it was never answered
 *
 * Since: 0.32.0
 */
AiInteractionChoice
ai_interaction_get_choice(AiInteraction *self)
{
	AiInteractionChoice choice;

	g_return_val_if_fail(AI_IS_INTERACTION(self), AI_INTERACTION_CHOICE_NONE);

	g_mutex_lock(&self->lock);
	choice = self->choice;
	g_mutex_unlock(&self->lock);
	return choice;
}

/**
 * ai_interaction_get_feedback:
 * @self: an #AiInteraction
 *
 * Returns: (transfer none) (nullable): what was said with a refusal
 *
 * Since: 0.32.0
 */
const gchar *
ai_interaction_get_feedback(AiInteraction *self)
{
	const gchar *feedback;

	g_return_val_if_fail(AI_IS_INTERACTION(self), NULL);

	g_mutex_lock(&self->lock);
	feedback = self->feedback;
	g_mutex_unlock(&self->lock);
	return feedback;
}
