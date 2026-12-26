/* SPDX-License-Identifier: AGPL-3.0-or-later */
#pragma once
#ifndef AI_GLIB_COMPILATION
#error "Private header"
#endif
#include <gio/gio.h>
#include "../../deps/sherpa-onnx-c-api/c-api.h"
G_BEGIN_DECLS
/* The sherpa-onnx whose header this is built against.  Its structures are
 * passed by address and grow between releases, so no other version will do. */
#define AI_SHERPA_VERSION "2.0.1"

#define AI_SHERPA_FUNCTIONS(X)                                                                  \
	X(SherpaOnnxGetVersionStr)                                                                  \
	X(SherpaOnnxCreateOnlineRecognizer)                                                         \
	X(SherpaOnnxDestroyOnlineRecognizer)                                                        \
	X(SherpaOnnxCreateOnlineStream)                                                             \
	X(SherpaOnnxDestroyOnlineStream)                                                            \
	X(SherpaOnnxOnlineStreamAcceptWaveform)                                                     \
	X(SherpaOnnxOnlineStreamInputFinished)                                                      \
	X(SherpaOnnxIsOnlineStreamReady)                                                            \
	X(SherpaOnnxDecodeOnlineStream)                                                             \
	X(SherpaOnnxGetOnlineStreamResult)                                                          \
	X(SherpaOnnxDestroyOnlineRecognizerResult)                                                  \
	X(SherpaOnnxCreateOfflineRecognizer)                                                        \
	X(SherpaOnnxDestroyOfflineRecognizer)                                                       \
	X(SherpaOnnxCreateOfflineStream)                                                            \
	X(SherpaOnnxDestroyOfflineStream)                                                           \
	X(SherpaOnnxAcceptWaveformOffline)                                                          \
	X(SherpaOnnxDecodeOfflineStream)                                                            \
	X(SherpaOnnxGetOfflineStreamResult)                                                         \
	X(SherpaOnnxDestroyOfflineRecognizerResult)                                                 \
	X(SherpaOnnxCreateOfflineTts)                                                               \
	X(SherpaOnnxDestroyOfflineTts)                                                              \
	X(SherpaOnnxOfflineTtsSampleRate)                                                           \
	X(SherpaOnnxOfflineTtsNumSpeakers)                                                          \
	X(SherpaOnnxOfflineTtsLang)                                                                 \
	X(SherpaOnnxDestroyOfflineTtsLang)                                                          \
	X(SherpaOnnxOfflineTtsGenerateWithConfig)                                                   \
	X(SherpaOnnxDestroyOfflineTtsGeneratedAudio)

typedef struct {
#define AI_SHERPA_MEMBER(name) __typeof__(name) *name;
	AI_SHERPA_FUNCTIONS(AI_SHERPA_MEMBER)
#undef AI_SHERPA_MEMBER
} AiSherpaApi;

/* The engine, opened on first use; NULL with @error saying what to install. */
const AiSherpaApi *
ai_sherpa_api(GError **error);
/* The file in @dir ending in @suffix with @part in its name, the quantized
 * one when there are both; NULL when there is none. */
gchar *
ai_sherpa_find(const gchar *dir, const gchar *part, const gchar *suffix);
/* Whether the last component of @dir says @word, in any case. */
gboolean
ai_sherpa_dir_says(const gchar *dir, const gchar *word);
/* A thread count for this machine when @threads is 0. */
gint
ai_sherpa_threads(guint threads);
/* espeak-ng's phonemes for @text: gint32 codepoints, and how many there are
 * in each sentence.  Any thread. */
gboolean
ai_sherpa_phonemize(const gchar *data_dir, const gchar *voice, const gchar *text,
					GArray *codepoints, GArray *lengths, GError **error);
G_END_DECLS
