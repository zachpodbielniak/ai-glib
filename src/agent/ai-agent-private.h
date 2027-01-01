/*
 * ai-agent-private.h - AiAgent and AiBudget internals shared in src/agent
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-agent-private.h is an internal header"
#endif

#include "agent/ai-agent.h"
#include "agent/ai-json-schema.h"
#include "model/ai-response.h"

G_BEGIN_DECLS

/* What a budget had consumed when its record was written. */
void
ai_budget_restore_internal(
	AiBudget *self,
	guint     turns,
	guint64   in_tokens,
	guint64   out_tokens,
	gint64    cost_micros,
	gint64    elapsed_ms
);

/* Add to what the last turn cost, once somebody has priced it. */
void
ai_agent_add_cost_internal(
	AiAgent *self,
	gint64   cost_micros
);

/*
 * The messages of the run that is going on.  They become history when the
 * run ends; until then a record written mid-run includes as many of them
 * as form a complete exchange, which is what makes an interrupted agent
 * resumable from the last thing it finished.
 */
void
ai_agent_add_run_message_internal(
	AiAgent   *self,
	AiMessage *message          /* transfer full */
);

/* End the run: @messages (transfer full, nullable) is what it produced; NULL
 * keeps the complete part of what was added above. */
void
ai_agent_commit_run_internal(
	AiAgent *self,
	GList   *messages
);

/* Words the running turn took.  They go into the history at its end unless
 * the run's own messages already have them. */
void
ai_agent_note_steered_internal(
	AiAgent     *self,
	const gchar *text
);

/* A further round of the same run: what the agent is told, not shown as
 * something a person typed. */
void
ai_agent_continue_run_internal(
	AiAgent     *self,
	const gchar *text
);

/* Instructions of ours after what the run was asked; not in the transcript. */
void
ai_agent_amend_prompt_internal(
	AiAgent     *self,
	const gchar *text
);

AiJsonSchema *
ai_agent_get_schema_internal(AiAgent *self);

/* A reply that arrived without having been streamed. */
void
ai_agent_fold_response_internal(
	AiAgent    *self,
	AiResponse *response,
	gboolean    with_tools
);

void
ai_agent_close_transcript_internal(AiAgent *self);

void
ai_agent_set_pending_approval_internal(
	AiAgent   *self,
	AiToolUse *tool_use         /* NULL: answered */
);

/* Where this run happens, when that is not ai_agent_get_working_directory(). */
void
ai_agent_set_sandbox_internal(
	AiAgent     *self,
	const gchar *directory,
	GHashTable  *env
);

GHashTable *
ai_agent_get_sandbox_env_internal(AiAgent *self);

const gchar *
ai_agent_get_sandbox_internal(AiAgent *self);

void
ai_agent_set_diffstat_internal(
	AiAgent *self,
	guint    files,
	guint    added,
	guint    removed
);

void
ai_agent_set_group_internal(
	AiAgent     *self,
	const gchar *group
);

/* The directory the last run of a CLI happened in.  A CLI's sessions
 * belong to a directory, so another one cannot resume them. */
const gchar *
ai_agent_get_session_directory_internal(AiAgent *self);

void
ai_agent_set_session_directory_internal(
	AiAgent     *self,
	const gchar *directory
);

/*
 * Dormant: read back from a record and without an executor of its own.
 * It must not run until somebody has given it one, because the executor is
 * where its tools and whose approval they need are decided.
 */
gboolean
ai_agent_is_dormant_internal(AiAgent *self);

const gchar * const *
ai_agent_get_saved_tools_internal(AiAgent *self);

/* The history and the complete part of the run that is going on. */
GList *
ai_agent_copy_messages_internal(AiAgent *self);

gboolean
ai_agent_get_unpriced_internal(AiAgent *self);

typedef struct
{
	AiAgentState         state;
	guint                runs;
	gboolean             unpriced;
	gint64               elapsed_ms;
	const gchar         *result;
	const gchar         *output;
	const gchar         *error;
	const gchar         *session_id;
	const gchar * const *tools;
	GList               *history;   /* AiMessage, transfer full */
} AiAgentRestore;

/* Put a record's contents into a new agent, leaving it dormant. */
void
ai_agent_restore_internal(
	AiAgent              *self,
	const AiAgentRestore *from
);

/* ================================================================
 * Records
 * ================================================================ */

/* What a record needs, taken on the loop; cheap. */
typedef struct _AiAgentSnapshot AiAgentSnapshot;

typedef struct
{
	gboolean     collected;     /* its answer was fetched */
	gboolean     reported;      /* its finish was announced */
	gboolean     isolated;      /* has, or asks for, a sandbox */
	gboolean     held;          /* ...that is kept until somebody chooses */
	const gchar *mail;          /* words waiting for its next run */
} AiAgentRecordFlags;

AiAgentSnapshot *
ai_agent_snapshot_new_internal(
	AiAgent                  *self,
	const AiAgentRecordFlags *flags
);

void
ai_agent_snapshot_free_internal(AiAgentSnapshot *snapshot);

/* Off the loop: serialises the history.  Returns a floating-free record. */
GVariant *
ai_agent_snapshot_to_record_internal(AiAgentSnapshot *snapshot);

/* Off the loop: the whole agent back, dormant.  @mail is transfer full. */
AiAgent *
ai_agent_new_from_record_internal(
	GVariant            *record,
	AiAgentRecordFlags  *flags,
	gchar              **mail,
	GError             **error
);

G_END_DECLS
