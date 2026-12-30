/*
 * ai-cli-tools-off.c - Files a tools-off CLI run is started with
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>
#include <glib/gstdio.h>

#include "core/ai-cli-tools-off-private.h"

/*
 * ai_cli_tools_off_prepare:
 * @self: the client's tools-off files
 * @subdir: (nullable): a relative directory to put the file in
 * @suffix: the file's suffix, such as ".md"
 * @error: (nullable): return location for a #GError
 *
 * Creates the private directory and picks the file's name.  Does nothing
 * when that was already done, so every run of a client uses one name and
 * a resumed session finds the definition it started with.
 *
 * Returns: %TRUE when @self has a directory, a name and a file path
 */
gboolean
ai_cli_tools_off_prepare(
	AiCliToolsOff  *self,
	const gchar    *subdir,
	const gchar    *suffix,
	GError        **error
){
	g_autofree gchar *parent = NULL;
	g_autofree gchar *base = NULL;
	g_autofree gchar *uuid = NULL;

	if (self->file != NULL)
		return TRUE;

	g_free(self->dir);
	self->dir = g_dir_make_tmp("ai-glib-no-tools-XXXXXX", error);
	if (self->dir == NULL)
		return FALSE;

	parent = subdir != NULL ? g_build_filename(self->dir, subdir, NULL)
	                        : g_strdup(self->dir);
	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, G_FILE_ERROR_FAILED,
		            "Could not create %s", parent);
		return FALSE;
	}

	uuid = g_uuid_string_random();
	g_free(self->name);
	self->name = g_strconcat("ai-glib-no-tools-", uuid, NULL);
	base = g_strconcat(self->name, suffix, NULL);
	self->file = g_build_filename(parent, base, NULL);
	return TRUE;
}

/*
 * ai_cli_tools_off_write:
 * @self: prepared tools-off files
 * @text: the file's whole content
 * @error: (nullable): return location for a #GError
 *
 * Returns: %TRUE when the file holds @text
 */
gboolean
ai_cli_tools_off_write(
	AiCliToolsOff  *self,
	const gchar    *text,
	GError        **error
){
	g_return_val_if_fail(self->file != NULL, FALSE);

	return g_file_set_contents_full(self->file, text, -1,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

/*
 * ai_cli_tools_off_clear:
 * @self: the client's tools-off files
 *
 * Removes the file and the directories made for it, and nothing else: a
 * directory something else was put in is left behind rather than emptied.
 */
void
ai_cli_tools_off_clear(AiCliToolsOff *self)
{
	if (self->file != NULL)
	{
		g_autofree gchar *parent = g_path_get_dirname(self->file);

		(void)g_unlink(self->file);
		/* Up from the file to @dir; rmdir refuses one that is not empty. */
		while (self->dir != NULL && strlen(parent) > strlen(self->dir))
		{
			gchar *up = g_path_get_dirname(parent);

			(void)g_rmdir(parent);
			g_free(parent);
			parent = up;
		}
	}
	if (self->dir != NULL)
		(void)g_rmdir(self->dir);
	g_clear_pointer(&self->file, g_free);
	g_clear_pointer(&self->name, g_free);
	g_clear_pointer(&self->dir, g_free);
}
