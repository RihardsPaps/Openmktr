// FORK MODIFICATION NOTICE (2026)
// Expose shell assignment evaluation separately from shell function evaluation.
// Transfer validated command output into the replay queue.
// Classify incremental evaluation once in the built-in function table.
// Share immediate shell expansion, captured environments and ordered replay.
// Preserve captured Make environments and ordered validation effects.
// Own invocation state and publish coherent generations with typed freshness.
// Invalidate native filesystem query epochs after ordered effects.
// Changed by the Openmktr fork, maintained by Rihards Paps and Haralds Paps.
// Upstream material retains its Apache-2.0 terms. Fork modifications use
// Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE.
//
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

#ifndef FUNC_H_
#define FUNC_H_

#include <memory>
#include <string>
#include <vector>

#include "expr.h"
#include "loc.h"
#include "session.h"

struct FuncInfo {
  const char* name;
  void (*func)(const std::vector<Value*>& args, Evaluator* ev, std::string* s);
  int arity;
  int min_arity;
  // Tracked functions are pure or record their own native observations.
  enum class Replay { Barrier, Tracked, FullOnly, Candidate };
  Replay replay = Replay::Barrier;
  // For all parameters.
  bool trim_space = false;
  // Only for the first parameter.
  bool trim_right_space_1st = false;
};

const FuncInfo* GetFuncInfo(std::string_view name);

struct FindCommand;

enum struct CommandOp {
  SHELL,
  FIND,
  READ,
  READ_MISSING,
  WRITE,
  APPEND,
  GLOB,
  REALPATH,
  EVAL_BARRIER,
};

struct CommandResult : public SessionAllocated<CommandResult> {
  CommandOp op;
  std::string shell;
  std::string shellflag;
  std::string cmd;
  std::vector<std::string> environment;
  std::vector<std::string> unset_environment;
  std::string environment_observations;
  std::unique_ptr<FindCommand> find;
  std::string result;
  int status = 0;
  Loc loc;
};

const std::vector<CommandResult*>& GetShellCommandResults();
void EvalShellAssignment(Value* rhs, Evaluator* ev, std::string* result);
void ResetValidatedShellResults();
bool HasValidatedEvaluationPrefix();
void RememberValidatedShellResult(const std::string& shell,
                                  const std::string& shellflag,
                                  const std::string& command,
                                  const std::vector<std::string>& environment,
                                  const std::vector<std::string>& unsets,
                                  std::string result,
                                  int status,
                                  std::string native_packet = {});
void RememberValidatedFileEffect(CommandOp op,
                                 const std::string& filename,
                                 const std::string& text);
void RememberValidatedQuery(CommandOp op,
                            const std::string& input,
                            const std::string& result);
bool ReuseValidatedQuery(CommandOp op,
                         const std::string& input,
                         std::string* result);
void InvalidateEvaluationFilesystemQueries();
void RecordNativeGlob(Evaluator* evaluator,
                      const std::string& pattern,
                      const std::vector<std::string>& matches);
void RecordNativeRealpath(Evaluator* evaluator,
                          const std::string& path,
                          const std::string& result);
void ReplayNativeFileRead(Evaluator* evaluator,
                          const std::string& filename,
                          bool missing);
bool ReplayNativeFind(Evaluator* evaluator,
                      const std::string& shell,
                      const std::string& shellflag,
                      const std::string& command,
                      const std::string& packet);

#endif  // FUNC_H_
