// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#ifndef JOBSERVER_H_
#define JOBSERVER_H_

#include <string>
#include "scoped_fd.h"

// Keep a locally created FIFO or pipe alive for the entire build.
// An inherited jobserver remains the responsibility of its creator.
class JobserverOwner {
 public:
  JobserverOwner() = default;
  JobserverOwner(const JobserverOwner&) = delete;
  JobserverOwner& operator=(const JobserverOwner&) = delete;
  ~JobserverOwner();
  bool Start();
  // Direct builds can finish without launching a single process.
  void Defer();
  bool owned() const { return pipe_[0] >= 0 || !fifo_.empty(); }

 private:
  int fifo_fd_ = -1;
  int pipe_[2] = {-1, -1};
  std::string fifo_;
  bool deferred_ = false;
};

// Check that the inherited jobserver can be opened as a read/write FIFO.
bool IsKatiJobserverAvailable();
void ConfigureDirectJobserver();

// Coordinate timestamp-based writes by sibling submakes. Closing the
// descriptor releases the lock, independently of the FIFO token leases.
ScopedFd LockSiblingOutput(const std::string& output, int level);

// Acquire and release one slot from the optional inherited Kati jobserver.
// -1 means no slot; -2 is the inherited slot reserved by a parent recipe.
// Recursive boundaries can take the inherited slot without borrowing a token.
int AcquireKatiJobToken(bool borrow = true);
void ReleaseKatiJobToken(int fd);

// Hold one per-launcher load slot until close(fd). No FIFO token is held while
// waiting; fcntl locks release the slot automatically if the helper dies.
// Returns -1 when admission is disabled or interrupted.
int AcquireNinjaLoadSlot();

// Serialize deferred expansion and opaque recursive boundaries. Release the
// lease before executing an expanded nonrecursive command so compilers remain
// parallel even when their variable selectors required a full runtime context.
class RecipeAdmission {
 public:
  explicit RecipeAdmission(bool acquire = true, bool adopt = false);
  ~RecipeAdmission();
  void Release();
  void Export();
  bool held() const { return fd_ >= 0; }
  RecipeAdmission(const RecipeAdmission&) = delete;
  RecipeAdmission& operator=(const RecipeAdmission&) = delete;

 private:
  int fd_ = -1;
};

// The reservation belongs to the process. Overlapping leases release a
// shared token first, keeping the inherited slot for the final active job.
class JobLease {
 public:
  explicit JobLease(bool acquire = true);
  ~JobLease();
  JobLease(const JobLease&) = delete;
  JobLease& operator=(const JobLease&) = delete;
  bool reserved() const { return token_ != -1; }

 private:
  int token_;
};

// Admission for every shell, including evaluation-time functions. Acquired
// before shared tokens, released after child cleanup; no evaluator lock is
// needed to return a slot.
class ProcessLease {
 public:
  ProcessLease();
  ~ProcessLease();
  explicit operator bool() const { return acquired_; }
  ProcessLease(const ProcessLease&) = delete;
  ProcessLease& operator=(const ProcessLease&) = delete;

 private:
  bool acquired_ = false;
};

#endif  // JOBSERVER_H_
