/*
 * ai-gui-panel-chart.h - Bars, drawn with cairo in the theme's colours
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#include "ai-gui-panel-model.h"

#include <adwaita.h>

G_BEGIN_DECLS

/*
 * @data is taken.  Columns stacked by series with an axis, or with @rows
 * one bar for each label with its value beside it.  Under the pointer, and
 * with the arrow keys, a column says its numbers.  A key for the colours
 * is part of it when there is more than one series.
 */
GtkWidget *
ai_gui_chart_new(AiGuiChartData *data, gboolean rows, const gchar *title);

/* One bar of parts that make a whole: @parts of AiGuiContextPart, @whole 0
 * when it is not known.  Takes @parts. */
GtkWidget *
ai_gui_chart_new_parts(GArray *parts, gint64 whole);

G_END_DECLS
