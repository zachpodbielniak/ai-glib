#!/bin/bash
# ai-glib - GLib/GObject library for AI providers
# Copyright (C) 2026  Zach Podbielniak
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU Affero General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU Affero General Public License for more details.
#
# You should have received a copy of the GNU Affero General Public License
# along with this program.  If not, see <https://www.gnu.org/licenses/>.
#
# fake-claude.bash - a scripted stand-in for `claude` and its control protocol
#
# tests/test-interactions.c copies this file into a temporary directory as
# `claude` and points AiClaudeCodeClient at it.  Like the codex fake it
# speaks nothing by itself: it plays the script the test wrote.
#
# FAKE_CLAUDE_DIR names the directory.  It holds:
#
#   script        one action per line, played in order:
#                   read         read one line from stdin, append it to
#                                requests.log (fails if stdin is closed)
#                   echo         write the last line read back with
#                                "isReplay":true, as claude does with
#                                --replay-user-messages
#                   send JSON    write JSON to stdout as one line
#                   sleep SECS   pause
#                   eof          wait for EOF on stdin, then write `eof`
#                   exit CODE    stop at once with CODE
#   argv.log      written: the arguments it was started with, a line a start
#   requests.log  written: every line read
#   eof           written by `eof`: proof the client closed stdin

set -euo pipefail

fake_claude_main () {
    local dir="${FAKE_CLAUDE_DIR:?FAKE_CLAUDE_DIR must name the fixture directory}"
    local action=""
    local line=""

    printf '%s\n' "$*" >> "${dir}/argv.log"
    exec 3< "${dir}/script"

    while IFS= read -r action <&3
    do
        case "${action}" in
            read)
                if ! IFS= read -r line
                then
                    echo "fake claude: stdin closed while a request was expected" >&2
                    exit 3
                fi
                printf '%s\n' "${line}" >> "${dir}/requests.log"
                ;;
            echo)
                printf '%s\n' "${line%\}},\"isReplay\":true}"
                ;;
            send\ *)
                printf '%s\n' "${action#send }"
                ;;
            sleep\ *)
                sleep "${action#sleep }"
                ;;
            eof)
                cat > /dev/null
                echo eof > "${dir}/eof"
                ;;
            exit\ *)
                exit "${action#exit }"
                ;;
            '')
                ;;
            *)
                echo "fake claude: unknown action: ${action}" >&2
                exit 2
                ;;
        esac
    done

    exit 0
}

fake_claude_main "$@"
