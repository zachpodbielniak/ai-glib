/*
 * ai-gui-capture.h - A picture of a window, through the desktop's portal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui.h"

G_BEGIN_DECLS

typedef void (*AiGuiCaptureFunc)(
	GBytes       *png,        /* NULL: none was taken */
	const GError *error,      /* NULL with no picture: it was called off */
	gpointer      user_data
);

/* org.freedesktop.portal.Screenshot, interactive: the desktop's own
 * dialog, where the person picks the window or the area and agrees.  The
 * file the portal leaves is read and deleted. */
void
ai_gui_capture_window(
	GtkWindow        *parent,
	AiGuiCaptureFunc  done,
	gpointer          user_data
);

G_END_DECLS
