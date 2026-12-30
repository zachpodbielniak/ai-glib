/*
 * ai-acp-fs-private.h - File access an ACP agent asks the client for
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * fs/read_text_file and fs/write_text_file name a path the agent chose,
 * and the agent runs while the client serves it.  The path is checked
 * against the session directory first (acp_confine()), but a check by
 * name followed by an open by name leaves a window: the agent can swap a
 * checked file for a symlink, or a missing parent for a link to another
 * directory, between the two (VENTURE #913).  These do the I/O itself
 * relative to a descriptor of the session directory, resolving every
 * component beneath it, so what the check approved is what is touched.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * Reads @relative, a path below the directory @root, refusing anything
 * that resolves outside @root, anything but a regular file, and anything
 * longer than @max_bytes.  Returns the contents, NUL-terminated, with
 * their length in @length.
 */
gchar *ai_acp_fs_read_beneath (const gchar  *root,
                               const gchar  *relative,
                               gsize         max_bytes,
                               gsize        *length,
                               GError      **error);

/*
 * Replaces @relative, a path below the directory @root, with @content:
 * missing directories are created beneath @root, the bytes go to a
 * temporary file beside the target and are renamed over it, so a
 * symlink of that name is replaced rather than followed.
 */
gboolean ai_acp_fs_write_beneath (const gchar  *root,
                                  const gchar  *relative,
                                  const gchar  *content,
                                  GError      **error);

G_END_DECLS
