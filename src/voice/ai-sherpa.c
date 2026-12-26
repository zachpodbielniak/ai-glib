/* SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE /* RTLD_DEEPBIND */
#endif
#include "voice/ai-sherpa-private.h"
#include <dlfcn.h>
#include <string.h>

/*
 * sherpa-onnx, and espeak-ng for the voices that need it, are opened when
 * first used and never linked: they are for one way of hearing and
 * speaking, and a program that embeds this library without it should not
 * load a neural network runtime.  A missing one is an error that says what
 * to install, from the type that needed it.
 */
#ifndef AI_GLIB_LIBDIR
#define AI_GLIB_LIBDIR "/usr/local/lib"
#endif

static GMutex sherpa_lock;
static AiSherpaApi sherpa_api;
static gboolean sherpa_loaded;

static void *
open_sherpa(gchar **tried)
{
	const gchar *named = g_getenv("AI_SHERPA_LIBRARY");
	g_autoptr(GPtrArray) places = g_ptr_array_new_with_free_func(g_free);
	static const gchar name[] = "libsherpa-onnx-c-api.so";
	void *library = NULL;
	guint i;
	if (named != NULL && *named != '\0')
		g_ptr_array_add(places, g_strdup(named));
	else {
		g_ptr_array_add(places, g_build_filename(g_get_home_dir(), ".local", "lib", "ai-glib",
												 name, NULL));
		g_ptr_array_add(places, g_build_filename(AI_GLIB_LIBDIR, "ai-glib", name, NULL));
		g_ptr_array_add(places, g_strdup(name));
	}
	for (i = 0; i < places->len && library == NULL; i++) {
		const gchar *place = g_ptr_array_index(places, i);
		if (strchr(place, '/') != NULL && !g_file_test(place, G_FILE_TEST_EXISTS))
			continue;
		library = dlopen(place, RTLD_NOW | RTLD_LOCAL);
		if (library == NULL) {
			g_free(*tried);
			*tried = g_strdup(dlerror());
		}
	}
	return library;
}

const AiSherpaApi *
ai_sherpa_api(GError **error)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&sherpa_lock);
	g_autofree gchar *why = NULL;
	AiSherpaApi api;
	const gchar *missing = NULL;
	const gchar *version;
	void *library;
	if (sherpa_loaded)
		return &sherpa_api;
	library = open_sherpa(&why);
	if (library == NULL) {
		g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
					"Local speech needs sherpa-onnx " AI_SHERPA_VERSION
					" (libsherpa-onnx-c-api.so); build it with tools/build-sherpa.sh%s%s",
					why != NULL ? ": " : "", why != NULL ? why : "");
		return NULL;
	}
#define AI_SHERPA_RESOLVE(name)                                                                 \
	*(void **)&api.name = dlsym(library, #name);                                                \
	if (api.name == NULL && missing == NULL)                                                    \
		missing = #name;
	AI_SHERPA_FUNCTIONS(AI_SHERPA_RESOLVE)
#undef AI_SHERPA_RESOLVE
	version = api.SherpaOnnxGetVersionStr != NULL ? api.SherpaOnnxGetVersionStr() : NULL;
	/* The version first: a function that is not there is what another one
	 * looks like. */
	if (g_strcmp0(version, AI_SHERPA_VERSION) != 0 || missing != NULL) {
		if (g_strcmp0(version, AI_SHERPA_VERSION) != 0)
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
						"Local speech needs sherpa-onnx " AI_SHERPA_VERSION
						", and the one installed is %s",
						version != NULL ? version : "of no known version");
		else
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
						"The sherpa-onnx installed has no %s", missing);
		dlclose(library);
		return NULL;
	}
	sherpa_api = api;
	sherpa_loaded = TRUE;
	return &sherpa_api;
}

gchar *
ai_sherpa_find(const gchar *dir, const gchar *part, const gchar *suffix)
{
	g_autoptr(GDir) d = g_dir_open(dir, 0, NULL);
	g_autofree gchar *best = NULL;
	const gchar *name;
	if (d == NULL)
		return NULL;
	while ((name = g_dir_read_name(d)) != NULL) {
		gboolean small, best_small;
		if (!g_str_has_suffix(name, suffix) || strstr(name, part) == NULL)
			continue;
		small = strstr(name, "int8") != NULL;
		best_small = best != NULL && strstr(best, "int8") != NULL;
		/* By name among equals, so the choice is the same every time. */
		if (best == NULL || (small && !best_small) ||
			(small == best_small && strcmp(name, best) < 0)) {
			g_free(best);
			best = g_strdup(name);
		}
	}
	return best != NULL ? g_build_filename(dir, best, NULL) : NULL;
}

gboolean
ai_sherpa_dir_says(const gchar *dir, const gchar *word)
{
	g_autofree gchar *real = g_canonicalize_filename(dir, NULL);
	g_autofree gchar *base = g_path_get_basename(real);
	g_autofree gchar *lower = g_ascii_strdown(base, -1);
	return strstr(lower, word) != NULL;
}

gint
ai_sherpa_threads(guint threads)
{
	/* Fast enough without starving whatever else a call needs. */
	return threads > 0 ? (gint)threads : CLAMP((gint)g_get_num_processors() / 2, 1, 4);
}

/* ---- espeak-ng ----
 *
 * sherpa-onnx 2 no longer carries it, so a Piper voice (or Kokoro without a
 * lexicon) is handed phonemes, made the way Piper makes them: clause by
 * clause, with the punctuation put back, a new sentence at each full stop.
 * The numbers are from espeak-ng's speak_lib.h; Fedora ships that header
 * only in -devel, and the library with espeak-ng itself. */
#define ESPEAK_SYNCHRONOUS 2
#define ESPEAK_IPA 0x02
#define CLAUSE_SENTENCE 0x00080000
#define CLAUSE_PERIOD (40 | 0x0000 | CLAUSE_SENTENCE)
#define CLAUSE_QUESTION (40 | 0x2000 | CLAUSE_SENTENCE)
#define CLAUSE_EXCLAMATION (45 | 0x3000 | CLAUSE_SENTENCE)
#define CLAUSE_COMMA (20 | 0x1000 | 0x00040000)
#define CLAUSE_COLON (30 | 0x0000 | 0x00040000)
#define CLAUSE_SEMICOLON (30 | 0x1000 | 0x00040000)
/* espeak-ng names its helpers GetFileLength and the like, and calls them
 * through the PLT: in a program that has its own (raylib does) it would call
 * those, and find no voice.  The sanitizers cannot run with it. */
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define ESPEAK_FLAGS (RTLD_NOW | RTLD_LOCAL)
#else
#define ESPEAK_FLAGS (RTLD_NOW | RTLD_LOCAL | RTLD_DEEPBIND)
#endif

typedef struct {
	void *library;
	gint (*initialize)(gint output, gint buffer, const gchar *path, gint options);
	gint (*set_voice)(const gchar *name);
	const gchar *(*phonemes)(const void **text, gint text_mode, gint phoneme_mode,
							 gint *terminator);
	gchar *path, *voice; /* what it is set to now */
} Espeak;
static GMutex espeak_lock; /* it keeps one global state */
static Espeak espeak;

static gboolean
open_espeak(GError **error)
{
	const gchar *named = g_getenv("AI_ESPEAK_LIBRARY");
	if (espeak.phonemes != NULL)
		return TRUE;
	espeak.library = dlopen(named != NULL && *named != '\0' ? named : "libespeak-ng.so.1",
							ESPEAK_FLAGS);
	if (espeak.library != NULL) {
		*(void **)&espeak.initialize = dlsym(espeak.library, "espeak_Initialize");
		*(void **)&espeak.set_voice = dlsym(espeak.library, "espeak_SetVoiceByName");
		*(void **)&espeak.phonemes = dlsym(espeak.library, "espeak_TextToPhonemesWithTerminator");
	}
	if (espeak.initialize == NULL || espeak.set_voice == NULL || espeak.phonemes == NULL) {
		espeak.phonemes = NULL;
		if (espeak.library != NULL)
			dlclose(espeak.library);
		espeak.library = NULL;
		g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_SUPPORTED,
							"This voice needs espeak-ng 1.52 or newer; install espeak-ng");
		return FALSE;
	}
	return TRUE;
}
static void
append_codepoints(GArray *codepoints, const gchar *text)
{
	for (; text != NULL && *text != '\0'; text = g_utf8_next_char(text)) {
		gint32 c = (gint32)g_utf8_get_char(text);
		g_array_append_val(codepoints, c);
	}
}

gboolean
ai_sherpa_phonemize(const gchar *data_dir, const gchar *voice, const gchar *text,
					GArray *codepoints, GArray *lengths, GError **error)
{
	g_autoptr(GMutexLocker) locker = g_mutex_locker_new(&espeak_lock);
	g_autofree gchar *parent = g_path_get_dirname(data_dir);
	const void *left = text;
	guint start = codepoints->len;
	if (!open_espeak(error))
		return FALSE;
	/* It wants the directory that espeak-ng-data is in. */
	if (g_strcmp0(parent, espeak.path) != 0) {
		g_clear_pointer(&espeak.path, g_free);
		g_clear_pointer(&espeak.voice, g_free);
		if (espeak.initialize(ESPEAK_SYNCHRONOUS, 0, parent, 0) < 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_FAILED, "espeak-ng cannot read %s",
						data_dir);
			return FALSE;
		}
		espeak.path = g_steal_pointer(&parent);
	}
	if (g_strcmp0(voice, espeak.voice) != 0) {
		g_clear_pointer(&espeak.voice, g_free);
		if (espeak.set_voice(voice) != 0) {
			g_set_error(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "espeak-ng has no voice '%s'",
						voice);
			return FALSE;
		}
		espeak.voice = g_strdup(voice);
	}
	while (left != NULL) {
		gint terminator = 0;
		const gchar *clause = espeak.phonemes(&left, 1 /* UTF-8 */, ESPEAK_IPA, &terminator);
		append_codepoints(codepoints, clause);
		switch (terminator & 0x000fffff) {
		case CLAUSE_PERIOD:
			append_codepoints(codepoints, ".");
			break;
		case CLAUSE_QUESTION:
			append_codepoints(codepoints, "?");
			break;
		case CLAUSE_EXCLAMATION:
			append_codepoints(codepoints, "!");
			break;
		case CLAUSE_COMMA:
			append_codepoints(codepoints, ", ");
			break;
		case CLAUSE_COLON:
			append_codepoints(codepoints, ": ");
			break;
		case CLAUSE_SEMICOLON:
			append_codepoints(codepoints, "; ");
			break;
		default:
			break;
		}
		if ((terminator & CLAUSE_SENTENCE) != 0 || left == NULL) {
			gint32 n = (gint32)(codepoints->len - start);
			if (n > 0)
				g_array_append_val(lengths, n);
			start = codepoints->len;
		}
	}
	return TRUE;
}
