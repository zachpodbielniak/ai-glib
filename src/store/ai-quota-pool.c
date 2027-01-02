/*
 * ai-quota-pool.c - What is left across several accounts and machines
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * A pool is a set of account reports, one per account, the freshest of each.
 * The one thing it must not do is count an account twice, so every account
 * is either identified -- a hash both machines arrive at for the same login
 * -- or it is not, and then one from another machine is shown but left out
 * of the sum: it may well be one that is in it already.
 *
 * Which way a percentage runs is decided in core/ai-quota.h and nowhere
 * here.
 */

#include "config.h"

#include <math.h>
#include <string.h>

#include "store/ai-quota-pool.h"
#include "store/ai-store-private.h"
#include "core/ai-error.h"
#include "core/ai-json-util.h"
#include "core/ai-quota.h"

#define SNAPSHOT_MAX ((gsize)(1024 * 1024))
#define CLAUDE_STATE_MAX ((gsize)(64 * 1024 * 1024))
#define MAX_ACCOUNTS (256)
#define MAX_PEERS    (256)

typedef struct
{
	gchar     *provider;
	gchar     *label;
	gchar     *identity;     /* NULL when nobody knows */
	gchar     *machine;
	gint64     checked_us;
	JsonArray *entries;
} Account;

typedef struct
{
	gchar   *provider;
	gchar   *label;
	gdouble  sum;
	guint    accounts;
	guint    unknown;
	gint64   reset_us;
} Window;

struct _AiQuotaPool
{
	GObject parent_instance;

	gchar     *machine;
	GPtrArray *accounts;
	GPtrArray *windows;      /* made on demand for @windows_at */
	gint64     windows_at;
};

/**
 * AiQuotaPool:
 *
 * What is left across accounts and machines.
 */
G_DEFINE_FINAL_TYPE(AiQuotaPool, ai_quota_pool, G_TYPE_OBJECT)

static void
account_free(gpointer data)
{
	Account *account = data;

	g_free(account->provider);
	g_free(account->label);
	g_free(account->identity);
	g_free(account->machine);
	json_array_unref(account->entries);
	g_free(account);
}

static void
window_free(gpointer data)
{
	Window *window = data;

	g_free(window->provider);
	g_free(window->label);
	g_free(window);
}

static void
ai_quota_pool_finalize(GObject *object)
{
	AiQuotaPool *self = AI_QUOTA_POOL(object);

	g_free(self->machine);
	g_ptr_array_unref(self->accounts);
	g_clear_pointer(&self->windows, g_ptr_array_unref);

	G_OBJECT_CLASS(ai_quota_pool_parent_class)->finalize(object);
}

static void
ai_quota_pool_class_init(AiQuotaPoolClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_quota_pool_finalize;
}

static void
ai_quota_pool_init(AiQuotaPool *self)
{
	self->accounts = g_ptr_array_new_with_free_func(account_free);
}

/**
 * ai_quota_pool_new:
 * @machine: (nullable): what to call this machine, or %NULL for its host
 *   name; machines that share a directory need different names
 *
 * Returns: (transfer full): an empty pool
 */
AiQuotaPool *
ai_quota_pool_new(const gchar *machine)
{
	AiQuotaPool *self = g_object_new(AI_TYPE_QUOTA_POOL, NULL);

	self->machine = g_utf8_make_valid(machine != NULL && machine[0] != '\0'
		? machine : g_get_host_name(), -1);
	return self;
}

/* Two ways to drive one CLI spend one allowance. */
static const gchar *
family_of(const gchar *provider)
{
	return g_strcmp0(provider, "claude-tmux") == 0 ? "claude-code" : provider;
}

/**
 * ai_quota_pool_dup_identity:
 * @provider: a canonical provider name
 * @config_dir: (nullable): the account's directory, or %NULL for the CLI's
 *   default
 *
 * Who an account is, for recognising it under another directory or on
 * another machine. It is a hash of the id the CLI keeps in its own settings:
 * it cannot be turned back, and no login or token is read for it. Only
 * Claude Code keeps such an id outside its credentials, so for every other
 * provider this is %NULL. Reads a file; not for a main loop.
 *
 * Returns: (transfer full) (nullable): the identity, or %NULL when it is
 *   not known
 */
gchar *
ai_quota_pool_dup_identity(const gchar *provider, const gchar *config_dir)
{
	g_autofree gchar *path = NULL;
	g_autofree gchar *salted = NULL;
	g_autoptr(JsonNode) state = NULL;
	const gchar *id;

	g_return_val_if_fail(provider != NULL, NULL);

	if (!g_str_equal(family_of(provider), "claude-code"))
		return NULL;

	path = g_build_filename(config_dir != NULL ? config_dir : g_get_home_dir(),
	                        ".claude.json", NULL);
	state = ai_store_read_json(path, CLAUDE_STATE_MAX, NULL);

	if (state == NULL)
		return NULL;

	id = ai_json_get_string(ai_json_get_object(json_node_get_object(state),
		"oauthAccount"), "accountUuid", NULL);

	if (id == NULL || id[0] == '\0')
		return NULL;

	salted = g_strconcat("ai-glib quota identity\nclaude\n", id, NULL);
	return g_compute_checksum_for_string(G_CHECKSUM_SHA256, salted, -1);
}

static gboolean
same_account(const Account *a, const Account *b)
{
	if (!g_str_equal(a->provider, b->provider))
		return FALSE;

	if (a->identity != NULL && b->identity != NULL)
		return g_str_equal(a->identity, b->identity);

	return a->identity == NULL && b->identity == NULL
		&& g_str_equal(a->machine, b->machine)
		&& g_strcmp0(a->label, b->label) == 0;
}

/* @account is taken.  The freshest report of an account is the account. */
static gboolean
add_account(AiQuotaPool *self, Account *account)
{
	guint i;

	g_clear_pointer(&self->windows, g_ptr_array_unref);

	for (i = 0; i < self->accounts->len; i++)
	{
		Account *known = g_ptr_array_index(self->accounts, i);

		if (!same_account(known, account))
			continue;

		if (known->checked_us >= account->checked_us)
		{
			account_free(account);
			return FALSE;
		}

		account_free(known);
		self->accounts->pdata[i] = account;
		return TRUE;
	}

	if (self->accounts->len >= MAX_ACCOUNTS)
	{
		account_free(account);
		return FALSE;
	}

	g_ptr_array_add(self->accounts, account);
	return TRUE;
}

static gint64
parse_time(const gchar *text)
{
	g_autoptr(GDateTime) when = text != NULL
		? g_date_time_new_from_iso8601(text, NULL) : NULL;

	return when != NULL ? ai_store_time_to_us(when) : 0;
}

static JsonArray *
copy_entries(JsonArray *entries)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_ARRAY);
	g_autoptr(JsonNode) copy = NULL;

	if (entries == NULL)
		return json_array_new();

	json_node_set_array(node, entries);
	copy = ai_store_json_dup(node);
	return json_node_dup_array(copy);
}

/**
 * ai_quota_pool_add_report:
 * @self: a pool
 * @report: what ai_cli_client_query_report_finish() gave for the account
 * @label: (nullable): what to call the account; it is written into what
 *   other machines read
 * @identity: (nullable): what ai_quota_pool_dup_identity() says
 *
 * Adds an account of this machine, or brings it up to date. A report of
 * past usage is not an allowance and is ignored.
 */
void
ai_quota_pool_add_report(
	AiQuotaPool *self,
	AiCliReport *report,
	const gchar *label,
	const gchar *identity
){
	g_autoptr(JsonNode) data = NULL;
	JsonObject *object;
	Account *account;

	g_return_if_fail(AI_IS_QUOTA_POOL(self));
	g_return_if_fail(AI_IS_CLI_REPORT(report));

	if (ai_cli_report_get_kind(report) != AI_CLI_REPORT_USAGE)
		return;

	data = ai_cli_report_dup_data(report);
	object = json_node_get_object(data);
	account = g_new0(Account, 1);
	account->provider = g_strdup(family_of(ai_cli_report_get_provider(report)));
	account->label = g_strdup(label != NULL ? label : "default");
	account->identity = g_strdup(identity);
	account->machine = g_strdup(self->machine);
	account->checked_us = parse_time(ai_json_get_string(object, "collected_at",
	                                                    NULL));
	account->entries = copy_entries(ai_json_get_array(object, "entries"));
	add_account(self, account);
}

/* ================================================================
 * Other machines
 * ================================================================ */

/**
 * ai_quota_pool_export:
 * @self: a pool
 *
 * This machine's own accounts, for ai_quota_pool_import() on another: the
 * labels, the identity hashes, when each was checked and what is left. Put
 * it where the other machine can read it in any way you like.
 *
 * Returns: (transfer full): JSON
 */
gchar *
ai_quota_pool_export(AiQuotaPool *self)
{
	g_autoptr(JsonNode) node = json_node_new(JSON_NODE_OBJECT);
	JsonObject *object = json_object_new();
	JsonArray *accounts = json_array_new();
	guint i;

	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), NULL);

	for (i = 0; i < self->accounts->len; i++)
	{
		Account *account = g_ptr_array_index(self->accounts, i);
		JsonObject *entry;

		if (!g_str_equal(account->machine, self->machine))
			continue;

		entry = json_object_new();
		json_object_set_string_member(entry, "provider", account->provider);
		json_object_set_string_member(entry, "label", account->label);
		ai_store_json_set_string(entry, "identity", account->identity);
		json_object_set_int_member(entry, "checked", account->checked_us);
		json_object_set_array_member(entry, "entries",
		                             copy_entries(account->entries));
		json_array_add_object_element(accounts, entry);
	}

	json_object_set_int_member(object, "version", 1);
	json_object_set_string_member(object, "machine", self->machine);
	json_object_set_array_member(object, "accounts", accounts);
	json_node_take_object(node, object);
	return ai_store_json_text(node, TRUE);
}

/**
 * ai_quota_pool_import:
 * @self: a pool
 * @json: what ai_quota_pool_export() gave on another machine
 * @error: return location for a #GError
 *
 * Adds another machine's accounts. One that is here already is replaced
 * only by a later reading. This machine's own export is ignored.
 *
 * Returns: how many accounts were added or brought up to date
 */
guint
ai_quota_pool_import(AiQuotaPool *self, const gchar *json, GError **error)
{
	g_autoptr(JsonParser) parser = json_parser_new();
	JsonObject *object;
	JsonArray *accounts;
	const gchar *machine;
	guint added = 0;
	guint i;
	gint64 now = g_get_real_time();

	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), 0);
	g_return_val_if_fail(json != NULL, 0);

	if (!g_utf8_validate(json, -1, NULL)
	    || !json_parser_load_from_data(parser, json, -1, error))
	{
		if (error != NULL && *error == NULL)
			g_set_error_literal(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR,
			                    "the accounts are not UTF-8 text");
		return 0;
	}

	object = ai_json_root_object(parser);
	accounts = ai_json_get_array(object, "accounts");
	machine = ai_json_get_string(object, "machine", NULL);

	if (accounts == NULL || machine == NULL
	    || ai_json_get_int(object, "version", 0) != 1)
	{
		g_set_error_literal(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR,
		                    "this is not a list of accounts ai-glib wrote");
		return 0;
	}

	if (g_str_equal(machine, self->machine))
		return 0;

	for (i = 0; i < json_array_get_length(accounts) && i < MAX_ACCOUNTS; i++)
	{
		JsonObject *entry = ai_json_array_get_object(accounts, i);
		const gchar *provider = ai_json_get_string(entry, "provider", NULL);
		gint64 checked = ai_json_get_int(entry, "checked", 0);
		Account *account;

		/* A clock that is ahead would win over every later reading. */
		if (provider == NULL || checked <= 0
		    || checked > now + 300 * G_USEC_PER_SEC)
			continue;

		account = g_new0(Account, 1);
		account->provider = g_strdup(family_of(provider));
		account->label = g_strdup(ai_json_get_string(entry, "label", "default"));
		account->identity = g_strdup(ai_json_get_string(entry, "identity", NULL));
		account->machine = g_strdup(machine);
		account->checked_us = checked;
		account->entries = copy_entries(ai_json_get_array(entry, "entries"));

		if (add_account(self, account))
			added++;
	}

	return added;
}

typedef struct
{
	gchar *directory;
	gchar *name;
	gchar *text;
} SyncJob;

static void
sync_job_free(gpointer data)
{
	SyncJob *job = data;

	g_free(job->directory);
	g_free(job->name);
	g_free(job->text);
	g_free(job);
}

static SyncJob *
sync_job_new(AiQuotaPool *self, const gchar *directory)
{
	SyncJob *job = g_new0(SyncJob, 1);
	g_autofree gchar *sum = g_compute_checksum_for_string(G_CHECKSUM_SHA256,
		self->machine, -1);

	/* Hashed: a machine's name need not be a file name. */
	job->name = g_strdup_printf("quota-%.16s.json", sum);
	job->directory = g_strdup(directory);
	job->text = ai_quota_pool_export(self);
	return job;
}

/* The files: ours written, everybody else's read.  NULL on error. */
static GPtrArray *
run_sync(SyncJob *job, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *path = g_build_filename(job->directory, job->name, NULL);
	g_autoptr(GPtrArray) texts = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GDir) dir = NULL;
	const gchar *name;

	if (!ai_store_make_directory(job->directory, error)
	    || !ai_store_write_file(path, job->text, -1, error))
		return NULL;

	dir = g_dir_open(job->directory, 0, error);

	if (dir == NULL)
		return NULL;

	while ((name = g_dir_read_name(dir)) != NULL && texts->len < MAX_PEERS)
	{
		g_autofree gchar *peer = NULL;
		g_autoptr(GError) local = NULL;
		gchar *text;

		if (g_cancellable_set_error_if_cancelled(cancellable, error))
			return NULL;

		if (!g_str_has_prefix(name, "quota-") || !g_str_has_suffix(name, ".json")
		    || g_str_equal(name, job->name))
			continue;

		peer = g_build_filename(job->directory, name, NULL);
		text = ai_store_read_file(peer, SNAPSHOT_MAX, NULL, &local);

		if (text != NULL)
			g_ptr_array_add(texts, text);
		else
			g_debug("quota: skipping %s: %s", peer, local->message);
	}

	return g_steal_pointer(&texts);
}

static gint
take_texts(AiQuotaPool *self, GPtrArray *texts)
{
	gint added = 0;
	guint i;

	for (i = 0; i < texts->len; i++)
	{
		g_autoptr(GError) error = NULL;

		added += (gint)ai_quota_pool_import(self, g_ptr_array_index(texts, i),
		                                    &error);

		if (error != NULL)
			g_debug("quota: skipping another machine's file: %s", error->message);
	}

	return added;
}

/**
 * ai_quota_pool_sync:
 * @self: a pool
 * @directory: a directory the machines share
 * @cancellable: (nullable): a #GCancellable
 * @error: return location for a #GError
 *
 * Writes this machine's accounts into @directory and takes in what the
 * others wrote there. How the directory gets from one machine to another --
 * a synchronised folder, a network mount, a git repository -- is not this
 * library's business: it opens no connection. Blocks; see
 * ai_quota_pool_sync_async().
 *
 * Returns: how many accounts were added or brought up to date, or -1
 */
gint
ai_quota_pool_sync(
	AiQuotaPool   *self,
	const gchar   *directory,
	GCancellable  *cancellable,
	GError       **error
){
	g_autoptr(GPtrArray) texts = NULL;
	SyncJob *job;

	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), -1);
	g_return_val_if_fail(directory != NULL, -1);

	job = sync_job_new(self, directory);
	texts = run_sync(job, cancellable, error);
	sync_job_free(job);
	return texts != NULL ? take_texts(self, texts) : -1;
}

static void
sync_worker(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
	g_autoptr(GError) error = NULL;
	GPtrArray *texts = run_sync(data, cancellable, &error);

	if (texts != NULL)
		g_task_return_pointer(task, texts, (GDestroyNotify)g_ptr_array_unref);
	else
		g_task_return_error(task, g_steal_pointer(&error));
}

/**
 * ai_quota_pool_sync_async:
 * @self: a pool
 * @directory: a directory the machines share
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * As ai_quota_pool_sync(), without blocking. The pool changes in
 * ai_quota_pool_sync_finish().
 */
void
ai_quota_pool_sync_async(
	AiQuotaPool         *self,
	const gchar         *directory,
	GCancellable        *cancellable,
	GAsyncReadyCallback  callback,
	gpointer             user_data
){
	g_autoptr(GTask) task = NULL;

	g_return_if_fail(AI_IS_QUOTA_POOL(self));
	g_return_if_fail(directory != NULL);

	task = g_task_new(self, cancellable, callback, user_data);
	g_task_set_source_tag(task, ai_quota_pool_sync_async);
	g_task_set_task_data(task, sync_job_new(self, directory), sync_job_free);
	g_task_run_in_thread(task, sync_worker);
}

/**
 * ai_quota_pool_sync_finish:
 * @self: a pool
 * @result: the result given to the callback
 * @error: return location for a #GError
 *
 * Returns: how many accounts were added or brought up to date, or -1
 */
gint
ai_quota_pool_sync_finish(
	AiQuotaPool   *self,
	GAsyncResult  *result,
	GError       **error
){
	g_autoptr(GPtrArray) texts = NULL;

	g_return_val_if_fail(g_task_is_valid(result, self), -1);

	texts = g_task_propagate_pointer(G_TASK(result), error);
	return texts != NULL ? take_texts(self, texts) : -1;
}

/* ================================================================
 * Accounts and windows
 * ================================================================ */

/**
 * ai_quota_pool_get_n_accounts:
 * @self: a pool
 *
 * Returns: how many different accounts it knows of
 */
guint
ai_quota_pool_get_n_accounts(AiQuotaPool *self)
{
	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), 0);

	return self->accounts->len;
}

/**
 * ai_quota_pool_get_account:
 * @self: a pool
 * @index_: which, from 0
 * @out_provider: (out) (optional) (transfer none): its provider
 * @out_label: (out) (optional) (transfer none): its label
 * @out_machine: (out) (optional) (transfer none): where it was last checked
 * @out_checked_us: (out) (optional): when, in microseconds since the epoch
 * @out_identified: (out) (optional): whether it would be recognised
 *   elsewhere
 *
 * Returns: %TRUE if there is an account at @index_
 */
gboolean
ai_quota_pool_get_account(
	AiQuotaPool  *self,
	guint         index_,
	const gchar **out_provider,
	const gchar **out_label,
	const gchar **out_machine,
	gint64       *out_checked_us,
	gboolean     *out_identified
){
	Account *account;

	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), FALSE);

	if (index_ >= self->accounts->len)
		return FALSE;

	account = g_ptr_array_index(self->accounts, index_);

	if (out_provider != NULL)
		*out_provider = account->provider;
	if (out_label != NULL)
		*out_label = account->label;
	if (out_machine != NULL)
		*out_machine = account->machine;
	if (out_checked_us != NULL)
		*out_checked_us = account->checked_us;
	if (out_identified != NULL)
		*out_identified = account->identity != NULL;

	return TRUE;
}

static Window *
window_for(GPtrArray *windows, const gchar *provider, const gchar *label)
{
	Window *window;
	guint i;

	for (i = 0; i < windows->len; i++)
	{
		window = g_ptr_array_index(windows, i);

		if (g_str_equal(window->provider, provider)
		    && g_str_equal(window->label, label))
			return window;
	}

	window = g_new0(Window, 1);
	window->provider = g_strdup(provider);
	window->label = g_strdup(label);
	g_ptr_array_add(windows, window);
	return window;
}

static gint
by_provider(gconstpointer a, gconstpointer b)
{
	const Window *left = *(Window * const *)a;
	const Window *right = *(Window * const *)b;
	gint order = g_strcmp0(left->provider, right->provider);

	return order != 0 ? order : g_strcmp0(left->label, right->label);
}

static void
make_windows(AiQuotaPool *self, gint64 now_us)
{
	guint i;

	if (self->windows != NULL && self->windows_at == now_us)
		return;

	g_clear_pointer(&self->windows, g_ptr_array_unref);
	self->windows = g_ptr_array_new_with_free_func(window_free);
	self->windows_at = now_us;

	for (i = 0; i < self->accounts->len; i++)
	{
		Account *account = g_ptr_array_index(self->accounts, i);
		gboolean doubtful = account->identity == NULL
			&& !g_str_equal(account->machine, self->machine);
		guint j;

		for (j = 0; j < json_array_get_length(account->entries); j++)
		{
			JsonObject *row = ai_json_array_get_object(account->entries, j);
			gdouble remaining = ai_quota_remaining(row);
			gint64 reset = parse_time(ai_json_get_string(row, "reset_at", NULL));
			Window *window;

			/* Money and token counts are in there too: not an allowance. */
			if (row == NULL || (!isfinite(remaining)
			    && g_strcmp0(ai_json_get_string(row, "unit", NULL), "percent") != 0))
				continue;

			window = window_for(self->windows, account->provider,
			                    ai_quota_row_label(row));

			/* A window that has been reset since is not what it was. */
			if (!isfinite(remaining) || doubtful || (reset > 0 && reset <= now_us))
			{
				window->unknown++;
				continue;
			}

			window->sum += remaining;
			window->accounts++;

			if (reset > 0 && (window->reset_us == 0 || reset < window->reset_us))
				window->reset_us = reset;
		}
	}

	g_ptr_array_sort(self->windows, by_provider);
}

/**
 * ai_quota_pool_get_n_windows:
 * @self: a pool
 * @now_us: the current time, in microseconds since the epoch
 *
 * Returns: how many kinds of allowance there are, such as Claude's five
 *   hours and its week
 */
guint
ai_quota_pool_get_n_windows(AiQuotaPool *self, gint64 now_us)
{
	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), 0);

	make_windows(self, now_us);
	return self->windows->len;
}

/**
 * ai_quota_pool_get_window:
 * @self: a pool
 * @index_: which, from 0
 * @now_us: the time given to ai_quota_pool_get_n_windows()
 * @out_provider: (out) (optional) (transfer none): the provider
 * @out_label: (out) (optional) (transfer none): the allowance
 * @out_remaining: (out) (optional): how much is left of all the accounts in
 *   the sum together, from 0 to 100, or -1 when it is known of none
 * @out_accounts: (out) (optional): how many accounts are in the sum
 * @out_unknown: (out) (optional): how many are not: those that did not say,
 *   those whose allowance has been reset since they were checked, and those
 *   of another machine that may be one of the others
 * @out_reset_us: (out) (optional): when the first of them is next reset, or
 *   0 when none says
 *
 * One kind of allowance across every account. Two accounts with 100 and 20
 * left have 60 left together, which is more than half a session of work but
 * not in one account.
 *
 * Returns: %TRUE if there is an allowance at @index_
 */
gboolean
ai_quota_pool_get_window(
	AiQuotaPool  *self,
	guint         index_,
	gint64        now_us,
	const gchar **out_provider,
	const gchar **out_label,
	gdouble      *out_remaining,
	guint        *out_accounts,
	guint        *out_unknown,
	gint64       *out_reset_us
){
	Window *window;

	g_return_val_if_fail(AI_IS_QUOTA_POOL(self), FALSE);

	make_windows(self, now_us);

	if (index_ >= self->windows->len)
		return FALSE;

	window = g_ptr_array_index(self->windows, index_);

	if (out_provider != NULL)
		*out_provider = window->provider;
	if (out_label != NULL)
		*out_label = window->label;
	if (out_remaining != NULL)
		*out_remaining = window->accounts > 0 ? window->sum / window->accounts : -1;
	if (out_accounts != NULL)
		*out_accounts = window->accounts;
	if (out_unknown != NULL)
		*out_unknown = window->unknown;
	if (out_reset_us != NULL)
		*out_reset_us = window->reset_us;

	return TRUE;
}
