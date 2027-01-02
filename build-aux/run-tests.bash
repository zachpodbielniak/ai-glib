#!/usr/bin/env bash
# run-tests.bash - run the built test binaries side by side
#
# Copyright (C) 2027
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# `make test` runs every binary one after another.  This runs the same
# binaries with a bounded number of jobs, longest first (from the times of
# the previous run), and reports every failure instead of stopping at the
# first.  A binary that took long last time is split by test path; every
# listed test still runs, and the runner checks that it did.  It builds nothing and skips nothing: a binary that is missing is
# a failure.
#
# One suite at a time per user: a lock makes a second one wait, so several
# worktrees cannot overload the machine (or each other's timeouts).  A run of
# a few binaries does not wait for somebody's whole suite.

set -u -o pipefail

usage () {
	cat <<'USAGE'
Usage: run-tests.bash [-j JOBS] [-t SECONDS] BINARY...

Options:
  -j JOBS      how many run at once (default: $TEST_JOBS, or 8)
  -t SECONDS   kill a binary after this long (default: 600)
  -h, --help   show this help
  --license    show the license

Examples:
  make test-parallel
  TEST_JOBS=12 make test-parallel
  build-aux/run-tests.bash -j 4 build/release/tests/test-config
USAGE
}

jobs="${TEST_JOBS:-8}"
limit=600

while [[ $# -gt 0 ]]
do
	case "${1}" in
		-j) jobs="${2}"; shift 2 ;;
		-t) limit="${2}"; shift 2 ;;
		-h|--help) usage; exit 0 ;;
		--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
		--) shift; break ;;
		-*) usage >&2; exit 2 ;;
		*) break ;;
	esac
done

if [[ $# -eq 0 ]]
then
	usage >&2
	exit 2
fi

logs="$(dirname -- "${1}")/logs"
mkdir -p -- "${logs}"
rm -f -- "${logs}"/*.status

# A unit of work is "BINARY SHARD SHARDS".  A shard runs every SHARDSth test
# the binary lists, each in the binary's own order; 0 1 is the whole binary.
# shellcheck disable=SC2317,SC2329 # called through xargs
run_one () {
	local binary shard shards
	read -r binary shard shards <<< "${1}"
	local name="${binary##*/}"
	local out="${logs}/${name}.${shard}"
	local start="${EPOCHREALTIME/./}"
	local code=0
	local -a paths=() args=()
	local path

	if [[ ${shards} -gt 1 ]]
	then
		mapfile -t paths < <("${binary}" -l 2>/dev/null < /dev/null | sed -n 's|^# /|/|p')
		local i
		for (( i = shard; i < ${#paths[@]}; i += shards ))
		do
			args+=(-p "${paths[i]}")
		done
	fi

	env -u CLAUDE_CONFIG_DIR -u G_MESSAGES_DEBUG \
		timeout -k 10 "${limit}" "${binary}" "${args[@]}" > "${out}.log" 2>&1 < /dev/null || code=$?

	# Every test a shard was given has to have reported.
	for path in "${paths[@]:+${args[@]}}"
	do
		[[ "${path}" == -p ]] && continue
		grep -qE "^(not )?ok [0-9]+ ${path}( |\$)" "${out}.log" || { echo "did not run: ${path}" >> "${out}.log"; code=97; }
	done
	echo "${code} $(( ${EPOCHREALTIME/./} - start ))" > "${out}.status"
	[[ ${code} -eq 0 ]] || echo "FAIL ${name} (exit ${code}): ${out}.log"
	return 0
}
export -f run_one
export logs limit

exec 9> "${XDG_RUNTIME_DIR:-/tmp}/ai-glib-tests-${UID}.lock"
if [[ $# -gt 12 ]]
then
	flock 9
fi

# Longest first, by the last run's times; unknown ones go first.
declare -A took=()
if [[ -r "${logs}/times" ]]
then
	while read -r name us
	do
		took["${name}"]="${us}"
	done < "${logs}/times"
fi

# A binary that took longer than this is split, into at most eight shards.
slice=15000000
declare -A split=()
begin="${EPOCHSECONDS}"
for binary in "$@"
do
	us="${took["${binary##*/}"]:-0}"
	n=$(( us / slice + 1 ))
	(( n > 8 )) && n=8
	# A test that is not a GTest program, or has one test, stays whole.
	if (( n > 1 ))
	then
		tests="$("${binary}" -l 2>/dev/null < /dev/null | grep -c '^# /')" || tests=0
		(( tests < n )) && n="$(( tests > 1 ? tests : 1 ))"
	fi
	split["${binary}"]="${n}"
done

# shellcheck disable=SC2016 # the inner bash expands it
for binary in "$@"
do
	us="${took["${binary##*/}"]:-999999999999}"
	n="${split["${binary}"]}"
	for (( i = 0; i < n; i++ ))
	do
		printf '%s\t%s %s %s\n' "$(( us / n ))" "${binary}" "${i}" "${n}"
	done
done | sort -rn | cut -f2- | tr '\n' '\0' |
	xargs -0 -n1 -P "${jobs}" bash -c 'exec 9>&-; run_one "$1"' _

failed=0
: > "${logs}/times"
for binary in "$@"
do
	name="${binary##*/}"
	total=0 bad=0
	for (( i = 0; i < split["${binary}"]; i++ ))
	do
		code=missing us=0
		[[ -r "${logs}/${name}.${i}.status" ]] && read -r code us < "${logs}/${name}.${i}.status"
		total=$(( total + us ))
		[[ "${code}" == 0 ]] || bad=1
	done
	echo "${name} ${total}" >> "${logs}/times"
	failed=$(( failed + bad ))
done

echo "$(( $# - failed ))/$# test binaries passed in $(( EPOCHSECONDS - begin ))s"
[[ ${failed} -eq 0 ]]
