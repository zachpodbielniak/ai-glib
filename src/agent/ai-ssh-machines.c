/*
 * ai-ssh-machines.c - The machines of the configuration, for a brigade
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include "agent/ai-ssh-machines.h"
#include "agent/ai-ssh-worker.h"

/**
 * ai_ssh_machines_add:
 * @brigade: an #AiBrigade
 * @config: what the person configured
 * @error: (nullable): return location for a #GError
 *
 * Makes each machine of `agents.machines` an #AiSshWorker of @brigade, by
 * its name. Nothing is connected to. Call it where the brigade is made.
 *
 * Returns: how many there are, or -1 when one could not be used; the ones
 *   before it are there
 *
 * Since: 0.32.0
 */
gint
ai_ssh_machines_add(AiBrigade *brigade, AiConfig *config, GError **error)
{
	g_auto(GStrv) names = NULL;
	guint         i;

	g_return_val_if_fail(AI_IS_BRIGADE(brigade), -1);
	g_return_val_if_fail(AI_IS_CONFIG(config), -1);
	names = ai_config_list_machines(config);

	for (i = 0; names[i] != NULL; i++)
	{
		g_autoptr(AiSshWorker) worker = NULL;
		g_autofree gchar      *host = NULL;
		g_autofree gchar      *directory = NULL;
		g_autofree gchar      *program = NULL;

		ai_config_get_machine(config, names[i], &host, &directory, &program);
		worker = ai_ssh_worker_new(host, error);

		if (worker == NULL)
			return -1;

		ai_ssh_worker_set_directory(worker, directory);

		if (program != NULL)
			ai_ssh_worker_set_program(worker, program);

		if (!ai_brigade_add_machine(brigade, names[i], AI_AGENT_WORKER(worker), error))
			return -1;
	}

	return (gint)i;
}
