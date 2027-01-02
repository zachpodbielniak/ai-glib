/*
 * ai-dev-servers.h - What a session is serving on this machine
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#pragma once

#if !defined(AI_GLIB_INSIDE) && !defined(AI_GLIB_COMPILATION)
#error "Only <ai-glib.h> can be included directly."
#endif

#include <gio/gio.h>

G_BEGIN_DECLS

#define AI_TYPE_DEV_SERVER (ai_dev_server_get_type())
G_DECLARE_FINAL_TYPE(AiDevServer, ai_dev_server, AI, DEV_SERVER, GObject)

gint          ai_dev_server_get_pid(AiDevServer *self);
guint         ai_dev_server_get_port(AiDevServer *self);
const gchar  *ai_dev_server_get_address(AiDevServer *self);
const gchar  *ai_dev_server_get_command(AiDevServer *self);
const gchar  *ai_dev_server_get_url(AiDevServer *self);

#define AI_TYPE_DEV_SERVERS (ai_dev_servers_get_type())
G_DECLARE_FINAL_TYPE(AiDevServers, ai_dev_servers, AI, DEV_SERVERS, GObject)

AiDevServers *ai_dev_servers_new(const gchar *session);

gboolean      ai_dev_servers_add_process(AiDevServers *self, gint pid);

GList        *ai_dev_servers_list(AiDevServers *self, GCancellable *cancellable, GError **error);
void          ai_dev_servers_list_async(AiDevServers *self, GCancellable *cancellable, GAsyncReadyCallback callback,
                                        gpointer user_data);
GList        *ai_dev_servers_list_finish(AiDevServers *self, GAsyncResult *result, GError **error);

gboolean      ai_dev_servers_stop(AiDevServers *self, AiDevServer *server, GCancellable *cancellable, GError **error);
void          ai_dev_servers_stop_async(AiDevServers *self, AiDevServer *server, GCancellable *cancellable,
                                        GAsyncReadyCallback callback, gpointer user_data);
gboolean      ai_dev_servers_stop_finish(AiDevServers *self, GAsyncResult *result, GError **error);

G_END_DECLS
