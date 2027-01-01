/*
 * ai-approval-store.h - Approvals somebody gave for good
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

#include "core/ai-interaction.h"

G_BEGIN_DECLS

/**
 * AiApprovalRuleKind:
 * @AI_APPROVAL_RULE_COMMAND: one command line, exactly, in one directory
 * @AI_APPROVAL_RULE_PATH: one tool on one file
 * @AI_APPROVAL_RULE_TOOL: one tool, whatever it is given, for as long as
 *   its name, description and input schema stay what they were
 *
 * What an #AiApprovalRule covers.
 *
 * Since: 0.32.0
 */
typedef enum
{
	AI_APPROVAL_RULE_COMMAND,
	AI_APPROVAL_RULE_PATH,
	AI_APPROVAL_RULE_TOOL
} AiApprovalRuleKind;

#define AI_TYPE_APPROVAL_RULE_KIND (ai_approval_rule_kind_get_type())

GType
ai_approval_rule_kind_get_type(void) G_GNUC_CONST;

/**
 * AiApprovalRule:
 *
 * One thing that is allowed without asking again.
 *
 * Since: 0.32.0
 */
#define AI_TYPE_APPROVAL_RULE (ai_approval_rule_get_type())
G_DECLARE_FINAL_TYPE(AiApprovalRule, ai_approval_rule, AI, APPROVAL_RULE, GObject)

AiApprovalRule *
ai_approval_rule_new_for_interaction(
	AiInteraction *interaction,
	const gchar   *project
);

const gchar *
ai_approval_rule_get_id(AiApprovalRule *self);

const gchar *
ai_approval_rule_get_project(AiApprovalRule *self);

const gchar *
ai_approval_rule_get_provider(AiApprovalRule *self);

const gchar *
ai_approval_rule_get_tool(AiApprovalRule *self);

AiApprovalRuleKind
ai_approval_rule_get_kind(AiApprovalRule *self);

const gchar *
ai_approval_rule_get_value(AiApprovalRule *self);

const gchar *
ai_approval_rule_get_cwd(AiApprovalRule *self);

gint64
ai_approval_rule_get_created_at(AiApprovalRule *self);

gchar *
ai_approval_rule_dup_description(AiApprovalRule *self);

/**
 * AiApprovalStore:
 *
 * The rules somebody said "always" to, in a file of their own, or for one
 * conversation in memory.
 *
 * Since: 0.32.0
 */
#define AI_TYPE_APPROVAL_STORE (ai_approval_store_get_type())
G_DECLARE_FINAL_TYPE(AiApprovalStore, ai_approval_store, AI, APPROVAL_STORE, GObject)

AiApprovalStore *
ai_approval_store_new(const gchar *path);

AiApprovalStore *
ai_approval_store_new_in_memory(void);

const gchar *
ai_approval_store_get_path(AiApprovalStore *self);

gboolean
ai_approval_store_add(
	AiApprovalStore  *self,
	AiApprovalRule   *rule,
	GError          **error
);

void
ai_approval_store_add_async(
	AiApprovalStore     *self,
	AiApprovalRule      *rule,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_approval_store_add_finish(
	AiApprovalStore  *self,
	GAsyncResult     *result,
	GError          **error
);

AiApprovalRule *
ai_approval_store_match(
	AiApprovalStore  *self,
	AiInteraction    *interaction,
	const gchar      *project,
	GError          **error
);

void
ai_approval_store_match_async(
	AiApprovalStore     *self,
	AiInteraction       *interaction,
	const gchar         *project,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

AiApprovalRule *
ai_approval_store_match_finish(
	AiApprovalStore  *self,
	GAsyncResult     *result,
	GError          **error
);

GList *
ai_approval_store_list(
	AiApprovalStore  *self,
	const gchar      *project,
	GError          **error
);

gboolean
ai_approval_store_revoke(
	AiApprovalStore  *self,
	const gchar      *id,
	GError          **error
);

gboolean
ai_approval_store_clear(
	AiApprovalStore  *self,
	const gchar      *project,
	GError          **error
);

G_END_DECLS
