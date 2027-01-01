/*
 * ai-sqlite-private.h - Opening somebody else's SQLite database
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Private: NOT installed.  `static inline`, so a build without sqlite3
 * simply does not include it.
 */

#pragma once

#if !defined(AI_GLIB_COMPILATION)
#error "This is a private ai-glib header."
#endif

#include <gio/gio.h>
#include <sqlite3.h>

#include "core/ai-error.h"

G_BEGIN_DECLS

/* One row larger than this is refused by SQLite itself. */
#define AI_SQLITE_MAX_ROW (64 * 1024 * 1024)

static inline void
ai_sqlite_close(sqlite3 *db)
{
	if (db != NULL)
		sqlite3_close_v2(db);
}

static inline void
ai_sqlite_finalize(sqlite3_stmt *statement)
{
	sqlite3_finalize(statement);
}

G_DEFINE_AUTOPTR_CLEANUP_FUNC(sqlite3, ai_sqlite_close)
G_DEFINE_AUTOPTR_CLEANUP_FUNC(sqlite3_stmt, ai_sqlite_finalize)

/* A statement that is cancelled stops within this many VM steps. */
static inline int
ai_sqlite_progress(gpointer data)
{
	return g_cancellable_is_cancelled(G_CANCELLABLE(data)) ? 1 : 0;
}

static inline void
ai_sqlite_set_cancellable(sqlite3 *db, GCancellable *cancellable)
{
	sqlite3_progress_handler(db, cancellable != NULL ? 2000 : 0,
	                         cancellable != NULL ? ai_sqlite_progress : NULL,
	                         cancellable);
}

/*
 * Turn SQLite's answer into a GError, as a cancellation when that is what
 * stopped it.  Always FALSE, so a caller can return it.
 */
static inline gboolean
ai_sqlite_error(sqlite3 *db, GCancellable *cancellable, const gchar *what, GError **error)
{
	if (cancellable != NULL && g_cancellable_set_error_if_cancelled(cancellable, error))
		return FALSE;

	g_set_error(error, AI_ERROR, AI_ERROR_SERIALIZATION_ERROR, "%s: %s", what,
	            db != NULL ? sqlite3_errmsg(db) : "out of memory");
	return FALSE;
}

/*
 * Open a database another program owns, for reading only.
 *
 * The file is untrusted input: trusted_schema is off and the defensive flag
 * is on, so a view or a trigger somebody planted cannot call into anything.
 * A short busy timeout covers the owner writing at that moment.
 */
static inline sqlite3 *
ai_sqlite_open_foreign(const gchar *path, GCancellable *cancellable, GError **error)
{
	sqlite3 *db = NULL;

	if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX,
	                    NULL) != SQLITE_OK)
	{
		ai_sqlite_error(db, cancellable, "cannot open database", error);
		ai_sqlite_close(db);
		return NULL;
	}

	sqlite3_busy_timeout(db, 2000);
	sqlite3_limit(db, SQLITE_LIMIT_LENGTH, AI_SQLITE_MAX_ROW);
	sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, NULL);
	sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, NULL);
	ai_sqlite_set_cancellable(db, cancellable);
	return db;
}

G_END_DECLS
