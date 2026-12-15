#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Train on synthetic rules and internal tests. Keep the ordinary build intact.
set -eu
test -f tools/gen_profile_build.py
test -f build.ninja
if [ -e out/profile ]; then
    echo 'Use a fresh source directory without an existing out/profile' >&2
    exit 1
fi
if [ -z "${JOBS:-}" ]; then
    JOBS=$(python3 -c 'import os; print(len(os.sched_getaffinity(0)))')
fi
case "$JOBS" in
    0*|*[!0-9]*) echo 'JOBS must be a positive integer' >&2; exit 1 ;;
esac

mkdir -p out/profile/raw
unset LLVM_PROFILE_FILE
python3 tools/gen_profile_build.py instrumented --profile-dir "$PWD/out/profile/raw" \
    >out/profile/train-receipt.json
ninja -j"$JOBS" -f out/profile/instrumented/build.ninja out/profile/instrumented/omktr

# Exercise includes, variable expansion, implicit rules and a wide ready queue
# without invoking a compiler for the generated targets.
mkdir out/profile/train
python3 - <<'PY'
from pathlib import Path

root = Path("out/profile/train")
for group in range(16):
    (root / f"group{group}.mk").write_text("".join(
        f"group{group}-{i}.o: item{i}.c header{i % 15}.h\n"
        f"item{i}.c header{i % 15}.h:\n" for i in range(200)))
sources = " ".join(f"item{i}.c" for i in range(40))
libs = " ".join(f"lib{i}" for i in range(400))
(root / "Makefile").write_text(f"""define library
LIB_$(1)_FILES := $(addprefix $(1)/,$(SOURCES))
LIB_$(1)_OBJ = $$(LIB_$(1)_FILES:.c=.o)
$(1): $$(LIB_$(1)_OBJ)
$(1)/%.o: %.c
\t@:
endef
SOURCES := {sources}
LIBS := {libs}
.PHONY: all $(LIBS)
all: $(LIBS)
include $(wildcard *.mk)
$(foreach L,$(LIBS),$(eval $(call library,$(L))))
""")
PY

train="$PWD/out/profile/instrumented/omktr"
"$train" -C out/profile/train -j"$JOBS" all
OMKTR_BINARY="$train" python3 tests/correctness.py -k eval
OMKTR_BINARY="$train" python3 tests/correctness.py -k recursive
llvm-profdata merge out/profile/raw -o out/profile/trained.profdata
python3 tools/gen_profile_build.py use --profile-data "$PWD/out/profile/trained.profdata" \
    >out/profile/use-receipt.json
ninja -j"$JOBS" -f out/profile/use/build.ninja out/profile/use/omktr
OMKTR_BINARY="$PWD/out/profile/use/omktr" python3 tests/correctness.py
