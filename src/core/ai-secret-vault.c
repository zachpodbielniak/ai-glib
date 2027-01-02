/*
 * ai-secret-vault.c - A secret in a file instead of in the conversation
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A message is sent to a provider, kept in a transcript, and sent again
 * with every later turn. A secret in one is in all of those. Here it goes
 * into a file only its owner can read, in memory (XDG_RUNTIME_DIR is a
 * tmpfs), for a while, and the message gets the file's name.
 *
 * What this does not do is keep the secret from the agent. An agent that
 * may read files can read this one; that is how it uses it. See
 * docs/secrets.org.
 *
 * The time a file is to go is its modification time. That needs no list,
 * so a vault cleans up after one whose process was killed.
 *
 * Nothing here puts a value in an error, a log line or a property.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <glib/gstdio.h>

#include "core/ai-error.h"
#include "core/ai-secret-scan.h"
#include "core/ai-secret-vault.h"

#define MAX_SECRET (128 * 1024)
#define MAX_TTL (24 * 60 * 60)

struct _AiSecretVault
{
	GObject     parent_instance;
	GMutex      lock;        /* over files: a worker may be storing */
	gchar      *directory;
	GHashTable *files;       /* names this vault made */
	GSource    *timer;
	GArray     *due;         /* gint64, monotonic: when something runs out */
};

/**
 * AiSecretVault:
 *
 * Puts secrets in private files that expire.
 */
G_DEFINE_TYPE(AiSecretVault, ai_secret_vault, G_TYPE_OBJECT)

static void G_GNUC_PRINTF(3, 4)
vault_fail(GError **error, gint code, const gchar *format, ...)
{
	g_autofree gchar *message = NULL;
	va_list args;

	va_start(args, format);
	message = g_strdup_vprintf(format, args);
	va_end(args);
	g_set_error(error, AI_ERROR, code, "secrets: %s", message);
}

/* ================================================================
 * Files
 * ================================================================ */

/*
 * The folder, opened: made if it is not there, and refused when somebody
 * else owns it or can look into it. Everything after goes through the
 * descriptor, so it is this folder and not whatever has its name later.
 */
static gint
open_directory(AiSecretVault *self, gboolean create, GError **error)
{
	struct stat info;
	gint fd;

	if (self->directory == NULL)
	{
		vault_fail(error, AI_ERROR_NOT_SUPPORTED,
		           "there is no XDG_RUNTIME_DIR, so there is nowhere a secret would not be written to a disk");
		return -1;
	}
	if (create)
	{
		g_autofree gchar *parent = g_path_get_dirname(self->directory);

		if (g_mkdir_with_parents(parent, 0700) != 0 || (g_mkdir(self->directory, 0700) != 0 && errno != EEXIST))
		{
			gint saved = errno;

			vault_fail(error, AI_ERROR_PERMISSION_DENIED, "%s: %s", self->directory, g_strerror(saved));
			return -1;
		}
	}
	fd = g_open(self->directory, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
	if (fd < 0 || fstat(fd, &info) != 0)
	{
		gint saved = errno;

		if (fd >= 0)
			close(fd);
		vault_fail(error, AI_ERROR_PERMISSION_DENIED, "%s: %s", self->directory, g_strerror(saved));
		return -1;
	}
	if (info.st_uid != geteuid() || (info.st_mode & 0077) != 0)
	{
		close(fd);
		vault_fail(error, AI_ERROR_PERMISSION_DENIED, "%s can be read by others; it has to be yours, with mode 0700",
		           self->directory);
		return -1;
	}
	return fd;
}

static gboolean
write_all(gint fd, const gchar *data, gsize length)
{
	while (length > 0)
	{
		gssize wrote = write(fd, data, length);

		if (wrote < 0 && errno == EINTR)
			continue;
		if (wrote <= 0)
			return FALSE;
		data += wrote;
		length -= (gsize)wrote;
	}
	return TRUE;
}

/* Write over a file, then remove it. */
static gboolean
wipe_file(gint folder, const gchar *name)
{
	struct stat info;
	gint fd = openat(folder, name, O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);

	if (fd >= 0)
	{
		if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode))
		{
			static const gchar zero[4096];
			goffset left = MIN(info.st_size, (goffset)MAX_SECRET);

			while (left > 0 && write_all(fd, zero, (gsize)MIN(left, (goffset)sizeof(zero))))
				left -= MIN(left, (goffset)sizeof(zero));
		}
		close(fd);
	}
	return unlinkat(folder, name, 0) == 0;
}

/* `github-token-1f2e3d4c5b6a7988`: what it is, and nothing to guess it by. */
static gchar *
file_name(const gchar *label)
{
	guint8 random[8];
	g_autoptr(GString) out = g_string_new(NULL);
	const gchar *p;
	guint i;

	for (p = label != NULL ? label : ""; *p != '\0' && out->len < 40; p++)
	{
		if (g_ascii_isalnum(*p))
			g_string_append_c(out, g_ascii_tolower(*p));
		else if (out->len > 0 && out->str[out->len - 1] != '-')
			g_string_append_c(out, '-');
	}
	if (out->len == 0)
		g_string_append(out, "secret");
	if (out->str[out->len - 1] != '-')
		g_string_append_c(out, '-');
	if (getrandom(random, sizeof(random), 0) != (gssize)sizeof(random))
		for (i = 0; i < sizeof(random); i++)
			random[i] = (guint8)g_random_int_range(0, 256);
	for (i = 0; i < sizeof(random); i++)
		g_string_append_printf(out, "%02x", random[i]);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

static gchar *
store(AiSecretVault *self, const gchar *value, gsize length, const gchar *label, guint ttl, GError **error)
{
	g_autofree gchar *name = NULL;
	struct timespec times[2];
	gint folder;
	gint fd;
	gint saved = 0;

	if (length == 0 || length > MAX_SECRET)
	{
		vault_fail(error, AI_ERROR_INVALID_REQUEST, "a secret is between 1 byte and %d KiB", MAX_SECRET / 1024);
		return NULL;
	}
	ttl = MIN(ttl > 0 ? ttl : AI_SECRET_VAULT_DEFAULT_TTL, MAX_TTL);
	folder = open_directory(self, TRUE, error);
	if (folder < 0)
		return NULL;
	name = file_name(label);
	fd = openat(folder, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
	if (fd < 0)
		saved = errno;
	else
	{
		clock_gettime(CLOCK_REALTIME, &times[0]);
		times[1] = times[0];
		times[1].tv_sec += ttl;
		if (fchmod(fd, 0600) != 0 || !write_all(fd, value, length) || futimens(fd, times) != 0)
			saved = errno != 0 ? errno : EIO;
		close(fd);
		if (saved != 0)
			wipe_file(folder, name);
	}
	close(folder);
	if (saved != 0)
	{
		vault_fail(error, AI_ERROR_PERMISSION_DENIED, "%s: %s", self->directory, g_strerror(saved));
		return NULL;
	}
	{
		gchar *path = g_build_filename(self->directory, name, NULL);

		g_mutex_lock(&self->lock);
		g_hash_table_add(self->files, g_steal_pointer(&name));
		g_mutex_unlock(&self->lock);
		return path;
	}
}

/* Whether file_name() could have made @name: anything else is not ours to
 * wipe, in whatever directory the vault was given. */
static gboolean
is_secret_name(const gchar *name)
{
	gsize length = strlen(name);
	gsize i;

	if (length < 18 || name[length - 17] != '-')
		return FALSE;
	for (i = length - 16; i < length; i++)
		if (!g_ascii_isxdigit(name[i]))
			return FALSE;
	return TRUE;
}

/* Remove what is past its time, or, with @own, everything this vault made. */
static guint
sweep(AiSecretVault *self, gboolean own)
{
	g_autoptr(GPtrArray) names = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;
	gint folder;
	guint removed = 0;
	guint i;

	folder = open_directory(self, FALSE, NULL);
	if (folder < 0)
		return 0;
	dir = g_dir_open(self->directory, 0, NULL);
	while (dir != NULL && (name = g_dir_read_name(dir)) != NULL)
	{
		struct stat info;
		gboolean ours;

		if (!is_secret_name(name))
			continue;
		g_mutex_lock(&self->lock);
		ours = own && g_hash_table_contains(self->files, name);
		g_mutex_unlock(&self->lock);
		if (ours || (fstatat(folder, name, &info, AT_SYMLINK_NOFOLLOW) == 0 && S_ISREG(info.st_mode) &&
		             info.st_mtime <= time(NULL)))
			g_ptr_array_add(names, g_strdup(name));
	}
	for (i = 0; i < names->len; i++)
	{
		name = g_ptr_array_index(names, i);
		if (wipe_file(folder, name))
			removed++;
		g_mutex_lock(&self->lock);
		g_hash_table_remove(self->files, name);
		g_mutex_unlock(&self->lock);
	}
	close(folder);
	return removed;
}

/* ================================================================
 * The clock
 * ================================================================ */

static void
sweep_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	(void)data;
	(void)cancellable;
	g_task_return_int(task, (gssize)sweep(AI_SECRET_VAULT(source), FALSE));
}

static gboolean
on_expired(gpointer user_data);

/* Set the timer to the first of the times in the list. */
static void
arm(AiSecretVault *self, GMainContext *context)
{
	gint64 first = G_MAXINT64;
	guint i;

	if (self->timer != NULL)
	{
		g_source_destroy(self->timer);
		g_clear_pointer(&self->timer, g_source_unref);
	}
	if (self->due->len == 0)
		return;
	for (i = 0; i < self->due->len; i++)
		first = MIN(first, g_array_index(self->due, gint64, i));
	self->timer = g_timeout_source_new_seconds(MAX_TTL);
	g_source_set_callback(self->timer, on_expired, self, NULL);
	g_source_set_ready_time(self->timer, first);
	g_source_attach(self->timer, context);
}

static gboolean
on_expired(gpointer user_data)
{
	AiSecretVault *self = user_data;
	/* The one the timer is on, which need not be the thread's default
	 * while it is dispatched. */
	g_autoptr(GMainContext) context = g_main_context_ref(g_source_get_context(self->timer));
	g_autoptr(GTask) task = g_task_new(self, NULL, NULL, NULL);
	gint64 now = g_get_monotonic_time();
	guint i;

	for (i = self->due->len; i > 0; i--)
		if (g_array_index(self->due, gint64, i - 1) <= now)
			g_array_remove_index_fast(self->due, i - 1);
	arm(self, context);
	g_task_run_in_thread(task, sweep_thread);
	return G_SOURCE_REMOVE;
}

/* Look again when a secret stored now for @ttl seconds has run out. */
static void
schedule(AiSecretVault *self, guint ttl)
{
	g_autoptr(GMainContext) context = g_main_context_ref_thread_default();
	guint seconds = MIN(ttl > 0 ? ttl : AI_SECRET_VAULT_DEFAULT_TTL, MAX_TTL) + 1;
	gint64 due = g_get_monotonic_time() + (gint64)seconds * G_USEC_PER_SEC;

	g_array_append_val(self->due, due);
	arm(self, context);
}

/* ================================================================
 * The object
 * ================================================================ */

static void
ai_secret_vault_finalize(GObject *object)
{
	AiSecretVault *self = AI_SECRET_VAULT(object);

	if (self->timer != NULL)
	{
		g_source_destroy(self->timer);
		g_source_unref(self->timer);
	}
	if (g_hash_table_size(self->files) > 0)
		sweep(self, TRUE);
	g_hash_table_unref(self->files);
	g_array_unref(self->due);
	g_free(self->directory);
	g_mutex_clear(&self->lock);
	G_OBJECT_CLASS(ai_secret_vault_parent_class)->finalize(object);
}

static void
ai_secret_vault_class_init(AiSecretVaultClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_secret_vault_finalize;
}

static void
ai_secret_vault_init(AiSecretVault *self)
{
	g_mutex_init(&self->lock);
	self->due = g_array_new(FALSE, FALSE, sizeof(gint64));
	self->files = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
}

/**
 * ai_secret_vault_new:
 * @directory: (nullable): the folder for the files, or %NULL for
 *   `$XDG_RUNTIME_DIR/ai-glib/secrets`
 *
 * A place for secrets that are to be used and not said. What it stores is
 * gone after its time, and when the vault is.
 *
 * Without an XDG_RUNTIME_DIR storing fails: any other folder is on a disk,
 * where removing a file does not remove what was in it.
 *
 * Returns: (transfer full): a new #AiSecretVault
 */
AiSecretVault *
ai_secret_vault_new(const gchar *directory)
{
	AiSecretVault *self = g_object_new(AI_TYPE_SECRET_VAULT, NULL);
	const gchar *runtime = g_getenv("XDG_RUNTIME_DIR");

	/* Not g_get_user_runtime_dir(), which answers with the cache. */
	if (directory != NULL)
		self->directory = g_strdup(directory);
	else if (runtime != NULL && g_path_is_absolute(runtime))
		self->directory = g_build_filename(runtime, "ai-glib", "secrets", NULL);
	return self;
}

/**
 * ai_secret_vault_get_directory:
 * @self: an #AiSecretVault
 *
 * Returns: (transfer none) (nullable): the folder, or %NULL when there is
 *   nowhere to put one. An agent in a sandbox needs to be let into it
 */
const gchar *
ai_secret_vault_get_directory(AiSecretVault *self)
{
	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), NULL);

	return self->directory;
}

/**
 * ai_secret_vault_store:
 * @self: an #AiSecretVault
 * @value: the secret
 * @label: (nullable): what it is, in a word; part of the file's name, so
 *   nothing that is itself a secret
 * @ttl_seconds: how long to keep it, up to a day, or 0 for
 *   %AI_SECRET_VAULT_DEFAULT_TTL
 * @error: return location for a #GError
 *
 * Puts a secret in a file with mode 0600, with no newline after it. The
 * caller's copy of it is the caller's to wipe; see ai_secret_wipe().
 *
 * Writes here and now. On a main loop use ai_secret_vault_protect_async()
 * or a thread. Needs a loop on the calling thread to remove the file on
 * time; without one it goes with the next sweep, or with the vault.
 *
 * Returns: (transfer full) (nullable): the file's path, or %NULL with
 *   @error set
 */
gchar *
ai_secret_vault_store(
	AiSecretVault  *self,
	const gchar    *value,
	const gchar    *label,
	guint           ttl_seconds,
	GError        **error
){
	gchar *path;

	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), NULL);
	g_return_val_if_fail(value != NULL, NULL);

	sweep(self, FALSE);
	path = store(self, value, strlen(value), label, ttl_seconds, error);
	if (path != NULL)
		schedule(self, ttl_seconds);
	return path;
}

static gchar *
protect(AiSecretVault *self, const gchar *text, guint ttl, GError **error)
{
	g_autolist(AiSecretMatch) found = ai_secret_scan(text);
	g_autoptr(GString) out = g_string_new(NULL);
	guint at = 0;
	GList *l;

	for (l = found; l != NULL; l = l->next)
	{
		const gchar *name = ai_secret_match_get_name(l->data);
		g_autofree gchar *path = NULL;
		guint start = 0;
		guint len = 0;

		ai_secret_match_get_range(l->data, &start, &len);
		path = store(self, text + start, len, name, ttl, error);
		if (path == NULL)
		{
			/* What has been built so far has no secret in it. */
			return NULL;
		}
		g_string_append_len(out, text + at, start - at);
		g_string_append_printf(out, "[%s: read it from the file %s when a command needs it; do not print it]", name, path);
		at = start + len;
	}
	g_string_append(out, text + at);
	return g_string_free(g_steal_pointer(&out), FALSE);
}

/**
 * ai_secret_vault_protect:
 * @self: an #AiSecretVault
 * @text: a message that is about to be sent
 * @ttl_seconds: how long to keep each secret, or 0 for
 *   %AI_SECRET_VAULT_DEFAULT_TTL
 * @error: return location for a #GError
 *
 * Takes the secrets ai_secret_scan() finds out of a message, stores them,
 * and puts in the place of each a sentence that says which file has it.
 *
 * Returns: (transfer full) (nullable): the message without them, or %NULL
 *   with @error set, when nothing should be sent
 */
gchar *
ai_secret_vault_protect(
	AiSecretVault  *self,
	const gchar    *text,
	guint           ttl_seconds,
	GError        **error
){
	gchar *out;

	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), NULL);
	g_return_val_if_fail(text != NULL, NULL);

	sweep(self, FALSE);
	out = protect(self, text, ttl_seconds, error);
	if (g_hash_table_size(self->files) > 0)
		schedule(self, ttl_seconds);
	return out;
}

typedef struct
{
	gchar *text;
	guint  ttl;
} ProtectJob;

static void
protect_job_free(gpointer data)
{
	ProtectJob *job = data;

	ai_secret_wipe(job->text);
	g_free(job);
}

static void
protect_thread(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	AiSecretVault *self = source;
	ProtectJob *job = data;
	GError *error = NULL;
	gchar *out;

	(void)cancellable;
	sweep(self, FALSE);
	out = protect(self, job->text, job->ttl, &error);
	if (out != NULL)
		g_task_return_pointer(task, out, g_free);
	else
		g_task_return_error(task, error);
}

/**
 * ai_secret_vault_protect_async:
 * @self: an #AiSecretVault
 * @text: a message that is about to be sent
 * @ttl_seconds: how long to keep each secret, or 0 for the default
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when it is done
 * @user_data: data for @callback
 *
 * ai_secret_vault_protect() on a worker thread. The copy of @text it makes
 * is wiped.
 */
void
ai_secret_vault_protect_async(
	AiSecretVault       *self,
	const gchar         *text,
	guint                ttl_seconds,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;
	ProtectJob *job;

	g_return_if_fail(AI_IS_SECRET_VAULT(self));
	g_return_if_fail(text != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_secret_vault_protect_async);
	job = g_new0(ProtectJob, 1);
	job->text = g_strdup(text);
	job->ttl = ttl_seconds;
	g_task_set_task_data(task, job, protect_job_free);
	g_task_run_in_thread(task, protect_thread);
}

/**
 * ai_secret_vault_protect_finish:
 * @self: an #AiSecretVault
 * @result: the #GAsyncResult
 * @error: return location for a #GError
 *
 * Returns: (transfer full) (nullable): the message without secrets, or
 *   %NULL with @error set
 */
gchar *
ai_secret_vault_protect_finish(
	AiSecretVault  *self,
	GAsyncResult   *result,
	GError        **error
){
	ProtectJob *job;
	gboolean any;

	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), NULL);
	g_return_val_if_fail(g_task_is_valid(result, self), NULL);

	job = g_task_get_task_data(G_TASK(result));
	g_mutex_lock(&self->lock);
	any = g_hash_table_size(self->files) > 0;
	g_mutex_unlock(&self->lock);
	if (any)
		schedule(self, job->ttl);
	return g_task_propagate_pointer(G_TASK(result), error);
}

/**
 * ai_secret_vault_forget:
 * @self: an #AiSecretVault
 * @path: what ai_secret_vault_store() returned
 * @error: return location for a #GError
 *
 * Overwrites a secret's file and removes it.
 *
 * Returns: %TRUE when it is gone
 */
gboolean
ai_secret_vault_forget(
	AiSecretVault  *self,
	const gchar    *path,
	GError        **error
){
	g_autofree gchar *folder_name = NULL;
	g_autofree gchar *name = NULL;
	gboolean done;
	gint folder;
	gint saved;

	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), FALSE);
	g_return_val_if_fail(path != NULL, FALSE);

	folder_name = g_path_get_dirname(path);
	name = g_path_get_basename(path);
	if (g_strcmp0(folder_name, self->directory) != 0 || name[0] == '.')
	{
		vault_fail(error, AI_ERROR_INVALID_REQUEST, "%s is not one of this vault's files", path);
		return FALSE;
	}
	folder = open_directory(self, FALSE, error);
	if (folder < 0)
		return FALSE;
	done = wipe_file(folder, name);
	saved = errno;
	close(folder);
	g_mutex_lock(&self->lock);
	g_hash_table_remove(self->files, name);
	g_mutex_unlock(&self->lock);
	if (!done && saved != ENOENT)
	{
		vault_fail(error, AI_ERROR_PERMISSION_DENIED, "%s: %s", path, g_strerror(saved));
		return FALSE;
	}
	return TRUE;
}

/**
 * ai_secret_vault_sweep:
 * @self: an #AiSecretVault
 *
 * Removes every file in the folder whose time has passed, one left by a
 * process that is gone included.
 *
 * Returns: how many
 */
guint
ai_secret_vault_sweep(AiSecretVault *self)
{
	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), 0);

	return sweep(self, FALSE);
}

/**
 * ai_secret_vault_clear:
 * @self: an #AiSecretVault
 *
 * Removes everything this vault stored, now. Freeing the vault does too.
 *
 * Returns: how many
 */
guint
ai_secret_vault_clear(AiSecretVault *self)
{
	g_return_val_if_fail(AI_IS_SECRET_VAULT(self), 0);

	return sweep(self, TRUE);
}
