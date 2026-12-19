#!/bin/sh

# Openmktr fork (2026) — verify GNU Make 4.4.1 virtual old timestamps.
# The named dependency cannot trigger its dependent until the next normal run.
set -u

mk=$(realpath "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/Makefile" <<'EOF'
all: out

out: dep
	@printf out >> log; : > out

dep:
	@printf dep >> log; : > dep
EOF

(cd "$tmp" && "$mk" -f Makefile all >/dev/null)
[ "$(cat "$tmp/log")" = depout ] || exit 1

# Both spellings temporarily hide the newer timestamp.
sleep 1
printf changed >"$tmp/dep"
: >"$tmp/log"
(cd "$tmp" && "$mk" -o dep -f Makefile all >/dev/null)
[ ! -s "$tmp/log" ] || {
  echo "-o propagated the ignored timestamp" >&2
  exit 1
}

: >"$tmp/log"
(cd "$tmp" && "$mk" --old-file=dep -f Makefile all >/dev/null)
[ ! -s "$tmp/log" ] || {
  echo "--old-file did not suppress the named target's dependency rebuild" >&2
  exit 1
}

(cd "$tmp" && "$mk" -f Makefile all >/dev/null)
[ "$(cat "$tmp/log")" = out ] || exit 1
