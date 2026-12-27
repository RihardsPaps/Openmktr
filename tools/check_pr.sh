#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Run in a disposable Chimera source image.
set -eu
if [ -n "${CLANG_FORMAT_FILES:-}" ]; then
    sh clang-format-check
fi

# Reuse the production graph without optimizing and linking it repeatedly
# under ThinLTO. The full gate builds the unmodified release configuration.
sed -e 's/-O2/-O0/g' -e 's/-flto=thin//g' build.ninja > build.pr.ninja
ninja -f build.pr.ninja -j4 omktr tests
for test in session ready_queue timeutil find ninja strutil load_limit \
            capsule_sequence capsule_graph capsule_atom_pages capsule_atom_store \
            generation_page_provenance capsule_arena_snapshot; do
    "out/${test}_test"
done
python tests/version_generator.py
python tests/correctness.py
python tests/semantics_compat.py
python tests/build_reliability.py
python tests/incremental_builds.py
python tests/gnu_workflows.py
python tests/release_packaging.py
python tests/make_compat_regressions.py
python tests/regression.py
sh testcase/dump/run.sh
