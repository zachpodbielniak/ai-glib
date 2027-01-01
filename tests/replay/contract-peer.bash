#!/bin/bash
# ai-glib - GLib/GObject library for AI providers
# Copyright (C) 2027
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# contract-peer.bash - a CLI that does what its script says
#
# tests/provider-contract.h copies this into a temporary directory and
# points each CLI provider at it.  PEER_DIR names the directory; it holds
# `script`, one action per line:
#
#   read         read one line from stdin; fail if there is none
#   eof          read stdin to its end
#   send TEXT    write TEXT as one line
#   raw TEXT     write TEXT with no newline
#   stderr TEXT  write TEXT to stderr as one line
#   sleep SECS   pause
#   hang         start a child that outlives any test, and wait for it
#   exit CODE    stop at once
#   take         read one line from stdin and append it to `heard`
#
# Every process started writes its pid to `pids`, so a test can tell
# whether anything was left behind.

set -euo pipefail

contract_peer_main () {
    local dir="${PEER_DIR:?PEER_DIR must name the directory of the script}"
    local action=""
    local line=""

    echo "$$" >> "${dir}/pids"
    exec 3< "${dir}/script"

    while IFS= read -r action <&3
    do
        case "${action}" in
            read)
                IFS= read -r _ || exit 3
                ;;
            take)
                IFS= read -r line || exit 3
                printf '%s\n' "${line}" >> "${dir}/heard"
                ;;
            eof)
                cat > /dev/null
                ;;
            send\ *)
                printf '%s\n' "${action#send }"
                ;;
            raw\ *)
                printf '%s' "${action#raw }"
                ;;
            stderr\ *)
                printf '%s\n' "${action#stderr }" >&2
                ;;
            sleep\ *)
                sleep "${action#sleep }"
                ;;
            hang)
                sleep 300 &
                echo "$!" >> "${dir}/pids"
                wait
                ;;
            exit\ *)
                exit "${action#exit }"
                ;;
            '')
                ;;
            *)
                echo "contract peer: unknown action: ${action}" >&2
                exit 2
                ;;
        esac
    done

    exit 0
}

contract_peer_main "$@"
