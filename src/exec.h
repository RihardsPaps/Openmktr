// FORK MODIFICATION NOTICE (2026)
// Report failures and pending work for individual include roots.
// Report compiler checks to graph reuse.
// Share shell quoting, identifier checks and recursive command recognition.
// Allow silent no-op checks while remaking included makefiles.
// Certify successful computed include-remake recipes for subsequent Ninja use.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed build execution, evaluation, or portability for this fork.
// Upstream material retains its Apache-2.0 terms. Fork modifications are
// covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
// at the repository root. Original notices below remain applicable.

// Copyright 2015 Google Inc. All rights reserved
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef EXEC_H_
#define EXEC_H_

#include <string_view>
#include <vector>

#include "dep.h"
class Evaluator;

// True when a shell recipe invokes this Kati executable recursively.  Both
// the direct executor and the Ninja emitter use the same boundary test so
// recursive scheduling and recursive environment handling cannot drift apart.
bool IsRecursiveKatiCommand(std::string_view command);

void AnnounceNoWork(std::string_view target);

struct ExecResult {
  bool needs_build;
  bool failed;
  // Whether a requested root itself ran a recipe. Dependency recipes alone
  // must not trigger an included-makefile restart.
  bool roots_built;
  bool tracked_compiler;
  std::vector<Symbol> failed_roots;
  std::vector<NamedDepNode> pending_roots;
};

ExecResult Exec(const std::vector<NamedDepNode>& roots,
                Evaluator* ev,
                bool parallel = true,
                bool runtime_bootstrap = false,
                bool remaking_includes = false);

#endif  // EXEC_H_
