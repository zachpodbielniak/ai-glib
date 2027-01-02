#!/usr/bin/env bash
# panel-project.bash - a repository with something for every panel of ai-gui
#
# Copyright (C) 2027
# SPDX-License-Identifier: AGPL-3.0-or-later
#
# Usage: panel-project.bash <directory> <bin directory>
#
# Makes a repository on a branch with commits and uncommitted changes, a
# bare "origin" beside it, and stand-ins for gh, glab and tea that answer
# from files.  Nothing here reaches a network.

set -euo pipefail

if [[ $# -ne 2 ]]
then
	echo 'panel-project.bash <directory> <bin directory>' >&2
	exit 2
fi

project="${1}"
bin="${2}"
answers="${bin}/answers"
mkdir -p -- "${project}" "${bin}" "${answers}"
cd -- "${project}"

git init -q -b main .
git config user.name 'Ada Example'
git config user.email 'ada@example.invalid'
git config commit.gpgsign false
mkdir -p src/net src/core docs web data

cat > src/net/retry.c <<'EOF'
#include "retry.h"

/* How long to wait before the next attempt. */
static guint
delay_for(guint attempt)
{
	return 100 * attempt;
}

gboolean
retry_send(Request *request, guint limit)
{
	guint i;

	for (i = 0; i < limit; i++)
	{
		if (request_send(request))
			return TRUE;
		g_usleep(delay_for(i) * 1000);
	}
	return FALSE;
}
EOF
cat > src/net/retry.h <<'EOF'
#pragma once

#include "request.h"

gboolean retry_send(Request *request, guint limit);
EOF
cat > src/core/config.c <<'EOF'
#include "config.h"

static const gchar *const keys[] = { "timeout", "limit", NULL };

const gchar *
config_get(const gchar *name)
{
	return g_getenv(name);
}
EOF
cat > docs/guide.md <<'EOF'
# Ferry

A small program that carries messages across a bad network.

## Running it

1. Start the *relay*.
2. Point `ferry` at it.

| Option    | Means                     |
|-----------|---------------------------|
| `--limit` | attempts before giving up |
| `--relay` | where to send             |

> It never drops a message without saying so.
EOF
printf 'name,sent\nalpha,12\nbeta,9\n' > data/sent.csv
printf 'body { margin: 0; }\n' > web/style.css
cat > .ai-glib.yaml <<'EOF'
version: 1
scripts:
  setup: { run: [make, deps], run-on-worktree-create: true }
  test: { run: [bash, -c, "for i in 1 2 3; do echo \"test $i ok\"; sleep 0.1; done"] }
  serve: { run: [python3, -m, http.server, "8080"], directory: web, stop-on-settle: true }
EOF
printf 'deps:\n\t: > deps-are-here\n' > Makefile
git add -A
git commit -q -m 'Carry messages with a fixed number of attempts'
git init -q --bare "${bin}/origin.git"
git remote add origin "${bin}/origin.git"
git push -q -u origin main 2>/dev/null
git remote set-head origin main

git checkout -q -b retry-backoff
sed -i 's/return 100 \* attempt;/return MIN(100u << attempt, 30000u);/' src/net/retry.c
sed -i 's/fixed/growing/' docs/guide.md
git commit -q -am 'Wait longer after each failure'
cat > src/net/jitter.c <<'EOF'
#include "retry.h"

/* Two clients that failed together should not try again together. */
guint
jitter(guint delay)
{
	return delay / 2 + g_random_int_range(0, (gint32)(delay / 2 + 1));
}
EOF
git add -A
git commit -q -m 'Spread the attempts of clients that failed together'
git push -q -u origin retry-backoff 2>/dev/null

# The forge is a stand-in; pushes go to the bare repository beside it.
git remote set-url --push origin "${bin}/origin.git"
git remote set-url origin https://github.com/ada/ferry.git
head="$(git rev-parse HEAD)"
pull='"user":{"login":"ada"},"base":{"ref":"main"},"draft":false'
cat > "${answers}/repos_ada_ferry_pulls_state_open_per_page_100" <<EOF
[{"number":41,"title":"Wait longer after each failure","body":"The wait doubles and is *capped at 30 s*.\n\n- clients spread out\n- \`retry_send()\` keeps its contract\n\nCloses #17","state":"open",
  "html_url":"https://github.com/ada/ferry/pull/41","head":{"ref":"retry-backoff","sha":"${head}"},${pull}},
 {"number":39,"title":"Read the relay from the configuration","body":"","state":"open","html_url":"https://github.com/ada/ferry/pull/39",
  "head":{"ref":"relay-config","sha":"1111111111111111111111111111111111111111"},"user":{"login":"grace"},"base":{"ref":"main"},"draft":true}]
EOF
git diff main...retry-backoff > "${answers}/repos_ada_ferry_pulls_41.diff"
cat > "${answers}/repos_ada_ferry_pulls_41" <<EOF
{"number":41,"title":"Wait longer after each failure","body":"The wait doubles.","state":"open",
 "html_url":"https://github.com/ada/ferry/pull/41","head":{"ref":"retry-backoff","sha":"${head}"},${pull}}
EOF
cat > "${answers}/repos_ada_ferry_commits_${head}_check_runs_per_page_100" <<'EOF'
{"check_runs":[{"name":"build (gcc)","status":"completed","conclusion":"success","html_url":"https://github.com/ada/ferry/runs/1"},
 {"name":"tests with a sanitizer","status":"completed","conclusion":"failure","html_url":"https://github.com/ada/ferry/runs/2"},
 {"name":"docs","status":"in_progress","html_url":"https://github.com/ada/ferry/runs/3"}]}
EOF
cat > "${answers}/repos_ada_ferry_issues_41_comments_per_page_100" <<'EOF'
[{"body":"Could the cap be a **setting**?","user":{"login":"grace"},"created_at":"2026-12-30T10:00:00Z"}]
EOF
cat > "${answers}/repos_ada_ferry_pulls_41_comments_per_page_100" <<'EOF'
[{"body":"This overflows for a large attempt.","path":"src/net/retry.c","line":7,"user":{"login":"grace"},"created_at":"2026-12-30T10:02:00Z"}]
EOF
one='{"number":17,"title":"Clients retry in step after an outage","body":"All of them come back **at once**.","state":"open","html_url":"https://github.com/ada/ferry/issues/17","user":{"login":"grace"},"labels":[{"name":"bug"},{"name":"network"}],"assignee":{"login":"ada"}}'
printf '%s\n' "${one}" > "${answers}/repos_ada_ferry_issues_17"
cat > "${answers}/repos_ada_ferry_issues_state_open_per_page_100" <<EOF
[${one},
 {"number":12,"title":"Document the relay option","body":null,"state":"open","html_url":"https://github.com/ada/ferry/issues/12","user":{"login":"linus"},"labels":[]}]
EOF
cat > "${answers}/repos_ada_ferry_issues_17_comments_per_page_100" <<'EOF'
[{"body":"Seen again on Tuesday, with 400 clients.","user":{"login":"linus"},"created_at":"2026-12-29T08:00:00Z"}]
EOF

# What is not committed: staged, changed, new, deleted.
sed -i 's/g_usleep(delay_for(i) \* 1000);/g_usleep(jitter(delay_for(i)) * 1000);/' src/net/retry.c
sed -i 's/"limit", NULL/"limit", "relay", NULL/' src/core/config.c
git add src/core/config.c
cat > src/net/relay.c <<'EOF'
#include "relay.h"

/* Where messages go when nothing was configured. */
const gchar *
relay_default(void)
{
	return "localhost:7700";
}
EOF
git rm -q --cached data/sent.csv
rm data/sent.csv
ln -s /etc/hostname outside-link
printf 'PNG is not text\0\1\2' > data/blob.bin
base64 -d > web/logo.png <<'EOF'
iVBORw0KGgoAAAANSUhEUgAAAAgAAAAICAIAAABLbSncAAAAEklEQVR4nGNgaPiPFY1KDC0JAKtpf4G0hs5bAAAAAElFTkSuQmCC
EOF

cat > "${bin}/gh" <<'EOF'
#!/usr/bin/env bash
# Writes down what it was asked and answers from a file named after it.
here="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
printf '%s\n' "$*" >> "${here}/calls"
last="${*: -1}"
case " $* " in
	*' --input - '*) cat >> "${here}/calls"; echo >> "${here}/calls" ;;
esac
[[ -n "${GH_STALL:-}" ]] && sleep "${GH_STALL}"
name="${last//[^A-Za-z0-9]/_}"
# A diff is asked for at the same address, with another type.
[[ " $* " == *diff* && -e "${here}/answers/${name}.diff" ]] && name="${name}.diff"
if [[ -e "${here}/answers/${name}" ]]
then
	cat -- "${here}/answers/${name}"
elif [[ "${last}" == *commits* || "${last}" == *comments* || "${last}" == *reviews* || "${last}" == *'?'* ]]
then
	echo '[]'
else
	echo '{}'
fi
EOF
chmod +x "${bin}/gh"
cp -- "${bin}/gh" "${bin}/glab"
cp -- "${bin}/gh" "${bin}/tea"
