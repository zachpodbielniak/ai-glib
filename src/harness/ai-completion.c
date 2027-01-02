/*
 * ai-completion.c - Completing / and @ in a line of input
 *
 * Copyright (C) 2026
 * SPDX-License-Identifier: AGPL-3.0-or-later
 *
 * This file is part of ai-glib.
 */

#include "config.h"

#include <string.h>

#include "harness/ai-completion.h"
#include "harness/ai-completion-private.h"
#include "harness/ai-command-match.h"
#include "harness/ai-mention.h"

/* Directories never worth offering. A completion list is a menu, and
 * these are never the answer. */
static const gchar *IGNORED_DIRECTORIES[] = {
    ".git", ".svn", ".hg", "node_modules", "__pycache__", ".mypy_cache",
    ".pytest_cache", ".venv", NULL
};

#define DEFAULT_MAX_ITEMS (200)

/* ================================================================
 * AiCompletionItem
 * ================================================================ */

G_DEFINE_BOXED_TYPE(AiCompletionItem, ai_completion_item,
                    ai_completion_item_copy, ai_completion_item_free)

static AiCompletionItem *
completion_item_new(
    const gchar      *text,
    const gchar      *display,
    const gchar      *description,
    const gchar      *origin,
    AiCompletionKind  kind,
    gboolean          is_directory
){
    AiCompletionItem *self = g_slice_new0(AiCompletionItem);

    self->text = g_strdup(text);
    self->display = g_strdup(display != NULL ? display : text);
    self->description = g_strdup(description);
    self->origin = g_strdup(origin);
    self->kind = kind;
    self->is_directory = is_directory;

    return self;
}

/**
 * ai_completion_item_copy:
 * @self: (nullable): an #AiCompletionItem
 *
 * Returns: (transfer full) (nullable): a copy
 */
AiCompletionItem *
ai_completion_item_copy(const AiCompletionItem *self)
{
    if (self == NULL)
    {
        return NULL;
    }

    return completion_item_new(self->text, self->display, self->description,
                               self->origin, self->kind, self->is_directory);
}

/**
 * ai_completion_item_free:
 * @self: (nullable): an #AiCompletionItem
 *
 * Frees @self.
 */
void
ai_completion_item_free(AiCompletionItem *self)
{
    if (self == NULL)
    {
        return;
    }

    g_free(self->text);
    g_free(self->display);
    g_free(self->description);
    g_free(self->origin);
    g_slice_free(AiCompletionItem, self);
}

/* ================================================================
 * AiCompletionResult
 * ================================================================ */

struct _AiCompletionResult
{
    GObject           parent_instance;

    AiCompletionKind  kind;
    guint             start;
    guint             end;
    GPtrArray        *items;
};

G_DEFINE_TYPE(AiCompletionResult, ai_completion_result, G_TYPE_OBJECT)

static void
ai_completion_result_finalize(GObject *object)
{
    AiCompletionResult *self = AI_COMPLETION_RESULT(object);

    g_clear_pointer(&self->items, g_ptr_array_unref);

    G_OBJECT_CLASS(ai_completion_result_parent_class)->finalize(object);
}

static void
ai_completion_result_class_init(AiCompletionResultClass *klass)
{
    G_OBJECT_CLASS(klass)->finalize = ai_completion_result_finalize;
}

static void
ai_completion_result_init(AiCompletionResult *self)
{
    self->items = g_ptr_array_new_with_free_func(
        (GDestroyNotify)ai_completion_item_free);
}

/**
 * ai_completion_result_get_kind:
 * @self: an #AiCompletionResult
 *
 * Returns: what is being completed
 */
AiCompletionKind
ai_completion_result_get_kind(AiCompletionResult *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), AI_COMPLETION_NONE);

    return self->kind;
}

/**
 * ai_completion_result_get_start:
 * @self: an #AiCompletionResult
 *
 * The byte offset where the replacement begins.
 *
 * This and ai_completion_result_get_end() are the whole product: they
 * are exactly what `completion-at-point-functions` wants, and what lets
 * a frontend replace a token without re-deriving where it started.
 *
 * Returns: a byte offset into the buffer that was queried
 */
guint
ai_completion_result_get_start(AiCompletionResult *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), 0);

    return self->start;
}

/**
 * ai_completion_result_get_end:
 * @self: an #AiCompletionResult
 *
 * Returns: the byte offset just past the replacement
 */
guint
ai_completion_result_get_end(AiCompletionResult *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), 0);

    return self->end;
}

/**
 * ai_completion_result_get_n_items:
 * @self: an #AiCompletionResult
 *
 * Returns: how many candidates there are, possibly zero
 */
guint
ai_completion_result_get_n_items(AiCompletionResult *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), 0);

    return self->items->len;
}

/**
 * ai_completion_result_get_item:
 * @self: an #AiCompletionResult
 * @index: which candidate
 *
 * Returns: (transfer none) (nullable): the candidate, or %NULL if
 *   @index is out of range
 */
const AiCompletionItem *
ai_completion_result_get_item(
    AiCompletionResult *self,
    guint               index
){
    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), NULL);

    if (index >= self->items->len)
    {
        return NULL;
    }

    return g_ptr_array_index(self->items, index);
}

/**
 * ai_completion_result_get_item_fields:
 * @self: an #AiCompletionResult
 * @index: which candidate
 * @out_text: (out) (optional) (transfer none): what to insert
 * @out_display: (out) (optional) (transfer none): what to show
 * @out_description: (out) (optional) (transfer none) (nullable): a
 *   one-line summary
 * @out_origin: (out) (optional) (transfer none) (nullable): which
 *   harness's directory it came from
 * @out_is_directory: (out) (optional): whether it names a directory
 *
 * Reads one candidate through out-parameters.
 *
 * This exists alongside ai_completion_result_get_item() for the same
 * reason ai_rendered_text_get_span() exists: a plain struct behind a
 * pointer does not survive g-ir-scanner usefully, and this API has to
 * work from bindings --- the Emacs frontend reaches it exactly this way.
 *
 * Returns: %FALSE if @index is out of range, leaving the outputs alone
 */
gboolean
ai_completion_result_get_item_fields(
    AiCompletionResult  *self,
    guint                index,
    const gchar        **out_text,
    const gchar        **out_display,
    const gchar        **out_description,
    const gchar        **out_origin,
    gboolean            *out_is_directory
){
    const AiCompletionItem *item;

    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), FALSE);

    if (index >= self->items->len)
    {
        return FALSE;
    }

    item = g_ptr_array_index(self->items, index);

    if (out_text != NULL)
    {
        *out_text = item->text;
    }

    if (out_display != NULL)
    {
        *out_display = item->display;
    }

    if (out_description != NULL)
    {
        *out_description = item->description;
    }

    if (out_origin != NULL)
    {
        *out_origin = item->origin;
    }

    if (out_is_directory != NULL)
    {
        *out_is_directory = item->is_directory;
    }

    return TRUE;
}

/**
 * ai_completion_result_get_common_prefix:
 * @self: an #AiCompletionResult
 *
 * The longest prefix every candidate shares.
 *
 * This is what makes one Tab useful when several candidates match: the
 * frontend inserts the prefix and shows the menu, rather than making the
 * user pick between eight things that all start the same way.
 *
 * Returns: (transfer full) (nullable): the prefix, or %NULL if there are
 *   no candidates
 */
gchar *
ai_completion_result_get_common_prefix(AiCompletionResult *self)
{
    const AiCompletionItem *first;
    gsize                   prefix;
    guint                   i;

    g_return_val_if_fail(AI_IS_COMPLETION_RESULT(self), NULL);

    if (self->items->len == 0)
    {
        return NULL;
    }

    first = g_ptr_array_index(self->items, 0);
    prefix = strlen(first->text);

    for (i = 1; i < self->items->len; i++)
    {
        const AiCompletionItem *item = g_ptr_array_index(self->items, i);
        gsize                   j = 0;

        while (j < prefix && item->text[j] != '\0' &&
               item->text[j] == first->text[j])
        {
            j++;
        }

        prefix = j;
    }

    /* Never return a partial character: a frontend inserts this
     * verbatim, and half a UTF-8 sequence in a buffer is corruption. */
    while (prefix > 0 &&
           (first->text[prefix] & 0xC0) == 0x80)
    {
        prefix--;
    }

    return g_strndup(first->text, prefix);
}

/* ================================================================
 * AiCompletionContext
 * ================================================================ */

struct _AiCompletionContext
{
    GObject       parent_instance;

    AiCommandSet *commands;
    gchar        *working_directory;
    guint         max_items;

    gboolean      reading;   /* a worker is in a directory */
    GTask        *next;      /* the one query that waits for it */
};

enum
{
    PROP_0,
    PROP_COMMANDS,
    PROP_WORKING_DIRECTORY,
    PROP_MAX_ITEMS,
    N_PROPS
};

static GParamSpec *properties[N_PROPS];

G_DEFINE_TYPE(AiCompletionContext, ai_completion_context, G_TYPE_OBJECT)

static void
ai_completion_context_finalize(GObject *object)
{
    AiCompletionContext *self = AI_COMPLETION_CONTEXT(object);

    g_clear_object(&self->commands);
    g_clear_pointer(&self->working_directory, g_free);
    g_clear_object(&self->next);

    G_OBJECT_CLASS(ai_completion_context_parent_class)->finalize(object);
}

static void
ai_completion_context_get_property(
    GObject    *object,
    guint       prop_id,
    GValue     *value,
    GParamSpec *pspec
){
    AiCompletionContext *self = AI_COMPLETION_CONTEXT(object);

    switch (prop_id)
    {
        case PROP_COMMANDS:
            g_value_set_object(value, self->commands);
            break;

        case PROP_WORKING_DIRECTORY:
            g_value_set_string(value, self->working_directory);
            break;

        case PROP_MAX_ITEMS:
            g_value_set_uint(value, self->max_items);
            break;

        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_completion_context_set_property(
    GObject      *object,
    guint         prop_id,
    const GValue *value,
    GParamSpec   *pspec
){
    AiCompletionContext *self = AI_COMPLETION_CONTEXT(object);

    switch (prop_id)
    {
        case PROP_COMMANDS:
            g_set_object(&self->commands, g_value_get_object(value));
            break;

        case PROP_WORKING_DIRECTORY:
            ai_completion_context_set_working_directory(
                self, g_value_get_string(value));
            break;

        case PROP_MAX_ITEMS:
            self->max_items = g_value_get_uint(value);
            break;

        default:
            G_OBJECT_WARN_INVALID_PROPERTY_ID(object, prop_id, pspec);
            break;
    }
}

static void
ai_completion_context_class_init(AiCompletionContextClass *klass)
{
    GObjectClass *object_class = G_OBJECT_CLASS(klass);

    object_class->finalize = ai_completion_context_finalize;
    object_class->get_property = ai_completion_context_get_property;
    object_class->set_property = ai_completion_context_set_property;

    /**
     * AiCompletionContext:commands:
     *
     * Where `/name` candidates come from. %NULL completes paths only.
     */
    properties[PROP_COMMANDS] =
        g_param_spec_object("commands", NULL, NULL, AI_TYPE_COMMAND_SET,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCompletionContext:working-directory:
     *
     * What a relative `@path` completes against.
     */
    properties[PROP_WORKING_DIRECTORY] =
        g_param_spec_string("working-directory", NULL, NULL, NULL,
                            G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    /**
     * AiCompletionContext:max-items:
     *
     * How many candidates a query returns at most.
     *
     * A bound rather than a nicety: this runs on a keystroke, and a
     * directory of forty thousand files must not turn one into a pause.
     */
    properties[PROP_MAX_ITEMS] =
        g_param_spec_uint("max-items", NULL, NULL, 1, G_MAXUINT,
                          DEFAULT_MAX_ITEMS,
                          G_PARAM_READWRITE | G_PARAM_STATIC_STRINGS);

    g_object_class_install_properties(object_class, N_PROPS, properties);
}

static void
ai_completion_context_init(AiCompletionContext *self)
{
    self->max_items = DEFAULT_MAX_ITEMS;
    self->working_directory = g_get_current_dir();
}

/**
 * ai_completion_context_new:
 * @commands: (nullable) (transfer none): where `/name` candidates come from
 * @working_directory: (nullable): what `@path` completes against
 *
 * Returns: (transfer full): a new #AiCompletionContext
 */
AiCompletionContext *
ai_completion_context_new(
    AiCommandSet *commands,
    const gchar  *working_directory
){
    AiCompletionContext *self =
        g_object_new(AI_TYPE_COMPLETION_CONTEXT, "commands", commands, NULL);

    if (working_directory != NULL)
    {
        ai_completion_context_set_working_directory(self, working_directory);
    }

    return self;
}

/**
 * ai_completion_context_set_working_directory:
 * @self: an #AiCompletionContext
 * @path: (nullable): the directory, or %NULL for the current one
 *
 * Sets what a relative path completes against.
 */
void
ai_completion_context_set_working_directory(
    AiCompletionContext *self,
    const gchar         *path
){
    g_return_if_fail(AI_IS_COMPLETION_CONTEXT(self));

    if (g_strcmp0(self->working_directory, path) == 0)
    {
        return;
    }

    g_free(self->working_directory);
    self->working_directory = (path != NULL) ? g_strdup(path)
                                             : g_get_current_dir();

    g_object_notify_by_pspec(G_OBJECT(self),
                             properties[PROP_WORKING_DIRECTORY]);
}

/**
 * ai_completion_context_get_working_directory:
 * @self: an #AiCompletionContext
 *
 * Returns: (transfer none): the directory relative paths resolve against
 */
const gchar *
ai_completion_context_get_working_directory(AiCompletionContext *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_CONTEXT(self), NULL);

    return self->working_directory;
}

/**
 * ai_completion_context_set_max_items:
 * @self: an #AiCompletionContext
 * @max_items: the cap, at least 1
 *
 * Sets how many candidates a query returns at most.
 */
void
ai_completion_context_set_max_items(
    AiCompletionContext *self,
    guint                max_items
){
    g_return_if_fail(AI_IS_COMPLETION_CONTEXT(self));
    g_return_if_fail(max_items >= 1);

    if (self->max_items == max_items)
    {
        return;
    }

    self->max_items = max_items;
    g_object_notify_by_pspec(G_OBJECT(self), properties[PROP_MAX_ITEMS]);
}

/**
 * ai_completion_context_get_max_items:
 * @self: an #AiCompletionContext
 *
 * Returns: the cap on candidates per query
 */
guint
ai_completion_context_get_max_items(AiCompletionContext *self)
{
    g_return_val_if_fail(AI_IS_COMPLETION_CONTEXT(self), 0);

    return self->max_items;
}

/* ================================================================
 * Querying
 * ================================================================ */

static gboolean
is_ignored_directory(const gchar *name)
{
    gsize i;

    for (i = 0; IGNORED_DIRECTORIES[i] != NULL; i++)
    {
        if (g_strcmp0(name, IGNORED_DIRECTORIES[i]) == 0)
        {
            return TRUE;
        }
    }

    return FALSE;
}

/*
 * Ordering for g_ptr_array_sort_values(), which hands the comparator the
 * elements themselves --- not pointers to them, the way the older
 * g_ptr_array_sort() does.
 */
static gint
compare_items(gconstpointer a, gconstpointer b)
{
    const AiCompletionItem *ia = a;
    const AiCompletionItem *ib = b;

    /* Directories first: completing a path is usually a walk down, and
     * the next step is nearly always a directory. */
    if (ia->is_directory != ib->is_directory)
    {
        return ia->is_directory ? -1 : 1;
    }

    return g_strcmp0(ia->text, ib->text);
}

typedef struct
{
    AiCommand *command;
    gint       score;
} RankedCommand;

static gint
compare_ranked_commands(gconstpointer a, gconstpointer b)
{
    const RankedCommand *ra = a;
    const RankedCommand *rb = b;

    if (ra->score != rb->score)
    {
        return ra->score - rb->score;
    }

    return g_strcmp0(ai_command_get_name(ra->command),
                     ai_command_get_name(rb->command));
}

/* Complete a `/name` against the command set.
 *
 * Matching is fuzzy rather than a prefix of the name: `/git` has to
 * find `skill-git-worktree`, because that is how those files are named.
 * Candidates are ranked (exact, prefix, a hit at a `-`/`_`/`:` break,
 * any substring, then subsequence) and only then truncated to
 * max-items, so a cap cannot hide the best match behind an alphabetical
 * neighbour. */
static void
complete_commands(
    AiCompletionContext *self,
    AiCompletionResult  *result,
    const gchar         *fragment
){
    g_autoptr(GArray) ranked = NULL;
    GList            *commands;
    GList            *iter;
    guint             i;

    if (self->commands == NULL)
    {
        return;
    }

    ranked = g_array_new(FALSE, FALSE, sizeof(RankedCommand));
    commands = ai_command_set_list(self->commands);

    for (iter = commands; iter != NULL; iter = iter->next)
    {
        AiCommand     *command = iter->data;
        const gchar   *name = ai_command_get_name(command);
        RankedCommand  entry;
        gint           score;

        if (name == NULL)
        {
            continue;
        }

        score = ai_command_fuzzy_score(name, fragment);

        if (score < 0)
        {
            continue;
        }

        entry.command = command;
        entry.score = score;
        g_array_append_val(ranked, entry);
    }

    g_array_sort(ranked, compare_ranked_commands);

    for (i = 0; i < ranked->len && result->items->len < self->max_items; i++)
    {
        RankedCommand *entry;
        const gchar   *name;

        entry = &g_array_index(ranked, RankedCommand, i);
        name = ai_command_get_name(entry->command);

        g_ptr_array_add(
            result->items,
            completion_item_new(name, name,
                                ai_command_get_description(entry->command),
                                ai_command_get_origin(entry->command),
                                AI_COMPLETION_COMMAND, FALSE));
    }

    g_list_free_full(commands, g_object_unref);
}

void (*ai_completion_before_read_internal)(const gchar *directory) = NULL;

/* Complete an `@path` against the filesystem.  On any thread: it is given
 * all it needs and has nothing of the context. */
static void
complete_paths(
    const gchar         *working_directory,
    guint                max_items,
    AiCompletionResult  *result,
    const gchar         *fragment
){
    g_autofree gchar *directory_part = NULL;
    g_autofree gchar *file_part = NULL;
    g_autofree gchar *search_dir = NULL;
    g_autoptr(GDir)   dir = NULL;
    g_autoptr(GError) local_error = NULL;
    const gchar      *entry;
    const gchar      *slash;

    slash = strrchr(fragment, '/');

    if (slash != NULL)
    {
        directory_part = g_strndup(fragment, (gsize)(slash - fragment) + 1);
        file_part = g_strdup(slash + 1);
    }
    else
    {
        directory_part = g_strdup("");
        file_part = g_strdup(fragment);
    }

    search_dir = ai_mention_resolve(
        directory_part[0] != '\0' ? directory_part : ".",
        working_directory);

    if (search_dir == NULL)
    {
        return;
    }

    if (ai_completion_before_read_internal != NULL)
    {
        ai_completion_before_read_internal(search_dir);
    }

    dir = g_dir_open(search_dir, 0, &local_error);

    if (dir == NULL)
    {
        /* Half-typed paths name directories that do not exist yet. That
         * is the normal case here, not a problem. */
        g_debug("ai_completion: %s", local_error->message);
        return;
    }

    while ((entry = g_dir_read_name(dir)) != NULL)
    {
        g_autofree gchar *child = NULL;
        g_autofree gchar *text = NULL;
        gboolean          is_dir;

        if (!g_str_has_prefix(entry, file_part))
        {
            continue;
        }

        /* Hidden entries only when the user has committed to one by
         * typing the dot. */
        if (entry[0] == '.' && file_part[0] != '.')
        {
            continue;
        }

        child = g_build_filename(search_dir, entry, NULL);
        is_dir = g_file_test(child, G_FILE_TEST_IS_DIR);

        if (is_dir && is_ignored_directory(entry))
        {
            continue;
        }

        /* A trailing slash on a directory means one Tab walks into it
         * instead of stopping at its name. */
        text = g_strdup_printf("%s%s%s", directory_part, entry,
                               is_dir ? "/" : "");

        g_ptr_array_add(result->items,
                        completion_item_new(text, entry, NULL, NULL,
                                            AI_COMPLETION_PATH, is_dir));

        if (result->items->len >= max_items)
        {
            break;
        }
    }

    g_ptr_array_sort_values(result->items, compare_items);
}

static AiCompletionResult *
query_token(
    AiCompletionContext  *self,
    const gchar          *buffer,
    guint                 cursor,
    gchar               **out_path
);

/**
 * ai_completion_context_query:
 * @self: an #AiCompletionContext
 * @buffer: the whole input line
 * @cursor: a byte offset into @buffer
 *
 * Finds what can be completed at @cursor.
 *
 * The returned range covers the token being replaced --- for `@src/co`
 * that is everything after the `@`, directory component included, so a
 * frontend replaces the whole path rather than splicing a fragment. Text
 * to the right of @cursor is ignored, which is what makes completing in
 * the middle of a line behave.
 *
 * A `/name` only completes at the very start of the buffer, because that
 * is the only place a slash means a command. The fragment is matched
 * fuzzily against each name --- prefix, a hyphenated segment, substring,
 * then subsequence --- so `/git` offers `skill-git-worktree`.
 *
 * For a path this reads a directory, which can take as long as its file
 * system does.  ai_completion_context_query_async() does not wait.
 *
 * Returns: (transfer full): the result, never %NULL. A result with no
 *   items and kind %AI_COMPLETION_NONE means "nothing to do here".
 */
AiCompletionResult *
ai_completion_context_query(
    AiCompletionContext *self,
    const gchar         *buffer,
    guint                cursor
){
    g_autofree gchar   *path = NULL;
    AiCompletionResult *result;

    g_return_val_if_fail(AI_IS_COMPLETION_CONTEXT(self), NULL);

    result = query_token(self, buffer, cursor, &path);

    if (path != NULL)
    {
        complete_paths(self->working_directory, self->max_items, result, path);
    }

    return result;
}

/* Everything but reading a directory: that is left to the caller, who gets
 * the path it is about in @out_path. */
static AiCompletionResult *
query_token(
    AiCompletionContext  *self,
    const gchar          *buffer,
    guint                 cursor,
    gchar               **out_path
){
    g_autoptr(AiCompletionResult) result = NULL;
    g_autofree gchar             *fragment = NULL;
    gsize                         len;
    gsize                         start;

    result = g_object_new(AI_TYPE_COMPLETION_RESULT, NULL);

    if (buffer == NULL)
    {
        return (AiCompletionResult *)g_steal_pointer(&result);
    }

    len = strlen(buffer);

    /* A cursor past the end is a frontend bug, not a reason to read out
     * of bounds. */
    if (cursor > len)
    {
        cursor = (guint)len;
    }

    result->start = cursor;
    result->end = cursor;

    /* Before the first character there is no token to complete. In
     * particular, subtracting the slash below would underflow at zero. */
    if (cursor == 0)
    {
        return (AiCompletionResult *)g_steal_pointer(&result);
    }

    /* A slash command: only at offset 0, and only while the cursor is
     * still inside the name. */
    if (buffer[0] == '/')
    {
        gsize i;

        for (i = 1; i < cursor; i++)
        {
            if (buffer[i] == ' ' || buffer[i] == '\t')
            {
                return (AiCompletionResult *)g_steal_pointer(&result);
            }
        }

        fragment = g_strndup(buffer + 1, cursor - 1);
        result->kind = AI_COMPLETION_COMMAND;
        result->start = 1;
        result->end = cursor;

        complete_commands(self, result, fragment);

        return (AiCompletionResult *)g_steal_pointer(&result);
    }

    /* A mention: scan back to the `@` that opens the token at the
     * cursor, stopping at whitespace. */
    start = cursor;

    while (start > 0 &&
           buffer[start - 1] != ' ' && buffer[start - 1] != '\t' &&
           buffer[start - 1] != '\n' && buffer[start - 1] != '\r')
    {
        start--;

        if (buffer[start] == '@')
        {
            break;
        }
    }

    if (buffer[start] != '@' || (start > 0 &&
                                 buffer[start - 1] != ' ' &&
                                 buffer[start - 1] != '\t' &&
                                 buffer[start - 1] != '\n' &&
                                 buffer[start - 1] != '\r' &&
                                 buffer[start - 1] != '(' &&
                                 buffer[start - 1] != '[' &&
                                 buffer[start - 1] != '{'))
    {
        return (AiCompletionResult *)g_steal_pointer(&result);
    }

    fragment = g_strndup(buffer + start + 1, cursor - start - 1);
    result->kind = AI_COMPLETION_PATH;
    result->start = (guint)start + 1;
    result->end = cursor;

    *out_path = g_steal_pointer(&fragment);

    return (AiCompletionResult *)g_steal_pointer(&result);
}

/* ================================================================
 * Querying without waiting
 * ================================================================ */

typedef struct
{
    gchar              *working_directory;
    guint               max_items;
    gchar              *fragment;
    AiCompletionResult *result;
} PathRead;

static void
path_read_free(gpointer data)
{
    PathRead *read = data;

    g_free(read->working_directory);
    g_free(read->fragment);
    g_clear_object(&read->result);
    g_free(read);
}

static void
path_read_thread(
    GTask        *task,
    gpointer      source,
    gpointer      data,
    GCancellable *cancellable
){
    PathRead *read = data;

    complete_paths(read->working_directory, read->max_items, read->result,
                   read->fragment);
    g_task_return_boolean(task, TRUE);
}

static void
start_read(
    AiCompletionContext *self,
    GTask               *query
);

/* The worker is out of the directory: its query is answered and the one
 * that waited goes in. */
static void
on_path_read(
    GObject      *source,
    GAsyncResult *result,
    gpointer      user_data
){
    AiCompletionContext *self = AI_COMPLETION_CONTEXT(source);
    g_autoptr(GTask)     query = user_data;
    g_autoptr(GTask)     next = g_steal_pointer(&self->next);
    PathRead            *read = g_task_get_task_data(query);

    self->reading = FALSE;

    if (next != NULL)
    {
        start_read(self, next);
    }

    if (!g_task_return_error_if_cancelled(query))
    {
        g_task_return_pointer(query, g_steal_pointer(&read->result),
                              g_object_unref);
    }
}

static void
start_read(
    AiCompletionContext *self,
    GTask               *query
){
    /* A task of its own, never cancelled: what it ends is the reading. */
    g_autoptr(GTask) worker = g_task_new(self, NULL, on_path_read,
                                         g_object_ref(query));

    self->reading = TRUE;
    g_task_set_task_data(worker, g_task_get_task_data(query), NULL);
    g_task_run_in_thread(worker, path_read_thread);
}

/**
 * ai_completion_context_query_async:
 * @self: an #AiCompletionContext
 * @buffer: (nullable): the whole input line
 * @cursor: a byte offset into @buffer
 * @cancellable: (nullable): a #GCancellable
 * @callback: (scope async): called with the answer
 * @user_data: for @callback
 *
 * ai_completion_context_query() for a main loop: a directory is read on a
 * worker thread, so a slow one holds nothing up.
 *
 * Call it at every keystroke.  One directory is read at a time, and of the
 * queries that come meanwhile only the newest is kept: each one it replaces
 * ends with %G_IO_ERROR_CANCELLED.  A query can therefore be answered after
 * the text went on, and the caller checks that the answer is still about
 * what is there.  One that is cancelled while its directory is read ends
 * when the directory has answered.
 *
 * Use one context from one thread only.
 *
 * Since: 0.33.0
 */
void
ai_completion_context_query_async(
    AiCompletionContext *self,
    const gchar         *buffer,
    guint                cursor,
    GCancellable        *cancellable,
    GAsyncReadyCallback  callback,
    gpointer             user_data
){
    g_autoptr(GTask)              task = NULL;
    g_autoptr(AiCompletionResult) result = NULL;
    g_autofree gchar             *path = NULL;
    PathRead                     *read;

    g_return_if_fail(AI_IS_COMPLETION_CONTEXT(self));

    task = g_task_new(self, cancellable, callback, user_data);
    g_task_set_source_tag(task, ai_completion_context_query_async);
    result = query_token(self, buffer, cursor, &path);

    if (path == NULL)
    {
        g_task_return_pointer(task, g_steal_pointer(&result), g_object_unref);
        return;
    }

    read = g_new0(PathRead, 1);
    read->working_directory = g_strdup(self->working_directory);
    read->max_items = self->max_items;
    read->fragment = g_steal_pointer(&path);
    read->result = g_steal_pointer(&result);
    g_task_set_task_data(task, read, path_read_free);

    if (!self->reading)
    {
        start_read(self, task);
        return;
    }

    if (self->next != NULL)
    {
        g_autoptr(GTask) old = g_steal_pointer(&self->next);

        g_task_return_new_error(old, G_IO_ERROR, G_IO_ERROR_CANCELLED,
                                "a later query took its place");
    }

    self->next = g_steal_pointer(&task);
}

/**
 * ai_completion_context_query_finish:
 * @self: an #AiCompletionContext
 * @result: what the callback was given
 * @error: (out) (optional): %G_IO_ERROR_CANCELLED when it was cancelled or
 *   a later query took its place
 *
 * Returns: (transfer full) (nullable): what
 *   ai_completion_context_query() returns, or %NULL with @error set
 *
 * Since: 0.33.0
 */
AiCompletionResult *
ai_completion_context_query_finish(
    AiCompletionContext  *self,
    GAsyncResult         *result,
    GError              **error
){
    g_return_val_if_fail(AI_IS_COMPLETION_CONTEXT(self), NULL);
    g_return_val_if_fail(g_task_is_valid(result, self), NULL);

    return g_task_propagate_pointer(G_TASK(result), error);
}
