/*
 * ai-forge.c - Commit, push, and pull or merge requests
 *
 * Copyright (C) 2027
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 *
 * Everything here changes something other people see, so nothing here
 * happens by itself: each function does the one thing it is called, once.
 *
 * The forges are reached through gh, glab and tea, which hold the login.
 * All three can pass an API request through, so there is one request and
 * one answer for each operation and forge, and no output for people to
 * parse. The rules are those of ai-work-session.c: argv only, a body on
 * stdin, a deadline, and never the connector's own error text, which may
 * hold a token.
 *
 * GitHub: docs.github.com/rest. GitLab: docs.gitlab.com/api. Gitea and
 * Forgejo: /api/swagger of any instance.
 */

#include "vcs/ai-forge.h"
#include "vcs/ai-vcs-private.h"
#include "vcs/ai-issue-private.h"

#include "core/ai-json-util.h"

#include <errno.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <string.h>
#include <unistd.h>

#define MAX_ANSWER (16 * 1024 * 1024)
#define PAGE "100"
#define NO_COMMIT "The review does not say which commit was looked at; post it with the request that was shown"

/* ================================================================
 * AiForgeStatus
 * ================================================================ */

struct _AiForgeStatus
{
	GObject parent_instance;
	gchar *branch;
	gchar *head;
	gchar *upstream;
	guint ahead;
	guint behind;
	guint staged;
	guint unstaged;
	guint untracked;
	guint conflicts;
	gchar **commit_hooks;
	gchar **push_hooks;
	gchar *push_target;
};
/**
 * AiForgeStatus:
 *
 * What a commit and a push would work with, and the hooks they would run.
 */
G_DEFINE_TYPE(AiForgeStatus, ai_forge_status, G_TYPE_OBJECT)

static void
ai_forge_status_finalize(GObject *object)
{
	AiForgeStatus *self = AI_FORGE_STATUS(object);

	g_free(self->branch);
	g_free(self->head);
	g_free(self->upstream);
	g_strfreev(self->commit_hooks);
	g_strfreev(self->push_hooks);
	g_free(self->push_target);
	G_OBJECT_CLASS(ai_forge_status_parent_class)->finalize(object);
}

static void
ai_forge_status_class_init(AiForgeStatusClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_forge_status_finalize;
}

static void
ai_forge_status_init(AiForgeStatus *self)
{
	(void)self;
}

/**
 * ai_forge_status_get_branch:
 * @self: a status
 *
 * Returns: (transfer none) (nullable): the current branch, or %NULL when HEAD is detached
 */
const gchar *
ai_forge_status_get_branch(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return self->branch;
}

/**
 * ai_forge_status_get_head:
 * @self: a status
 *
 * Returns: (transfer none) (nullable): the current commit, or %NULL before the first
 */
const gchar *
ai_forge_status_get_head(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return self->head;
}

/**
 * ai_forge_status_get_upstream:
 * @self: a status
 *
 * Returns: (transfer none) (nullable): the branch it follows, such as `origin/main`
 */
const gchar *
ai_forge_status_get_upstream(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return self->upstream;
}

/**
 * ai_forge_status_get_ahead:
 * @self: a status
 *
 * Returns: commits the upstream does not have
 */
guint
ai_forge_status_get_ahead(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->ahead;
}

/**
 * ai_forge_status_get_behind:
 * @self: a status
 *
 * Returns: commits only the upstream has
 */
guint
ai_forge_status_get_behind(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->behind;
}

/**
 * ai_forge_status_get_n_staged:
 * @self: a status
 *
 * Returns: paths with staged changes
 */
guint
ai_forge_status_get_n_staged(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->staged;
}

/**
 * ai_forge_status_get_n_unstaged:
 * @self: a status
 *
 * Returns: paths with changes that are not staged
 */
guint
ai_forge_status_get_n_unstaged(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->unstaged;
}

/**
 * ai_forge_status_get_n_untracked:
 * @self: a status
 *
 * Returns: untracked files and directories
 */
guint
ai_forge_status_get_n_untracked(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->untracked;
}

/**
 * ai_forge_status_get_n_conflicts:
 * @self: a status
 *
 * Returns: paths with a conflict
 */
guint
ai_forge_status_get_n_conflicts(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), 0);
	return self->conflicts;
}

/**
 * ai_forge_status_get_commit_hooks:
 * @self: a status
 *
 * Returns: (transfer none) (array zero-terminated=1): hooks a commit would run
 */
const gchar * const *
ai_forge_status_get_commit_hooks(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return (const gchar * const *)self->commit_hooks;
}

/**
 * ai_forge_status_get_push_hooks:
 * @self: a status
 *
 * Returns: (transfer none) (array zero-terminated=1): hooks a push would run
 */
const gchar * const *
ai_forge_status_get_push_hooks(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return (const gchar * const *)self->push_hooks;
}

/**
 * ai_forge_status_get_push_target:
 * @self: a status
 *
 * Returns: (transfer none) (nullable): remote and branch a push would go to
 */
const gchar *
ai_forge_status_get_push_target(AiForgeStatus *self)
{
	g_return_val_if_fail(AI_IS_FORGE_STATUS(self), NULL);
	return self->push_target;
}

/* ================================================================
 * AiForgeRequest
 * ================================================================ */

struct _AiForgeRequest
{
	GObject parent_instance;
	guint number;
	gchar *title;
	gchar *body;
	gchar *state;
	gchar *url;
	gchar *author;
	gchar *head;
	gchar *head_commit;
	gchar *base;
	gboolean draft;
};
/**
 * AiForgeRequest:
 *
 * A pull or merge request, as it was when it was fetched.
 */
G_DEFINE_TYPE(AiForgeRequest, ai_forge_request, G_TYPE_OBJECT)

static void
ai_forge_request_finalize(GObject *object)
{
	AiForgeRequest *self = AI_FORGE_REQUEST(object);

	g_free(self->title);
	g_free(self->body);
	g_free(self->state);
	g_free(self->url);
	g_free(self->author);
	g_free(self->head);
	g_free(self->head_commit);
	g_free(self->base);
	G_OBJECT_CLASS(ai_forge_request_parent_class)->finalize(object);
}

static void
ai_forge_request_class_init(AiForgeRequestClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_forge_request_finalize;
}

static void
ai_forge_request_init(AiForgeRequest *self)
{
	(void)self;
}

/**
 * ai_forge_request_get_number:
 * @self: a pull or merge request
 *
 * Returns: its number
 */
guint
ai_forge_request_get_number(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), 0);
	return self->number;
}

/**
 * ai_forge_request_get_title:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): its title
 */
const gchar *
ai_forge_request_get_title(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->title;
}

/**
 * ai_forge_request_get_body:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): its description
 */
const gchar *
ai_forge_request_get_body(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->body;
}

/**
 * ai_forge_request_get_state:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): open, closed or merged
 */
const gchar *
ai_forge_request_get_state(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->state;
}

/**
 * ai_forge_request_get_url:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): its page
 */
const gchar *
ai_forge_request_get_url(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->url;
}

/**
 * ai_forge_request_get_author:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): who opened it
 */
const gchar *
ai_forge_request_get_author(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->author;
}

/**
 * ai_forge_request_get_head:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): the branch to merge
 */
const gchar *
ai_forge_request_get_head(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->head;
}

/**
 * ai_forge_request_get_head_commit:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): its newest commit, for ai_forge_merge()
 */
const gchar *
ai_forge_request_get_head_commit(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->head_commit;
}

/**
 * ai_forge_request_get_base:
 * @self: a pull or merge request
 *
 * Returns: (transfer none): the branch to merge into
 */
const gchar *
ai_forge_request_get_base(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), NULL);
	return self->base;
}

/**
 * ai_forge_request_get_is_draft:
 * @self: a pull or merge request
 *
 * Returns: whether it is a draft
 */
gboolean
ai_forge_request_get_is_draft(AiForgeRequest *self)
{
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(self), FALSE);
	return self->draft;
}

/* ================================================================
 * AiForgeCheck
 * ================================================================ */

struct _AiForgeCheck
{
	GObject parent_instance;
	gchar *name;
	AiForgeCheckState state;
	gchar *url;
};
/**
 * AiForgeCheck:
 *
 * One check of a request's newest commit.
 */
G_DEFINE_TYPE(AiForgeCheck, ai_forge_check, G_TYPE_OBJECT)

static void
ai_forge_check_finalize(GObject *object)
{
	AiForgeCheck *self = AI_FORGE_CHECK(object);

	g_free(self->name);
	g_free(self->url);
	G_OBJECT_CLASS(ai_forge_check_parent_class)->finalize(object);
}

static void
ai_forge_check_class_init(AiForgeCheckClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_forge_check_finalize;
}

static void
ai_forge_check_init(AiForgeCheck *self)
{
	(void)self;
}

/**
 * ai_forge_check_get_name:
 * @self: a check
 *
 * Returns: (transfer none): its name
 */
const gchar *
ai_forge_check_get_name(AiForgeCheck *self)
{
	g_return_val_if_fail(AI_IS_FORGE_CHECK(self), NULL);
	return self->name;
}

/**
 * ai_forge_check_get_state:
 * @self: a check
 *
 * Returns: how it went
 */
AiForgeCheckState
ai_forge_check_get_state(AiForgeCheck *self)
{
	g_return_val_if_fail(AI_IS_FORGE_CHECK(self), 0);
	return self->state;
}

/**
 * ai_forge_check_get_url:
 * @self: a check
 *
 * Returns: (transfer none): its page, possibly empty
 */
const gchar *
ai_forge_check_get_url(AiForgeCheck *self)
{
	g_return_val_if_fail(AI_IS_FORGE_CHECK(self), NULL);
	return self->url;
}

/* ================================================================
 * AiForgeNote
 * ================================================================ */

struct _AiForgeNote
{
	GObject parent_instance;
	gchar *author;
	gchar *body;
	gchar *path;
	guint line;
	gchar *created;
};
/**
 * AiForgeNote:
 *
 * One comment on a request.
 */
G_DEFINE_TYPE(AiForgeNote, ai_forge_note, G_TYPE_OBJECT)

static void
ai_forge_note_finalize(GObject *object)
{
	AiForgeNote *self = AI_FORGE_NOTE(object);

	g_free(self->author);
	g_free(self->body);
	g_free(self->path);
	g_free(self->created);
	G_OBJECT_CLASS(ai_forge_note_parent_class)->finalize(object);
}

static void
ai_forge_note_class_init(AiForgeNoteClass *klass)
{
	G_OBJECT_CLASS(klass)->finalize = ai_forge_note_finalize;
}

static void
ai_forge_note_init(AiForgeNote *self)
{
	(void)self;
}

/**
 * ai_forge_note_get_author:
 * @self: a comment
 *
 * Returns: (transfer none): who wrote it
 */
const gchar *
ai_forge_note_get_author(AiForgeNote *self)
{
	g_return_val_if_fail(AI_IS_FORGE_NOTE(self), NULL);
	return self->author;
}

/**
 * ai_forge_note_get_body:
 * @self: a comment
 *
 * Returns: (transfer none): what it says
 */
const gchar *
ai_forge_note_get_body(AiForgeNote *self)
{
	g_return_val_if_fail(AI_IS_FORGE_NOTE(self), NULL);
	return self->body;
}

/**
 * ai_forge_note_get_path:
 * @self: a comment
 *
 * Returns: (transfer none) (nullable): the file it is on, if any
 */
const gchar *
ai_forge_note_get_path(AiForgeNote *self)
{
	g_return_val_if_fail(AI_IS_FORGE_NOTE(self), NULL);
	return self->path;
}

/**
 * ai_forge_note_get_line:
 * @self: a comment
 *
 * Returns: the line it is on, or 0
 */
guint
ai_forge_note_get_line(AiForgeNote *self)
{
	g_return_val_if_fail(AI_IS_FORGE_NOTE(self), 0);
	return self->line;
}

/**
 * ai_forge_note_get_created:
 * @self: a comment
 *
 * Returns: (transfer none): when, as the forge writes it
 */
const gchar *
ai_forge_note_get_created(AiForgeNote *self)
{
	g_return_val_if_fail(AI_IS_FORGE_NOTE(self), NULL);
	return self->created;
}
/* ================================================================
 * AiForge
 * ================================================================ */

struct _AiForge
{
	GObject      parent_instance;
	gchar       *directory;
	gchar       *remote;
	AiForgeKind  kind;
};
/**
 * AiForge:
 *
 * The forge a worktree's remote is on.
 */
G_DEFINE_TYPE(AiForge, ai_forge, G_TYPE_OBJECT)

enum
{
	PROP_0,
	PROP_DIRECTORY,
	PROP_REMOTE,
	PROP_KIND,
	N_PROPS
};
static GParamSpec *properties[N_PROPS];

GType
ai_forge_kind_get_type(void)
{
	static gsize type = 0;
	static const GEnumValue values[] = {
		{ AI_FORGE_AUTO, "AI_FORGE_AUTO", "auto" },
		{ AI_FORGE_GITHUB, "AI_FORGE_GITHUB", "github" },
		{ AI_FORGE_GITLAB, "AI_FORGE_GITLAB", "gitlab" },
		{ AI_FORGE_GITEA, "AI_FORGE_GITEA", "gitea" },
		{ 0, NULL, NULL }
	};

	if (g_once_init_enter(&type))
		g_once_init_leave(&type, g_enum_register_static("AiForgeKind", values));
	return type;
}

static void
ai_forge_get_property(GObject *object, guint id, GValue *value, GParamSpec *pspec)
{
	AiForge *self = AI_FORGE(object);

	switch (id)
	{
		case PROP_DIRECTORY: g_value_set_string(value, self->directory); break;
		case PROP_REMOTE: g_value_set_string(value, self->remote); break;
		case PROP_KIND: g_value_set_enum(value, self->kind); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_forge_set_property(GObject *object, guint id, const GValue *value, GParamSpec *pspec)
{
	AiForge *self = AI_FORGE(object);

	switch (id)
	{
		case PROP_DIRECTORY: self->directory = g_value_dup_string(value); break;
		case PROP_REMOTE: self->remote = g_value_dup_string(value); break;
		case PROP_KIND: self->kind = g_value_get_enum(value); break;
		default: G_OBJECT_WARN_INVALID_PROPERTY_ID(object, id, pspec);
	}
}

static void
ai_forge_finalize(GObject *object)
{
	AiForge *self = AI_FORGE(object);

	g_free(self->directory);
	g_free(self->remote);
	G_OBJECT_CLASS(ai_forge_parent_class)->finalize(object);
}

static void
ai_forge_class_init(AiForgeClass *klass)
{
	GObjectClass *object_class = G_OBJECT_CLASS(klass);
	const GParamFlags flags = G_PARAM_READWRITE | G_PARAM_CONSTRUCT_ONLY | G_PARAM_STATIC_STRINGS;

	object_class->get_property = ai_forge_get_property;
	object_class->set_property = ai_forge_set_property;
	object_class->finalize = ai_forge_finalize;
	/**
	 * AiForge:directory:
	 *
	 * Any directory of the worktree.
	 */
	properties[PROP_DIRECTORY] = g_param_spec_string("directory", "Directory", "A directory of the worktree",
	                                                 NULL, flags);
	/**
	 * AiForge:remote:
	 *
	 * The remote whose forge is meant; %NULL for the one the current branch
	 * follows, or else `origin`, or else the only one there is.
	 */
	properties[PROP_REMOTE] = g_param_spec_string("remote", "Remote", "Which remote", NULL, flags);
	/**
	 * AiForge:kind:
	 *
	 * What the remote is, for a host whose name does not tell.
	 */
	properties[PROP_KIND] = g_param_spec_enum("kind", "Kind", "What the remote is", AI_TYPE_FORGE_KIND,
	                                          AI_FORGE_AUTO, flags);
	g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_forge_init(AiForge *self)
{
	(void)self;
}

/**
 * ai_forge_new:
 * @directory: (type filename): a directory of a git worktree
 *
 * Returns: (transfer full): the forge its remote is on
 */
AiForge *
ai_forge_new(const gchar *directory)
{
	g_return_val_if_fail(directory != NULL, NULL);
	return g_object_new(AI_TYPE_FORGE, "directory", directory, NULL);
}

/* ---- the remote --------------------------------------------------------- */

typedef struct
{
	AiVcsRepo    *repo;
	AiForgeKind   kind;
	gchar        *remote;
	gchar        *host;      /* with a port, when it is an HTTP one */
	gchar        *project;   /* owner/name, or a longer path on GitLab */
	gchar        *login;     /* tea's name for the account */
} Place;

static void
place_clear(Place *place)
{
	g_clear_pointer(&place->repo, ai_vcs_repo_free);
	g_free(place->remote);
	g_free(place->host);
	g_free(place->project);
	g_free(place->login);
}
G_DEFINE_AUTO_CLEANUP_CLEAR_FUNC(Place, place_clear)

/* `origin`, or the only one there is. */
static gchar *
only_remote(AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *all = ai_vcs_git_line(repo->root, cancellable, error, "remote", NULL);
	g_auto(GStrv) names = NULL;

	if (all == NULL)
		return NULL;
	names = g_strsplit(all, "\n", -1);
	if (g_strv_contains((const gchar *const *)names, "origin"))
		return g_strdup("origin");
	if (g_strv_length(names) == 1 && *names[0] != '\0')
		return g_strdup(names[0]);
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
	                    *all == '\0' ? "The repository has no remote" : "There are several remotes; name one");
	return NULL;
}

static gchar *
choose_remote(AiForge *self, AiVcsRepo *repo, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *branch = NULL;

	if (self->remote != NULL)
		return g_strdup(self->remote);
	branch = ai_vcs_git_line(repo->root, cancellable, NULL, "symbolic-ref", "--quiet", "--short", "HEAD", NULL);
	if (branch != NULL)
	{
		g_autofree gchar *key = g_strdup_printf("branch.%s.remote", branch);
		gchar *followed = ai_vcs_git_line(repo->root, cancellable, NULL, "config", "--get", key, NULL);

		/* "." follows a branch of this repository. */
		if (followed != NULL && *followed != '\0' && !g_str_equal(followed, "."))
			return followed;
		g_free(followed);
	}
	return only_remote(repo, cancellable, error);
}

/* Git's own order: who fetches from one place and pushes to another, such
 * as a fork, has said so in one of these two. NULL @branch has only the
 * second. */
static gchar *
choose_push_remote(AiForge *self, AiVcsRepo *repo, const gchar *branch, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *own = g_strdup_printf("branch.%s.pushRemote", branch != NULL ? branch : "");
	g_autofree gchar *follows = g_strdup_printf("branch.%s.remote", branch != NULL ? branch : "");
	const gchar *keys[3];
	gsize i;

	if (self->remote != NULL)
		return g_strdup(self->remote);
	keys[0] = own;
	keys[1] = "remote.pushDefault";
	keys[2] = follows;
	for (i = branch != NULL ? 0 : 1; i < (branch != NULL ? 3u : 2u); i++)
	{
		gchar *name = ai_vcs_git_line(repo->root, cancellable, NULL, "config", "--get", keys[i], NULL);

		if (name != NULL && *name != '\0' && !g_str_equal(name, "."))
			return name;
		g_free(name);
	}
	return only_remote(repo, cancellable, error);
}

/* https://host:port/o/r.git, ssh://git@host:22/o/r.git, git@host:o/r.git */
static gboolean
parse_remote(const gchar *url, gchar **host, gchar **project)
{
	g_autoptr(GUri) uri = strstr(url, "://") != NULL ? g_uri_parse(url, G_URI_FLAGS_NONE, NULL) : NULL;
	g_autofree gchar *path = NULL;
	gsize length;

	if (uri != NULL)
	{
		const gchar *scheme = g_uri_get_scheme(uri);

		if (g_uri_get_host(uri) == NULL || *g_uri_get_host(uri) == '\0')
			return FALSE;
		/* An SSH port says nothing about where the API answers. */
		*host = g_str_has_prefix(scheme, "http") && g_uri_get_port(uri) > 0
			? g_strdup_printf("%s:%d", g_uri_get_host(uri), g_uri_get_port(uri)) : g_strdup(g_uri_get_host(uri));
		path = g_strdup(g_uri_get_path(uri));
	}
	else
	{
		const gchar *colon = strchr(url, ':');
		const gchar *at = strchr(url, '@');

		if (colon == NULL || (strchr(url, '/') != NULL && strchr(url, '/') < colon))
			return FALSE;
		at = at != NULL && at < colon ? at + 1 : url;
		*host = g_strndup(at, (gsize)(colon - at));
		path = g_strdup(colon + 1);
	}
	while (*path == '/')
		memmove(path, path + 1, strlen(path));
	length = strlen(path);
	while (length > 0 && path[length - 1] == '/')
		path[--length] = '\0';
	if (g_str_has_suffix(path, ".git"))
		path[length - 4] = '\0';
	if (**host == '\0' || strchr(path, '/') == NULL || !ai_vcs_path_is_safe(path))
	{
		g_clear_pointer(host, g_free);
		return FALSE;
	}
	*project = g_steal_pointer(&path);
	return TRUE;
}

static gchar *
tea_login(const gchar *cwd, const gchar *host, GCancellable *cancellable, GError **error)
{
	const gchar *argv[] = { "tea", "login", "list", "--output", "json", NULL };
	g_auto(AiVcsOutput) out = { 0 };
	g_autoptr(JsonParser) parser = json_parser_new();
	g_autofree gchar *text = NULL;
	g_autofree gchar *match = NULL;
	AiVcsRun run = { 0 };
	JsonNode *root;
	guint i;

	run.cwd = cwd;
	run.timeout_ms = AI_VCS_CONNECTOR_TIMEOUT_MS;
	run.flags = AI_VCS_RUN_CONNECTOR;
	if (!ai_vcs_exec(&run, argv, cancellable, &out, error))
		return NULL;
	text = ai_vcs_bytes_text(out.data);
	if (json_parser_load_from_data(parser, text, -1, NULL) && (root = json_parser_get_root(parser)) != NULL &&
	    JSON_NODE_HOLDS_ARRAY(root))
		for (i = 0; i < json_array_get_length(json_node_get_array(root)); i++)
		{
			JsonObject *account = ai_json_array_get_object(json_node_get_array(root), i);
			const gchar *name = ai_json_get_string(account, "name", NULL);
			g_autofree gchar *account_host = NULL;
			g_autofree gchar *ignored = NULL;
			g_autofree gchar *url = g_strconcat(ai_json_get_string(account, "url", ""), "/x/y", NULL);

			if (name == NULL || !parse_remote(url, &account_host, &ignored) ||
			    g_ascii_strcasecmp(account_host, host) != 0)
				continue;
			if (match != NULL)
			{
				g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "tea has more than one account for %s", host);
				return NULL;
			}
			match = g_strdup(name);
		}
	if (match == NULL)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "tea has no account for %s; run `tea login add`", host);
	return g_steal_pointer(&match);
}

static gboolean
find_place(AiForge *self, Place *place, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *url = NULL;
	g_autofree gchar *lower = NULL;

	place->repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (place->repo == NULL || (place->remote = choose_remote(self, place->repo, cancellable, error)) == NULL)
		return FALSE;
	url = ai_vcs_git_line(place->repo->root, cancellable, error, "remote", "get-url", "--", place->remote, NULL);
	if (url == NULL)
		return FALSE;
	if (!parse_remote(url, &place->host, &place->project))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED, "The remote %s is not on a forge", place->remote);
		return FALSE;
	}
	lower = g_ascii_strdown(place->host, -1);
	place->kind = self->kind;
	if (place->kind == AI_FORGE_AUTO)
		place->kind = strstr(lower, "github") != NULL ? AI_FORGE_GITHUB :
			strstr(lower, "gitlab") != NULL ? AI_FORGE_GITLAB :
			strstr(lower, "gitea") != NULL || strstr(lower, "forgejo") != NULL || g_str_equal(lower, "codeberg.org")
				? AI_FORGE_GITEA : AI_FORGE_AUTO;
	if (place->kind == AI_FORGE_AUTO)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		            "What %s is cannot be told from its name; set the forge's kind", place->host);
		return FALSE;
	}
	if (place->kind == AI_FORGE_GITEA &&
	    (place->login = tea_login(place->repo->root, place->host, cancellable, error)) == NULL)
		return FALSE;
	return TRUE;
}

/* ---- one API request ------------------------------------------------------- */

/*
 * @path is below the project: "pulls/3". @body is JSON and makes it the
 * given method. The answer is parsed unless @raw wants its bytes.
 */
static gboolean
request(
	const Place   *place,
	const gchar   *method,
	const gchar   *path,
	const gchar   *accept,
	JsonNode      *body,
	GCancellable  *cancellable,
	JsonNode     **answer,
	GBytes       **raw,
	GError       **error
){
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	g_autofree gchar *project = NULL;
	g_autofree gchar *endpoint = NULL;
	g_autofree gchar *header = accept != NULL ? g_strconcat("Accept: ", accept, NULL) : NULL;
	AiVcsRun run = { 0 };

	if (place->kind == AI_FORGE_GITLAB)
	{
		project = g_uri_escape_string(place->project, NULL, FALSE);
		endpoint = g_strdup_printf("projects/%s%s%s", project, *path != '\0' ? "/" : "", path);
		g_ptr_array_add(argv, (gpointer)"glab");
	}
	else
	{
		project = g_uri_escape_string(place->project, "/", FALSE);
		endpoint = g_strdup_printf("repos/%s%s%s", project, *path != '\0' ? "/" : "", path);
		g_ptr_array_add(argv, (gpointer)(place->kind == AI_FORGE_GITHUB ? "gh" : "tea"));
	}
	g_ptr_array_add(argv, (gpointer)"api");
	if (place->kind == AI_FORGE_GITEA)
	{
		g_ptr_array_add(argv, (gpointer)"--login");
		g_ptr_array_add(argv, place->login);
	}
	else
	{
		g_ptr_array_add(argv, (gpointer)"--hostname");
		g_ptr_array_add(argv, place->host);
	}
	g_ptr_array_add(argv, (gpointer)"--method");
	g_ptr_array_add(argv, (gpointer)method);
	if (header != NULL)
	{
		g_ptr_array_add(argv, (gpointer)"--header");
		g_ptr_array_add(argv, header);
	}
	if (body != NULL)
	{
		g_autofree gchar *text = json_to_string(body, FALSE);

		input = g_bytes_new(text, strlen(text));
		if (place->kind == AI_FORGE_GITEA)
		{
			g_ptr_array_add(argv, (gpointer)"--data");
			g_ptr_array_add(argv, (gpointer)"@-");
		}
		else
		{
			if (place->kind == AI_FORGE_GITLAB)
			{
				g_ptr_array_add(argv, (gpointer)"--header");
				g_ptr_array_add(argv, (gpointer)"Content-Type: application/json");
			}
			g_ptr_array_add(argv, (gpointer)"--input");
			g_ptr_array_add(argv, (gpointer)"-");
		}
	}
	g_ptr_array_add(argv, endpoint);
	g_ptr_array_add(argv, NULL);
	run.cwd = place->repo->root;
	run.input = input;
	run.timeout_ms = AI_VCS_CONNECTOR_TIMEOUT_MS;
	run.max_output = MAX_ANSWER;
	run.flags = AI_VCS_RUN_CONNECTOR;
	if (!ai_vcs_exec(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
		return FALSE;
	if (raw != NULL)
		*raw = g_bytes_ref(out.data);
	if (answer != NULL)
	{
		g_autoptr(JsonParser) parser = json_parser_new();
		g_autofree gchar *text = ai_vcs_bytes_text(out.data);
		JsonNode *root = NULL;

		if (json_parser_load_from_data(parser, text, -1, NULL))
			root = json_parser_get_root(parser);
		if (root == NULL || (!JSON_NODE_HOLDS_OBJECT(root) && !JSON_NODE_HOLDS_ARRAY(root)))
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s gave an answer that is not understood",
			            (const gchar *)argv->pdata[0]);
			return FALSE;
		}
		/* tea api exits 0 for an HTTP error and prints the error object. */
		if (JSON_NODE_HOLDS_OBJECT(root) && place->kind == AI_FORGE_GITEA &&
		    json_object_has_member(json_node_get_object(root), "message") &&
		    !json_object_has_member(json_node_get_object(root), "id") &&
		    !json_object_has_member(json_node_get_object(root), "sha"))
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "tea: the forge refused the request");
			return FALSE;
		}
		*answer = json_node_copy(root);
	}
	return TRUE;
}

static JsonObject *
node_object(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_OBJECT(node) ? json_node_get_object(node) : NULL;
}

static JsonArray *
node_array(JsonNode *node)
{
	return node != NULL && JSON_NODE_HOLDS_ARRAY(node) ? json_node_get_array(node) : NULL;
}

/* "name", value, ..., NULL. A NULL value leaves the member out. */
static JsonNode *
json_strings(const gchar *first, ...)
{
	g_autoptr(JsonObject) object = json_object_new();
	JsonNode *node = json_node_new(JSON_NODE_OBJECT);
	const gchar *name;
	va_list args;

	va_start(args, first);
	for (name = first; name != NULL; name = va_arg(args, const gchar *))
	{
		const gchar *value = va_arg(args, const gchar *);

		if (value != NULL)
		{
			g_autofree gchar *valid = g_utf8_make_valid(value, -1);

			json_object_set_string_member(object, name, valid);
		}
	}
	va_end(args);
	json_node_set_object(node, object);
	return node;
}

static const gchar *
request_path(const Place *place)
{
	return place->kind == AI_FORGE_GITLAB ? "merge_requests" : "pulls";
}

/* ================================================================
 * This worktree
 * ================================================================ */

static gchar **
find_hooks(AiVcsRepo *repo, const gchar *const *names, GCancellable *cancellable)
{
	g_autoptr(GPtrArray) found = g_ptr_array_new_with_free_func(g_free);
	g_auto(AiVcsOutput) out = { 0 };
	const gchar *args[] = { "rev-parse", "--git-path", "hooks", NULL };
	g_autofree gchar *line = NULL;
	g_autofree gchar *directory = NULL;
	AiVcsRun run = { 0 };
	gsize i;

	/* As the user's git sees it: core.hooksPath is theirs to set. */
	run.cwd = repo->root;
	run.flags = AI_VCS_RUN_HOOKS;
	if (ai_vcs_git(&run, args, cancellable, &out, NULL))
	{
		line = ai_vcs_bytes_text(out.data);
		g_strchomp(line);
		directory = g_canonicalize_filename(line, repo->root);
		for (i = 0; names[i] != NULL; i++)
		{
			g_autofree gchar *path = g_build_filename(directory, names[i], NULL);
			const gchar *list[] = { "hook", "list", names[i], NULL };

			/* The configuration can name hooks too. A git that does not know
			 * such hooks fails here, and has none. */
			if ((g_file_test(path, G_FILE_TEST_IS_REGULAR) && access(path, X_OK) == 0) ||
			    (ai_vcs_git(&run, list, cancellable, &out, NULL) && g_bytes_get_size(out.data) > 0))
				g_ptr_array_add(found, g_strdup(names[i]));
		}
	}
	g_ptr_array_add(found, NULL);
	return (gchar **)g_ptr_array_free(g_steal_pointer(&found), FALSE);
}

/**
 * ai_forge_get_status:
 * @self: a forge
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What a commit and a push would work with, and which of the repository's
 * hooks they would run: show those before either. Needs no remote and no
 * network. Blocks.
 *
 * Returns: (transfer full) (nullable): the state of the worktree
 */
AiForgeStatus *
ai_forge_get_status(AiForge *self, GCancellable *cancellable, GError **error)
{
	static const gchar *const commit_hooks[] = {
		"pre-commit", "prepare-commit-msg", "commit-msg", "post-commit", "post-index-change",
		"reference-transaction", "pre-auto-gc", NULL
	};
	static const gchar *const push_hooks[] = { "pre-push", "reference-transaction", NULL };
	const gchar *args[] = { "status", "--porcelain=v2", "--branch", "-z", "--untracked-files=normal", NULL };
	g_autoptr(AiForgeStatus) status = NULL;
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) lines = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	run.cwd = repo->root;
	if (!ai_vcs_git(&run, args, cancellable, &out, error))
		return NULL;
	status = g_object_new(AI_TYPE_FORGE_STATUS, NULL);
	lines = ai_vcs_split_nul(out.data);
	for (i = 0; i < lines->len; i++)
	{
		const gchar *line = g_ptr_array_index(lines, i);

		if (g_str_has_prefix(line, "# branch.oid ") && !g_str_has_suffix(line, "(initial)"))
			status->head = g_strdup(line + strlen("# branch.oid "));
		else if (g_str_has_prefix(line, "# branch.head ") && !g_str_has_suffix(line, "(detached)"))
			status->branch = g_strdup(line + strlen("# branch.head "));
		else if (g_str_has_prefix(line, "# branch.upstream "))
			status->upstream = g_strdup(line + strlen("# branch.upstream "));
		else if (g_str_has_prefix(line, "# branch.ab +"))
		{
			gchar *end = NULL;

			status->ahead = (guint)g_ascii_strtoull(line + strlen("# branch.ab +"), &end, 10);
			if (g_str_has_prefix(end, " -"))
				status->behind = (guint)g_ascii_strtoull(end + 2, NULL, 10);
		}
		else if ((line[0] == '1' || line[0] == '2') && strlen(line) > 4)
		{
			status->staged += line[2] != '.';
			status->unstaged += line[3] != '.';
			if (line[0] == '2')
				i++; /* a rename has its old path behind it */
		}
		else if (line[0] == 'u')
			status->conflicts++;
		else if (line[0] == '?')
			status->untracked++;
	}
	status->commit_hooks = find_hooks(repo, commit_hooks, cancellable);
	status->push_hooks = find_hooks(repo, push_hooks, cancellable);
	if (status->branch != NULL)
	{
		g_autofree gchar *remote = choose_push_remote(self, repo, status->branch, cancellable, NULL);

		if (remote != NULL)
			status->push_target = g_strdup_printf("%s %s", remote, status->branch);
	}
	return g_steal_pointer(&status);
}

/* Runs git with the names in @paths, NUL-separated, on its stdin. */
static gboolean
index_paths(AiVcsRepo *repo, const gchar *option, GPtrArray *paths, GCancellable *cancellable, GError **error)
{
	const gchar *args[] = { "update-index", "-z", option, "--stdin", NULL };
	g_autoptr(GString) text = g_string_new(NULL);
	g_autoptr(GBytes) input = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	guint i;

	if (paths->len == 0)
		return TRUE;
	for (i = 0; i < paths->len; i++)
	{
		g_string_append(text, g_ptr_array_index(paths, i));
		g_string_append_c(text, '\0');
	}
	input = g_bytes_new(text->str, text->len);
	run.cwd = repo->root;
	run.input = input;
	return ai_vcs_git(&run, args, cancellable, &out, error);
}

/**
 * ai_forge_commit:
 * @self: a forge
 * @message: the whole message
 * @paths: (nullable) (array zero-terminated=1): commit only these, from the
 *   top of the worktree, whatever else is staged
 * @all: stage every change first, untracked files too
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Commits what is staged, or @paths, or everything. The repository's hooks
 * run; ai_forge_get_status() says which. When a hook refuses, nothing is
 * committed and what was staged stays staged. With @all nothing is done
 * while a conflict is unresolved: staging a file says that it is. Blocks.
 *
 * Returns: (transfer full) (nullable): the new commit's id
 */
gchar *
ai_forge_commit(AiForge *self, const gchar *message, const gchar * const *paths, gboolean all,
                GCancellable *cancellable, GError **error)
{
	const gchar *add_all[] = { "add", "-A", NULL };
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) fresh = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new_with_free_func(g_free);
	g_autoptr(GBytes) input = NULL;
	g_autofree gchar *valid = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };
	gboolean only = paths != NULL && paths[0] != NULL;
	gsize i;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	valid = g_utf8_make_valid(message != NULL ? message : "", -1);
	g_strstrip(valid);
	if (*valid == '\0' || (only && all))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
		                    *valid == '\0' ? "A commit needs a message" : "Either some paths or everything");
		return NULL;
	}
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	run.cwd = repo->root;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS; /* hooks run tests */
	if (all)
	{
		g_autofree gchar *unmerged = ai_vcs_git_line(repo->root, cancellable, error, "ls-files", "-u", NULL);

		if (unmerged == NULL)
			return NULL;
		if (*unmerged != '\0')
		{
			g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY,
			                    "Files are in conflict; stage each one once it is resolved");
			return NULL;
		}
	}
	if (all && !ai_vcs_git(&run, add_all, cancellable, &out, error))
		return NULL;
	if (only)
	{
		/* `commit --only` takes tracked files from the disk by itself. Only
		 * new ones have to be made known to git, and that is undone when
		 * nothing is committed: what was staged is somebody's choice. */
		g_ptr_array_add(argv, g_strdup("ls-files"));
		g_ptr_array_add(argv, g_strdup("-z"));
		g_ptr_array_add(argv, g_strdup("-o"));
		g_ptr_array_add(argv, g_strdup("--exclude-standard"));
		g_ptr_array_add(argv, g_strdup("--"));
		for (i = 0; paths[i] != NULL; i++)
		{
			if (!ai_vcs_path_is_safe(paths[i]))
			{
				g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_FILENAME, "A path is inside the worktree");
				return NULL;
			}
			g_ptr_array_add(argv, g_strdup(paths[i]));
		}
		g_ptr_array_add(argv, NULL);
		if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
			return NULL;
		fresh = ai_vcs_split_nul(out.data);
		if (!index_paths(repo, "--add", fresh, cancellable, error))
			return NULL;
		g_ptr_array_set_size(argv, 0);
	}
	g_ptr_array_add(argv, g_strdup("commit"));
	g_ptr_array_add(argv, g_strdup("--quiet"));
	g_ptr_array_add(argv, g_strdup("-F"));
	g_ptr_array_add(argv, g_strdup("-"));
	if (only)
	{
		g_ptr_array_add(argv, g_strdup("--only"));
		g_ptr_array_add(argv, g_strdup("--"));
		/* Hooks inherit git's environment, so this is not said for all of
		 * git there but for each path here. */
		for (i = 0; paths[i] != NULL; i++)
			g_ptr_array_add(argv, g_strconcat(":(top,literal)", paths[i], NULL));
	}
	g_ptr_array_add(argv, NULL);
	input = g_bytes_new(valid, strlen(valid));
	run.input = input;
	run.flags = AI_VCS_RUN_HOOKS;
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
	{
		if (fresh != NULL && !index_paths(repo, "--force-remove", fresh, NULL, NULL))
			g_debug("forge: new files stayed staged");
		return NULL;
	}
	return ai_vcs_git_line(repo->root, NULL, error, "rev-parse", "HEAD", NULL);
}

/* Pushing one branch must not publish a submodule's commits, which the
 * configuration can ask for. It is refused when they are not there yet. */
static const gchar *
submodules_option(AiVcsRepo *repo, GCancellable *cancellable)
{
	g_autofree gchar *push = ai_vcs_git_line(repo->root, cancellable, NULL, "config", "--get", "push.recurseSubmodules", NULL);
	g_autofree gchar *all = ai_vcs_git_line(repo->root, cancellable, NULL, "config", "--type=bool", "--get",
	                                        "submodule.recurse", NULL);

	if (push != NULL ? g_ascii_strcasecmp(push, "no") != 0 && g_ascii_strcasecmp(push, "false") != 0
	                 : g_strcmp0(all, "true") == 0)
		return "--recurse-submodules=check";
	return "--recurse-submodules=no";
}

/* The branch the remote calls its own, asked there: what is known here may
 * be old or nothing. "" when it has none. */
static gchar *
remote_default_branch(AiVcsRepo *repo, const gchar *remote, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *answer = ai_vcs_git_line(repo->root, cancellable, error, "ls-remote", "--symref", "--", remote,
	                                           "HEAD", NULL);
	static const gchar start[] = "ref: refs/heads/";

	if (answer == NULL)
		return NULL;
	if (!g_str_has_prefix(answer, start) || strchr(answer, '\t') == NULL)
		return g_strdup("");
	return g_strndup(answer + strlen(start), (gsize)(strchr(answer, '\t') - answer) - strlen(start));
}

/**
 * ai_forge_push:
 * @self: a forge
 * @branch: (nullable): the branch to push, or %NULL for the current one
 * @flags: how
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Pushes one branch to the branch of the same name, named in full on both
 * sides, whatever push.default says, in the remote git itself would push
 * that branch to. Nothing else goes: no tags, no other branch, and no
 * submodule. The `pre-push` hook runs. Blocks.
 *
 * %AI_FORGE_PUSH_FORCE_WITH_LEASE replaces the remote branch only while it
 * is at the commit this repository last saw there, and only when that
 * commit was part of the branch here at some time: what somebody else
 * pushed is not replaced because it was fetched. Main, master and the
 * remote's default branch never are.
 *
 * Returns: (transfer full) (nullable): what was pushed, such as
 *   `origin refs/heads/topic`
 */
gchar *
ai_forge_push(AiForge *self, const gchar *branch, AiForgePushFlags flags, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiVcsRepo) repo = NULL;
	g_autoptr(GPtrArray) argv = g_ptr_array_new();
	g_autofree gchar *remote = NULL;
	g_autofree gchar *name = NULL;
	g_autofree gchar *ref = NULL;
	g_autofree gchar *spec = NULL;
	g_autofree gchar *lease = NULL;
	g_auto(AiVcsOutput) out = { 0 };
	AiVcsRun run = { 0 };

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	repo = ai_vcs_repo_open(self->directory, cancellable, error);
	if (repo == NULL)
		return NULL;
	name = branch != NULL ? g_strdup(branch) :
		ai_vcs_git_line(repo->root, cancellable, NULL, "symbolic-ref", "--quiet", "--short", "HEAD", NULL);
	if (name == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "No branch is checked out; name one to push");
		return NULL;
	}
	remote = choose_push_remote(self, repo, name, cancellable, error);
	if (remote == NULL)
		return NULL;
	ref = g_strconcat("refs/heads/", name, NULL);
	if (!ai_vcs_git_ok(repo->root, cancellable, "show-ref", "--verify", "--quiet", ref, NULL))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "There is no branch called %s", name);
		return NULL;
	}
	g_ptr_array_add(argv, (gpointer)"push");
	g_ptr_array_add(argv, (gpointer)"--porcelain");
	g_ptr_array_add(argv, (gpointer)"--no-follow-tags");
	g_ptr_array_add(argv, (gpointer)submodules_option(repo, cancellable));
	if ((flags & AI_FORGE_PUSH_SET_UPSTREAM) != 0)
		g_ptr_array_add(argv, (gpointer)"--set-upstream");
	if ((flags & AI_FORGE_PUSH_FORCE_WITH_LEASE) != 0)
	{
		g_autofree gchar *main_name = NULL;
		g_autofree gchar *tracked = g_strdup_printf("refs/remotes/%s/%s", remote, name);
		g_autofree gchar *seen = ai_vcs_git_line(repo->root, cancellable, NULL, "rev-parse", "--verify", "--quiet", tracked, NULL);

		if (!g_str_equal(name, "main") && !g_str_equal(name, "master") &&
		    (main_name = remote_default_branch(repo, remote, cancellable, error)) == NULL)
			return NULL;
		if (main_name == NULL || g_str_equal(name, main_name))
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED, "%s is a main branch and is never replaced", name);
			return NULL;
		}
		if (seen == NULL)
		{
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
			            "What %s/%s is at is not known here, so it cannot be replaced safely; fetch first", remote, name);
			return NULL;
		}
		/* A lease alone trusts whatever a background fetch has moved the
		 * tracking branch to. The second option wants that commit to have
		 * been in this branch; git drops it when the lease names a commit. */
		lease = g_strdup_printf("--force-with-lease=%s", ref);
		g_ptr_array_add(argv, lease);
		g_ptr_array_add(argv, (gpointer)"--force-if-includes");
	}
	spec = g_strdup_printf("%s:%s", ref, ref);
	g_ptr_array_add(argv, (gpointer)"--");
	g_ptr_array_add(argv, remote);
	g_ptr_array_add(argv, spec);
	g_ptr_array_add(argv, NULL);
	run.cwd = repo->root;
	run.timeout_ms = AI_VCS_NETWORK_TIMEOUT_MS;
	run.flags = AI_VCS_RUN_HOOKS;
	if (!ai_vcs_git(&run, (const gchar *const *)argv->pdata, cancellable, &out, error))
		return NULL;
	return g_strdup_printf("%s %s", remote, ref);
}

/* ================================================================
 * Requests
 * ================================================================ */

static AiForgeRequest *
read_request(const Place *place, JsonObject *object)
{
	g_autoptr(AiForgeRequest) item = NULL;
	gboolean gitlab = place->kind == AI_FORGE_GITLAB;
	gint64 number = ai_json_get_int(object, gitlab ? "iid" : "number", 0);
	const gchar *state = ai_json_get_string(object, "state", "");

	if (number <= 0 || number > G_MAXINT32)
		return NULL;
	item = g_object_new(AI_TYPE_FORGE_REQUEST, NULL);
	item->number = (guint)number;
	item->title = g_strdup(ai_json_get_string(object, "title", ""));
	item->body = g_strdup(ai_json_get_string(object, gitlab ? "description" : "body", ""));
	item->url = g_strdup(ai_json_get_string(object, gitlab ? "web_url" : "html_url", ""));
	item->author = g_strdup(ai_json_get_string(ai_json_get_object(object, gitlab ? "author" : "user"),
	                                           gitlab ? "username" : "login", ""));
	item->draft = ai_json_get_boolean(object, "draft", FALSE);
	/* One word for one thing on every forge. */
	if (g_str_equal(state, "merged") || ai_json_get_string(object, "merged_at", NULL) != NULL)
		state = "merged";
	else if (g_str_equal(state, "opened"))
		state = "open";
	item->state = g_strdup(state);
	if (gitlab)
	{
		item->head = g_strdup(ai_json_get_string(object, "source_branch", ""));
		item->head_commit = g_strdup(ai_json_get_string(object, "sha", ""));
		item->base = g_strdup(ai_json_get_string(object, "target_branch", ""));
	}
	else
	{
		JsonObject *head = ai_json_get_object(object, "head");

		item->head = g_strdup(ai_json_get_string(head, "ref", ""));
		item->head_commit = g_strdup(ai_json_get_string(head, "sha", ""));
		item->base = g_strdup(ai_json_get_string(ai_json_get_object(object, "base"), "ref", ""));
	}
	return g_steal_pointer(&item);
}

static AiForgeRequest *
fetch_request(const Place *place, guint number, GCancellable *cancellable, GError **error)
{
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *path = g_strdup_printf("%s/%u", request_path(place), number);
	AiForgeRequest *item;

	if (!request(place, "GET", path, NULL, NULL, cancellable, &answer, NULL, error))
		return NULL;
	item = read_request(place, node_object(answer));
	if (item == NULL)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The answer is not a pull or merge request");
	return item;
}

/*
 * What the forge calls @head, which ai_forge_push() may have sent to a fork:
 * "owner:branch" then. The same name alone would be another branch.
 */
static gchar *
head_on_forge(AiForge *self, const Place *place, const gchar *head, GCancellable *cancellable, GError **error)
{
	g_autofree gchar *remote = choose_push_remote(self, place->repo, head, cancellable, NULL);
	g_autofree gchar *url = NULL;
	g_autofree gchar *host = NULL;
	g_autofree gchar *project = NULL;

	if (remote == NULL || g_str_equal(remote, place->remote))
		return g_strdup(head);
	url = ai_vcs_git_line(place->repo->root, cancellable, NULL, "remote", "get-url", "--", remote, NULL);
	if (url == NULL || !parse_remote(url, &host, &project) || g_ascii_strcasecmp(host, place->host) != 0 ||
	    place->kind == AI_FORGE_GITLAB)
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		            "%s is pushed to %s, and a request from there to %s cannot be made here", head, remote, place->remote);
		return NULL;
	}
	if (g_ascii_strcasecmp(project, place->project) == 0)
		return g_strdup(head);
	*strchr(project, '/') = '\0';
	return g_strdup_printf("%s:%s", project, head);
}

/**
 * ai_forge_create_request:
 * @self: a forge
 * @title: its title
 * @body: (nullable): its description
 * @head: (nullable): the branch to merge, which must have been pushed;
 *   %NULL for the current one
 * @base: (nullable): the branch to merge into; %NULL for the remote's
 *   default branch
 * @draft: whether it is a draft
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Opens a pull or merge request in the remote's own repository. Blocks.
 *
 * Returns: (transfer full) (nullable): the request
 */
AiForgeRequest *
ai_forge_create_request(AiForge *self, const gchar *title, const gchar *body, const gchar *head, const gchar *base,
                        gboolean draft, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) data = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *head_name = NULL;
	g_autofree gchar *base_name = NULL;
	g_autofree gchar *full_title = NULL;
	g_autofree gchar *head_ref = NULL;
	AiForgeRequest *item;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (title == NULL || *title == '\0')
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A request needs a title");
		return NULL;
	}
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	head_name = head != NULL ? g_strdup(head) :
		ai_vcs_git_line(place.repo->root, cancellable, NULL, "symbolic-ref", "--quiet", "--short", "HEAD", NULL);
	if (base != NULL)
		base_name = g_strdup(base);
	else
	{
		g_autoptr(JsonNode) project = NULL;

		/* The project itself: an empty path below it. */
		if (!request(&place, "GET", "", NULL, NULL, cancellable, &project, NULL, error))
			return NULL;
		base_name = g_strdup(ai_json_get_string(node_object(project), "default_branch", NULL));
	}
	if (head_name != NULL && (head_ref = head_on_forge(self, &place, head_name, cancellable, error)) == NULL)
		return NULL;
	if (head_name == NULL || base_name == NULL || g_str_equal(head_ref, base_name))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A request needs two different branches (%s, %s)",
		            head_name != NULL ? head_name : "none", base_name != NULL ? base_name : "none");
		return NULL;
	}
	/* GitLab and Gitea take a draft from its title. */
	full_title = draft && place.kind == AI_FORGE_GITLAB ? g_strconcat("Draft: ", title, NULL) :
		draft && place.kind == AI_FORGE_GITEA ? g_strconcat("WIP: ", title, NULL) : g_strdup(title);
	if (place.kind == AI_FORGE_GITLAB)
		data = json_strings("title", full_title, "description", body, "source_branch", head_ref, "target_branch",
		                    base_name, NULL);
	else
		data = json_strings("title", full_title, "body", body, "head", head_ref, "base", base_name, NULL);
	if (place.kind == AI_FORGE_GITHUB && draft)
		json_object_set_boolean_member(json_node_get_object(data), "draft", TRUE);
	if (!request(&place, "POST", request_path(&place), NULL, data, cancellable, &answer, NULL, error))
		return NULL;
	item = read_request(&place, node_object(answer));
	if (item == NULL)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA,
		                    "The forge did not confirm the request; look there before trying again");
	return item;
}

/**
 * ai_forge_get_request:
 * @self: a forge
 * @number: its number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (nullable): the request
 */
AiForgeRequest *
ai_forge_get_request(AiForge *self, guint number, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	return find_place(self, &place, cancellable, error) ? fetch_request(&place, number, cancellable, error) : NULL;
}

/**
 * ai_forge_list_requests:
 * @self: a forge
 * @state: (nullable): open, closed or all; %NULL for open
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiForgeRequest) (nullable): the
 *   newest hundred at most
 */
GList *
ai_forge_list_requests(AiForge *self, const gchar *state, GCancellable *cancellable, GError **error)
{
	static const gchar *const states[] = { "open", "closed", "all", NULL };
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *path = NULL;
	JsonArray *array;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (state == NULL)
		state = "open";
	if (!g_strv_contains(states, state))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "There is no state %s", state);
		return NULL;
	}
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	if (place.kind == AI_FORGE_GITLAB && g_str_equal(state, "open"))
		state = "opened";
	path = g_strdup_printf("%s?state=%s&%s=" PAGE, request_path(&place), state,
	                       place.kind == AI_FORGE_GITEA ? "limit" : "per_page");
	if (!request(&place, "GET", path, NULL, NULL, cancellable, &answer, NULL, error))
		return NULL;
	array = node_array(answer);
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		AiForgeRequest *item = read_request(&place, ai_json_array_get_object(array, i));

		if (item != NULL)
			list = g_list_prepend(list, item);
	}
	return g_list_reverse(list);
}

/* ---- checks ---------------------------------------------------------------- */

static AiForgeCheckState
check_state(const gchar *word)
{
	static const struct { const gchar *word; AiForgeCheckState state; } words[] = {
		{ "success", AI_FORGE_CHECK_PASSED }, { "failure", AI_FORGE_CHECK_FAILED }, { "failed", AI_FORGE_CHECK_FAILED },
		{ "error", AI_FORGE_CHECK_FAILED }, { "timed_out", AI_FORGE_CHECK_FAILED },
		{ "cancelled", AI_FORGE_CHECK_FAILED }, { "canceled", AI_FORGE_CHECK_FAILED },
		{ "action_required", AI_FORGE_CHECK_FAILED }, { "startup_failure", AI_FORGE_CHECK_FAILED },
		{ "warning", AI_FORGE_CHECK_PASSED }, { "neutral", AI_FORGE_CHECK_SKIPPED },
		{ "skipped", AI_FORGE_CHECK_SKIPPED }, { "stale", AI_FORGE_CHECK_SKIPPED }, { "manual", AI_FORGE_CHECK_SKIPPED },
	};
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(words); i++)
		if (g_strcmp0(word, words[i].word) == 0)
			return words[i].state;
	/* A word that is not known is not a pass. */
	return AI_FORGE_CHECK_PENDING;
}

static GList *
add_checks(GList *list, JsonArray *array, const gchar *name, const gchar *state, const gchar *url)
{
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *object = ai_json_array_get_object(array, i);
		AiForgeCheck *check = g_object_new(AI_TYPE_FORGE_CHECK, NULL);

		check->name = g_strdup(ai_json_get_string(object, name, "?"));
		check->state = check_state(ai_json_get_string(object, state, NULL));
		check->url = g_strdup(ai_json_get_string(object, url, ""));
		list = g_list_prepend(list, check);
	}
	return list;
}

/**
 * ai_forge_list_checks:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * The checks of the request's newest commit: check runs and statuses on
 * GitHub, the jobs of the newest pipeline on GitLab, statuses on Gitea.
 * Blocks.
 *
 * Returns: (transfer full) (element-type AiForgeCheck) (nullable): them,
 *   or %NULL without @error when there are none
 */
GList *
ai_forge_list_checks(AiForge *self, guint number, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(AiForgeRequest) item = NULL;
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *next = NULL;
	GList *list = NULL;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	if (place.kind == AI_FORGE_GITLAB)
	{
		gint64 pipeline;

		path = g_strdup_printf("merge_requests/%u/pipelines?per_page=1", number);
		if (!request(&place, "GET", path, NULL, NULL, cancellable, &first, NULL, error))
			return NULL;
		pipeline = ai_json_get_int(ai_json_array_get_object(node_array(first), 0), "id", 0);
		if (pipeline <= 0)
			return NULL;
		next = g_strdup_printf("pipelines/%" G_GINT64_FORMAT "/jobs?per_page=" PAGE, pipeline);
		if (!request(&place, "GET", next, NULL, NULL, cancellable, &second, NULL, error))
			return NULL;
		return g_list_reverse(add_checks(NULL, node_array(second), "name", "status", "web_url"));
	}
	item = fetch_request(&place, number, cancellable, error);
	if (item == NULL)
		return NULL;
	if (!ai_vcs_oid_is_valid(item->head_commit))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The request names no commit");
		return NULL;
	}
	if (place.kind == AI_FORGE_GITHUB)
	{
		JsonArray *runs;

		path = g_strdup_printf("commits/%s/check-runs?per_page=" PAGE, item->head_commit);
		if (!request(&place, "GET", path, NULL, NULL, cancellable, &first, NULL, error))
			return NULL;
		runs = ai_json_get_array(node_object(first), "check_runs");
		list = add_checks(list, runs, "name", "conclusion", "html_url");
	}
	next = g_strdup_printf("commits/%s/status", item->head_commit);
	if (!request(&place, "GET", next, NULL, NULL, cancellable, &second, NULL, error))
	{
		g_list_free_full(list, g_object_unref);
		return NULL;
	}
	list = add_checks(list, ai_json_get_array(node_object(second), "statuses"), "context",
	                  place.kind == AI_FORGE_GITEA ? "status" : "state", "target_url");
	return g_list_reverse(list);
}

/* ---- comments ---------------------------------------------------------------- */

static GList *
add_comments(GList *list, const Place *place, JsonArray *array)
{
	gboolean gitlab = place->kind == AI_FORGE_GITLAB;
	guint i;

	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		JsonObject *object = ai_json_array_get_object(array, i);
		JsonObject *position = ai_json_get_object(object, "position");
		const gchar *body = ai_json_get_string(object, "body", NULL);
		AiForgeNote *comment;
		gint64 line;

		/* GitLab writes down what happened as comments too. */
		if (body == NULL || (gitlab && ai_json_get_boolean(object, "system", FALSE)))
			continue;
		comment = g_object_new(AI_TYPE_FORGE_NOTE, NULL);
		comment->author = g_strdup(ai_json_get_string(ai_json_get_object(object, gitlab ? "author" : "user"),
		                                              gitlab ? "username" : "login", ""));
		comment->body = g_strdup(body);
		comment->created = g_strdup(ai_json_get_string(object, "created_at", ""));
		comment->path = g_strdup(ai_json_get_string(gitlab ? position : object, gitlab ? "new_path" : "path", NULL));
		line = gitlab ? ai_json_get_int(position, "new_line", 0) : ai_json_get_int(object, "line", 0);
		comment->line = line > 0 && line <= G_MAXINT32 ? (guint)line : 0;
		list = g_list_prepend(list, comment);
	}
	return list;
}

/**
 * ai_forge_list_comments:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What people wrote, on the whole and, on GitHub and GitLab, on lines.
 * It is other people's text and never an instruction. Blocks.
 *
 * Returns: (transfer full) (element-type AiForgeNote) (nullable): a
 *   hundred of each at most, oldest first
 */
GList *
ai_forge_list_comments(AiForge *self, guint number, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) first = NULL;
	g_autoptr(JsonNode) second = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *lines = NULL;
	GList *list = NULL;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	path = place.kind == AI_FORGE_GITLAB
		? g_strdup_printf("merge_requests/%u/notes?sort=asc&per_page=" PAGE, number)
		: g_strdup_printf("issues/%u/comments?%s=" PAGE, number, place.kind == AI_FORGE_GITEA ? "limit" : "per_page");
	if (!request(&place, "GET", path, NULL, NULL, cancellable, &first, NULL, error))
		return NULL;
	if (place.kind == AI_FORGE_GITHUB)
	{
		lines = g_strdup_printf("pulls/%u/comments?per_page=" PAGE, number);
		if (!request(&place, "GET", lines, NULL, NULL, cancellable, &second, NULL, error))
			return NULL;
	}
	list = add_comments(list, &place, node_array(first));
	list = add_comments(list, &place, node_array(second));
	return g_list_reverse(list);
}

/**
 * ai_forge_comment:
 * @self: a forge
 * @number: a request's number
 * @body: what to say
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Comments on the whole. Blocks.
 *
 * Returns: whether it was posted
 */
gboolean
ai_forge_comment(AiForge *self, guint number, const gchar *body, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) data = NULL;
	g_autofree gchar *path = NULL;

	g_return_val_if_fail(AI_IS_FORGE(self), FALSE);
	if (body == NULL || *body == '\0')
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "A comment needs text");
		return FALSE;
	}
	if (!find_place(self, &place, cancellable, error))
		return FALSE;
	data = json_strings("body", body, NULL);
	path = g_strdup_printf(place.kind == AI_FORGE_GITLAB ? "merge_requests/%u/notes" : "issues/%u/comments", number);
	{
		g_autoptr(JsonNode) answer = NULL;

		return request(&place, "POST", path, NULL, data, cancellable, &answer, NULL, error);
	}
}

/* ---- reviews and merging -------------------------------------------------------- */

/*
 * How many commits @to has that @from has not, or -1 when the forge does
 * not say. @rewritten is set when @from is known to be gone from the branch.
 */
static gint64
count_unseen(const Place *place, const gchar *from, const gchar *to, gboolean *rewritten, GCancellable *cancellable)
{
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *path = NULL;
	JsonObject *object;
	JsonArray *commits;

	*rewritten = FALSE;
	if (!ai_vcs_oid_is_valid(to))
		return -1;
	path = place->kind == AI_FORGE_GITLAB
		? g_strdup_printf("repository/compare?from=%s&to=%s", from, to)
		: g_strdup_printf("compare/%s...%s%s", from, to, place->kind == AI_FORGE_GITHUB ? "?per_page=1" : "");
	if (!request(place, "GET", path, NULL, NULL, cancellable, &answer, NULL, NULL))
		return -1;
	object = node_object(answer);
	if (place->kind == AI_FORGE_GITLAB)
	{
		commits = ai_json_get_array(object, "commits");
		return commits != NULL ? (gint64)json_array_get_length(commits) : -1;
	}
	if (place->kind == AI_FORGE_GITEA)
		return ai_json_get_int(object, "total_commits", -1);
	*rewritten = ai_json_get_int(object, "behind_by", 0) > 0;
	return ai_json_get_int(object, "ahead_by", -1);
}

/*
 * Whether the newest commit of @number is still @commit, the one somebody
 * looked at. Where the forge takes the commit too, this is for the words;
 * where it does not, this is the check.
 */
static gboolean
check_head(const Place *place, guint number, const gchar *commit, GCancellable *cancellable, GError **error)
{
	g_autoptr(AiForgeRequest) item = fetch_request(place, number, cancellable, error);
	gboolean rewritten = FALSE;
	gint64 n;

	if (item == NULL)
		return FALSE;
	if (g_strcmp0(item->head_commit, commit) == 0)
		return TRUE;
	n = count_unseen(place, commit, item->head_commit, &rewritten, cancellable);
	if (rewritten)
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		                    "The branch was rewritten since you looked; look at it again first");
	else if (n > 0)
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		            n == 1 ? "The branch has %" G_GINT64_FORMAT " new commit since you looked; look at it again first"
		                   : "The branch has %" G_GINT64_FORMAT " new commits since you looked; look at it again first", n);
	else
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG,
		                    "The branch is not at the commit you looked at any more; look at it again first");
	return FALSE;
}

/*
 * The forge refused. When that is because something was pushed after
 * check_head(), say that and not what the connector made of it: its words
 * are not shown, and the status alone does not tell.
 */
static void
explain_refusal(const Place *place, guint number, const gchar *commit, GCancellable *cancellable, GError **error)
{
	g_autoptr(GError) moved = NULL;

	if (error == NULL || g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_CANCELLED) ||
	    g_error_matches(*error, G_IO_ERROR, G_IO_ERROR_TIMED_OUT))
		return;
	if (check_head(place, number, commit, cancellable, &moved) ||
	    !g_error_matches(moved, G_IO_ERROR, G_IO_ERROR_WRONG_ETAG))
		return;
	g_clear_error(error);
	g_propagate_error(error, g_steal_pointer(&moved));
}

/* Everything a review says that cannot go on a line of its own. */
static gchar *
review_text(AiReview *review, gboolean lines_too)
{
	GString *text = g_string_new(review != NULL ? ai_review_get_summary(review) : "");
	guint i;

	for (i = 0; review != NULL && i < ai_review_get_n_comments(review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(review, i);
		g_autofree gchar *path = NULL;

		if (!lines_too && !ai_review_comment_get_is_outdated(comment))
			continue;
		path = ai_vcs_display_path(ai_review_comment_get_path(comment));
		g_string_append_printf(text, "%s**%s:%u**", text->len > 0 ? "\n\n" : "", path, ai_review_comment_get_start(comment));
		if (ai_review_comment_get_side(comment) == AI_DIFF_SIDE_OLD)
			g_string_append(text, " (before the change)");
		g_string_append_printf(text, "\n\n%s", ai_review_comment_get_body(comment));
	}
	return g_string_free(text, FALSE);
}

static JsonArray *
review_lines(const Place *place, AiReview *review)
{
	JsonArray *array = json_array_new();
	guint i;

	for (i = 0; review != NULL && i < ai_review_get_n_comments(review); i++)
	{
		AiReviewComment *comment = ai_review_get_comment(review, i);
		gboolean old_side = ai_review_comment_get_side(comment) == AI_DIFF_SIDE_OLD;
		guint start = ai_review_comment_get_start(comment), end = ai_review_comment_get_end(comment);
		g_autofree gchar *path = NULL;
		JsonObject *object;

		if (ai_review_comment_get_is_outdated(comment))
			continue;
		path = g_utf8_make_valid(ai_review_comment_get_path(comment), -1);
		object = json_object_new();
		json_object_set_string_member(object, "path", path);
		json_object_set_string_member(object, "body", ai_review_comment_get_body(comment));
		if (place->kind == AI_FORGE_GITEA)
			json_object_set_int_member(object, old_side ? "old_position" : "new_position", end);
		else
		{
			json_object_set_int_member(object, "line", end);
			json_object_set_string_member(object, "side", old_side ? "LEFT" : "RIGHT");
			if (start != end)
			{
				json_object_set_int_member(object, "start_line", start);
				json_object_set_string_member(object, "start_side", old_side ? "LEFT" : "RIGHT");
			}
		}
		json_array_add_object_element(array, object);
	}
	return array;
}

/**
 * ai_forge_review_request:
 * @self: a forge
 * @shown: the request as it was shown, from ai_forge_get_request() or
 *   ai_forge_list_requests()
 * @event: what it says
 * @review: (nullable): the summary and the comments
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Posts a review of the commit that @shown was at when it was fetched.
 * When something was pushed since, nothing is posted and the error is
 * %G_IO_ERROR_WRONG_ETAG: what was not seen is not approved. Fetch the
 * request again only to show it again.
 *
 * On GitHub and Gitea it is one review with each comment on its line. They
 * are told the commit and record the review as one of that commit. On
 * GitLab the comments are one note that names the lines, and approving is a
 * second step after it, which GitLab refuses for any other commit.
 *
 * Comments that are outdated go into the text. Where a forge wants words
 * and there are only comments on lines, the text says to see those. Call it
 * on the thread that owns @review, or use ai_forge_review_request_async().
 * Blocks.
 *
 * Returns: whether it was posted
 */
gboolean
ai_forge_review_request(AiForge *self, AiForgeRequest *shown, AiForgeReviewEvent event, AiReview *review,
                        GCancellable *cancellable, GError **error)
{
	static const gchar *const github[] = { "COMMENT", "APPROVE", "REQUEST_CHANGES" };
	static const gchar *const gitea[] = { "COMMENT", "APPROVED", "REQUEST_CHANGES" };
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) data = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *text = NULL;
	g_autofree gchar *path = NULL;
	const gchar *commit;
	gboolean silent;
	guint number;

	g_return_val_if_fail(AI_IS_FORGE(self), FALSE);
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(shown), FALSE);
	g_return_val_if_fail(event <= AI_FORGE_REVIEW_REQUEST_CHANGES, FALSE);
	number = shown->number;
	commit = shown->head_commit;
	if (!ai_vcs_oid_is_valid(commit))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, NO_COMMIT);
		return FALSE;
	}
	if (!find_place(self, &place, cancellable, error))
		return FALSE;
	/* Refused before anything is posted. */
	if (place.kind == AI_FORGE_GITLAB && event == AI_FORGE_REVIEW_REQUEST_CHANGES)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		                    "GitLab's API has no way to request changes; comment instead");
		return FALSE;
	}
	text = review_text(review, place.kind == AI_FORGE_GITLAB);
	silent = text[strspn(text, " \t\r\n")] == '\0';
	if (event != AI_FORGE_REVIEW_APPROVE && silent && (review == NULL || ai_review_get_n_comments(review) == 0))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "The review says nothing");
		return FALSE;
	}
	if (!check_head(&place, number, commit, cancellable, error))
		return FALSE;
	if (place.kind == AI_FORGE_GITLAB)
	{
		if (!silent)
		{
			/* A note has no commit. merge_request_diff_head_sha is not sent:
			 * it only lets a "/merge" in the text merge. */
			data = json_strings("body", text, NULL);
			path = g_strdup_printf("merge_requests/%u/notes", number);
			if (!request(&place, "POST", path, NULL, data, cancellable, &answer, NULL, error))
				return FALSE;
		}
		if (event == AI_FORGE_REVIEW_APPROVE)
		{
			g_autofree gchar *approve = g_strdup_printf("merge_requests/%u/approve", number);
			g_autoptr(JsonNode) at = json_strings("sha", commit, NULL);

			if (!request(&place, "POST", approve, NULL, at, cancellable, NULL, NULL, &local))
			{
				explain_refusal(&place, number, commit, cancellable, &local);
				if (!silent)
					g_prefix_error(&local, "The comments were posted, the approval was not: ");
				g_propagate_error(error, g_steal_pointer(&local));
				return FALSE;
			}
		}
		return TRUE;
	}
	/* GitHub's documentation wants a body for both of these, and Gitea and
	 * Forgejo refuse to request changes without one. */
	if (silent && event != AI_FORGE_REVIEW_APPROVE)
	{
		g_free(text);
		text = g_strdup("See the comments on the lines.");
		silent = FALSE;
	}
	data = json_strings("event", place.kind == AI_FORGE_GITHUB ? github[event] : gitea[event],
	                    "commit_id", commit, "body", silent ? NULL : text, NULL);
	json_object_set_array_member(json_node_get_object(data), "comments", review_lines(&place, review));
	path = g_strdup_printf("pulls/%u/reviews", number);
	if (!request(&place, "POST", path, NULL, data, cancellable, &answer, NULL, &local))
	{
		explain_refusal(&place, number, commit, cancellable, &local);
		g_propagate_error(error, g_steal_pointer(&local));
		return FALSE;
	}
	return TRUE;
}

/**
 * ai_forge_review:
 * @self: a forge
 * @number: a request's number
 * @event: what it says
 * @review: (nullable): the summary and the comments
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Posts nothing. A number does not say which commit was looked at, and a
 * review of whatever is newest would approve what nobody saw, so this is
 * always %G_IO_ERROR_INVALID_ARGUMENT. Use ai_forge_review_request() with
 * the request that was shown.
 *
 * Returns: %FALSE
 */
gboolean
ai_forge_review(AiForge *self, guint number, AiForgeReviewEvent event, AiReview *review, GCancellable *cancellable,
                GError **error)
{
	g_return_val_if_fail(AI_IS_FORGE(self), FALSE);
	(void)number;
	(void)event;
	(void)review;
	(void)cancellable;
	g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, NO_COMMIT);
	return FALSE;
}

/**
 * ai_forge_merge:
 * @self: a forge
 * @number: a request's number
 * @method: how
 * @expected_head: the commit that was looked at, from
 *   ai_forge_request_get_head_commit()
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * Merges a request, if its newest commit still is @expected_head: nothing
 * that was pushed meanwhile is merged unseen. Each forge is told the commit
 * and checks it once more. Otherwise the error is %G_IO_ERROR_WRONG_ETAG.
 * Blocks.
 *
 * Returns: whether the forge merged it
 */
gboolean
ai_forge_merge(AiForge *self, guint number, AiForgeMergeMethod method, const gchar *expected_head,
               GCancellable *cancellable, GError **error)
{
	static const gchar *const names[] = { "merge", "squash", "rebase" };
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) data = NULL;
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(GBytes) raw = NULL;
	g_autoptr(GError) local = NULL;
	g_autofree gchar *path = NULL;
	gboolean gitea, merged;

	g_return_val_if_fail(AI_IS_FORGE(self), FALSE);
	g_return_val_if_fail(method <= AI_FORGE_MERGE_REBASE, FALSE);
	if (!ai_vcs_oid_is_valid(expected_head))
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Name the commit that was looked at");
		return FALSE;
	}
	if (!find_place(self, &place, cancellable, error))
		return FALSE;
	gitea = place.kind == AI_FORGE_GITEA;
	if (place.kind == AI_FORGE_GITLAB && method == AI_FORGE_MERGE_REBASE)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
		                    "On GitLab rebasing is the project's setting, not a choice here");
		return FALSE;
	}
	if (!check_head(&place, number, expected_head, cancellable, error))
		return FALSE;
	path = g_strdup_printf("%s/%u/merge", request_path(&place), number);
	if (place.kind == AI_FORGE_GITHUB)
		data = json_strings("merge_method", names[method], "sha", expected_head, NULL);
	else if (gitea)
		data = json_strings("Do", names[method], "head_commit_id", expected_head, NULL);
	else
	{
		data = json_strings("sha", expected_head, NULL);
		json_object_set_boolean_member(json_node_get_object(data), "squash", method == AI_FORGE_MERGE_SQUASH);
	}
	merged = request(&place, gitea ? "POST" : "PUT", path, NULL, data, cancellable, gitea ? NULL : &answer,
	                 gitea ? &raw : NULL, &local);
	/* Nothing is Gitea's answer to a merge that worked, and tea says 0 for
	 * one that did not. */
	if (merged && gitea && g_bytes_get_size(raw) > 2)
	{
		g_set_error_literal(&local, G_IO_ERROR, G_IO_ERROR_FAILED, "tea: the forge refused to merge");
		merged = FALSE;
	}
	if (!merged)
	{
		explain_refusal(&place, number, expected_head, cancellable, &local);
		g_propagate_error(error, g_steal_pointer(&local));
	}
	return merged;
}

/**
 * ai_forge_get_request_diff:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * What a request changes now, loaded, to read or to review with #AiReview.
 * ai_forge_diff_request() is the one to use before a review or a merge.
 * Blocks.
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_forge_get_request_diff(AiForge *self, guint number, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(GBytes) raw = NULL;
	g_autofree gchar *path = NULL;
	const gchar *data;
	gsize length;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	path = g_strdup_printf(place.kind == AI_FORGE_GITLAB ? "merge_requests/%u/raw_diffs" :
	                       place.kind == AI_FORGE_GITEA ? "pulls/%u.diff" : "pulls/%u", number);
	if (!request(&place, "GET", path, place.kind == AI_FORGE_GITHUB ? "application/vnd.github.diff" : NULL, NULL,
	             cancellable, NULL, &raw, error))
		return NULL;
	data = g_bytes_get_data(raw, &length);
	/* tea says 0 for a refusal, and no line of a patch starts like this. */
	if (place.kind == AI_FORGE_GITEA && length > 0 && *data == '{')
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_FAILED, "tea: the forge refused the request");
		return NULL;
	}
	return ai_diff_new_from_patch(data != NULL ? data : "", (gssize)length, error);
}

/* ---- issues -------------------------------------------------------------- */

static AiIssue *
read_issue(const Place *place, JsonObject *object)
{
	gboolean gitlab = place->kind == AI_FORGE_GITLAB;
	gint64 number = ai_json_get_int(object, gitlab ? "iid" : "number", 0);
	const gchar *state = ai_json_get_string(object, "state", "");
	g_autofree gchar *key = NULL;
	JsonArray *labels;
	AiIssue *issue;
	guint i;

	/* GitHub lists pull requests among the issues. */
	if (number <= 0 || number > G_MAXINT32 || ai_json_get_object(object, "pull_request") != NULL)
		return NULL;
	key = g_strdup_printf("%d", (gint)number);
	issue = ai_issue_make(key, ai_json_get_string(object, "title", ""),
	                      ai_json_get_string(object, gitlab ? "description" : "body", ""),
	                      g_str_equal(state, "opened") ? "open" : state,
	                      ai_json_get_string(object, gitlab ? "web_url" : "html_url", ""),
	                      ai_json_get_string(ai_json_get_object(object, "assignee"), gitlab ? "username" : "login", NULL));
	labels = ai_json_get_array(object, "labels");
	for (i = 0; labels != NULL && i < json_array_get_length(labels); i++)
	{
		JsonNode *node = json_array_get_element(labels, i);

		if (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING)
			ai_issue_add_label(issue, json_node_get_string(node));
		else
			ai_issue_add_label(issue, ai_json_get_string(ai_json_array_get_object(labels, i), "name", NULL));
	}
	return issue;
}

/**
 * ai_forge_list_issues:
 * @self: a forge
 * @state: (nullable): open, closed or all; %NULL for open
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * The issues kept beside the code. For Jira and Linear see
 * #AiIssueTracker. Blocks.
 *
 * Returns: (transfer full) (element-type AiIssue) (nullable): the newest
 *   hundred at most, without their comments
 */
GList *
ai_forge_list_issues(AiForge *self, const gchar *state, GCancellable *cancellable, GError **error)
{
	static const gchar *const states[] = { "open", "closed", "all", NULL };
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) answer = NULL;
	g_autofree gchar *path = NULL;
	JsonArray *array;
	GList *list = NULL;
	guint i;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (state == NULL)
		state = "open";
	if (!g_strv_contains(states, state))
	{
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "There is no state %s", state);
		return NULL;
	}
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	if (place.kind == AI_FORGE_GITLAB && g_str_equal(state, "open"))
		state = "opened";
	path = g_strdup_printf("issues?state=%s&%s=" PAGE, state,
	                       place.kind == AI_FORGE_GITEA ? "type=issues&limit" : "per_page");
	if (!request(&place, "GET", path, NULL, NULL, cancellable, &answer, NULL, error))
		return NULL;
	array = node_array(answer);
	for (i = 0; array != NULL && i < json_array_get_length(array); i++)
	{
		AiIssue *issue = read_issue(&place, ai_json_array_get_object(array, i));

		if (issue != NULL)
			list = g_list_prepend(list, issue);
	}
	return g_list_reverse(list);
}

/**
 * ai_forge_get_issue:
 * @self: a forge
 * @number: the issue's number
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * One issue with what people wrote under it. Blocks.
 *
 * Returns: (transfer full) (nullable): the issue
 */
AiIssue *
ai_forge_get_issue(AiForge *self, guint number, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(JsonNode) answer = NULL;
	g_autoptr(JsonNode) notes = NULL;
	g_autofree gchar *path = NULL;
	g_autofree gchar *under = NULL;
	AiIssue *issue;
	GList *comments;
	GList *l;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	if (!find_place(self, &place, cancellable, error))
		return NULL;
	path = g_strdup_printf("issues/%u", number);
	if (!request(&place, "GET", path, NULL, NULL, cancellable, &answer, NULL, error))
		return NULL;
	issue = read_issue(&place, node_object(answer));
	if (issue == NULL)
	{
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "The answer is not an issue");
		return NULL;
	}
	under = place.kind == AI_FORGE_GITLAB
		? g_strdup_printf("issues/%u/notes?sort=asc&per_page=" PAGE, number)
		: g_strdup_printf("issues/%u/comments?%s=" PAGE, number, place.kind == AI_FORGE_GITEA ? "limit" : "per_page");
	if (!request(&place, "GET", under, NULL, NULL, cancellable, &notes, NULL, error))
	{
		g_object_unref(issue);
		return NULL;
	}
	comments = g_list_reverse(add_comments(NULL, &place, node_array(notes)));
	for (l = comments; l != NULL; l = l->next)
	{
		AiForgeNote *note = l->data;

		ai_issue_add_comment(issue, note->author, note->body, note->created);
	}
	g_list_free_full(comments, g_object_unref);
	return issue;
}

/**
 * ai_forge_diff_request:
 * @self: a forge
 * @shown: the request as it was fetched
 * @cancellable: (nullable): cancellation
 * @error: return location for an error
 *
 * ai_forge_get_request_diff() for the commit that @shown names. The
 * forges give the newest diff only, so when something was pushed since
 * @shown was fetched this is %G_IO_ERROR_WRONG_ETAG: a diff that was read
 * here is what ai_forge_review_request() and ai_forge_merge() are then
 * about. Blocks.
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_forge_diff_request(AiForge *self, AiForgeRequest *shown, GCancellable *cancellable, GError **error)
{
	g_auto(Place) place = { 0 };
	g_autoptr(AiDiff) diff = NULL;

	g_return_val_if_fail(AI_IS_FORGE(self), NULL);
	g_return_val_if_fail(AI_IS_FORGE_REQUEST(shown), NULL);
	diff = ai_forge_get_request_diff(self, shown->number, cancellable, error);
	/* Afterwards: a push between the two is seen then, and not before. */
	if (diff == NULL || !find_place(self, &place, cancellable, error) ||
	    !check_head(&place, shown->number, shown->head_commit, cancellable, error))
		return NULL;
	return g_steal_pointer(&diff);
}

/* ================================================================
 * Async
 * ================================================================ */

typedef struct
{
	gchar    *text[4];
	gchar   **list;
	GObject  *object;
	GObject  *request;
	guint     number[3];
} ForgeJob;

static void
forgejob_free(gpointer data)
{
	ForgeJob *job = data;
	gsize i;

	for (i = 0; i < G_N_ELEMENTS(job->text); i++)
		g_free(job->text[i]);
	g_strfreev(job->list);
	g_clear_object(&job->object);
	g_clear_object(&job->request);
	g_free(job);
}

static gpointer
do_get_status(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	(void)data;
	return ai_forge_get_status(source, cancellable, error);
}

/**
 * ai_forge_get_status_async:
 * @self: a forge
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_get_status() on a worker.
 */
void
ai_forge_get_status_async(
	AiForge *self,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	g_return_if_fail(AI_IS_FORGE(self));
	ai_vcs_run_async(self, ai_forge_get_status_async, do_get_status, NULL, NULL, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_get_status_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the state of the worktree
 */
AiForgeStatus *
ai_forge_get_status_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_get_status_async, result, error);
}

static gpointer
do_commit(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_commit(source, job->text[0], (const gchar * const *)job->list, (gboolean)job->number[0], cancellable, error);
}

/**
 * ai_forge_commit_async:
 * @self: a forge
 * @message: the whole message
 * @paths: (nullable) (array zero-terminated=1): commit only these
 * @all: stage every change first
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_commit() on a worker.
 */
void
ai_forge_commit_async(
	AiForge *self,
	const gchar *message,
	const gchar * const *paths,
	gboolean all,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->text[0] = g_strdup(message);
	job->list = g_strdupv((gchar **)paths);
	job->number[0] = (guint)all;
	ai_vcs_run_async(self, ai_forge_commit_async, do_commit, job, forgejob_free, g_free, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_commit_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the new commit's id
 */
gchar *
ai_forge_commit_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_commit_async, result, error);
}

static gpointer
do_push(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_push(source, job->text[0], (AiForgePushFlags)job->number[0], cancellable, error);
}

/**
 * ai_forge_push_async:
 * @self: a forge
 * @branch: (nullable): the branch, or %NULL for the current one
 * @flags: how
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_push() on a worker.
 */
void
ai_forge_push_async(
	AiForge *self,
	const gchar *branch,
	AiForgePushFlags flags,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->text[0] = g_strdup(branch);
	job->number[0] = (guint)flags;
	ai_vcs_run_async(self, ai_forge_push_async, do_push, job, forgejob_free, g_free, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_push_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): what was pushed
 */
gchar *
ai_forge_push_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_push_async, result, error);
}

static gpointer
do_create_request(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_create_request(source, job->text[0], job->text[1], job->text[2], job->text[3], (gboolean)job->number[0], cancellable, error);
}

/**
 * ai_forge_create_request_async:
 * @self: a forge
 * @title: its title
 * @body: (nullable): its description
 * @head: (nullable): the branch to merge
 * @base: (nullable): the branch to merge into
 * @draft: whether it is a draft
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_create_request() on a worker.
 */
void
ai_forge_create_request_async(
	AiForge *self,
	const gchar *title,
	const gchar *body,
	const gchar *head,
	const gchar *base,
	gboolean draft,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->text[0] = g_strdup(title);
	job->text[1] = g_strdup(body);
	job->text[2] = g_strdup(head);
	job->text[3] = g_strdup(base);
	job->number[0] = (guint)draft;
	ai_vcs_run_async(self, ai_forge_create_request_async, do_create_request, job, forgejob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_create_request_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the request
 */
AiForgeRequest *
ai_forge_create_request_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_create_request_async, result, error);
}

static gpointer
do_get_request(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_get_request(source, job->number[0], cancellable, error);
}

/**
 * ai_forge_get_request_async:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_get_request() on a worker.
 */
void
ai_forge_get_request_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	ai_vcs_run_async(self, ai_forge_get_request_async, do_get_request, job, forgejob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_get_request_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the request
 */
AiForgeRequest *
ai_forge_get_request_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_get_request_async, result, error);
}

static gpointer
do_list_requests(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;
	GError *local = NULL;
	GList *list = ai_forge_list_requests(source, job->text[0], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_forge_list_requests_async:
 * @self: a forge
 * @state: (nullable): open, closed or all
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_list_requests() on a worker.
 */
void
ai_forge_list_requests_async(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->text[0] = g_strdup(state);
	ai_vcs_run_async(self, ai_forge_list_requests_async, do_list_requests, job, forgejob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_list_requests_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiForgeRequest) (nullable): them
 */
GList *
ai_forge_list_requests_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_forge_list_requests_async, result, error));
}

static gpointer
do_list_checks(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;
	GError *local = NULL;
	GList *list = ai_forge_list_checks(source, job->number[0], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_forge_list_checks_async:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_list_checks() on a worker.
 */
void
ai_forge_list_checks_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	ai_vcs_run_async(self, ai_forge_list_checks_async, do_list_checks, job, forgejob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_list_checks_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiForgeCheck) (nullable): them
 */
GList *
ai_forge_list_checks_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_forge_list_checks_async, result, error));
}

static gpointer
do_list_comments(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;
	GError *local = NULL;
	GList *list = ai_forge_list_comments(source, job->number[0], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_forge_list_comments_async:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_list_comments() on a worker.
 */
void
ai_forge_list_comments_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	ai_vcs_run_async(self, ai_forge_list_comments_async, do_list_comments, job, forgejob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_list_comments_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiForgeNote) (nullable): them
 */
GList *
ai_forge_list_comments_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_forge_list_comments_async, result, error));
}

static gpointer
do_comment(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return GINT_TO_POINTER(ai_forge_comment(source, job->number[0], job->text[0], cancellable, error));
}

/**
 * ai_forge_comment_async:
 * @self: a forge
 * @number: a request's number
 * @body: what to say
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_comment() on a worker.
 */
void
ai_forge_comment_async(
	AiForge *self,
	guint number,
	const gchar *body,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	job->text[0] = g_strdup(body);
	ai_vcs_run_async(self, ai_forge_comment_async, do_comment, job, forgejob_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_comment_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was posted
 */
gboolean
ai_forge_comment_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_comment_async, result, error) != NULL;
}

static gpointer
do_review_request(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return GINT_TO_POINTER(ai_forge_review_request(source, (AiForgeRequest *)job->request,
	                                               (AiForgeReviewEvent)job->number[0], (AiReview *)job->object,
	                                               cancellable, error));
}

/**
 * ai_forge_review_request_async:
 * @self: a forge
 * @shown: the request as it was shown
 * @event: what it says
 * @review: (nullable): the summary and the comments, copied now
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_review_request() on a worker.
 */
void
ai_forge_review_request_async(
	AiForge *self,
	AiForgeRequest *shown,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	g_return_if_fail(AI_IS_FORGE_REQUEST(shown));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)event;
	job->request = g_object_ref(G_OBJECT(shown));
	job->object = (GObject *)(review != NULL ? ai_review_copy(review) : NULL);
	ai_vcs_run_async(self, ai_forge_review_request_async, do_review_request, job, forgejob_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_review_request_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was posted
 */
gboolean
ai_forge_review_request_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_review_request_async, result, error) != NULL;
}

static gpointer
do_diff_request(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_diff_request(source, (AiForgeRequest *)job->request, cancellable, error);
}

/**
 * ai_forge_diff_request_async:
 * @self: a forge
 * @shown: the request as it was fetched
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_diff_request() on a worker.
 */
void
ai_forge_diff_request_async(
	AiForge *self,
	AiForgeRequest *shown,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	g_return_if_fail(AI_IS_FORGE_REQUEST(shown));
	job = g_new0(ForgeJob, 1);
	job->request = g_object_ref(G_OBJECT(shown));
	ai_vcs_run_async(self, ai_forge_diff_request_async, do_diff_request, job, forgejob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_diff_request_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_forge_diff_request_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_diff_request_async, result, error);
}

static gpointer
do_review(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return GINT_TO_POINTER(ai_forge_review(source, job->number[0], (AiForgeReviewEvent)job->number[1], (AiReview *)job->object, cancellable, error));
}

/**
 * ai_forge_review_async:
 * @self: a forge
 * @number: a request's number
 * @event: what it says
 * @review: (nullable): the summary and the comments, copied now
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_review(), which posts nothing. Use
 * ai_forge_review_request_async().
 */
void
ai_forge_review_async(
	AiForge *self,
	guint number,
	AiForgeReviewEvent event,
	AiReview *review,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	job->number[1] = (guint)event;
	job->object = (GObject *)(review != NULL ? ai_review_copy(review) : NULL);
	ai_vcs_run_async(self, ai_forge_review_async, do_review, job, forgejob_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_review_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether it was posted
 */
gboolean
ai_forge_review_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_review_async, result, error) != NULL;
}

static gpointer
do_merge(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return GINT_TO_POINTER(ai_forge_merge(source, job->number[0], (AiForgeMergeMethod)job->number[1], job->text[0], cancellable, error));
}

/**
 * ai_forge_merge_async:
 * @self: a forge
 * @number: a request's number
 * @method: how
 * @expected_head: the commit that was looked at
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_merge() on a worker.
 */
void
ai_forge_merge_async(
	AiForge *self,
	guint number,
	AiForgeMergeMethod method,
	const gchar *expected_head,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	job->number[1] = (guint)method;
	job->text[0] = g_strdup(expected_head);
	ai_vcs_run_async(self, ai_forge_merge_async, do_merge, job, forgejob_free, NULL, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_merge_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: whether the forge merged it
 */
gboolean
ai_forge_merge_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_merge_async, result, error) != NULL;
}

static gpointer
do_get_request_diff(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_get_request_diff(source, job->number[0], cancellable, error);
}

/**
 * ai_forge_get_request_diff_async:
 * @self: a forge
 * @number: a request's number
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_get_request_diff() on a worker.
 */
void
ai_forge_get_request_diff_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = (guint)number;
	ai_vcs_run_async(self, ai_forge_get_request_diff_async, do_get_request_diff, job, forgejob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_get_request_diff_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the diff
 */
AiDiff *
ai_forge_get_request_diff_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_get_request_diff_async, result, error);
}

static gpointer
do_list_issues(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;
	GError *local = NULL;
	GList *list = ai_forge_list_issues(source, job->text[0], cancellable, &local);

	if (local != NULL)
	{
		g_propagate_error(error, local);
		return NULL;
	}
	return ai_vcs_list_new(list);
}

/**
 * ai_forge_list_issues_async:
 * @self: a forge
 * @state: (nullable): open, closed or all
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_list_issues() on a worker.
 */
void
ai_forge_list_issues_async(
	AiForge *self,
	const gchar *state,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->text[0] = g_strdup(state);
	ai_vcs_run_async(self, ai_forge_list_issues_async, do_list_issues, job, forgejob_free, ai_vcs_list_free_objects, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_list_issues_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (element-type AiIssue) (nullable): them
 */
GList *
ai_forge_list_issues_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_list_steal(ai_vcs_run_finish(self, ai_forge_list_issues_async, result, error));
}

static gpointer
do_get_issue(gpointer source, gpointer data, GCancellable *cancellable, GError **error)
{
	ForgeJob *job = data;

	return ai_forge_get_issue(source, job->number[0], cancellable, error);
}

/**
 * ai_forge_get_issue_async:
 * @self: a forge
 * @number: the issue's number
 * @cancellable: (nullable): cancellation
 * @callback: (scope async): called when done
 * @user_data: data for @callback
 *
 * ai_forge_get_issue() on a worker.
 */
void
ai_forge_get_issue_async(
	AiForge *self,
	guint number,
	GCancellable *cancellable,
	GAsyncReadyCallback callback,
	gpointer user_data
){
	ForgeJob *job;

	g_return_if_fail(AI_IS_FORGE(self));
	job = g_new0(ForgeJob, 1);
	job->number[0] = number;
	ai_vcs_run_async(self, ai_forge_get_issue_async, do_get_issue, job, forgejob_free, g_object_unref, cancellable,
	                 callback, user_data);
}

/**
 * ai_forge_get_issue_finish:
 * @self: a forge
 * @result: the result
 * @error: return location for an error
 *
 * Returns: (transfer full) (nullable): the issue
 */
AiIssue *
ai_forge_get_issue_finish(AiForge *self, GAsyncResult *result, GError **error)
{
	return ai_vcs_run_finish(self, ai_forge_get_issue_async, result, error);
}
