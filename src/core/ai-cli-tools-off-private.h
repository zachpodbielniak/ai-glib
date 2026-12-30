/*
 * ai-cli-tools-off-private.h - Files a tools-off CLI run is started with
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include <glib.h>

G_BEGIN_DECLS

/*
 * AiCliToolsOff:
 * @dir: a private directory (mode 0700), or %NULL until first needed
 * @name: a random name no configuration file can already know
 * @file: the one file written in @dir
 *
 * Some CLIs take "no tools" as a file, not a flag: a model catalog for
 * codex, an agent definition for agy.  Each client owns one of these and
 * clears it in finalize, so the file outlives every run that names it.
 */
typedef struct
{
	gchar *dir;
	gchar *name;
	gchar *file;
} AiCliToolsOff;

gboolean
ai_cli_tools_off_prepare(
	AiCliToolsOff  *self,
	const gchar    *subdir,
	const gchar    *suffix,
	GError        **error
);

gboolean
ai_cli_tools_off_write(
	AiCliToolsOff  *self,
	const gchar    *text,
	GError        **error
);

void
ai_cli_tools_off_clear(AiCliToolsOff *self);

G_END_DECLS
