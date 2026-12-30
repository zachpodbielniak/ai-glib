/*
 * ai-config-text-private.h - Just enough TOML and JSONC to find MCP servers
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A host that names the one MCP configuration a CLI may use
 * (#AiCliClient:exclusive-mcp-config), or confines its tools, has to know
 * which servers the CLI's own configuration files declare: grok is started
 * with a copy of its config.toml that has none, codex and opencode with
 * each of theirs switched off by name.  Neither needs a parser of the whole
 * language, only one that can tell a table header or a key from the same
 * characters inside a string, an array or a comment.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * @text without any table or key whose first name is one of @roots
 * (NULL-terminated).  NULL with @error set when @text is not TOML this
 * can follow: a caller dropping something must not guess.
 */
gchar *
ai_config_toml_drop(
	const gchar          *text,
	const gchar * const  *roots,
	GError              **error
);

/*
 * The names declared one level below @root (`[root.NAME]`, `root.NAME.x =`,
 * `[root]` then `NAME.x =`, `root = { NAME = ... }`), each once, in order.
 * (transfer full) (element-type utf8)
 */
GPtrArray *
ai_config_toml_names(
	const gchar  *text,
	const gchar  *root,
	GError      **error
);

/* @text, JSON with comments and trailing commas, as plain JSON. */
gchar *
ai_config_jsonc_to_json(const gchar *text);

G_END_DECLS
