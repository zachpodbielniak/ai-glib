#!/usr/bin/env bash
# check-install.bash - what `make install` adds, `make uninstall` takes away
#
# Copyright (C) 2027
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Installs into a temporary directory of its own, beside files that are not
# ai-glib's, and uninstalls again.  Exactly the files that were not ours have
# to be left.  Nothing outside that directory is installed to or deleted.

set -u -o pipefail

case "${1-}" in
	-h|--help)
		cat <<'USAGE'
Usage: check-install.bash

Installs to a temporary directory, uninstalls, and checks what is left.
Run it from the top of a built tree.

Options:
  -h, --help   show this help
  --license    show the license

Examples:
  make check-install
  tests/check-install.bash
USAGE
		exit 0 ;;
	--license) echo 'AGPL-3.0-or-later'; exit 0 ;;
esac

fail () {
	echo "check-install: ${1}" >&2
	exit 1
}

[[ -f config.mk && -d src ]] || fail 'run it from the top of the tree'

stage="$(mktemp -d "${TMPDIR:-/tmp}/ai-glib-install-XXXXXXXX")" || fail 'no temporary directory'
pc='ai-glib-1.0.pc'

# The .pc in the tree is made for the last PREFIX; give back the one there was.
# shellcheck disable=SC2317,SC2329 # the trap calls it
clean_up () {
	if [[ -f "${stage}/saved.pc" ]]
	then
		cp -p -- "${stage}/saved.pc" "${pc}"
	else
		rm -f -- "${pc}"
	fi
	rm -rf -- "${stage:?}"
}
trap clean_up EXIT
[[ -f "${pc}" ]] && cp -p -- "${pc}" "${stage}/saved.pc"

root="${stage}/root"
foreign=(
	usr/bin/ai-something-else
	usr/lib/libai-glib-other.so
	usr/share/ai-glib/config.yaml
	usr/share/ai-glib/themes/mine.yaml
	usr/share/applications/other.desktop
)
for path in "${foreign[@]}"
do
	mkdir -p -- "${root}/$(dirname -- "${path}")"
	echo 'not ours' > "${root}/${path}"
done

run () {
	env -u MAKEFLAGS -u MAKELEVEL -u MFLAGS make --no-print-directory "${1}" DESTDIR="${root}" \
		PREFIX=/usr LIBDIR=/usr/lib INCLUDEDIR=/usr/include ${GIR:+GIR="${GIR}"} > "${stage}/${1}.log" 2>&1 ||
		{ tail -n 20 -- "${stage}/${1}.log" >&2; fail "make ${1} failed"; }
}

listing () {
	(cd -- "${root}" && find . ! -type d | sed 's|^\./||' | LC_ALL=C sort)
}

run install
for path in usr/bin/ai usr/lib/libai-glib-1.0.so usr/lib/libai-glib-1.0.a \
	usr/include/ai-glib-1.0/ai-glib.h usr/lib/pkgconfig/ai-glib-1.0.pc \
	usr/share/ai-glib/prices.yaml usr/share/ai-glib/models.yaml
do
	[[ -e "${root}/${path}" ]] || fail "install left out ${path}"
done
installed="$(listing | wc -l)"

run uninstall
left="$(listing)"
wanted="$(printf '%s\n' "${foreign[@]}" | LC_ALL=C sort)"
if [[ "${left}" != "${wanted}" ]]
then
	diff <(echo "${wanted}") <(echo "${left}") >&2
	fail 'uninstall left something of ours (>), or took what was not (<)'
fi
for path in "${foreign[@]}"
do
	[[ "$(< "${root}/${path}")" == 'not ours' ]] || fail "${path} was changed"
done

# With nothing foreign in them, our own directories go too.
rm -f -- "${root}/usr/share/ai-glib/config.yaml" "${root}/usr/share/ai-glib/themes/mine.yaml"
run uninstall
[[ ! -e "${root}/usr/share/ai-glib" ]] || fail 'an empty share/ai-glib was left behind'

echo "check-install: OK ($(( installed - ${#foreign[@]} )) files installed and removed, ${#foreign[@]} others untouched)"
