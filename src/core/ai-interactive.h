/*
 * ai-interactive.h - Something that can ask a person in the middle of a turn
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

#include <glib-object.h>

#include "core/ai-interaction.h"

G_BEGIN_DECLS

#define AI_TYPE_INTERACTIVE (ai_interactive_get_type())
G_DECLARE_INTERFACE(AiInteractive, ai_interactive, AI, INTERACTIVE, GObject)

/**
 * AiInteractiveInterface:
 * @parent_iface: the parent interface
 * @can_ask: whether an instance, as it is set up now, puts questions of a
 *   kind to a person; %NULL means it never does
 * @refusal: why it does not, as a sentence for a person
 *
 * Since: 0.32.0
 */
struct _AiInteractiveInterface
{
	GTypeInterface parent_iface;

	gboolean      (*can_ask) (AiInteractive     *self,
	                          AiInteractionKind  kind);

	const gchar * (*refusal) (AiInteractive     *self);

	gpointer _reserved[8];
};

gboolean
ai_interactive_can_ask(
	AiInteractive     *self,
	AiInteractionKind  kind
);

const gchar *
ai_interactive_get_refusal(AiInteractive *self);

gboolean
ai_interactive_has_handler(AiInteractive *self);

gboolean
ai_interactive_offer(
	AiInteractive *self,
	AiInteraction *interaction
);

G_END_DECLS
