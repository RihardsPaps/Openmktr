#!/bin/sh
# FORK MODIFICATION NOTICE (2026)
# Test serial fallback with an unavailable jobserver and atomic overlap detection.
# Upstream material retains its Apache-2.0 terms. Fork modifications are
# covered by Mozilla Public License 2.0. See docs/LICENSING.md and NOTICE.
set -eu

kati=$(realpath "$1")
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat >"$tmp/Makefile" <<'EOF'
.PHONY: all one two child-one child-two

all: one two

one:
	@$(MAKE) child-one

two:
	@$(MAKE) child-two

child-one child-two:
	@mkdir active
	@sleep 0.05
	@rmdir active
	@touch $@
EOF

# A working FIFO permits parallel siblings. Exercise the documented fallback
# while keeping both recursive commands ready to run under -j2.
(cd "$tmp" && KATI_JOBSERVER_FIFO="$tmp/missing-fifo" "$kati" -j2 -f Makefile all >/dev/null)
test -f "$tmp/child-one" && test -f "$tmp/child-two"
