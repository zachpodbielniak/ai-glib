/*
 * ai-completion-private.h - What a test needs of completion
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "harness/ai-completion.h"

G_BEGIN_DECLS

/* Called on the thread that reads, before it opens @directory; NULL unless
 * a test makes a directory slow with it. */
extern void (*ai_completion_before_read_internal)(const gchar *directory);

G_END_DECLS
