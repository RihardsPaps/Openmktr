// FORK MODIFICATION NOTICE (2026)
// Share staging inputs and literal progress messages with tool analysis.
// Check the effective tool search path before omitting staging exports.
// Keep the dependency rule target separate from the compiler output.
// Capture missing user-header dependencies during literal compilation.
// Share literal driver recognition with opt-in Direct command tracking.
// Expose literal compiler argument analysis for developer tools.
// Use ordered node views for aggregate emission validation.
// Retire the unreachable tagged-root path and keep aggregate and live roots.
// Drop the unused provisional mixed-demand interface.
// Validate fragments and sources from the request-owned sidecar storage.
// Check retained aggregate edge spelling and ordered source names.
// Check snapshot emissions against their ordered typed sources.
// Bind retained emission checks to their strict generation owner.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed build execution, evaluation, or portability for this fork.
// Keep depfile inference options shared by production and unit-test callers.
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

#ifndef NINJA_H_
#define NINJA_H_

#include <time.h>

#include <memory>
#include <memory_resource>
#include <string>
#include <string_view>
#include <vector>

#include "dep.h"

class Evaluator;
struct Command;
struct EmissionRecord;
namespace capsule_arena {
class NodeView;
}
namespace graph_capsule {
struct ArenaGeneration;
}
namespace resolved_graph {
class ContextTable;
}

// Pure, request-local check; it neither publishes nor reserves an owner.
bool RetainedAggregatePlanCurrent(const AggregateResolvedRoot& root,
                                  Evaluator* ev);

bool RetainedAggregateEmissionCurrent(
    const std::pmr::vector<std::shared_ptr<const EmissionRecord>>& fragments,
    std::string_view target,
    const std::pmr::vector<capsule_arena::NodeView>& sources,
    const graph_capsule::ArenaGeneration& generation,
    Evaluator* evaluator);
bool AggregateEmissionHeaderMatches(
    const EmissionRecord& fragment,
    std::string_view target,
    const std::pmr::vector<capsule_arena::NodeView>& sources,
    std::string_view snapshot_token);

void GenerateNinja(const std::vector<NamedDepNode>& nodes,
                   Evaluator* ev,
                   const std::string& orig_args,
                   double start_time);

void GenerateNinja(const std::vector<ResolvedRoot>& nodes,
                   Evaluator* ev,
                   const std::string& orig_args,
                   double start_time);

std::string GetNinjaFilename();
std::string GetNinjaShellScriptFilename();
std::string GetEnvScriptFilename();
std::string GetNinjaStampFilename();

// Return the literal argv only when a single compile action is identifiable.
struct CompileAction {
  std::vector<std::string> arguments;
  std::string source;
  std::string output;
  std::string depfile;
  std::string dep_target;
  const std::string& DependencyTarget() const {
    return dep_target.empty() ? output : dep_target;
  }
  bool Produces(std::string_view target) const;
  bool driver = false;
  bool staging_independent = false;
  bool infer_dependencies = false;
  static std::string DependencyFlags(const std::string& file);
};
bool ParseCompileAction(const std::string& command, CompileAction* action);
// Include the recipe environment when deciding staging independence.
bool ParseCompileAction(const Command& command, CompileAction* action);
// Preserve a current generated input if restaging rewrites identical bytes.
bool RestatGeneratedInput(std::string_view output);

// Return the literal command following a recognized build progress message.
std::string_view StripBuildProgress(std::string_view text,
                                    const std::string& output);
bool UsesSystemTool(const Command& command, std::string_view tool);

bool GetDepfileFromCommand(std::string_view cmd,
                           std::string* out,
                           bool relaxed_flags = false);

#endif  // NINJA_H_
