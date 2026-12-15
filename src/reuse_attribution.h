// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef REUSE_ATTRIBUTION_H_
#define REUSE_ATTRIBUTION_H_
#include "flags.h"
#include "stats.h"
#include "timeutil.h"
// Diagnostic only. Nested categories suspend the parent, so these times are
// exclusive within this instrumentation domain, including recursive traversal.
class ReuseAttribution {
 public:
  explicit ReuseAttribution(const char* name) : name_(name) {
    if (!g_flags.stats_json)
      return;
    previous_ = active_;
    const double now = GetMonotonicTime();
    if (previous_)
      previous_->elapsed_ += now - previous_->start_;
    start_ = now;
    active_ = this;
    enabled_ = true;
  }
  ~ReuseAttribution() {
    if (!enabled_)
      return;
    const double now = GetMonotonicTime();
    elapsed_ += now - start_;
    RecordPhaseTime(name_, elapsed_);
    active_ = previous_;
    if (previous_)
      previous_->start_ = GetMonotonicTime();
  }

 private:
  inline static thread_local ReuseAttribution* active_ = nullptr;
  ReuseAttribution* previous_ = nullptr;
  const char* name_;
  double start_ = 0, elapsed_ = 0;
  bool enabled_ = false;
};
#endif
