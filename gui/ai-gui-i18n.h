/*
 * ai-gui-i18n.h - Words that can be translated
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * _("text") for words that are drawn, N_("text") in a static table (and
 * _(row->text) where it is drawn).  Library strings are not translated.
 * Catalogues are optional: po/ and `make translations`.
 */

#pragma once

#include <glib.h>

#define AI_GUI_GETTEXT_DOMAIN "ai-gui"

#define _(text) g_dgettext(AI_GUI_GETTEXT_DOMAIN, text)
#define N_(text) (text)
#define ngettext_gui(one, many, n) \
	g_dngettext(AI_GUI_GETTEXT_DOMAIN, one, many, n)
