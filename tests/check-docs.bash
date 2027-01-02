#!/usr/bin/env bash
# check-docs.bash - what the documents say about the tree is so
#
# Copyright (C) 2027
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Five checks, each of which reads the tree and not a list kept by hand:
#
#   links      every [[file:...]] leads to a file, and to a heading in it
#   names      every ai_function(), AI_CONSTANT and AiType named exists
#   commands   every `ai ...` line uses options its --help knows
#   variables  every environment variable the code reads is in the tables of
#              docs/configuration.org, docs/voice.org or AGENTS.md
#   headers    every header that is not private is in <ai-glib.h>
#
# It asks nothing of the network, a provider or the user's own files: HOME and
# the XDG directories point at an empty directory while --help is run.

set -u -o pipefail

usage () {
	cat <<'USAGE'
Usage: check-docs.bash [--self-test] [BINDIR]

Checks the links, names, commands and variables in docs/, README.org and
AGENTS.md against the sources and the built programs in BINDIR (default:
build/release/bin). A program that was not built is not asked.

Options:
  --self-test   prove that each check still catches a mistake
  -h, --help    show this help
  --license     show the license

Examples:
  tests/check-docs.bash
  tests/check-docs.bash build/debug/bin
USAGE
}

self_test=0
bindir='build/release/bin'

while [[ $# -gt 0 ]]
do
	case "${1}" in
		-h|--help) usage; exit 0 ;;
		--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
		--self-test) self_test=1 ;;
		-*) usage >&2; exit 2 ;;
		*) bindir="${1}" ;;
	esac
	shift
done

CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." || exit 2

work="$(mktemp -d)" || exit 2
trap 'rm -rf -- "${work}"' EXIT
mkdir -p -- "${work}/home"

# The documents. The specifications are notes of one day and are only asked
# for their links; the changelog names what is gone on purpose.
documents () {
	find docs README.org -name '*.org' -not -path 'docs/specs/*' | sort
}

# FILE:LINE of each link, then the path from the root and the heading.
check_links () {
	local where path heading title

	# shellcheck disable=SC2016
	awk '
		{
			line = $0
			while (match(line, /\[\[(file:|\.\.?\/)[^]]+\]/))
			{
				target = substr(line, RSTART + 2, RLENGTH - 3)
				sub(/^file:/, "", target)
				line = substr(line, RSTART + RLENGTH)
				heading = ""
				at = index(target, "::")
				if (at > 0)
				{
					heading = substr(target, at + 2)
					target = substr(target, 1, at - 1)
				}
				dir = FILENAME
				if (!sub(/\/[^\/]*$/, "", dir))
					dir = "."
				print FILENAME ":" FNR "\t" dir "/" target "\t" heading
			}
			line = $0
			while (match(line, /\[\[\*[^]]+\]/))
			{
				print FILENAME ":" FNR "\t" FILENAME "\t" substr(line, RSTART + 2, RLENGTH - 3)
				line = substr(line, RSTART + RLENGTH)
			}
		}
	' "$@" | while IFS=$'\t' read -r where path heading
	do
		if [[ ! -e "${path}" ]]
		then
			echo "${where}: no such file: ${path}"
			continue
		fi
		[[ "${heading}" == \** ]] || continue
		title="${heading#\*}"
		title="${title# }"
		# Case, tags and a state word are org's business, not the link's.
		awk -v title="${title}" '
			/^\*+ / {
				text = $0
				sub(/^\*+ +/, "", text)
				sub(/ +:[a-z:]+: *$/, "", text)
				if (tolower(text) == tolower(title)) { found = 1; exit }
			}
			END { exit !found }
		' "${path}" || echo "${where}: no heading \"${title}\" in ${path}"
	done
}

# Every identifier a document may use: what is defined, and not merely talked
# about in a comment.
known_names () {
	# A function's name starts its line here, in a header or a source file.
	grep -rhoE '^ai_[a-z0-9_]+ ?\(' src bin gui tui | tr -d ' ('
	grep -rhoE '^(static inline |static )?[A-Za-z_]+ \**ai_[a-z0-9_]+ ?\(' src bin gui tui |
		grep -oE 'ai_[a-z0-9_]+'
	grep -rhoE 'G_DE(CLARE|FINE)[A-Z_]* ?\([^)]*' src |
		grep -oE '\b(ai|Ai)_?[A-Za-z0-9_]+' |
		awk '/^ai_/ { print $0 "_get_type" } /^Ai/ { print }'
	# AI_THING, AI_IS_THING, AI_THING_CLASS, AI_THING_GET_CLASS and _GET_IFACE.
	find src -name '*.h' -print0 | xargs -0 cat | tr '\n\t' '  ' |
		grep -oE 'G_DECLARE_[A-Z_]+ ?\( *Ai[A-Za-z0-9]+ *, *ai_[a-z0-9_]+ *, *AI *, *[A-Z0-9_]+' |
		sed -E 's/.*[, ]([A-Z0-9_]+)$/\1/' |
		awk '{ print "AI_" $0; print "AI_IS_" $0; print "AI_" $0 "_CLASS"
		       print "AI_" $0 "_GET_CLASS"; print "AI_" $0 "_GET_IFACE" }'
	# Switches of the tests.
	grep -rhoE 'getenv ?\("AI_[A-Z0-9_]+"|\bAI_[A-Z0-9_]+(:-|=)' --exclude=check-docs.bash tests build-aux Makefile | grep -oE 'AI_[A-Z0-9_]+'
	# Properties and signals, as the code spells them: a whole literal.
	grep -rhoE '"[a-z][a-z0-9-]+"' src | tr -d '"' | sed 's/^/:/'
	# Constants and types: a word of the code with the comments taken out.
	# shellcheck disable=SC2016
	find src bin gui tui -name '*.[ch]' -print0 | xargs -0 awk '
		{
			line = $0
			if (FNR == 1)
				inside = 0
			while (1)
			{
				if (inside)
				{
					at = index(line, "*/")
					if (at == 0) { line = ""; break }
					line = substr(line, at + 2)
					inside = 0
				}
				at = index(line, "/*")
				if (at == 0) { emit(line); break }
				emit(substr(line, 1, at - 1))
				line = substr(line, at + 2)
				inside = 1
			}
		}
		function emit(text) {
			while (match(text, /(AI_[A-Z0-9_]+|Ai[A-Z][A-Za-z0-9]+)/))
			{
				word = substr(text, RSTART, RLENGTH)
				if (!(word in seen)) { seen[word] = 1; print word }
				text = substr(text, RSTART + RLENGTH)
			}
		}
	'
}

# Names that stand for "one like this", or are an application's own, have a
# line each in tests/check-docs.allow.
check_names () {
	[[ -s "${work}/names" ]] || known_names | sort -u > "${work}/names"

	awk -v known="${work}/names" -v allow='tests/check-docs.allow' '
		BEGIN {
			while ((getline word < known) > 0) have[word] = 1
			while ((getline word < allow) > 0) have[word] = 1
		}
		{
			line = $0
			while (match(line, /(^|[^A-Za-z0-9_<])(ai_[a-z0-9_]+ ?\(|AI_[A-Z0-9_]+|Ai[A-Z][A-Za-z0-9]+)/))
			{
				word = substr(line, RSTART, RLENGTH)
				rest = substr(line, RSTART + RLENGTH)
				line = rest
				sub(/^[^A-Za-z0-9_]/, "", word)
				is_call = sub(/ ?\($/, "", word)
				# A prefix: AI_THING_*, ai_thing_<name>().
				if (word ~ /_$/ || rest ~ /^[*<{]/)
					continue
				if (!(word in have))
				{
					print FILENAME ":" FNR ": not in the sources: " word (is_call ? "()" : "")
					continue
				}
				# AiType:property and AiType::signal.
				if (word ~ /^Ai/ && match(rest, /^::?[a-z][a-z0-9-]+/))
				{
					member = substr(rest, 1, RLENGTH)
					sub(/^:+/, ":", member)
					if (!(member in have))
						print FILENAME ":" FNR ": no such property or signal: " word member
				}
			}
		}
	' "$@"
}

# The help of a program, or of one of its subcommands, made once.
help_of () {
	local program="${1}"
	local sub="${2}"
	local file="${work}/help-${program}-${sub}"

	if [[ ! -e "${file}" ]]
	then
		# shellcheck disable=SC2086
		env -i PATH="${PATH}" HOME="${work}/home" XDG_CONFIG_HOME="${work}/home" \
			XDG_STATE_HOME="${work}/home" XDG_DATA_HOME="${work}/home" \
			AI_GLIB_NO_UPDATE_CHECK=1 \
			timeout 20 "${bindir}/${program}" ${sub:+"${sub}"} --help > "${file}" 2>&1 < /dev/null
	fi
	echo "${file}"
}

check_commands () {
	local where program sub verb options option help

	# FILE:LINE, program, subcommand, its verb, and the options of each
	# command. Commands are looked for in =code=, ~code~ and blocks only:
	# prose says "ai" in many ways.
	awk '
		function take(text,    parts, n, i, words, count, j, k, program, sub_, verb, options) {
			gsub(/"[^"]*"/, "Q", text)
			gsub(/\047[^\047]*\047/, "Q", text)
			n = split(text, parts, /[|;&(]+|\$\(/)
			for (i = 1; i <= n; i++)
			{
				count = split(parts[i], words, /[ \t]+/)
				j = 1
				while (j <= count && (words[j] == "" || words[j] == "$" || words[j] == "env" ||
				                      words[j] == "exec" || words[j] ~ /^[A-Z_]+=/))
					j++
				program = words[j]
				sub(/^.*\//, "", program)
				if (program !~ /^(ai|ai-tui|ai-gui|ai-call|ai-voiceprint-server)$/ || j == count)
					continue
				sub_ = verb = "-"
				if (program == "ai" && words[j + 1] ~ /^(decide|project|thread|schedule|checkpoint|worktree|usage|benchmark|trace|loop|goal)$/)
				{
					sub_ = words[++j]
					if (words[j + 1] ~ /^[a-z][a-z-]*$/)
						verb = words[j + 1]
				}
				options = ""
				for (k = j + 1; k <= count; k++)
				{
					if (words[k] == "--" || words[k] ~ /^#/)
						break
					if (words[k] ~ /^--[a-z]/)
					{
						sub(/[^a-z0-9-].*$/, "", words[k])
						options = options " " words[k]
					}
				}
				print FILENAME ":" FNR "\t" program "\t" sub_ "\t" verb "\t" options
			}
		}
		FNR == 1 { block = 0; held = "" }
		tolower($0) ~ /^[ \t]*#\+begin_(src +(sh|bash|shell)|example)/ { block = 1; next }
		tolower($0) ~ /^[ \t]*#\+end_/ { block = 0; held = ""; next }
		block {
			line = held $0
			if (sub(/\\$/, " ", line)) { held = line; next }
			held = ""
			take(line)
			next
		}
		{
			line = $0
			while (match(line, /[=~]ai[a-z-]* [^=~]*(=[^=~ ][^=~]*)*[=~]/))
			{
				take(substr(line, RSTART + 1, RLENGTH - 2))
				line = substr(line, RSTART + RLENGTH)
			}
		}
	' "$@" > "${work}/commands"

	while IFS=$'\t' read -r where program sub verb options
	do
		[[ -x "${bindir}/${program}" ]] || continue
		[[ "${sub}" != '-' ]] || sub=''
		help="$(help_of "${program}" "${sub}")"
		for option in ${options}
		do
			grep -qE -- "(^|[^a-z0-9-])${option}([^a-z0-9-]|$)" "${help}" ||
				echo "${where}: ${program}${sub:+ ${sub}} has no ${option}"
		done
		# What can follow these is a name or a file, not a verb.
		case "${sub}" in
			thread|schedule|checkpoint|worktree|usage|trace|loop|goal)
				[[ "${verb}" == '-' ]] ||
					grep -qE "(^|[^a-z-])${verb}([^a-z-]|$)" "${help}" ||
					echo "${where}: ${program} ${sub} has no ${verb}"
				;;
		esac
	done < "${work}/commands"
}

# What is read: a literal in a call that reads the environment, and every
# AI_GLIB_ name, *_ENV define and setting of an issue tracker.
variables_read () {
	grep -rhoE '(getenv|lookup_env[a-z_]*|dup_env) ?\([^;"]*"[A-Z][A-Z0-9_]{2,}"' src bin gui tui |
		grep -oE '[A-Z][A-Z0-9_]{2,}"' | tr -d '"'
	grep -rhoE '(ai_issue_setting ?\([^"]*|define [A-Z_]+_ENV +|")"?(AI_GLIB_)?[A-Z][A-Z0-9_]+"' src bin gui tui |
		grep -E '^(ai_issue|define|"AI_GLIB_)' | grep -oE '[A-Z][A-Z0-9_]+"' | tr -d '"'
}

check_variables () {
	local name

	variables_read | sort -u | while read -r name
	do
		grep -qE "[=\`]${name}[=\`]" "$@" ||
			echo "${1}: nothing about the environment variable ${name}"
	done
}

check_headers () {
	local umbrella="${1}"
	local header

	find src -mindepth 2 -name '*.h' -not -name '*-private.h' -not -name '*-internal.h' | sort |
		while read -r header
		do
			# One that only the library itself may include is private.
			grep -qE 'AI_GLIB_INSIDE' "${header}" || continue
			grep -qF "\"${header#src/}\"" "${umbrella}" ||
				echo "${header}: public and not in ${umbrella}"
		done
}

run_checks () {
	local -a pages=() linked=()

	mapfile -t pages < <(documents)
	mapfile -t linked < <(find docs -name '*.org' -path 'docs/specs/*' | sort)
	check_links "${pages[@]}" "${linked[@]}"
	check_names "${pages[@]}" AGENTS.md
	check_commands "${pages[@]}"
	check_variables docs/configuration.org docs/voice.org AGENTS.md
	check_headers src/ai-glib.h
}

# One mistake of each kind, in a page of its own, has to be found.
prove () {
	local page="${work}/page.org"
	local failed=0
	local said

	cat > "${page}" <<'PAGE'
* A heading
[[file:page.org::*A heading][fine]] [[file:page.org::*Another][no heading]]
[[file:nowhere.org][no file]]
=ai_client_new_nothing()= =AI_NO_SUCH_THING= =AiNoSuchType= =AiClient=
#+begin_src sh
ai thread list --no-such-option
#+end_src
PAGE
	said="$(check_links "${page}")"
	[[ "${said}" == *'no heading "Another"'* && "${said}" == *'nowhere.org'* &&
		"${said}" != *'"A heading"'* ]] || { echo 'self-test: links'; failed=1; }
	said="$(check_names "${page}")"
	[[ "${said}" == *'ai_client_new_nothing()'* && "${said}" == *'AI_NO_SUCH_THING'* &&
		"${said}" == *'AiNoSuchType'* && "${said}" != *'AiClient'* ]] ||
		{ echo 'self-test: names'; failed=1; }
	if [[ -x "${bindir}/ai" ]]
	then
		said="$(check_commands "${page}")"
		[[ "${said}" == *'ai thread has no --no-such-option'* ]] ||
			{ echo 'self-test: commands'; failed=1; }
	fi
	[[ -n "$(check_variables "${page}")" ]] || { echo 'self-test: variables'; failed=1; }
	[[ -n "$(check_headers "${page}")" ]] || { echo 'self-test: headers'; failed=1; }
	return "${failed}"
}

if [[ ${self_test} -eq 1 ]]
then
	prove || exit 1
	echo 'check-docs: self-test OK'
	exit 0
fi

run_checks > "${work}/found"
if [[ -s "${work}/found" ]]
then
	sort -u -- "${work}/found" | sed 's/^/check-docs: /'
	exit 1
fi
echo 'check-docs: OK'
