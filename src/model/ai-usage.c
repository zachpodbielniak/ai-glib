/*
 * ai-usage.c - Token usage information
 *
 * Copyright (C) 2025
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "model/ai-usage.h"

/*
 * Private structure for AiUsage boxed type.
 * Stores the token counts from an API response.
 */
struct _AiUsage
{
    gint input_tokens;
    gint output_tokens;
    gint cache_read_tokens;   /* -1: not reported */
    gint cache_write_tokens;  /* -1: not reported */
    gint64 context_tokens;    /* -1: not reported */
    gint64 context_window;    /* -1: not reported */
    gint ref_count;
};

/*
 * ai_usage_get_type:
 *
 * Registers the AiUsage boxed type with the GLib type system.
 * Uses copy and free functions for memory management.
 */
G_DEFINE_BOXED_TYPE(AiUsage, ai_usage, ai_usage_copy, ai_usage_free)

/**
 * ai_usage_new:
 * @input_tokens: number of input tokens
 * @output_tokens: number of output tokens
 *
 * Creates a new #AiUsage instance with the specified token counts.
 *
 * Returns: (transfer full): a new #AiUsage
 */
AiUsage *
ai_usage_new(
    gint input_tokens,
    gint output_tokens
){
    AiUsage *self;

    self = g_slice_new0(AiUsage);
    self->input_tokens = input_tokens;
    self->output_tokens = output_tokens;
    self->cache_read_tokens = -1;
    self->cache_write_tokens = -1;
    self->context_tokens = -1;
    self->context_window = -1;
    self->ref_count = 1;

    return self;
}

/**
 * ai_usage_copy:
 * @self: an #AiUsage
 *
 * Creates a copy of an #AiUsage instance.
 *
 * Returns: (transfer full): a copy of @self
 */
AiUsage *
ai_usage_copy(const AiUsage *self)
{
    AiUsage *copy;

    if (self == NULL)
    {
        return NULL;
    }

    copy = ai_usage_new(self->input_tokens, self->output_tokens);
    copy->cache_read_tokens = self->cache_read_tokens;
    copy->context_tokens = self->context_tokens;
    copy->context_window = self->context_window;
    copy->cache_write_tokens = self->cache_write_tokens;
    return copy;
}

/**
 * ai_usage_free:
 * @self: (nullable): an #AiUsage
 *
 * Frees an #AiUsage instance.
 * If @self is %NULL, this function does nothing.
 */
void
ai_usage_free(AiUsage *self)
{
    if (self == NULL)
    {
        return;
    }

    g_slice_free(AiUsage, self);
}

/**
 * ai_usage_get_input_tokens:
 * @self: an #AiUsage
 *
 * Gets the number of input tokens used in the request.
 *
 * Returns: the input token count
 */
gint
ai_usage_get_input_tokens(const AiUsage *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->input_tokens;
}

/**
 * ai_usage_get_output_tokens:
 * @self: an #AiUsage
 *
 * Gets the number of output tokens generated in the response.
 *
 * Returns: the output token count
 */
gint
ai_usage_get_output_tokens(const AiUsage *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->output_tokens;
}

/**
 * ai_usage_get_total_tokens:
 * @self: an #AiUsage
 *
 * Gets the total number of tokens (input + output).
 *
 * Returns: the total token count
 */
gint
ai_usage_get_total_tokens(const AiUsage *self)
{
    g_return_val_if_fail(self != NULL, 0);

    return self->input_tokens + self->output_tokens;
}

/**
 * ai_usage_set_cache_tokens:
 * @self: an #AiUsage
 * @read_tokens: input tokens read from the prompt cache, or -1 when the
 *   provider did not say
 * @write_tokens: input tokens written to the prompt cache, or -1 when the
 *   provider did not say
 *
 * Records the prompt cache's part of a turn.
 *
 * Whether ai_usage_get_input_tokens() already includes these is the
 * provider's own convention: Codex's input count includes its cached
 * tokens, Claude's does not.
 *
 * Since: 0.26.0
 */
void
ai_usage_set_cache_tokens(
    AiUsage *self,
    gint     read_tokens,
    gint     write_tokens
){
    g_return_if_fail(self != NULL);

    self->cache_read_tokens = MAX(read_tokens, -1);
    self->cache_write_tokens = MAX(write_tokens, -1);
}

/**
 * ai_usage_get_cache_read_tokens:
 * @self: an #AiUsage
 *
 * Returns: input tokens read from the prompt cache, or -1 when unknown
 *
 * Since: 0.26.0
 */
gint
ai_usage_get_cache_read_tokens(const AiUsage *self)
{
    g_return_val_if_fail(self != NULL, -1);

    return self->cache_read_tokens;
}

/**
 * ai_usage_get_cache_write_tokens:
 * @self: an #AiUsage
 *
 * Returns: input tokens written to the prompt cache, or -1 when unknown
 *
 * Since: 0.26.0
 */
gint
ai_usage_get_cache_write_tokens(const AiUsage *self)
{
    g_return_val_if_fail(self != NULL, -1);

    return self->cache_write_tokens;
}

/**
 * ai_usage_set_context:
 * @self: an #AiUsage
 * @tokens: how many tokens were in the model's context after its last
 *   request, or -1 when the provider does not say
 * @window: how many it can have, or -1 when the provider does not say
 *
 * Says what the context holds now.  The other counts are of everything a
 * turn used, and a turn that called tools made several requests, each with
 * nearly all of the context in it: their sum says nothing about its size.
 *
 * Since: 0.33.0
 */
void
ai_usage_set_context(
	AiUsage *self,
	gint64   tokens,
	gint64   window
){
	g_return_if_fail(self != NULL);

	self->context_tokens = tokens >= 0 ? tokens : -1;
	self->context_window = window > 0 ? window : -1;
}

/**
 * ai_usage_get_context_tokens:
 * @self: an #AiUsage
 *
 * Returns: how many tokens were in the context after the last request, or
 *   -1 when the provider did not say
 *
 * Since: 0.33.0
 */
gint64
ai_usage_get_context_tokens(const AiUsage *self)
{
	g_return_val_if_fail(self != NULL, -1);

	return self->context_tokens;
}

/**
 * ai_usage_get_context_window:
 * @self: an #AiUsage
 *
 * Returns: how many tokens the context can have, or -1 when the provider
 *   did not say
 *
 * Since: 0.33.0
 */
gint64
ai_usage_get_context_window(const AiUsage *self)
{
	g_return_val_if_fail(self != NULL, -1);

	return self->context_window;
}
