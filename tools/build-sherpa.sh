#!/usr/bin/env bash
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# build-sherpa.sh - build the sherpa-onnx that AiSherpaRecognizer and
# AiSherpaSynthesizer open at run time.
#
# The version is the one deps/sherpa-onnx-c-api/c-api.h came from, checked by
# commit.  onnxruntime is the system's: sherpa-onnx would otherwise download
# a second one.

set -euo pipefail

readonly VERSION='2.0.1'
readonly COMMIT='af2d8d81dbfa61c4cea4c568da78f3982edca005'
readonly REPOSITORY='https://github.com/k2-fsa/sherpa-onnx.git'
readonly LIBRARY='libsherpa-onnx-c-api.so'

usage () {
	cat <<USAGE
Usage: build-sherpa.sh [OPTIONS]

Build sherpa-onnx ${VERSION} and install ${LIBRARY}, for speech in this
process with no service (docs/voice.org, "Local speech").

Options:
  -d, --dest DIR     where to install it (default: ~/.local/lib/ai-glib)
  -b, --build DIR    where to build it (default: ~/.cache/ai-glib/sherpa-onnx)
  -j, --jobs N       jobs at once (default: all but two processors)
  -h, --help         show this help
      --license      show the license

Environment:
  SHERPA_ONNXRUNTIME_INCLUDE_DIR, SHERPA_ONNXRUNTIME_LIB_DIR
                     where onnxruntime is, instead of asking pkg-config

Fedora packages: git cmake gcc-c++ onnxruntime-devel

Examples:
  tools/build-sherpa.sh
  tools/build-sherpa.sh --dest /usr/local/lib/ai-glib --jobs 4
USAGE
}

fail () {
	echo "build-sherpa.sh: ${1}" >&2
	exit 1
}

need () {
	command -v "${1}" >/dev/null 2>&1 || fail "${1} is not installed (Fedora: ${2})"
}

# The source at the pinned commit, and nothing else.
fetch () {
	local source="${1}"
	if [[ ! -d "${source}/.git" ]]
	then
		git clone --quiet --depth 1 --branch "v${VERSION}" -- "${REPOSITORY}" "${source}"
	fi
	[[ "$(git -C "${source}" rev-parse HEAD)" == "${COMMIT}" ]] \
		|| fail "${source} is not sherpa-onnx ${VERSION} (${COMMIT}); move it away and run this again"
}

main () {
	local dest="${HOME}/.local/lib/ai-glib"
	local build="${XDG_CACHE_HOME:-${HOME}/.cache}/ai-glib/sherpa-onnx"
	local jobs
	jobs="$(nproc)"
	jobs=$(( jobs > 3 ? jobs - 2 : 1 ))

	while [[ $# -gt 0 ]]
	do
		case "${1}" in
			-h|--help)
				usage
				exit 0
				;;
			--license)
				echo 'AGPL-3.0-or-later. sherpa-onnx itself is Apache-2.0.'
				exit 0
				;;
			-d|--dest|-b|--build|-j|--jobs)
				[[ $# -ge 2 ]] || fail "${1} needs a value"
				case "${1}" in
					-d|--dest) dest="${2}" ;;
					-b|--build) build="${2}" ;;
					*) jobs="${2}" ;;
				esac
				shift 2
				;;
			*)
				fail "unknown option ${1} (see --help)"
				;;
		esac
	done
	[[ "${jobs}" =~ ^[1-9][0-9]*$ ]] || fail "--jobs takes a number, not ${jobs}"

	need git git
	need cmake cmake
	need g++ gcc-c++
	if [[ -z "${SHERPA_ONNXRUNTIME_INCLUDE_DIR:-}" || -z "${SHERPA_ONNXRUNTIME_LIB_DIR:-}" ]]
	then
		need pkg-config pkgconf-pkg-config
		pkg-config --exists libonnxruntime \
			|| fail 'onnxruntime has no development files here (Fedora: onnxruntime-devel)'
		SHERPA_ONNXRUNTIME_INCLUDE_DIR="$(pkg-config --variable=includedir libonnxruntime)"
		SHERPA_ONNXRUNTIME_LIB_DIR="$(pkg-config --variable=libdir libonnxruntime)"
	fi
	export SHERPA_ONNXRUNTIME_INCLUDE_DIR SHERPA_ONNXRUNTIME_LIB_DIR

	mkdir -p -- "${build}" "${dest}"
	fetch "${build}/source"
	cmake -S "${build}/source" -B "${build}/build" \
		-DCMAKE_BUILD_TYPE=Release \
		-DBUILD_SHARED_LIBS=ON \
		-DSHERPA_ONNX_USE_PRE_INSTALLED_ONNXRUNTIME_IF_AVAILABLE=ON \
		-DSHERPA_ONNX_ENABLE_PORTAUDIO=OFF \
		-DSHERPA_ONNX_ENABLE_WEBSOCKET=OFF \
		-DSHERPA_ONNX_ENABLE_BINARY=OFF \
		-DSHERPA_ONNX_ENABLE_PYTHON=OFF \
		-DSHERPA_ONNX_ENABLE_TESTS=OFF \
		-DSHERPA_ONNX_ENABLE_JNI=OFF \
		-DSHERPA_ONNX_ENABLE_GPU=OFF \
		-DSHERPA_ONNX_BUILD_C_API_EXAMPLES=OFF \
		-DSHERPA_ONNX_ENABLE_TTS=ON \
		-DSHERPA_ONNX_ENABLE_SPEAKER_DIARIZATION=OFF \
		-DSHERPA_ONNX_LINK_LIBSTDCPP_STATICALLY=OFF
	cmake --build "${build}/build" --parallel "${jobs}" --target sherpa-onnx-c-api
	[[ -f "${build}/build/lib/${LIBRARY}" ]] || fail "the build made no ${LIBRARY}"

	# Beside it and renamed over it: a program may have the old one open.
	install -m 755 -- "${build}/build/lib/${LIBRARY}" "${dest}/.${LIBRARY}.new"
	mv -f -- "${dest}/.${LIBRARY}.new" "${dest}/${LIBRARY}"
	echo "installed ${dest}/${LIBRARY}"
}

main "$@"
