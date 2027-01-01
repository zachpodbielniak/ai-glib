/*
 * ai-pi-client-internal.h - test seam for the Pi client
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private header. NOT installed and NOT part of the public API.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "ai-pi-client-internal.h is an internal header"
#endif

#include <glib.h>

G_BEGIN_DECLS

/*
 * The model ids in what `pi --list-models` prints: a header line, then a
 * table whose first two columns are the provider and the model.  Each is
 * returned as "provider/model", which is what --model takes.  Text with no
 * such header ("No models available. ...") is an empty list.
 * (transfer full) (element-type utf8)
 */
GList *
ai_pi_client_parse_model_table(const gchar *text);

G_END_DECLS
