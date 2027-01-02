/*
 * ai-gui-hub.h - What all windows of one ai-gui share
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The configuration, the sessions, the models, the providers' health, the
 * approvals and the notifications: one of each, whatever windows there
 * are.  No GTK: tests link it.
 */

#pragma once

#include <ai-glib.h>

#include "ai-gui-session-store.h"
#include "ai-gui-settings.h"

G_BEGIN_DECLS

#define AI_GUI_TYPE_HUB (ai_gui_hub_get_type())

/**
 * AiGuiHub:
 *
 * Signals:
 *  - ::config-changed: a setting of config.yaml is another one
 *  - ::settings-changed: one of the window's own is (ai-gui-settings.h)
 *  - ::open-session (AiGuiSession or %NULL): a notification was answered
 *    with "Open"
 *  - ::attention: somebody needs the person, or does not any more
 */
G_DECLARE_FINAL_TYPE(AiGuiHub, ai_gui_hub, AI_GUI, HUB, GObject)

AiGuiHub *
ai_gui_hub_new(const AiGuiOptions *options);

/* Reads the sessions, the model table and the text generator's provider. */
void
ai_gui_hub_start(AiGuiHub *self);

const AiGuiOptions *
ai_gui_hub_get_options(AiGuiHub *self);

AiConfig *
ai_gui_hub_get_config(AiGuiHub *self);

AiGuiSettings *
ai_gui_hub_get_settings(AiGuiHub *self);

AiGuiSessionStore *
ai_gui_hub_get_store(AiGuiHub *self);

AiApprovalStore *
ai_gui_hub_get_approvals(AiGuiHub *self);

AiModelCatalog *
ai_gui_hub_get_catalog(AiGuiHub *self);

AiUsageLedger *
ai_gui_hub_get_ledger(AiGuiHub *self);

AiNotifier *
ai_gui_hub_get_notifier(AiGuiHub *self);

AiProviderHealthMonitor *
ai_gui_hub_get_health(AiGuiHub *self);

AiTextGenerator *
ai_gui_hub_get_text_generator(AiGuiHub *self);

/**
 * ai_gui_hub_save_settings_async:
 * @self: the hub
 * @shared: for every ai-glib program, not for ai-gui alone
 * @settings: `name=value`, as ai_config_save_settings() takes them
 *
 * Writes them to config.yaml on a worker, touching nothing else in it,
 * and ::config-changed when it is done.
 */
void
ai_gui_hub_save_settings_async(
	AiGuiHub            *self,
	gboolean             shared,
	const gchar * const *settings,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

/* As above for a setting that is a list: `ui.bindings`. */
void
ai_gui_hub_save_setting_list_async(
	AiGuiHub            *self,
	gboolean             shared,
	const gchar         *name,
	const gchar * const *items,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_gui_hub_save_settings_finish(
	AiGuiHub      *self,
	GAsyncResult  *result,
	GError       **error
);

/* config.yaml again: somebody else wrote it (the first-run page). */
void
ai_gui_hub_reload_config(AiGuiHub *self);

/* The window's own settings changed: written soon, in the background. */
void
ai_gui_hub_settings_changed(AiGuiHub *self);

/* What the person looks at; %NULL when no window is in front. */
void
ai_gui_hub_set_focused(
	AiGuiHub     *self,
	AiGuiSession *session
);

/* How many sessions ask for something. */
guint
ai_gui_hub_get_n_waiting(AiGuiHub *self);

/**
 * ai_gui_hub_shutdown_async:
 * @self: the hub
 *
 * The end of the application: sessions ended and saved, settings written.
 */
void
ai_gui_hub_shutdown_async(
	AiGuiHub            *self,
	GAsyncReadyCallback  callback,
	gpointer             user_data
);

gboolean
ai_gui_hub_shutdown_finish(
	AiGuiHub      *self,
	GAsyncResult  *result,
	GError       **error
);

G_END_DECLS
