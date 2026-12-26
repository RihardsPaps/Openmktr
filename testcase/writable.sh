#!/bin/sh
# FORK MODIFICATION NOTICE (2026)
# Use the unified Openmktr command and option names.
# Changed by the Openmktr fork, maintained by Rihards Paps and
# Haralds Paps. Adapted regression fixtures for fork behavior and GNU-free testing.
# Upstream material retains its Apache-2.0 terms. Fork modifications are
# covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
# at the repository root. Original notices below remain applicable.

#
# Copyright 2018 Google Inc. All rights reserved
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http:#www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

set -u

mk="$@"

cat <<EOF > Makefile
test: out/foo.o
test2:
out/foo.o: foo.c foo.h test2
	@echo "END"
foo.c:
	@exit 0
foo.h: foo.c

.PHONY: test test2
EOF

# TODO: test implicit outputs

if echo "${mk}" | grep -Eqv '(ckati|omktr)'; then
  # Make doesn't support these warnings, so write the expected output.
  echo 'Makefile:6: warning: writing to readonly directory: "foo.c"'
  echo 'Makefile:7: warning: writing to readonly directory: "foo.h"'
  echo 'END'
else
  ${mk} --writable=out/ 2>&1
fi

if echo "${mk}" | grep -Eqv '(ckati|omktr)'; then
  # Make doesn't support these warnings, so write the expected output.
  echo 'Makefile:6: *** writing to readonly directory: "foo.c"'
else
  ${mk} --writable=out/ --werror-writable 2>&1
fi
