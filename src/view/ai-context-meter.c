/*
 * ai-context-meter.c - How full the model's context window is
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Two numbers, where each came from, and the one way to say them.  A number
 * nobody knows is -1 and is said to be unknown; an estimate says "about".
 */

#include "config.h"

#include "view/ai-context-meter.h"

#define CONTEXT_NEAR 0.75
#define CONTEXT_FULL 0.90

struct _AiContextMeter
{
	GObject          parent_instance;
	gint64           tokens;	/* -1: unknown */
	gint64           window;	/* -1: unknown */
	AiContextSource  tokens_source;
	AiContextSource  window_source;
	gdouble          threshold;	/* 0: no mark */
};

enum { PROP_0, PROP_TOKENS, PROP_WINDOW, PROP_SHARE, PROP_LEVEL, PROP_THRESHOLD, PROP_TEXT, N_PROPS };

static GParamSpec *properties[N_PROPS];
static guint       changed_signal;

/**
 * AiContextMeter:
 *
 * How much of a model's window is in use, as one line every client shows.
 */
G_DEFINE_FINAL_TYPE(AiContextMeter, ai_context_meter, G_TYPE_OBJECT)

GType
ai_context_level_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
	{
		static const GEnumValue values[] = {
			{ AI_CONTEXT_UNKNOWN, "AI_CONTEXT_UNKNOWN", "unknown" },
			{ AI_CONTEXT_FINE, "AI_CONTEXT_FINE", "fine" },
			{ AI_CONTEXT_NEAR, "AI_CONTEXT_NEAR", "near" },
			{ AI_CONTEXT_FULL, "AI_CONTEXT_FULL", "full" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type_id, g_enum_register_static("AiContextLevel", values));
	}
	return type_id;
}

GType
ai_context_source_get_type(void)
{
	static gsize type_id = 0;

	if (g_once_init_enter(&type_id))
	{
		static const GEnumValue values[] = {
			{ AI_CONTEXT_SOURCE_UNKNOWN, "AI_CONTEXT_SOURCE_UNKNOWN", "unknown" },
			{ AI_CONTEXT_SOURCE_PROVIDER, "AI_CONTEXT_SOURCE_PROVIDER", "provider" },
			{ AI_CONTEXT_SOURCE_ESTIMATE, "AI_CONTEXT_SOURCE_ESTIMATE", "estimate" },
			{ AI_CONTEXT_SOURCE_CATALOG, "AI_CONTEXT_SOURCE_CATALOG", "catalog" },
			{ AI_CONTEXT_SOURCE_HOST, "AI_CONTEXT_SOURCE_HOST", "host" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type_id, g_enum_register_static("AiContextSource", values));
	}
	return type_id;
}

/**
 * ai_context_level_to_string:
 * @level: an #AiContextLevel
 *
 * Returns: a word for it, such as a style class
 *
 * Since: 0.33.0
 */
const gchar *
ai_context_level_to_string(AiContextLevel level)
{
	switch (level)
	{
	case AI_CONTEXT_FINE: return "fine";
	case AI_CONTEXT_NEAR: return "near";
	case AI_CONTEXT_FULL: return "full";
	case AI_CONTEXT_UNKNOWN:
	default: return "unknown";
	}
}

/**
 * ai_context_source_to_string:
 * @source: an #AiContextSource
 *
 * Returns: where a number came from, in words
 *
 * Since: 0.33.0
 */
const gchar *
ai_context_source_to_string(AiContextSource source)
{
	switch (source)
	{
	case AI_CONTEXT_SOURCE_PROVIDER: return "reported by the provider";
	case AI_CONTEXT_SOURCE_ESTIMATE: return "estimated from the length of the text";
	case AI_CONTEXT_SOURCE_CATALOG: return "from the model catalog";
	case AI_CONTEXT_SOURCE_HOST: return "set by the application";
	case AI_CONTEXT_SOURCE_UNKNOWN:
	default: return "unknown";
	}
}

static void
ai_context_meter_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiContextMeter *self = AI_CONTEXT_METER(object);

	switch (id)
	{
	case PROP_TOKENS: g_value_set_int64(value, self->tokens); break;
	case PROP_WINDOW: g_value_set_int64(value, self->window); break;
	case PROP_SHARE: g_value_set_double(value, ai_context_meter_get_share(self)); break;
	case PROP_LEVEL: g_value_set_enum(value, ai_context_meter_get_level(self)); break;
	case PROP_THRESHOLD: g_value_set_double(value, self->threshold); break;
	case PROP_TEXT: g_value_take_string(value, ai_context_meter_dup_text(self)); break;
	default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec); break;
	}
}

static void
ai_context_meter_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	if (id == PROP_THRESHOLD)
		ai_context_meter_set_threshold(AI_CONTEXT_METER(object), g_value_get_double(value));
	else
		G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
}

static void
ai_context_meter_class_init(AiContextMeterClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);

	object_class->get_property = ai_context_meter_get_property;
	object_class->set_property = ai_context_meter_set_property;

	/**
	 * AiContextMeter:tokens:
	 *
	 * How many tokens are in the context, or -1 when that is not known.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_TOKENS] = g_param_spec_int64("tokens", "Tokens", "Tokens in use, or -1",
		-1, G_MAXINT64, -1, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiContextMeter:window:
	 *
	 * How many the model can have, or -1 when that is not known.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_WINDOW] = g_param_spec_int64("window", "Window", "The context window, or -1",
		-1, G_MAXINT64, -1, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiContextMeter:share:
	 *
	 * The part of the window in use, from 0 to 1, or -1.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_SHARE] = g_param_spec_double("share", "Share", "Part in use, or -1",
		-1.0, 1.0, -1.0, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiContextMeter:level:
	 *
	 * How worried to look.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_LEVEL] = g_param_spec_enum("level", "Level", "How full it is",
		AI_TYPE_CONTEXT_LEVEL, AI_CONTEXT_UNKNOWN,
		G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	/**
	 * AiContextMeter:threshold:
	 *
	 * The share at which the history is compacted, for a mark on the
	 * meter, or 0 for none.
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_THRESHOLD] = g_param_spec_double("threshold", "Threshold",
		"Where compaction begins, or 0", 0.0, 1.0, 0.0,
		G_PARAM_READWRITE | G_PARAM_EXPLICIT_NOTIFY | G_PARAM_STATIC_STRINGS);
	/**
	 * AiContextMeter:text:
	 *
	 * ai_context_meter_dup_text().
	 *
	 * Since: 0.33.0
	 */
	properties[PROP_TEXT] = g_param_spec_string("text", "Text", "The line to show",
		NULL, G_PARAM_READABLE | G_PARAM_STATIC_STRINGS);
	g_object_class_install_properties(object_class, N_PROPS, properties);

	/**
	 * AiContextMeter::changed:
	 * @self: the meter
	 *
	 * Draw it again.
	 *
	 * Since: 0.33.0
	 */
	changed_signal = g_signal_new("changed", G_TYPE_FROM_CLASS(klass),
		G_SIGNAL_RUN_LAST, 0, NULL, NULL, NULL, G_TYPE_NONE, 0);
}

static void
ai_context_meter_init(AiContextMeter *self)
{
	self->tokens = -1;
	self->window = -1;
}

/**
 * ai_context_meter_new:
 *
 * A meter that knows nothing yet.  A conversation has one of its own:
 * ai_conversation_get_context_meter().
 *
 * Returns: (transfer full): a new #AiContextMeter
 *
 * Since: 0.33.0
 */
AiContextMeter *
ai_context_meter_new(void)
{
	return g_object_new(AI_TYPE_CONTEXT_METER, NULL);
}

static void
meter_changed(AiContextMeter *self)
{
	guint i;

	g_object_freeze_notify(G_OBJECT(self));
	for (i = PROP_TOKENS; i < N_PROPS; i++)
		g_object_notify_by_pspec(G_OBJECT(self), properties[i]);
	g_object_thaw_notify(G_OBJECT(self));
	g_signal_emit(self, changed_signal, 0);
}

/**
 * ai_context_meter_get_tokens:
 * @self: an #AiContextMeter
 *
 * Returns: how many tokens are in the context, or -1 for unknown
 *
 * Since: 0.33.0
 */
gint64
ai_context_meter_get_tokens(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), -1);

	return self->tokens;
}

/**
 * ai_context_meter_get_tokens_source:
 * @self: an #AiContextMeter
 *
 * Returns: where the number of tokens came from
 *
 * Since: 0.33.0
 */
AiContextSource
ai_context_meter_get_tokens_source(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), AI_CONTEXT_SOURCE_UNKNOWN);

	return self->tokens_source;
}

/**
 * ai_context_meter_set_tokens:
 * @self: an #AiContextMeter
 * @tokens: how many are in the context, or -1 for unknown
 * @source: who says so
 *
 * Says how many tokens are in the context, and who says so.
 *
 * Since: 0.33.0
 */
void
ai_context_meter_set_tokens(
	AiContextMeter  *self,
	gint64           tokens,
	AiContextSource  source
){
	g_return_if_fail(AI_IS_CONTEXT_METER(self));

	if (tokens < 0)
	{
		tokens = -1;
		source = AI_CONTEXT_SOURCE_UNKNOWN;
	}
	if (self->tokens == tokens && self->tokens_source == source)
		return;
	self->tokens = tokens;
	self->tokens_source = source;
	meter_changed(self);
}

/**
 * ai_context_meter_get_window:
 * @self: an #AiContextMeter
 *
 * Returns: how many tokens the model can have, or -1 for unknown
 *
 * Since: 0.33.0
 */
gint64
ai_context_meter_get_window(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), -1);

	return self->window;
}

/**
 * ai_context_meter_get_window_source:
 * @self: an #AiContextMeter
 *
 * Returns: where the window came from
 *
 * Since: 0.33.0
 */
AiContextSource
ai_context_meter_get_window_source(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), AI_CONTEXT_SOURCE_UNKNOWN);

	return self->window_source;
}

/**
 * ai_context_meter_set_window:
 * @self: an #AiContextMeter
 * @window: how many tokens the model can have; 0 or less for unknown
 * @source: who says so
 *
 * Says how many tokens the model can have in context, and who says so.
 *
 * Since: 0.33.0
 */
void
ai_context_meter_set_window(
	AiContextMeter  *self,
	gint64           window,
	AiContextSource  source
){
	g_return_if_fail(AI_IS_CONTEXT_METER(self));

	if (window <= 0)
	{
		window = -1;
		source = AI_CONTEXT_SOURCE_UNKNOWN;
	}
	if (self->window == window && self->window_source == source)
		return;
	self->window = window;
	self->window_source = source;
	meter_changed(self);
}

/**
 * ai_context_meter_get_threshold:
 * @self: an #AiContextMeter
 *
 * Returns: the share at which the history is compacted, or 0 for none
 *
 * Since: 0.33.0
 */
gdouble
ai_context_meter_get_threshold(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), 0.0);

	return self->threshold;
}

/**
 * ai_context_meter_set_threshold:
 * @self: an #AiContextMeter
 * @share: from 0 to 1; 0 for no mark
 *
 * Says at which share of the window the history is compacted, for the text
 * to name it.
 *
 * Since: 0.33.0
 */
void
ai_context_meter_set_threshold(
	AiContextMeter *self,
	gdouble         share
){
	g_return_if_fail(AI_IS_CONTEXT_METER(self));

	share = CLAMP(share, 0.0, 1.0);
	if (self->threshold == share)
		return;
	self->threshold = share;
	meter_changed(self);
}

/**
 * ai_context_meter_get_share:
 * @self: an #AiContextMeter
 *
 * Returns: the part of the window in use, never more than 1, or -1 when
 *   either number is unknown
 *
 * Since: 0.33.0
 */
gdouble
ai_context_meter_get_share(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), -1.0);

	if (self->tokens < 0 || self->window <= 0)
		return -1.0;
	return MIN((gdouble)self->tokens / (gdouble)self->window, 1.0);
}

/**
 * ai_context_meter_get_remaining:
 * @self: an #AiContextMeter
 *
 * Returns: how many tokens still fit, or -1 when that is not known
 *
 * Since: 0.33.0
 */
gint64
ai_context_meter_get_remaining(AiContextMeter *self)
{
	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), -1);

	if (self->tokens < 0 || self->window <= 0)
		return -1;
	return MAX(self->window - self->tokens, 0);
}

/**
 * ai_context_meter_get_level:
 * @self: an #AiContextMeter
 *
 * Returns: how worried to look
 *
 * Since: 0.33.0
 */
AiContextLevel
ai_context_meter_get_level(AiContextMeter *self)
{
	gdouble share;

	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), AI_CONTEXT_UNKNOWN);

	share = ai_context_meter_get_share(self);
	if (share < 0.0)
		return AI_CONTEXT_UNKNOWN;
	if (share >= CONTEXT_FULL)
		return AI_CONTEXT_FULL;
	if (share >= CONTEXT_NEAR || (self->threshold > 0.0 && share >= self->threshold))
		return AI_CONTEXT_NEAR;
	return AI_CONTEXT_FINE;
}

/* "950", "42k", "1.2M": three figures at most, and never 0 for some. */
static gchar *
format_tokens(gint64 tokens)
{
	if (tokens < 1000)
		return g_strdup_printf("%" G_GINT64_FORMAT, tokens);
	if (tokens < 9950)
		return g_strdup_printf("%.1fk", (gdouble)tokens / 1000.0);
	if (tokens < 999500)
		return g_strdup_printf("%.0fk", (gdouble)tokens / 1000.0);
	if (tokens % 1000000 == 0)
		return g_strdup_printf("%" G_GINT64_FORMAT "M", tokens / 1000000);
	return g_strdup_printf("%.1fM", (gdouble)tokens / 1000000.0);
}

/* Rounding says neither "nothing" of something nor "all" of most. */
static gchar *
format_share(gdouble share)
{
	if (share <= 0.0)
		return g_strdup("0%");
	if (share < 0.01)
		return g_strdup("<1%");
	if (share > 0.99 && share < 1.0)
		return g_strdup(">99%");
	return g_strdup_printf("%.0f%%", share * 100.0);
}

/**
 * ai_context_meter_dup_text:
 * @self: an #AiContextMeter
 *
 * The one line every client shows.
 *
 * Returns: (transfer full): "42k of 200k tokens (21%)"; "about 42k" for an
 *   estimate; "42k tokens, window unknown"; or "Context unknown"
 *
 * Since: 0.33.0
 */
gchar *
ai_context_meter_dup_text(AiContextMeter *self)
{
	g_autofree gchar *tokens = NULL;
	g_autofree gchar *window = NULL;
	g_autofree gchar *share = NULL;
	const gchar *about;

	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), NULL);

	if (self->tokens < 0)
	{
		if (self->window <= 0)
			return g_strdup("Context unknown");
		window = format_tokens(self->window);
		return g_strdup_printf("Context unknown, of %s tokens", window);
	}

	about = self->tokens_source == AI_CONTEXT_SOURCE_ESTIMATE ? "about " : "";
	tokens = format_tokens(self->tokens);
	if (self->window <= 0)
		return g_strdup_printf("%s%s tokens, window unknown", about, tokens);
	window = format_tokens(self->window);
	share = format_share(ai_context_meter_get_share(self));
	return g_strdup_printf("%s%s of %s tokens (%s)", about, tokens, window, share);
}

/**
 * ai_context_meter_dup_short_text:
 * @self: an #AiContextMeter
 *
 * For a status line: "21%", "~21%" for an estimate, "42k" without a window.
 *
 * Returns: (transfer full) (nullable): the text, or %NULL to show nothing
 *
 * Since: 0.33.0
 */
gchar *
ai_context_meter_dup_short_text(AiContextMeter *self)
{
	g_autofree gchar *what = NULL;

	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), NULL);

	if (self->tokens < 0)
		return NULL;
	what = self->window > 0 ? format_share(ai_context_meter_get_share(self))
	                        : format_tokens(self->tokens);
	return g_strconcat(self->tokens_source == AI_CONTEXT_SOURCE_ESTIMATE ? "~" : "",
	                   what, NULL);
}

/**
 * ai_context_meter_dup_details:
 * @self: an #AiContextMeter
 *
 * What a tooltip or `/context` shows: the line, where each number came
 * from, what is left, and where compaction begins.
 *
 * Returns: (transfer full): a few lines
 *
 * Since: 0.33.0
 */
gchar *
ai_context_meter_dup_details(AiContextMeter *self)
{
	g_autofree gchar *text = NULL;
	GString *out;

	g_return_val_if_fail(AI_IS_CONTEXT_METER(self), NULL);

	text = ai_context_meter_dup_text(self);
	out = g_string_new(text);
	if (self->tokens >= 0)
		g_string_append_printf(out, "\nIn use: %s",
			ai_context_source_to_string(self->tokens_source));
	if (self->window > 0)
		g_string_append_printf(out, "\nWindow: %s",
			ai_context_source_to_string(self->window_source));
	if (self->tokens >= 0 && self->window > 0)
	{
		g_autofree gchar *left = format_tokens(ai_context_meter_get_remaining(self));

		g_string_append_printf(out, "\nLeft: %s tokens", left);
	}
	if (self->threshold > 0.0 && self->window > 0)
	{
		g_autofree gchar *at = format_tokens(
			(gint64)(self->threshold * (gdouble)self->window));

		g_string_append_printf(out, "\nCompacted at: %s tokens (%.0f%%)", at,
		                       self->threshold * 100.0);
	}
	return g_string_free(out, FALSE);
}
