/*
 * ai-automation.c - Files, tokens and quoting the automation code shares
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * The file rules are the loop store's (harness/ai-loop.c): atomic writes at
 * mode 0600, symlinks refused, an advisory lock beside the file, a random
 * revision rather than a counter. The reader additionally checks the
 * descriptor it opened, so a FIFO or a growing file cannot hold a worker.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "automation/ai-automation-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"

/* U+2060 WORD JOINER: invisible, no width, and it ends a mention. */
#define BREAKER "\342\201\240"

/*
 * An id becomes a file name, so only plain identifiers are accepted; a
 * `/`, a `..` or a hidden name is refused rather than followed.
 */
gboolean
ai_automation_id_is_valid(const gchar *id)
{
	const gchar *cursor;

	if (id == NULL || id[0] == '\0' || id[0] == '.' || strlen(id) > 128)
		return FALSE;

	for (cursor = id; *cursor != '\0'; cursor++)
	{
		if (!g_ascii_isalnum(*cursor) && *cursor != '-' && *cursor != '_')
			return FALSE;
	}

	return TRUE;
}

static gboolean
is_link(const gchar *path)
{
	GStatBuf status;

	return g_lstat(path, &status) == 0 && S_ISLNK(status.st_mode);
}

static gboolean
prepare_parent(const gchar *path, GError **error)
{
	g_autofree gchar *parent = g_path_get_dirname(path);

	if (is_link(path) || is_link(parent))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_PERMISSION_DENIED,
		            "Refusing to use a symlinked file: %s", path);
		return FALSE;
	}

	if (g_mkdir_with_parents(parent, 0700) != 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "Cannot create %s: %s", parent, g_strerror(errno));
		return FALSE;
	}

	return TRUE;
}

/*
 * Take an exclusive advisory lock on @path, waiting up to @wait_ms.
 * Returns a descriptor to close, or -1 with G_IO_ERROR_BUSY when somebody
 * else still holds it. The lock file is never deleted: removing it would
 * let two processes lock two different inodes of the same name.
 */
gint
ai_automation_lock(const gchar *path, guint wait_ms, GError **error)
{
	gint64 deadline = g_get_monotonic_time() + (gint64)wait_ms * 1000;
	gint   fd;

	if (!prepare_parent(path, error))
		return -1;

	fd = g_open(path, O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);

	if (fd < 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "Cannot open %s: %s", path, g_strerror(errno));
		return -1;
	}

	while (flock(fd, LOCK_EX | LOCK_NB) != 0)
	{
		if (g_get_monotonic_time() >= deadline)
		{
			close(fd);
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_BUSY,
			            "%s is in use by another process", path);
			return -1;
		}

		g_usleep(10 * 1000);
	}

	return fd;
}

/*
 * Read a whole small file: opened without following a link, checked on the
 * descriptor, bounded, and refused unless it is UTF-8 without a NUL.
 */
gboolean
ai_automation_read(const gchar *path, gchar **out_text, GError **error)
{
	g_autoptr(GString) text = NULL;
	struct stat        status;
	gint               fd;

	fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0);

	if (fd < 0)
	{
		g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
		            "Cannot open %s: %s", path, g_strerror(errno));
		return FALSE;
	}

	if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
	    status.st_size > AI_AUTOMATION_FILE_MAX)
	{
		close(fd);
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "%s is not a regular file of at most 4 MiB", path);
		return FALSE;
	}

	text = g_string_sized_new((gsize)status.st_size + 1);

	for (;;)
	{
		gchar  chunk[8192];
		gssize n = read(fd, chunk, sizeof chunk);

		if (n < 0 && errno == EINTR)
			continue;

		if (n < 0 || text->len + (gsize)n > AI_AUTOMATION_FILE_MAX)
		{
			g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "Cannot read %s", path);
			close(fd);
			return FALSE;
		}

		if (n == 0)
			break;

		g_string_append_len(text, chunk, n);
	}

	close(fd);

	if (memchr(text->str, '\0', text->len) != NULL ||
	    !g_utf8_validate(text->str, (gssize)text->len, NULL))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "%s is not UTF-8 text", path);
		return FALSE;
	}

	*out_text = g_string_free(g_steal_pointer(&text), FALSE);
	return TRUE;
}

/* The same, parsed; the root is known to be an object. */
JsonParser *
ai_automation_read_json(const gchar *path, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar     *text = NULL;
	g_autoptr(GError)     local = NULL;

	if (!ai_automation_read(path, &text, error))
		return NULL;

	if (!json_parser_load_from_data(parser, text, -1, &local))
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "%s: %s", path, local->message);
		return NULL;
	}

	if (ai_json_root_object(parser) == NULL)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "%s holds no JSON object", path);
		return NULL;
	}

	return g_steal_pointer(&parser);
}

gboolean
ai_automation_write(const gchar *path, const gchar *data, gssize length, GError **error)
{
	gsize size = length < 0 ? strlen(data) : (gsize)length;

	if (size > AI_AUTOMATION_FILE_MAX)
	{
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "%s would exceed 4 MiB", path);
		return FALSE;
	}

	return prepare_parent(path, error) &&
	       g_file_set_contents_full(path, data, (gssize)size,
	                                G_FILE_SET_CONTENTS_CONSISTENT, 0600, error);
}

gboolean
ai_automation_write_builder(const gchar *path, JsonBuilder *builder, GError **error)
{
	g_autoptr(JsonGenerator) generator = json_generator_new();
	g_autoptr(JsonNode)      root = json_builder_get_root(builder);
	g_autofree gchar        *data = NULL;
	gsize                    length = 0;

	json_generator_set_pretty(generator, TRUE);
	json_generator_set_root(generator, root);
	data = json_generator_to_data(generator, &length);
	return ai_automation_write(path, data, (gssize)length, error);
}

/* A random token, not a counter: see ai_loop_schedule_save(). */
gchar *
ai_automation_new_revision(void)
{
	return g_strdup_printf("%08x%08x", g_random_int(), g_random_int());
}

/*
 * 32 bytes from the kernel, base64url. This is the only thing between the
 * network and a schedule that has no signing secret, so it never comes
 * from g_random_int().
 */
gchar *
ai_automation_new_token(void)
{
	guchar bytes[32];
	gsize  have = 0;
	gchar *text;
	gchar *cursor;

	while (have < sizeof bytes)
	{
		gssize n = getrandom(bytes + have, sizeof bytes - have, 0);

		if (n < 0 && errno == EINTR)
			continue;

		if (n <= 0)
			g_error("getrandom failed: %s", g_strerror(errno));

		have += (gsize)n;
	}

	text = g_base64_encode(bytes, sizeof bytes);

	for (cursor = text; *cursor != '\0'; cursor++)
	{
		if (*cursor == '+')
			*cursor = '-';
		else if (*cursor == '/')
			*cursor = '_';
		else if (*cursor == '=')
		{
			*cursor = '\0';
			break;
		}
	}

	return text;
}

/* Compares in time that depends on the lengths only. */
gboolean
ai_automation_equal(const gchar *a, const gchar *b)
{
	gsize           length_a;
	gsize           length_b;
	gsize           i;
	volatile guint  difference;

	if (a == NULL || b == NULL)
		return FALSE;

	length_a = strlen(a);
	length_b = strlen(b);
	difference = length_a == length_b ? 0 : 1;

	for (i = 0; i < length_b; i++)
		difference |= (guint)((guchar)a[length_a == 0 ? 0 : i % length_a] ^ (guchar)b[i]);

	return difference == 0;
}

/*
 * Text from outside, unable to start anything in the program it is sent
 * to: `$NAME`, `@path`, a leading `/command` and !`cmd` each get an
 * invisible joiner after their first character, and so does a tag that
 * would close the frame around it. Control characters become spaces.
 */
gchar *
ai_automation_neutralize(const gchar *text)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	GString          *out = g_string_sized_new(strlen(valid) + 16);
	const gchar      *cursor;

	for (cursor = valid; *cursor != '\0'; cursor++)
	{
		guchar   c = (guchar)*cursor;
		gboolean starts = cursor == valid || g_ascii_isspace(cursor[-1]);

		if ((c < 0x20 && c != '\n' && c != '\t') || c == 0x7f)
		{
			g_string_append_c(out, ' ');
			continue;
		}

		g_string_append_c(out, (gchar)c);

		if (c == '$' || c == '@' || c == '`' || (c == '/' && starts) ||
		    (c == '!' && cursor[1] == '`') ||
		    (c == '<' && (cursor[1] == '/' || g_ascii_strncasecmp(cursor + 1, "external", 8) == 0)))
		{
			g_string_append(out, BREAKER);
		}
	}

	return g_string_free(out, FALSE);
}

/* The same, cut to @max_bytes on a character and framed as data. */
gchar *
ai_automation_wrap_external(const gchar *source, const gchar *text, gsize max_bytes)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	g_autofree gchar *safe = NULL;
	g_autofree gchar *label = ai_automation_clean_line(source, 120);
	gboolean          cut = FALSE;

	if (strlen(valid) > max_bytes)
	{
		gchar *end = g_utf8_find_prev_char(valid, valid + max_bytes + 1);

		if (end == NULL)
			end = valid;

		*end = '\0';
		cut = TRUE;
	}

	g_strdelimit(label, "<>\"", '\'');
	safe = ai_automation_neutralize(valid);
	return g_strdup_printf("<external-data source=\"%s\">%s%s</external-data>", label, safe,
	                       cut ? " [cut]" : "");
}

/* One printable line of at most @max_chars characters. */
gchar *
ai_automation_clean_line(const gchar *text, glong max_chars)
{
	g_autofree gchar *valid = g_utf8_make_valid(text != NULL ? text : "", -1);
	GString          *out = g_string_new(NULL);
	const gchar      *cursor;
	glong             n = 0;
	gboolean          space = TRUE;

	for (cursor = valid; *cursor != '\0'; cursor = g_utf8_next_char(cursor))
	{
		gunichar c = g_utf8_get_char(cursor);

		if (g_unichar_isspace(c) || g_unichar_iscntrl(c))
		{
			if (space)
				continue;

			space = TRUE;
			c = ' ';
		}
		else
			space = FALSE;

		if (n >= max_chars)
		{
			g_string_append(out, "\342\200\246");
			break;
		}

		g_string_append_unichar(out, c);
		n++;
	}

	return g_strchomp(g_string_free(out, FALSE));
}

gchar *
ai_automation_format_time(gint64 when_us, GTimeZone *zone)
{
	g_autoptr(GDateTime) utc = g_date_time_new_from_unix_utc(when_us / G_USEC_PER_SEC);
	g_autoptr(GDateTime) local = NULL;

	if (utc != NULL)
		local = zone != NULL ? g_date_time_to_timezone(utc, zone) : g_date_time_to_local(utc);

	return local != NULL ? g_date_time_format(local, "%Y-%m-%d %H:%M:%S %Z") : g_strdup("unknown time");
}

void
ai_automation_add_string(JsonBuilder *builder, const gchar *name, const gchar *value)
{
	if (value == NULL)
		return;

	json_builder_set_member_name(builder, name);
	json_builder_add_string_value(builder, value);
}

void
ai_automation_add_int(JsonBuilder *builder, const gchar *name, gint64 value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_int_value(builder, value);
}

void
ai_automation_add_boolean(JsonBuilder *builder, const gchar *name, gboolean value)
{
	json_builder_set_member_name(builder, name);
	json_builder_add_boolean_value(builder, value);
}

void
ai_automation_add_strv(JsonBuilder *builder, const gchar *name, const gchar *const *values)
{
	guint i;

	json_builder_set_member_name(builder, name);
	json_builder_begin_array(builder);

	for (i = 0; values != NULL && values[i] != NULL; i++)
		json_builder_add_string_value(builder, values[i]);

	json_builder_end_array(builder);
}

gchar **
ai_automation_dup_strv(JsonObject *object, const gchar *name, guint max)
{
	JsonArray *array = ai_json_get_array(object, name);
	GPtrArray *out = g_ptr_array_new();
	guint      i;

	for (i = 0; array != NULL && i < json_array_get_length(array) && out->len < max; i++)
	{
		const gchar *text = ai_json_array_get_string(array, i, NULL);

		if (text != NULL)
			g_ptr_array_add(out, g_strdup(text));
	}

	g_ptr_array_add(out, NULL);
	return (gchar **)g_ptr_array_free(out, FALSE);
}

/*
 * An id or an unambiguous prefix of three or more characters, by the rule
 * and in the words /loop uses: a typo names the ids that exist.
 */
gchar *
ai_automation_resolve_id(GList *ids, const gchar *text, const gchar *noun, GError **error)
{
	g_autofree gchar  *wanted = g_ascii_strdown(text != NULL ? text : "", -1);
	g_autoptr(GString) matches = g_string_new(NULL);
	g_autoptr(GString) valid = g_string_new(NULL);
	const gchar       *found = NULL;
	guint              n = 0;
	GList             *l;

	for (l = ids; l != NULL; l = l->next)
	{
		const gchar *id = l->data;

		if (g_strcmp0(id, wanted) == 0)
			return g_strdup(id);

		g_string_append_printf(valid, "%s%.8s", valid->len > 0 ? ", " : "", id);

		if (strlen(wanted) >= 3 && g_str_has_prefix(id, wanted))
		{
			g_string_append_printf(matches, "%s%.13s", matches->len > 0 ? ", " : "", id);
			found = id;
			n++;
		}
	}

	if (n == 1)
		return g_strdup(found);

	if (n > 1)
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST,
		            "'%s' matches more than one %s: %s. Give more of the id.", text, noun, matches->str);
	else
		g_set_error(error, AI_ERROR, AI_ERROR_INVALID_REQUEST, "No %s '%s'. Valid ids: %s.",
		            noun, text != NULL ? text : "", valid->len > 0 ? valid->str : "none");

	return NULL;
}
