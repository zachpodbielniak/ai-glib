/*
 * ai-text-generator.h - Titles, branch names, commit messages
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>

#include "core/ai-provider.h"

G_BEGIN_DECLS

/**
 * AiTextKind:
 * @AI_TEXT_TITLE: a thread's title, from its first prompt
 * @AI_TEXT_BRANCH: a git branch name, from what is to be done
 * @AI_TEXT_COMMIT: a commit message (Conventional Commits), from a diff
 * @AI_TEXT_PULL_REQUEST: a pull request's title, an empty line and its
 *   description, from its commits and diff
 * @AI_TEXT_NEXT_PROMPT: what the person may want to ask next, from the end
 *   of the conversation
 *
 * What an #AiTextGenerator writes.
 */
typedef enum
{
	AI_TEXT_TITLE = 0,
	AI_TEXT_BRANCH,
	AI_TEXT_COMMIT,
	AI_TEXT_PULL_REQUEST,
	AI_TEXT_NEXT_PROMPT
} AiTextKind;

#define AI_TYPE_TEXT_GENERATOR (ai_text_generator_get_type())
G_DECLARE_FINAL_TYPE(AiTextGenerator, ai_text_generator, AI, TEXT_GENERATOR, GObject)

AiTextGenerator *
ai_text_generator_new(AiProvider *provider);

AiTextGenerator *
ai_text_generator_new_from_config(
	const gchar  *path,
	GError      **error
);

AiProvider *
ai_text_generator_get_provider(AiTextGenerator *self);

void
ai_text_generator_generate_async(
	AiTextGenerator     *self,
	AiTextKind           kind,
	const gchar         *input,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gchar *
ai_text_generator_generate_finish(
	AiTextGenerator  *self,
	GAsyncResult     *result,
	gboolean         *out_from_model,
	GError          **error
);

gchar *
ai_text_generator_local(
	AiTextKind   kind,
	const gchar *input
);

gchar *
ai_text_generator_clean(
	AiTextKind   kind,
	const gchar *output
);

gchar *
ai_text_generator_redact(const gchar *text);

G_END_DECLS
