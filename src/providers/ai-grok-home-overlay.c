/*
 * ai-grok-home-overlay.c - A throwaway GROK_HOME with extra config
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "providers/ai-grok-home-overlay.h"

#include <gio/gio.h>
#include <glib/gstdio.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <json-glib/json-glib.h>

#include "core/ai-config-text-private.h"

/* The one file the overlay owns rather than links. */
#define GROK_CONFIG_NAME "config.toml"

/* Stamped into every overlay so destroy can refuse a path that is not
 * one.  Removing a directory tree on the strength of a caller-supplied
 * string is worth one cheap check. */
#define GROK_OVERLAY_STAMP ".ai-glib-overlay"

/* Where grok keeps its conversations, and its login. */
#define GROK_SESSIONS_NAME "sessions"
#define GROK_AUTH_NAME "auth.json"

/*
 * What an isolated overlay leaves behind.  A plugin brings MCP servers of
 * its own, and the trust store is where a folder's .mcp.json, .grok and
 * .claude hooks are allowed to run: without it no folder is trusted.
 */
static const gchar * const grok_isolated_skips[] = {
    "trusted_folders.toml", "trusted_folders.toml.lock",
    "plugins", "installed-plugins", NULL
};

/* The config.toml tables that name MCP servers or lift folder trust. */
static const gchar * const grok_isolated_tables[] = {
    "mcp_servers", "plugins", "folder_trust", NULL
};

/* Far above any login grok writes; a bound on what is read back. */
#define GROK_AUTH_MAX (1024 * 1024)

/* A grok still exiting can write into the overlay behind the removal. */
#define GROK_REMOVE_PASSES 3

static gchar *
grok_default_home(void)
{
    const gchar *env = g_getenv("GROK_HOME");

    if (env != NULL && env[0] != '\0')
    {
        return g_strdup(env);
    }

    return g_build_filename(g_get_home_dir(), ".grok", NULL);
}

/*
 * Writes the overlay's config.toml: the source config, then the
 * fragment.  A missing source config is not an error -- a fresh grok
 * install has none, and the fragment alone is a valid config.  With
 * @isolated the source's own MCP servers are left out; a config that
 * cannot be followed far enough to do that is an error, not a copy.
 */
static gboolean
grok_overlay_write_config(
    const gchar  *overlay,
    const gchar  *source_home,
    const gchar  *fragment,
    gboolean      isolated,
    GError      **error
){
    g_autofree gchar *source_config = NULL;
    g_autofree gchar *dest_config = NULL;
    g_autofree gchar *base = NULL;
    g_autoptr(GString) out = NULL;

    source_config = g_build_filename(source_home, GROK_CONFIG_NAME, NULL);
    dest_config = g_build_filename(overlay, GROK_CONFIG_NAME, NULL);
    out = g_string_new(NULL);

    if (g_file_get_contents(source_config, &base, NULL, NULL))
    {
        if (isolated)
        {
            gchar *kept = ai_config_toml_drop(base, grok_isolated_tables,
                                              error);

            if (kept == NULL)
            {
                g_prefix_error(error, "%s: ", source_config);
                return FALSE;
            }
            g_free(base);
            base = kept;
        }
        g_string_append(out, base);
        if (out->len > 0 && out->str[out->len - 1] != '\n')
        {
            g_string_append_c(out, '\n');
        }
    }

    if (fragment != NULL && fragment[0] != '\0')
    {
        g_string_append_c(out, '\n');
        g_string_append(out, fragment);
        if (out->len > 0 && out->str[out->len - 1] != '\n')
        {
            g_string_append_c(out, '\n');
        }
    }

    return g_file_set_contents(dest_config, out->str, out->len, error);
}

gchar *
ai_grok_home_overlay_create(
    const gchar  *source_home,
    const gchar  *config_fragment_path,
    GError      **error
){
    g_autofree gchar *fragment = NULL;

    if (config_fragment_path != NULL && config_fragment_path[0] != '\0' &&
        !g_file_get_contents(config_fragment_path, &fragment, NULL, error))
        return NULL;
    return ai_grok_home_overlay_create_full(source_home, fragment, FALSE,
                                            error);
}

gchar *
ai_grok_home_overlay_create_full(
    const gchar  *source_home,
    const gchar  *fragment,
    gboolean      isolated,
    GError      **error
){
    g_autofree gchar *home = NULL;
    g_autofree gchar *overlay = NULL;
    g_autofree gchar *stamp = NULL;
    g_autoptr(GDir) dir = NULL;
    const gchar *name;

    g_return_val_if_fail(error == NULL || *error == NULL, NULL);

    home = source_home != NULL && source_home[0] != '\0'
        ? g_strdup(source_home)
        : grok_default_home();

    overlay = g_dir_make_tmp("ai-glib-grok-XXXXXX", error);
    if (overlay == NULL)
    {
        return NULL;
    }

    stamp = g_build_filename(overlay, GROK_OVERLAY_STAMP, NULL);
    if (!g_file_set_contents(stamp, "", 0, error))
    {
        ai_grok_home_overlay_destroy(overlay, home);
        return NULL;
    }

    /*
     * Only what exists can be linked.  A home that has held no session yet
     * gets the directory grok would make in it, or grok makes it in the
     * overlay and the conversations go with that.  No home at all is
     * left alone: there is no login in it to run grok with either.
     */
    {
        g_autofree gchar *sessions =
            g_build_filename(home, GROK_SESSIONS_NAME, NULL);

        if (g_mkdir(sessions, 0700) != 0 && errno != EEXIST)
        {
            g_debug("grok overlay: could not make %s: %s", sessions,
                    g_strerror(errno));
        }
    }

    /*
     * Link every entry of the real home except the config, so auth,
     * sessions and plugins keep working and anything grok writes lands
     * in the real directory rather than a temporary one that is about
     * to be deleted.
     */
    dir = g_dir_open(home, 0, NULL);
    if (dir != NULL)
    {
        while ((name = g_dir_read_name(dir)) != NULL)
        {
            g_autofree gchar *target = NULL;
            g_autofree gchar *link = NULL;

            if (g_strcmp0(name, GROK_CONFIG_NAME) == 0)
            {
                continue;
            }
            if (isolated && g_strv_contains(grok_isolated_skips, name))
            {
                continue;
            }

            target = g_build_filename(home, name, NULL);
            link = g_build_filename(overlay, name, NULL);

            /* Best effort: a home we cannot fully mirror is still more
             * useful than no overlay, and grok treats a missing
             * optional file as absent rather than as an error. */
            if (symlink(target, link) != 0)
            {
                g_debug("grok overlay: could not link %s: %s", name,
                        g_strerror(errno));
            }
        }
    }

    if (!grok_overlay_write_config(overlay, home, fragment, isolated,
                                   error))
    {
        ai_grok_home_overlay_destroy(overlay, home);
        return NULL;
    }

    return g_steal_pointer(&overlay);
}

/*
 * Carries a login grok renewed back to the real home.
 *
 * grok writes auth.json by writing a new file and renaming it over the
 * old one, or may: a rename replaces the overlay's link, not what the link
 * names, so the renewed token exists only here and the real home keeps one
 * the provider may already have retired.
 *
 * Only the login, only where the real home has one, only a regular file
 * that is newer and reads as a JSON object.  Everything else grok leaves
 * in the overlay is cache: it is not copied, so nothing a run left behind
 * becomes configuration of the real home.
 */
static void
grok_overlay_keep_login(gint overlay_fd, const gchar *source_home)
{
    g_autofree gchar *home = NULL;
    g_autofree gchar *real = NULL;
    g_autofree gchar *target = NULL;
    g_autofree gchar *text = NULL;
    g_autoptr(JsonParser) parser = NULL;
    g_autoptr(GError) error = NULL;
    JsonNode *root;
    struct stat ours;
    struct stat theirs;
    gsize length = 0;
    gint fd;

    fd = openat(overlay_fd, GROK_AUTH_NAME,
                O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return;     /* still the link, or never there */

    if (fstat(fd, &ours) != 0 || !S_ISREG(ours.st_mode) ||
        ours.st_size <= 0 || ours.st_size > GROK_AUTH_MAX)
    {
        close(fd);
        return;
    }

    home = source_home != NULL && source_home[0] != '\0'
        ? g_strdup(source_home)
        : grok_default_home();
    real = g_build_filename(home, GROK_AUTH_NAME, NULL);

    /* Through the person's own link, if their auth.json is one. */
    target = realpath(real, NULL);
    if (target == NULL || stat(target, &theirs) != 0 ||
        !S_ISREG(theirs.st_mode) ||
        ours.st_mtim.tv_sec < theirs.st_mtim.tv_sec ||
        (ours.st_mtim.tv_sec == theirs.st_mtim.tv_sec &&
         ours.st_mtim.tv_nsec <= theirs.st_mtim.tv_nsec))
    {
        close(fd);
        return;
    }

    text = g_malloc((gsize)ours.st_size);
    while (length < (gsize)ours.st_size)
    {
        gssize got = read(fd, text + length, (gsize)ours.st_size - length);

        if (got < 0 && errno == EINTR)
            continue;
        if (got <= 0)
            break;
        length += (gsize)got;
    }
    close(fd);

    parser = json_parser_new();
    if (!json_parser_load_from_data(parser, text, (gssize)length, NULL) ||
        (root = json_parser_get_root(parser)) == NULL ||
        !JSON_NODE_HOLDS_OBJECT(root))
    {
        g_debug("grok overlay: a login that is not JSON was not kept");
        return;
    }

    /* Whole or not at all: grok may be reading it for another run. */
    if (!g_file_set_contents_full(target, text, (gssize)length,
                                  G_FILE_SET_CONTENTS_CONSISTENT,
                                  (gint)(theirs.st_mode & 0777), &error))
    {
        g_message("grok: a renewed login could not be saved to %s: %s",
                  target, error->message);
    }
}

/*
 * Empties the directory @dir_fd names, but for @keep.  Never leaves it: an
 * entry is opened with O_NOFOLLOW and unlinked by name in its own parent,
 * so a link into the real home is removed as a link however it got there.
 */
static void
grok_overlay_empty(gint dir_fd, const gchar *keep)
{
    g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
    struct dirent *entry;
    DIR *dir;
    gint fd;
    guint i;

    /* closedir() closes what it was given, and @dir_fd is the caller's. */
    fd = openat(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    dir = fdopendir(fd);
    if (dir == NULL)
    {
        close(fd);
        return;
    }

    /*
     * Collect first, unlink after.  Removing entries while readdir is
     * walking the same directory is not defined to work, and the failure
     * would be a silently half-removed overlay rather than an error.
     */
    while ((entry = readdir(dir)) != NULL)
    {
        if (strcmp(entry->d_name, ".") != 0 &&
            strcmp(entry->d_name, "..") != 0 &&
            g_strcmp0(entry->d_name, keep) != 0)
            g_ptr_array_add(names, g_strdup(entry->d_name));
    }
    closedir(dir);

    for (i = 0; i < names->len; i++)
    {
        const gchar *name = g_ptr_array_index(names, i);
        gint child;

        if (unlinkat(dir_fd, name, 0) == 0)
            continue;

        /* Not a file or a link: a directory, which grok made. */
        child = openat(dir_fd, name,
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (child < 0)
            continue;
        (void)fchmod(child, 0700);
        grok_overlay_empty(child, NULL);
        close(child);
        (void)unlinkat(dir_fd, name, AT_REMOVEDIR);
    }
}

void
ai_grok_home_overlay_destroy(
    const gchar *overlay_path,
    const gchar *source_home
){
    struct stat st;
    gint fd;
    gint pass;

    if (overlay_path == NULL || overlay_path[0] == '\0')
    {
        return;
    }

    fd = open(overlay_path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
    {
        return;
    }

    /* Refuse anything this module did not create.  Without the stamp a
     * stale or mistaken path could delete a real grok home. */
    if (fstatat(fd, GROK_OVERLAY_STAMP, &st, AT_SYMLINK_NOFOLLOW) != 0)
    {
        g_debug("grok overlay: refusing to remove %s, not an overlay",
                overlay_path);
        close(fd);
        return;
    }

    grok_overlay_keep_login(fd, source_home);

    /*
     * The stamp goes last and comes back if the directory did not go, so
     * an overlay that could not be removed is still known for one.
     */
    for (pass = 0; pass < GROK_REMOVE_PASSES; pass++)
    {
        gint stamp;

        grok_overlay_empty(fd, GROK_OVERLAY_STAMP);
        (void)unlinkat(fd, GROK_OVERLAY_STAMP, 0);
        if (g_rmdir(overlay_path) == 0)
        {
            close(fd);
            return;
        }

        stamp = openat(fd, GROK_OVERLAY_STAMP,
                       O_WRONLY | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (stamp >= 0)
            close(stamp);
    }

    g_message("grok: the temporary home %s could not be removed: %s",
              overlay_path, g_strerror(errno));
    close(fd);
}
