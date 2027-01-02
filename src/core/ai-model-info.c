/*
 * ai-model-info.c - What is known about one model of one provider
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-model-info-private.h"

/**
 * AiModelInfo:
 *
 * One model.
 */
G_DEFINE_BOXED_TYPE(AiModelInfo, ai_model_info, ai_model_info_ref,
                    ai_model_info_unref)

GType
ai_model_status_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ AI_MODEL_STATUS_UNKNOWN, "AI_MODEL_STATUS_UNKNOWN", "unknown" },
			{ AI_MODEL_STATUS_CURRENT, "AI_MODEL_STATUS_CURRENT", "current" },
			{ AI_MODEL_STATUS_PREVIEW, "AI_MODEL_STATUS_PREVIEW", "preview" },
			{ AI_MODEL_STATUS_DEPRECATED, "AI_MODEL_STATUS_DEPRECATED", "deprecated" },
			{ AI_MODEL_STATUS_RETIRED, "AI_MODEL_STATUS_RETIRED", "retired" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type, g_enum_register_static("AiModelStatus", values));
	}

	return type;
}

GType
ai_model_origin_get_type(void)
{
	static gsize type = 0;

	if (g_once_init_enter(&type))
	{
		static const GEnumValue values[] = {
			{ AI_MODEL_ORIGIN_SHIPPED, "AI_MODEL_ORIGIN_SHIPPED", "shipped" },
			{ AI_MODEL_ORIGIN_USER, "AI_MODEL_ORIGIN_USER", "user" },
			{ AI_MODEL_ORIGIN_LIVE, "AI_MODEL_ORIGIN_LIVE", "live" },
			{ 0, NULL, NULL }
		};

		g_once_init_leave(&type, g_enum_register_static("AiModelOrigin", values));
	}

	return type;
}

/**
 * ai_model_status_to_string:
 * @status: an #AiModelStatus
 *
 * Returns: (transfer none): the word models.yaml uses for it
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_status_to_string(AiModelStatus status)
{
	switch (status)
	{
		case AI_MODEL_STATUS_CURRENT:    return "current";
		case AI_MODEL_STATUS_PREVIEW:    return "preview";
		case AI_MODEL_STATUS_DEPRECATED: return "deprecated";
		case AI_MODEL_STATUS_RETIRED:    return "retired";
		case AI_MODEL_STATUS_UNKNOWN:
		default:                         return "unknown";
	}
}

AiModelInfo *
ai_model_info_new_internal(
	const gchar   *provider,
	const gchar   *id,
	AiModelOrigin  origin
){
	AiModelInfo *self = g_atomic_rc_box_new0(AiModelInfo);

	self->provider = g_strdup(provider);
	self->id = g_strdup(id);
	self->origin = origin;
	self->listed = AI_TRI_UNSET;

	return self;
}

AiModelInfo *
ai_model_info_copy_internal(const AiModelInfo *from)
{
	AiModelInfo *self =
		ai_model_info_new_internal(from->provider, from->id, from->origin);

	self->name = g_strdup(from->name);
	self->aliases = g_strdupv(from->aliases);
	self->context_window = from->context_window;
	self->max_output = from->max_output;
	self->input = g_strdupv(from->input);
	self->output = g_strdupv(from->output);
	self->efforts = g_strdupv(from->efforts);
	self->default_effort = g_strdup(from->default_effort);
	self->status = from->status;
	self->replacement = g_strdup(from->replacement);
	self->source = g_strdup(from->source);
	self->is_default = from->is_default;
	self->listed = from->listed;

	return self;
}

static void
take_text(gchar **into, const gchar *text)
{
	if (text != NULL)
	{
		g_free(*into);
		*into = g_strdup(text);
	}
}

static void
take_list(gchar ***into, gchar **list)
{
	if (list != NULL)
	{
		g_strfreev(*into);
		*into = g_strdupv(list);
	}
}

AiModelInfo *
ai_model_info_merge_internal(const AiModelInfo *base, const AiModelInfo *over)
{
	AiModelInfo *self = ai_model_info_copy_internal(base);

	take_text(&self->name, over->name);
	take_list(&self->aliases, over->aliases);
	take_list(&self->input, over->input);
	take_list(&self->output, over->output);
	take_list(&self->efforts, over->efforts);
	take_text(&self->default_effort, over->default_effort);
	take_text(&self->replacement, over->replacement);
	take_text(&self->source, over->source);
	if (over->context_window > 0)
		self->context_window = over->context_window;
	if (over->max_output > 0)
		self->max_output = over->max_output;
	if (over->status != AI_MODEL_STATUS_UNKNOWN)
		self->status = over->status;
	if (over->is_default)
		self->is_default = TRUE;
	if (over->listed != AI_TRI_UNSET)
		self->listed = over->listed;

	return self;
}

static void
info_clear(gpointer data)
{
	AiModelInfo *self = data;

	g_free(self->provider);
	g_free(self->id);
	g_free(self->name);
	g_strfreev(self->aliases);
	g_strfreev(self->input);
	g_strfreev(self->output);
	g_strfreev(self->efforts);
	g_free(self->default_effort);
	g_free(self->replacement);
	g_free(self->source);
}

/**
 * ai_model_info_ref:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer full): @self
 *
 * Since: 0.33.0
 */
AiModelInfo *
ai_model_info_ref(AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);

	return g_atomic_rc_box_acquire(self);
}

/**
 * ai_model_info_unref:
 * @self: (transfer full): an #AiModelInfo
 *
 * Since: 0.33.0
 */
void
ai_model_info_unref(AiModelInfo *self)
{
	g_return_if_fail(self != NULL);

	g_atomic_rc_box_release_full(self, info_clear);
}

/**
 * ai_model_info_get_provider:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none): the provider's canonical name
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_provider(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->provider;
}

/**
 * ai_model_info_get_id:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none): the id to send
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_id(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->id;
}

/**
 * ai_model_info_get_name:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none): the name to show; the id when it has no other
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_name(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->name != NULL ? self->name : self->id;
}

/**
 * ai_model_info_get_aliases:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): other names
 *   the provider takes for it
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_model_info_get_aliases(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->aliases;
}

/**
 * ai_model_info_get_context_window:
 * @self: an #AiModelInfo
 *
 * Returns: how many tokens the model can have in context, or 0 when
 *   nothing states it
 *
 * Since: 0.33.0
 */
gint64
ai_model_info_get_context_window(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, 0);
	return self->context_window;
}

/**
 * ai_model_info_get_max_output:
 * @self: an #AiModelInfo
 *
 * Returns: how many tokens it can write in one answer, or 0 when nothing
 *   states it
 *
 * Since: 0.33.0
 */
gint64
ai_model_info_get_max_output(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, 0);
	return self->max_output;
}

/**
 * ai_model_info_get_input_modalities:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): `text`,
 *   `image`, `audio`, `video`, `document`; %NULL when nothing states them
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_model_info_get_input_modalities(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->input;
}

/**
 * ai_model_info_get_output_modalities:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): what it
 *   writes; %NULL when nothing states it
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_model_info_get_output_modalities(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->output;
}

/**
 * ai_model_info_get_efforts:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (array zero-terminated=1) (nullable): the
 *   reasoning efforts it takes, lowest first, in the provider's own words;
 *   %NULL when nothing states them
 *
 * Since: 0.33.0
 */
const gchar * const *
ai_model_info_get_efforts(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return (const gchar * const *)self->efforts;
}

/**
 * ai_model_info_get_default_effort:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (nullable): the effort used when none is sent
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_default_effort(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->default_effort;
}

/**
 * ai_model_info_get_status:
 * @self: an #AiModelInfo
 *
 * Returns: where the model is in its life
 *
 * Since: 0.33.0
 */
AiModelStatus
ai_model_info_get_status(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, AI_MODEL_STATUS_UNKNOWN);
	return self->status;
}

/**
 * ai_model_info_get_replacement:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (nullable): the model its provider says to use
 *   instead
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_replacement(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->replacement;
}

/**
 * ai_model_info_get_source:
 * @self: an #AiModelInfo
 *
 * Returns: (transfer none) (nullable): the page or program the figures are
 *   from
 *
 * Since: 0.33.0
 */
const gchar *
ai_model_info_get_source(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, NULL);
	return self->source;
}

/**
 * ai_model_info_get_is_default:
 * @self: an #AiModelInfo
 *
 * Returns: whether the provider is used with this model when none is
 *   named
 *
 * Since: 0.33.0
 */
gboolean
ai_model_info_get_is_default(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, FALSE);
	return self->is_default;
}

/**
 * ai_model_info_get_origin:
 * @self: an #AiModelInfo
 *
 * Returns: which source first named it
 *
 * Since: 0.33.0
 */
AiModelOrigin
ai_model_info_get_origin(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, AI_MODEL_ORIGIN_SHIPPED);
	return self->origin;
}

/**
 * ai_model_info_get_listed:
 * @self: an #AiModelInfo
 *
 * Returns: whether the provider's own list has it: %AI_TRI_UNSET until that
 *   list was read with ai_model_catalog_refresh_async()
 *
 * Since: 0.33.0
 */
AiTriState
ai_model_info_get_listed(const AiModelInfo *self)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	return self->listed;
}

/**
 * ai_model_info_takes_input:
 * @self: an #AiModelInfo
 * @modality: `text`, `image`, `audio`, `video` or `document`
 *
 * Returns: whether the model reads @modality; %AI_TRI_UNSET when nothing
 *   says
 *
 * Since: 0.33.0
 */
AiTriState
ai_model_info_takes_input(const AiModelInfo *self, const gchar *modality)
{
	g_return_val_if_fail(self != NULL, AI_TRI_UNSET);
	g_return_val_if_fail(modality != NULL, AI_TRI_UNSET);

	if (self->input == NULL)
		return AI_TRI_UNSET;

	return g_strv_contains((const gchar * const *)self->input, modality)
		? AI_TRI_TRUE : AI_TRI_FALSE;
}
