// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef OMKTR_TIMELINE_H_
#define OMKTR_TIMELINE_H_

#include <memory>
#include <string>
#include <vector>

// An invocation-local observer. Scheduling and freshness never read trace data.
class BuildTimeline {
 public:
  BuildTimeline(const char* file, const char* mode);
  ~BuildTimeline();
  void Phase(const char* name, double start, double duration);
  void Dispatch(const std::string& name, double ready, double dispatched);
  void Recipe(const std::string& name,
              double queued,
              double admitted,
              double finished,
              bool recursive,
              int status);
  void Complete(const std::string& name,
                const char* decision,
                std::vector<std::string> dependencies);
  // Managed Ninja holds the workspace lock throughout these observations.
  void CheckGeneration(const std::string& pointer);
  void StartNinja(const std::string& log);
  void EndNinja(const std::string& graph);
  void Save();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

#endif  // OMKTR_TIMELINE_H_
