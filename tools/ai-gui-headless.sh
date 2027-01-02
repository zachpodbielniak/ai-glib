#!/usr/bin/env bash
# ai-gui-headless.sh - run a command on a private, invisible display
#
# Copyright (C) 2027 Zach Podbielniak
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: ai-gui-headless.sh [--size WxH] <command> [args...]
#
# Every smoke run and screenshot of ai-gui goes through this. It must never
# reach the person's session:
#
#   - the command gets a private XDG_RUNTIME_DIR, HOME and XDG directories,
#     and loses DISPLAY, WAYLAND_DISPLAY and DBUS_SESSION_BUS_ADDRESS;
#   - the display is a headless mutter on a socket inside that runtime dir;
#   - the session bus is private and has no service directories, so no
#     portal, gvfs or dconf can start on it;
#   - $EDITOR and $VISUAL are gone: one could talk to an editor that runs;
#   - no provider key and no path of a real CLI is in its environment.
#
# $AI_GUI_SCRATCH is the directory with all of it; without one a temporary
# directory is made and removed again. Exit status: the command's; 77
# (skipped) without mutter or dbus-run-session.
#
# Ported from lattice's tools/lattice-headless.sh, same author.
#
# Examples:
#   tools/ai-gui-headless.sh build/release/bin/ai-gui --version
#   tools/ai-gui-headless.sh --size 1440x900 python3 -I tests/gui/drive.py ...

set -euo pipefail

usage () {
	echo 'ai-gui-headless.sh requires a command'
	echo 'ai-gui-headless.sh [--size WxH] <command> [args...]'
	exit 1
}

main () {
	local size="1280x800"
	local here
	local scratch
	local own_scratch=""
	local status=0
	local name
	local unset_args=()

	if [[ $# -ge 2 && "${1}" == "--size" ]]
	then
		size="${2}"
		shift 2
	fi
	[[ $# -ge 1 ]] || usage
	if ! command -v mutter >/dev/null 2>&1 || ! command -v dbus-run-session >/dev/null 2>&1
	then
		echo 'ai-gui-headless: needs mutter and dbus-run-session (Fedora: mutter dbus-daemon)' >&2
		exit 77
	fi
	here="$(CDPATH='' cd -- "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
	scratch="${AI_GUI_SCRATCH:-}"
	if [[ -z "${scratch}" ]]
	then
		scratch="$(mktemp -d)"
		own_scratch="${scratch}"
	fi
	mkdir -p "${scratch}/home/.config" "${scratch}/home/.local/share" "${scratch}/home/.local/state" \
		"${scratch}/home/.cache" "${scratch}/project"

	# a key or a path of the person's is not for a test
	# and a language server of the person's is no part of one
	while IFS='=' read -r name _
	do
		case "${name}" in
			*_API_KEY|*_BASE_URL|*_PATH|CLAUDE_*|ANTHROPIC_*|OLLAMA_*|TYPESAFE_*|LAYA_*|CODEX_*|GROK_*|JIRA_*|LINEAR_*|AI_LSP|AI_ACP_*|AI_GLIB_*|GOWL_*|TMUX*|INSIDE_EMACS)
				[[ "${name}" == "LD_LIBRARY_PATH" ]] || unset_args+=(-u "${name}")
				;;
		esac
	done < <(env)

	env "${unset_args[@]}" -u EDITOR -u VISUAL -u GIT_EDITOR -u SUDO_ASKPASS \
		-u SWAYSOCK -u NIRI_SOCKET -u I3SOCK -u NO_COLOR \
		HOME="${scratch}/home" XDG_CONFIG_HOME="${scratch}/home/.config" \
		XDG_DATA_HOME="${scratch}/home/.local/share" XDG_STATE_HOME="${scratch}/home/.local/state" \
		XDG_CACHE_HOME="${scratch}/home/.cache" \
		XDG_CURRENT_DESKTOP=GNOME XDG_SESSION_DESKTOP=gnome DESKTOP_SESSION=gnome \
		AI_LSP="${AI_GUI_LSP:-off}" AI_GUI_HEADLESS=1 AI_GUI_SCRATCH="${scratch}" AI_GLIB_NO_UPDATE_CHECK=1 \
		AI_GLIB_SOURCE_DIR="${scratch}/no-such-checkout" GIT_ALLOW_PROTOCOL=file \
		GIT_CONFIG_GLOBAL="${scratch}/home/.gitconfig" GIT_CONFIG_NOSYSTEM=1 \
		timeout --kill-after=5 "${AI_GUI_TIMEOUT:-240}" \
		"${here}/xvfb-run" --size "${size}" -- "$@" || status=$?
	if [[ -n "${own_scratch}" ]]
	then
		rm -rf -- "${own_scratch}"
	fi
	return "${status}"
}

main "$@"
