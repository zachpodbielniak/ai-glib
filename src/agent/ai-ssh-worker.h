/*
 * ai-ssh-worker.h - Running an agent on another machine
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

#include "agent/ai-agent-worker.h"

G_BEGIN_DECLS

#define AI_TYPE_SSH_WORKER (ai_ssh_worker_get_type())

G_DECLARE_FINAL_TYPE(AiSshWorker, ai_ssh_worker, AI, SSH_WORKER, GObject)

AiSshWorker *
ai_ssh_worker_new(
	const gchar  *host,
	GError      **error
);

const gchar *
ai_ssh_worker_get_host(AiSshWorker *self);

void
ai_ssh_worker_set_directory(
	AiSshWorker *self,
	const gchar *directory
);

void
ai_ssh_worker_set_program(
	AiSshWorker *self,
	const gchar *program
);

void
ai_ssh_worker_set_ssh_program(
	AiSshWorker *self,
	const gchar *program
);

gchar **
ai_ssh_worker_build_argv(
	AiSshWorker *self,
	AiAgent     *agent
);

G_END_DECLS
