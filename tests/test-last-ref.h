/*
 * test-last-ref.h - Letting go of an object that a worker just answered for
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * A GTask's thread answers first and drops its reference to the task, and
 * with that to the source object, a moment later.  The callback runs on
 * the main loop in between, so g_assert_finalize_object() right after it
 * fails now and then on a busy machine without anything having leaked.
 */

#pragma once

#include <glib-object.h>

/* As g_assert_finalize_object(), with time for the others to let go. */
static inline void
test_finalize_object(gpointer object)
{
	gint64 limit = g_get_monotonic_time() + 10 * G_USEC_PER_SEC;

	while (g_atomic_int_get((gint *)&G_OBJECT(object)->ref_count) > 1 &&
	       g_get_monotonic_time() < limit)
	{
		g_main_context_iteration(NULL, FALSE);
		g_usleep(500);
	}
	g_assert_finalize_object(object);
}
