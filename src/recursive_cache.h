// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#ifndef RECURSIVE_CACHE_H_
#define RECURSIVE_CACHE_H_

#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "dep.h"

class Evaluator;
class ScopedFileObservations;
struct Command;

bool EnsureStateDirectory();
int ManageCache(bool clear);
// The executor supplies commands only after proving that expansion has
// no observable effects. A successful recipe commits the observed output
// and the dependencies its compiler(s) actually produced.
class CompilerRecord {
 public:
  ~CompilerRecord();
  static constexpr const char* kSearchPaths[] = {"PATH",
                                                 "CPATH",
                                                 "C_INCLUDE_PATH",
                                                 "CPLUS_INCLUDE_PATH",
                                                 "OBJC_INCLUDE_PATH",
                                                 "SDKROOT",
                                                 "LIBRARY_PATH",
                                                 "COMPILER_PATH"};
  static std::string SearchPathIdentity();
  static void AppendNinjaCommand(const std::vector<Command>& commands,
                                 std::string_view depfile,
                                 bool track_output,
                                 std::string* recipe);
  static bool NinjaOutputChanged(const std::string& owner,
                                 const std::string& recipe);
  static void SaveNinjaCompile(const std::string& owner,
                               const std::string& recipe);
  const char* Check(std::string_view target,
                    const std::vector<Command>& commands,
                    const struct stat* output,
                    bool infer);
  bool tracked() const { return tracked_; }
  void Prepare(std::vector<Command>* commands);
  void FinishCommand(size_t index);
  void Save(std::string_view target) const;

 private:
  bool Inputs(const std::vector<std::string>& discovered,
              std::string* digest,
              std::string* prior_digest = nullptr) const;
  bool tracked_ = false;
  struct Depfile {
    std::string path;
    std::string target;
    size_t index;
    std::vector<std::string> captured;
  };
  std::vector<Depfile> explicit_deps_;
  size_t capture_ = std::string::npos;
  std::string temporary_;
  std::string command_record_;
};

// The same no-op check covers top-level graphs and recursive invocations.
// Dirty or unsupported graphs return to the ordinary evaluator and executor.
class RecursiveCache {
 public:
  explicit RecursiveCache(const std::string& arguments);
  ~RecursiveCache();
  bool Reuse();
  void ObserveResolution(const ScopedFileObservations& observations);
  void Save(const std::vector<NamedDepNode>& roots, Evaluator* ev);
  RecursiveCache(const RecursiveCache&) = delete;
  RecursiveCache& operator=(const RecursiveCache&) = delete;

 private:
  bool Lock();
  int lock_ = -1;
  std::string key_;
  std::unordered_set<std::string> missing_candidates_;
  // Views remain owned by certificate_ through Save. They certify eligibility
  // only: returning a no-op still requires every input/graph identity to match.
  std::string certificate_;
  std::unordered_map<std::string, std::string_view> eligible_sources_;
};

#endif
