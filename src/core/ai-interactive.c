/*
 * ai-interactive.c - Something that can ask a person in the middle of a turn
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "core/ai-interactive.h"

enum
{
	SIGNAL_INTERACTION,
	N_SIGNALS
};

static guint signals[N_SIGNALS];

G_DEFINE_INTERFACE(AiInteractive, ai_interactive, G_TYPE_OBJECT)

static void
ai_interactive_default_init(AiInteractiveInterface *iface)
{
	/**
	 * AiInteractive::interaction:
	 * @self: what asks
	 * @interaction: what is asked
	 *
	 * An agent is waiting for an answer.  A handler that returns %TRUE
	 * has taken @interaction: it keeps a reference, returns at once, and
	 * answers whenever the person does.  The turn waits until then, with
	 * the main loop running.  The first handler to take it is the last
	 * one asked.
	 *
	 * When nobody takes it, it is refused the way a headless run refuses.
	 * With no handler connected at all when a turn starts, the engine is
	 * told not to ask in the first place, exactly as before 0.32.
	 *
	 * Emitted on the thread that drives the turn.
	 *
	 * Returns: %TRUE to take it
	 *
	 * Since: 0.32.0
	 */
	signals[SIGNAL_INTERACTION] = g_signal_new("interaction",
		G_TYPE_FROM_INTERFACE(iface), G_SIGNAL_RUN_LAST, 0,
		g_signal_accumulator_true_handled, NULL, NULL,
		G_TYPE_BOOLEAN, 1, AI_TYPE_INTERACTION);
}

/**
 * ai_interactive_can_ask:
 * @self: an #AiInteractive
 * @kind: what would be asked
 *
 * Whether a turn started now would put a question of @kind to a handler
 * of #AiInteractive::interaction.  It can change with the settings: codex
 * asks on its app-server transport and not on exec.
 *
 * Returns: %TRUE if it would
 *
 * Since: 0.32.0
 */
gboolean
ai_interactive_can_ask(
	AiInteractive     *self,
	AiInteractionKind  kind
){
	AiInteractiveInterface *iface;

	g_return_val_if_fail(AI_IS_INTERACTIVE(self), FALSE);

	iface = AI_INTERACTIVE_GET_IFACE(self);
	return iface->can_ask != NULL && iface->can_ask(self, kind);
}

/**
 * ai_interactive_get_refusal:
 * @self: an #AiInteractive
 *
 * Returns: (transfer none) (nullable): why it asks nobody, as a sentence
 *   for a person; %NULL when it does ask
 *
 * Since: 0.32.0
 */
const gchar *
ai_interactive_get_refusal(AiInteractive *self)
{
	AiInteractiveInterface *iface;

	g_return_val_if_fail(AI_IS_INTERACTIVE(self), NULL);

	if (ai_interactive_can_ask(self, AI_INTERACTION_PERMISSION))
		return NULL;
	iface = AI_INTERACTIVE_GET_IFACE(self);
	return iface->refusal != NULL ? iface->refusal(self)
	       : "This provider has no way to ask in the middle of a turn.";
}

/**
 * ai_interactive_has_handler:
 * @self: an #AiInteractive
 *
 * Returns: whether anybody listens to #AiInteractive::interaction
 *
 * Since: 0.32.0
 */
gboolean
ai_interactive_has_handler(AiInteractive *self)
{
	g_return_val_if_fail(AI_IS_INTERACTIVE(self), FALSE);

	return g_signal_has_handler_pending(self, signals[SIGNAL_INTERACTION], 0,
	                                    FALSE);
}

/**
 * ai_interactive_offer:
 * @self: an #AiInteractive
 * @interaction: what is asked
 *
 * Emits #AiInteractive::interaction.  For implementations.
 *
 * Returns: whether a handler took it; if not, the caller refuses it
 *
 * Since: 0.32.0
 */
gboolean
ai_interactive_offer(
	AiInteractive *self,
	AiInteraction *interaction
){
	gboolean taken = FALSE;

	g_return_val_if_fail(AI_IS_INTERACTIVE(self), FALSE);
	g_return_val_if_fail(AI_IS_INTERACTION(interaction), FALSE);

	g_signal_emit(self, signals[SIGNAL_INTERACTION], 0, interaction, &taken);
	return taken;
}
