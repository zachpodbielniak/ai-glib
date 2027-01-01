/*
 * ai-agent-isolation.h - Where an agent is allowed to make a mess
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <glib-object.h>
#include <gio/gio.h>

G_BEGIN_DECLS

#define AI_TYPE_AGENT_ISOLATION (ai_agent_isolation_get_type())

G_DECLARE_INTERFACE (AiAgentIsolation, ai_agent_isolation,
                     AI, AGENT_ISOLATION, GObject)

typedef struct _AiAgent AiAgent;

/**
 * AiAgentIsolationInterface:
 * @parent_iface: the parent interface
 * @prepare: creates the sandbox and reports where the agent should run
 * @teardown: destroys it
 * @describe: a short human-readable label
 * @keep: (nullable): makes what an agent did in its sandbox permanent --
 *   merges a branch, copies files out -- because a person chose it
 * @get_diffstat: (nullable): how much an agent changed in its sandbox
 * @_reserved: reserved for future expansion
 *
 * A sandbox backend: nothing, a scratch checkout, a container.
 *
 * @teardown must tolerate being called twice, and being called on a
 * @prepare that failed halfway.  It runs from an unwind path, which is
 * exactly when the state is least predictable, and an isolation backend
 * that only cleans up after a tidy success is one that leaks after every
 * interesting failure.
 *
 * #AiBrigade calls @prepare, @keep, @get_diffstat and @teardown from a
 * worker thread, never from the main loop, and never two of them at once
 * for one agent.  Of the agent they may read its id, description,
 * provider name and model, and nothing else: the agent belongs to the loop.
 */
struct _AiAgentIsolationInterface
{
    GTypeInterface parent_iface;

    gboolean (*prepare)  (AiAgentIsolation  *self,
                          AiAgent           *agent,
                          gchar            **out_cwd,
                          GHashTable       **out_env,
                          GError           **error);
    void     (*teardown) (AiAgentIsolation  *self,
                          AiAgent           *agent);
    gchar *  (*describe) (AiAgentIsolation  *self);
    gboolean (*keep)     (AiAgentIsolation  *self,
                          AiAgent           *agent,
                          GError           **error);
    gboolean (*get_diffstat) (AiAgentIsolation *self,
                              AiAgent          *agent,
                              guint            *out_files,
                              guint            *out_added,
                              guint            *out_removed);

    /*< private >*/
    gpointer _reserved[6];
};

gboolean ai_agent_isolation_prepare  (AiAgentIsolation *self, AiAgent *agent,
                                      gchar **out_cwd, GHashTable **out_env,
                                      GError **error);
void     ai_agent_isolation_teardown (AiAgentIsolation *self, AiAgent *agent);
gchar   *ai_agent_isolation_describe (AiAgentIsolation *self);
gboolean ai_agent_isolation_keep     (AiAgentIsolation *self, AiAgent *agent,
                                      GError **error);
gboolean ai_agent_isolation_get_diffstat (AiAgentIsolation *self,
                                          AiAgent *agent, guint *out_files,
                                          guint *out_added,
                                          guint *out_removed);

G_END_DECLS
