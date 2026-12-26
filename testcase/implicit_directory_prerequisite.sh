#!/bin/sh

# Resolve a generic %/ rule when the directory is an order-only input.
# A file that creates its own directory must not trigger that rule.
set -eu

mk=$(realpath "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/Makefile" <<'EOF'
all: out/result docs/site/index.html

docs/site/index.html:
	@mkdir -p docs/site
	@printf built > $@

%/:
	@test "$@" = out/
	@mkdir -p $(@:%/=%)
	@touch requested

out/result: input | out/
	@printf built > $@

input:
	@touch $@
EOF

(cd "$tmp" && "$mk" -f Makefile all >/dev/null)
[ "$(cat "$tmp/out/result")" = built ]
[ "$(cat "$tmp/docs/site/index.html")" = built ]
[ -f "$tmp/requested" ]

rm -rf "$tmp/out" "$tmp/docs" "$tmp/requested"
(cd "$tmp" && "$mk" --emit-ninja=. -f Makefile >/dev/null 2>&1)
(cd "$tmp" && ./ninja.sh -j2 all >/dev/null)
[ "$(cat "$tmp/out/result")" = built ]
[ "$(cat "$tmp/docs/site/index.html")" = built ]
[ -f "$tmp/requested" ]
