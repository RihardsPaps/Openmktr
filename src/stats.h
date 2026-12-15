// FORK MODIFICATION NOTICE (2026)
// Skip disabled statistics and keep active counters in the session map.
// Own invocation state and publish coherent generations with typed freshness.
// Bind opt-in route diagnostics to the completed converter invocation.
// Refactor runtime service ownership and diagnostic timing for Openmktr.
// Fork changes are covered by MPL-2.0; see docs/LICENSING.md and NOTICE.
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

#ifndef STATS_H_
#define STATS_H_

#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

struct StatsDetails {
  int cnt_ = 0;
  double elapsed_ = 0;
};

class Stats {
 public:
  explicit Stats(const char* name);

  void DumpTop() const;
  std::string Json() const;
  std::string String() const;

 private:
  friend class ScopedStatsRecorder;

  const char* name_;
  double elapsed_;
  int cnt_;
  mutable std::mutex mu_;
  std::unordered_map<std::string, StatsDetails> detailed_;
  std::unordered_set<std::string> interesting_;
};

class ScopedStatsRecorder {
 public:
  explicit ScopedStatsRecorder(const char* name, const char* msg = nullptr);
  void MarkInteresting(const std::string& msg);
  ~ScopedStatsRecorder();

 private:
  Stats* st_;
  const char* msg_;
  double start_time_;
};

struct ConverterRouteStats {
  const char* role = "external";
  long parent = 0;
  uint64_t request = 0;
  bool ordinary_controller = false;
};

Stats* SessionStats(const char* name);
void ReportAllStats(const ConverterRouteStats* route = nullptr);
void RecordPhaseTime(const char* name, double seconds);
void RecordStatCounter(const char* name, size_t count = 1);
void RecordStatMaximum(const char* name, size_t value);

#define COLLECT_STATS(name) ScopedStatsRecorder ssr(name)
#define COLLECT_STATS_WITH_SLOW_REPORT(name, msg) \
  ScopedStatsRecorder ssr(name, msg)

#endif  // STATS_H_
