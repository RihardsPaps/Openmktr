// FORK MODIFICATION NOTICE (2026)
// Feed opt-in build timelines from existing monotonic phase instrumentation.
// Print opt-in wall-clock phase timings with the selected job budget.
// Avoid reading the phase clock when statistics are disabled.
// Separate monotonic duration measurements from filesystem wall time.
// Fork changes are covered by MPL-2.0; see docs/LICENSING.md.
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

// +build ignore

#include "timeutil.h"

#include <sys/time.h>
#include <time.h>

#include "flags.h"
#include "log.h"
#include "stats.h"
#include "timeline.h"

double GetWallTime() {
#if defined(__linux__)
  struct timespec ts;
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0)
    PERROR("clock_gettime(CLOCK_REALTIME)");
  return ts.tv_sec + ts.tv_nsec * 0.001 * 0.001 * 0.001;
#else
  struct timeval tv;
  if (gettimeofday(&tv, NULL) < 0)
    PERROR("gettimeofday");
  return tv.tv_sec + tv.tv_usec * 0.001 * 0.001;
#endif
}

double GetMonotonicTime() {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
    PERROR("clock_gettime(CLOCK_MONOTONIC)");
  return ts.tv_sec + ts.tv_nsec * 1e-9;
}

ScopedTimeReporter::ScopedTimeReporter(const char* name)
    : name_(g_flags.enable_stat_logs || g_flags.stats_json || g_flags.profile ||
                    g_flags.timeline
                ? name
                : nullptr),
      start_(name_ ? GetMonotonicTime() : 0) {}

ScopedTimeReporter::~ScopedTimeReporter() {
  if (!name_)
    return;
  double elapsed = GetMonotonicTime() - start_;
  LOG_STAT("%s: %f", name_, elapsed);
  if (g_flags.profile)
    fprintf(stderr, "omktr profile [%s, jobs=%d] %s: %.3f ms\n",
            g_flags.pinned_recipe_dispatch ? "managed Ninja"
            : g_flags.generate_ninja       ? "Ninja"
                                           : "Direct",
            g_flags.num_jobs, name_, elapsed * 1000);
  if (g_flags.timeline)
    g_flags.timeline->Phase(name_, start_, elapsed);
  RecordPhaseTime(name_, elapsed);
}
