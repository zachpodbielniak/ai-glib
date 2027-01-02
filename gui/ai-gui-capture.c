/*
 * ai-gui-capture.c - A picture of a window, through the desktop's portal
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The one way a program on Wayland may see another's window: the portal
 * shows its own dialog and the person decides there.  The request is
 * always interactive.
 */

#include <string.h>

#include "ai-gui-capture.h"

#ifdef GDK_WINDOWING_WAYLAND
#include <gdk/wayland/gdkwayland.h>
#endif

#define PORTAL_NAME "org.freedesktop.portal.Desktop"
#define PORTAL_PATH "/org/freedesktop/portal/desktop"

typedef struct
{
	GDBusConnection  *bus;
	GtkWindow        *parent;
	gchar            *parent_handle;
	guint             response_id;
	AiGuiCaptureFunc  done;
	gpointer          user_data;
} Capture;

static void
capture_finish(
	Capture      *self,
	GBytes       *png,
	const GError *error
){
	if (self->response_id != 0)
		g_dbus_connection_signal_unsubscribe(self->bus, self->response_id);
	self->response_id = 0;
	self->done(png, error, self->user_data);
#ifdef GDK_WINDOWING_WAYLAND
	if (self->parent_handle != NULL && self->parent != NULL)
	{
		GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(self->parent));

		if (surface != NULL && GDK_IS_WAYLAND_TOPLEVEL(surface) && g_str_has_prefix(self->parent_handle, "wayland:"))
			gdk_wayland_toplevel_drop_exported_handle(GDK_WAYLAND_TOPLEVEL(surface), self->parent_handle + 8);
	}
#endif
	g_clear_object(&self->bus);
	g_clear_object(&self->parent);
	g_free(self->parent_handle);
	g_free(self);
}

static void
on_deleted(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	/* It stays in the pictures folder then, which is where some portals
	 * put it on purpose. */
	g_file_delete_finish(G_FILE(source), result, NULL);
}

static void
on_picture_read(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Capture *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GBytes) bytes = g_file_load_bytes_finish(G_FILE(source), result, NULL, &error);

	if (bytes != NULL)
		g_file_delete_async(G_FILE(source), G_PRIORITY_LOW, NULL, on_deleted, NULL);
	capture_finish(self, bytes, error);
}

static void
on_response(
	GDBusConnection *bus,
	const gchar     *sender,
	const gchar     *path,
	const gchar     *interface,
	const gchar     *signal,
	GVariant        *parameters,
	gpointer         user_data
){
	Capture *self = user_data;
	g_autoptr(GVariant) results = NULL;
	g_autoptr(GFile) file = NULL;
	const gchar *uri = NULL;
	guint32 response = 2;

	if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})")))
		return;
	g_variant_get(parameters, "(u@a{sv})", &response, &results);
	g_dbus_connection_signal_unsubscribe(self->bus, self->response_id);
	self->response_id = 0;
	if (response == 1)
	{
		/* Called off: nothing to report. */
		capture_finish(self, NULL, NULL);
		return;
	}
	if (response != 0 || !g_variant_lookup(results, "uri", "&s", &uri) || !g_str_has_prefix(uri, "file:"))
	{
		g_autoptr(GError) error = g_error_new_literal(G_IO_ERROR, G_IO_ERROR_FAILED,
			"The desktop did not give a picture.");

		capture_finish(self, NULL, error);
		return;
	}
	file = g_file_new_for_uri(uri);
	g_file_load_bytes_async(file, NULL, on_picture_read, self);
}

static void
on_asked(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Capture *self = user_data;
	g_autoptr(GError) error = NULL;
	g_autoptr(GVariant) reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error);

	if (reply != NULL)
		return;
	{
		g_autoptr(GError) told = g_error_new(G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
			"This desktop has no portal for pictures of windows (xdg-desktop-portal).");

		g_debug("ai-gui: the screenshot portal: %s", error->message);
		capture_finish(self, NULL, told);
	}
}

static void
capture_ask(Capture *self)
{
	GVariantBuilder options;
	g_autofree gchar *token = g_strdup_printf("ai_gui_%u", g_random_int());
	g_autofree gchar *sender = g_strdup(g_dbus_connection_get_unique_name(self->bus) + 1);
	g_autofree gchar *path = NULL;

	/* Listened for before it is asked: the answer may be quicker than the
	 * reply that names it. */
	g_strdelimit(sender, ".", '_');
	path = g_strdup_printf("/org/freedesktop/portal/desktop/request/%s/%s", sender, token);
	self->response_id = g_dbus_connection_signal_subscribe(self->bus, PORTAL_NAME,
		"org.freedesktop.portal.Request", "Response", path, NULL, G_DBUS_SIGNAL_FLAGS_NONE,
		on_response, self, NULL);
	g_variant_builder_init(&options, G_VARIANT_TYPE_VARDICT);
	g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token));
	g_variant_builder_add(&options, "{sv}", "interactive", g_variant_new_boolean(TRUE));
	g_variant_builder_add(&options, "{sv}", "modal", g_variant_new_boolean(TRUE));
	g_dbus_connection_call(self->bus, PORTAL_NAME, PORTAL_PATH, "org.freedesktop.portal.Screenshot", "Screenshot",
		g_variant_new("(sa{sv})", self->parent_handle != NULL ? self->parent_handle : "", &options),
		G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, on_asked, self);
}

#ifdef GDK_WINDOWING_WAYLAND
static void
on_handle(
	GdkToplevel *toplevel,
	const gchar *handle,
	gpointer     user_data
){
	Capture *self = user_data;

	self->parent_handle = handle != NULL ? g_strdup_printf("wayland:%s", handle) : NULL;
	capture_ask(self);
}
#endif

static void
on_bus(
	GObject      *source,
	GAsyncResult *result,
	gpointer      user_data
){
	Capture *self = user_data;
	g_autoptr(GError) error = NULL;

	self->bus = g_bus_get_finish(result, &error);
	if (self->bus == NULL)
	{
		capture_finish(self, NULL, error);
		return;
	}
#ifdef GDK_WINDOWING_WAYLAND
	{
		GdkSurface *surface = self->parent != NULL ? gtk_native_get_surface(GTK_NATIVE(self->parent)) : NULL;

		if (surface != NULL && GDK_IS_WAYLAND_TOPLEVEL(surface) &&
		    gdk_wayland_toplevel_export_handle(GDK_WAYLAND_TOPLEVEL(surface), on_handle, self, NULL))
			return;
	}
#endif
	capture_ask(self);
}

void
ai_gui_capture_window(
	GtkWindow        *parent,
	AiGuiCaptureFunc  done,
	gpointer          user_data
){
	Capture *self;

	g_return_if_fail(done != NULL);

	self = g_new0(Capture, 1);
	self->parent = parent != NULL ? g_object_ref(parent) : NULL;
	self->done = done;
	self->user_data = user_data;
	g_bus_get(G_BUS_TYPE_SESSION, NULL, on_bus, self);
}
