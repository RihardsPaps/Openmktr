// FORK MODIFICATION NOTICE (2026)
// Identify the recursion level when an inherited pipe is unavailable.
// Keep FIFO credentials a single word in recursive Make flags.
// Take ready tokens directly and poll only while the jobserver is empty.
// Join validated GNU pipe and FIFO budgets and return borrowed token bytes.
// Start a direct build's shared FIFO only when its first process needs it.
// Let surviving child jobs use the inherited slot as siblings finish.
// Own the recursive jobserver across both direct and Ninja launches.
// Coordinate sibling writers of the same output across process boundaries.
// Admit deferred expansion separately from parallel nonrecursive execution.
// Resolve each thread's owned connection once per acquisition, without macros.
// Own invocation state and publish coherent generations with typed freshness.
// Extract shared FIFO reservations and load admission into a runtime service.
// Scope recipe reservations and close per-thread transport descriptors.
// Changed by the Openmktr fork, maintained by Rihards Paps and Haralds Paps.
// Upstream material retains Apache-2.0 terms. Fork changes are covered by
// MPL-2.0; see docs/LICENSING.md and NOTICE. Original notices follow.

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

#include "jobserver.h"
#include <condition_variable>
#include <unordered_map>
#include <vector>
#include "session.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/eventfd.h>
#endif
#include <algorithm>
#include <atomic>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <functional>
#include <limits>
#include <mutex>

#include "fileutil.h"
#include "flags.h"
#include "load_limit.h"
#include "log.h"
#include "process.h"
#include "stats.h"
#include "strutil.h"

namespace {

struct JobserverConnection {
  JobserverConnection() = default;
  JobserverConnection(const JobserverConnection&) = delete;
  JobserverConnection& operator=(const JobserverConnection&) = delete;
  int fd = -1;
  ~JobserverConnection() {
    if (fd >= 0)
      close(fd);
  }
};
constexpr int kReservedKatiJobToken = -2;
struct JobserverState {
  // Connections are indexed only while read_mu is held and remain alive
  // until all workers have joined and the session is destroyed.
  std::unordered_map<std::string, JobserverConnection> connections;
  std::mutex read_mu;
  // A reader can sleep while another recipe finishes. Never take read_mu
  // to return a slot. The last active job keeps the inherited reservation.
  std::mutex slots_mu;
  bool reserved = false;
  std::vector<std::pair<int, char>> borrowed;
#if defined(__linux__)
  std::atomic<int> wakeup_fd{-1};
  bool initialized = false;
  ~JobserverState() {
    if (wakeup_fd >= 0)
      close(wakeup_fd);
  }
#endif
};

struct ProcessAdmission {
  std::mutex mutex;
  std::condition_variable available;
  int active = 0;
  bool load_warning = false;
  JobserverOwner* pending = nullptr;

  // Called under mutex. The first process establishes the environment before
  // its admission callback can start any ready-queue workers.
  void StartJobserver() {
    if (!pending)
      return;
    JobserverOwner* owner = pending;
    pending = nullptr;
    if (!owner->Start())
      LOG("cannot create direct jobserver; serializing recursive recipes");
  }
};

// Called with state.read_mu held. The descriptor carries wakeups,
// never job tokens, and must not survive a recipe exec.
int ReservedKatiWakeupFd(JobserverState& state) {
#if defined(__linux__)
  if (!state.initialized) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0 && fd <= STDERR_FILENO) {
      const int replacement = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      close(fd);
      fd = replacement;
    }
    state.wakeup_fd.store(fd, std::memory_order_release);
    state.initialized = true;
  }
  return state.wakeup_fd.load(std::memory_order_relaxed);
#else
  (void)state;
  return -1;
#endif
}

void WakeReservedKatiWaiters() {
#if defined(__linux__)
  const int fd = SessionService<JobserverState>().wakeup_fd.load(
      std::memory_order_acquire);
  const uint64_t notification = 1;
  if (fd >= 0 &&
      HANDLE_EINTR(write(fd, &notification, sizeof(notification))) < 0 &&
      errno != EAGAIN) {
    LOG("failed to notify reservation waiters");
  }
#endif
}

int OpenKatiJobserver() {
  const char* fifo = getenv("KATI_JOBSERVER_FIFO");
  if (fifo == nullptr || *fifo == '\0')
    return -1;

  // Check the opened object, not just its path. Keep this private descriptor
  // nonblocking so another process winning a token cannot strand our reader.
  int fd = open(fifo, O_RDWR | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return -1;
  struct stat st;
  if (fstat(fd, &st) < 0 || !S_ISFIFO(st.st_mode)) {
    close(fd);
    return -1;
  }
  return fd;
}

bool HasInheritedSlot() {
  const char* reserved = getenv("KATI_JOBSERVER_RESERVED");
  return reserved && !strcmp(reserved, "1");
}

bool TryReserveSlot(JobserverState& state) {
  std::lock_guard<std::mutex> lock(state.slots_mu);
  if (state.reserved)
    return false;
  state.reserved = true;
  return true;
}

void ReturnToken(int fd, char token = 'x') {
  if (HANDLE_EINTR(write(fd, &token, 1)) != 1)
    LOG("failed to return jobserver token");
}

}  // namespace

// GNU Make grants one implicit slot to a recursive command. Reopen a
// validated Linux pipe through procfs so O_NONBLOCK never changes the
// parent's file description. Retain its original descriptors for submakes.
void ConfigureDirectJobserver() {
  auto& flags = g_flags;
  auto& auth = flags.jobserver_auth;
  if (auth.empty())
    return;
  const char* prior = getenv("KATI_JOBSERVER_FIFO");
  if (flags.num_jobs_specified) {
    auth.clear();
    return;
  }
  std::string path = flags.ninja_jobserver_fifo;
  if (path.empty()) {
    int rd = -1, wr = -1;
    const char* end = auth.data() + auth.size();
    const auto left = std::from_chars(auth.data(), end, rd);
    if (left.ec == std::errc{} && left.ptr < end && *left.ptr == ',') {
      const auto right = std::from_chars(left.ptr + 1, end, wr);
      struct stat a, b;
      if (right.ec == std::errc{} && right.ptr == end && rd >= 3 && wr >= 3 &&
          fstat(rd, &a) == 0 && fstat(wr, &b) == 0 && S_ISFIFO(a.st_mode) &&
          a.st_dev == b.st_dev && a.st_ino == b.st_ino &&
          (fcntl(rd, F_GETFL) & O_ACCMODE) == O_RDONLY &&
          (fcntl(wr, F_GETFL) & O_ACCMODE) == O_WRONLY) {
        path = "/proc/self/fd/" + std::to_string(rd);
        flags.jobserver_read = rd;
        flags.jobserver_write = wr;
      }
    }
  }
  if (prior && *prior && path != prior && !HasPrefix(prior, "/proc/self/fd/")) {
    // A Ninja child may already have a private recursive reservation.
    auth.clear();
    flags.jobserver_read = flags.jobserver_write = -1;
    return;
  }
  struct stat st;
  if (path.empty() || stat(path.c_str(), &st) || !S_ISFIFO(st.st_mode) ||
      setenv("KATI_JOBSERVER_FIFO", path.c_str(), 1) ||
      !IsKatiJobserverAvailable()) {
    const auto level =
        flags.make_level ? "[" + std::to_string(flags.make_level) + "]" : "";
    WARN(
        "omktr%s: warning: jobserver unavailable: using -j1.  Add '+' to "
        "parent make rule.",
        level.c_str());
    flags.num_jobs = 1;
    flags.jobserver_read = flags.jobserver_write = -1;
    auth.clear();
    unsetenv("KATI_JOBSERVER_FIFO");
    return;
  }
  if (!getenv("KATI_JOBSERVER_RESERVED") &&
      setenv("KATI_JOBSERVER_RESERVED", "1", 1))
    PERROR("reserve inherited jobserver slot");
}

JobserverOwner::~JobserverOwner() {
  if (pipe_[0] >= 0) {
    close(pipe_[0]);
    close(pipe_[1]);
    unsetenv("KATI_JOBSERVER_FIFO");
  }
  if (deferred_) {
    auto& admission = SessionService<ProcessAdmission>();
    std::lock_guard<std::mutex> lock(admission.mutex);
    if (admission.pending == this)
      admission.pending = nullptr;
  }
  if (fifo_fd_ >= 0)
    close(fifo_fd_);
  if (!fifo_.empty()) {
    unsetenv("KATI_JOBSERVER_FIFO");
    unlink(fifo_.c_str());
  }
}

void JobserverOwner::Defer() {
  const char* inherited = getenv("KATI_JOBSERVER_FIFO");
  if (inherited && *inherited)
    return;
  auto& admission = SessionService<ProcessAdmission>();
  std::lock_guard<std::mutex> lock(admission.mutex);
  CHECK(!admission.pending);
  admission.pending = this;
  deferred_ = true;
}

bool JobserverOwner::Start() {
  const char* inherited = getenv("KATI_JOBSERVER_FIFO");
  if (inherited && *inherited)
    return true;
  const char* jobs = getenv("KATI_JOBS");
  char* end = nullptr;
  errno = 0;
  unsigned long count = jobs ? strtoul(jobs, &end, 10) : 0;
  if (!jobs || !*jobs || *end || errno || !count || *jobs == '-')
    count = 1;
  if (g_flags.pipe_jobserver) {
    if (pipe2(pipe_, O_CLOEXEC | O_NONBLOCK) != 0)
      PERROR("create jobserver pipe");
    for (int& fd : pipe_) {
      if (fd < 3) {
        int moved = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (moved < 0)
          PERROR("relocate jobserver pipe");
        close(fd);
        fd = moved;
      }
    }
    const std::string tokens(1024, '+');
    for (unsigned long left = count - 1; left;) {
      const ssize_t n =
          HANDLE_EINTR(write(pipe_[1], tokens.data(),
                             std::min<unsigned long>(left, tokens.size())));
      if (n <= 0)
        PERROR("fill jobserver pipe");
      left -= n;
    }
    for (int fd : pipe_)
      if (fcntl(fd, F_SETFL, 0))
        PERROR("restore blocking pipe");
    g_flags.jobserver_read = pipe_[0];
    g_flags.jobserver_write = pipe_[1];
    g_flags.jobserver_auth =
        std::to_string(pipe_[0]) + "," + std::to_string(pipe_[1]);
    const auto path = "/proc/self/fd/" + std::to_string(pipe_[0]);
    if (setenv("KATI_JOBSERVER_FIFO", path.c_str(), 1))
      PERROR("export jobserver pipe");
    ScopedFd check(OpenKatiJobserver());
    return check.get() >= 0;
  }
  const char* temp = getenv("TMPDIR");
  std::string base = temp && *temp ? temp : "/tmp";
  if (base.front() != '/') {
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)))
      return false;
    base = std::string(cwd) + "/" + base;
  }
  // Both explicit and deferred startup export this name in MAKEFLAGS.
  // Recursive makes split flags into words and expand dollar references.
  if (base.find_first_of(" \t\r\n\f\v\\$") != std::string::npos)
    base = "/tmp";
  base += "/kati-jobserver-" + std::to_string(getpid());
  for (size_t i = 0; i < 1024; ++i) {
    const std::string path = base + (i ? "-" + std::to_string(i) : "");
    if (mkfifo(path.c_str(), 0600) == 0) {
      fifo_ = path;
      break;
    }
    if (errno != EEXIST)
      return false;
  }
  if (fifo_.empty())
    return false;
  fifo_fd_ = open(fifo_.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fifo_fd_ < 0)
    return false;
  struct stat st;
  if (fstat(fifo_fd_, &st) != 0 || !S_ISFIFO(st.st_mode))
    return false;
  // A nonblocking fill also bounds oversized job counts to the transport's
  // capacity instead of hanging before any reader has started.
  const std::string tokens(1024, 'x');
  // A wrapper can pass a borrowed slot without passing its FIFO. Include
  // that slot in the budget rather than creating an extra one.
  unsigned long available = HasInheritedSlot() ? 1 : 0;
  while (available < count) {
    const ssize_t n = HANDLE_EINTR(
        write(fifo_fd_, tokens.data(),
              std::min<unsigned long>(count - available, tokens.size())));
    if (n < 0 && errno == EAGAIN)
      break;
    if (n <= 0)
      return false;
    available += n;
  }
  return available &&
         setenv("KATI_JOBS", std::to_string(available).c_str(), 1) == 0 &&
         setenv("KATI_JOBSERVER_FIFO", fifo_.c_str(), 1) == 0;
}

bool IsKatiJobserverAvailable() {
  // A recursive command checks the shared budget before taking its lease.
  {
    auto& admission = SessionService<ProcessAdmission>();
    std::lock_guard<std::mutex> lock(admission.mutex);
    admission.StartJobserver();
  }
  // Do not consume a token: a valid jobserver may currently have none free.
  int fd = OpenKatiJobserver();
  if (fd < 0)
    return false;
  close(fd);
  return true;
}

ScopedFd LockSiblingOutput(const std::string& output, int level) {
  ScopedFd fd(OpenKatiJobserver());
  if (fd.get() < 0)
    return fd;
  // Linux open-file-description locks on the jobserver inode survive closes
  // of unrelated token readers. The byte range is only a lock key, never
  // read or written. A hash collision merely serializes unrelated outputs.
  // Separate recursion levels so a delegating rule can request its own name.
  std::string path;
  AbsPath(output, &path);
  path += '\0';
  path += std::to_string(level);
  struct flock lock = {};
  lock.l_type = F_WRLCK;
  lock.l_whence = SEEK_SET;
  const size_t key = std::hash<std::string>{}(path);
  lock.l_start = key & std::numeric_limits<off_t>::max();
  lock.l_len = 1;
  while (!GetBuildSignal()) {
    if (fcntl(fd.get(), F_OFD_SETLK, &lock) == 0)
      return fd;
    if (errno != EAGAIN && errno != EACCES && errno != EINTR)
      PERROR("cannot lock recursive output %s", output.c_str());
    poll(nullptr, 0, 10);
  }
  return ScopedFd(-1);
}

int AcquireKatiJobToken(bool borrow) {
  const bool has_slot = HasInheritedSlot();
  if (has_slot && TryReserveSlot(SessionService<JobserverState>()))
    return kReservedKatiJobToken;
  if (!borrow)
    return -1;

  const char* fifo = getenv("KATI_JOBSERVER_FIFO");
  if (fifo == nullptr || *fifo == '\0')
    return -1;

  // One reader per process waits on the shared FIFO. Waking every local
  // recipe for one token only creates read/EAGAIN contention.
  auto& state = SessionService<JobserverState>();
  std::unique_lock<std::mutex> reader_lock(state.read_mu);
  auto& connection = state.connections[fifo];

  if (connection.fd < 0) {
    connection.fd = OpenKatiJobserver();
    if (connection.fd < 0) {
      LOG("jobserver unavailable: %s", fifo);
      return -1;
    }
  }

  char token;
  while (true) {
    if (GetBuildSignal() != 0)
      return -1;
    const ssize_t n = HANDLE_EINTR(read(connection.fd, &token, 1));
    if (n == 1) {
      if (!has_slot)
        return connection.fd;
      std::lock_guard<std::mutex> lock(state.slots_mu);
      if (state.reserved) {
        state.borrowed.emplace_back(connection.fd, token);
      } else {
        // The reservation became free while acquiring a token.
        state.reserved = true;
        ReturnToken(connection.fd, token);
      }
      return kReservedKatiJobToken;
    }
    if (n == 0 || errno != EAGAIN)
      break;
    // Publish the wakeup descriptor before rechecking the inherited slot.
    // A release either precedes this check or wakes the blocked reader.
    const int wakeup_fd = has_slot ? ReservedKatiWakeupFd(state) : -1;
    if (has_slot && TryReserveSlot(state))
      return kReservedKatiJobToken;
    struct pollfd ready[2] = {{connection.fd, POLLIN, 0},
                              {wakeup_fd, POLLIN, 0}};
    const int available = poll(ready, wakeup_fd >= 0 ? 2 : 1, 100);
    if (available == 0 || (available < 0 && errno == EINTR))
      continue;
    if (available < 0)
      break;
    if (wakeup_fd >= 0 && (ready[1].revents & POLLIN)) {
      uint64_t notifications;
      HANDLE_EINTR(read(wakeup_fd, &notifications, sizeof(notifications)));
    }
  }

  // Active jobs may still need this connection to return their tokens.
  return -1;
}

void ReleaseKatiJobToken(int fd) {
  char token = 'x';
  if (fd == kReservedKatiJobToken) {
    auto& state = SessionService<JobserverState>();
    std::lock_guard<std::mutex> lock(state.slots_mu);
    if (state.borrowed.empty()) {
      state.reserved = false;
      WakeReservedKatiWaiters();
      return;
    }
    std::tie(fd, token) = state.borrowed.back();
    state.borrowed.pop_back();
  }
  if (fd >= 0)
    ReturnToken(fd, token);
}

RecipeAdmission::RecipeAdmission(bool acquire, bool adopt) {
  const char* requested = getenv("KATI_NINJA_RECURSION_STATE");
  if (!acquire || !requested || !*requested)
    return;
  const std::string path(requested);
  if (adopt) {
    const char* value = getenv("KATI_RECIPE_ADMISSION_FD");
    if (value && *value) {
      char* end;
      errno = 0;
      const long inherited = strtol(value, &end, 10);
      if (errno || *end || inherited < 3 || inherited > INT_MAX)
        ERROR("invalid inherited recipe admission descriptor");
      fd_ = static_cast<int>(inherited);
      struct stat descriptor, state;
      if (fstat(fd_, &descriptor) != 0 || lstat(path.c_str(), &state) != 0 ||
          descriptor.st_dev != state.st_dev ||
          descriptor.st_ino != state.st_ino)
        ERROR("recipe admission descriptor does not match its state");
      if (fcntl(fd_, F_SETFD, FD_CLOEXEC) != 0)
        PERROR("scope inherited recipe admission descriptor");
    }
    unsetenv("KATI_RECIPE_ADMISSION_FD");
  }
  if (fd_ < 0)
    fd_ = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd_ < 0)
    PERROR("open Ninja recursive admission failed");
  struct stat metadata;
  if (fstat(fd_, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_nlink != 1)
    ERROR("invalid Ninja recursive admission state");
  while (!GetBuildSignal()) {
    if (flock(fd_, LOCK_EX) == 0)
      return;
    if (errno != EINTR)
      PERROR("lock Ninja recursive admission failed");
  }
  Release();
}

RecipeAdmission::~RecipeAdmission() {
  Release();
}

void RecipeAdmission::Export() {
  if (fd_ < 0)
    ERROR("missing recipe admission state");
  const int inherited = fcntl(fd_, F_DUPFD, 20);
  if (inherited < 0)
    PERROR("pass recipe admission descriptor");
  close(fd_);
  fd_ = inherited;
  setenv("KATI_RECIPE_ADMISSION_FD", std::to_string(fd_).c_str(), 1);
}

void RecipeAdmission::Release() {
  if (fd_ >= 0) {
    // flock follows the open file description across exec. Releasing an
    // expanded ordinary command also releases its supervisor's shared lease.
    if (flock(fd_, LOCK_UN) != 0)
      PERROR("release recipe admission failed");
    close(fd_);
    fd_ = -1;
  }
}

int AcquireNinjaLoadSlot() {
  const char* path = getenv("KATI_NINJA_LOAD_STATE");
  const char* value = getenv("KATI_NINJA_LOAD_LIMIT");
  if (!path || !*path || !value || !*value)
    return -1;
  const double limit = ParseLoadLimit(value);
  const int fd = open(path, O_RDWR | O_CLOEXEC);
  if (fd < 0)
    PERROR("open Ninja load state failed");
  while (!GetBuildSignal()) {
    struct flock guard = {};
    guard.l_type = F_WRLCK;
    guard.l_whence = SEEK_SET;
    guard.l_len = 1;
    if (fcntl(fd, F_SETLK, &guard) == 0) {
      // Only the presence of another recipe matters for Make's progress
      // exception. Each helper locks its own PID byte; the kernel drops that
      // lock on exit, including forced termination, without stale counters.
      struct flock active = {};
      active.l_type = F_WRLCK;
      active.l_whence = SEEK_SET;
      active.l_start = 1;
      if (fcntl(fd, F_GETLK, &active) < 0)
        PERROR("query Ninja load slots failed");
      char failed = 0;
      if (pread(fd, &failed, 1, 0) != 1)
        PERROR("read Ninja load state failed");
      double sample = -1;
      if (active.l_type != F_UNLCK && !failed && getloadavg(&sample, 1) != 1) {
        sample = -1;
        failed = 1;
        if (pwrite(fd, &failed, 1, 0) != 1)
          PERROR("write Ninja load state failed");
        fprintf(stderr,
                "omktr: cannot read load average; limiting this executor "
                "to one recipe at a time\n");
      }
      const bool admitted =
          LoadAllowsJob(limit, active.l_type == F_UNLCK ? 0 : 1, sample);
      if (admitted) {
        struct flock slot = {};
        slot.l_type = F_WRLCK;
        slot.l_whence = SEEK_SET;
        slot.l_start = static_cast<off_t>(getpid()) + 1;
        slot.l_len = 1;
        if (fcntl(fd, F_SETLK, &slot) < 0)
          PERROR("lock Ninja load slot failed");
      }
      guard.l_type = F_UNLCK;
      if (fcntl(fd, F_SETLK, &guard) < 0)
        PERROR("unlock Ninja load admission failed");
      if (admitted)
        return fd;
    } else if (errno != EACCES && errno != EAGAIN && errno != EINTR) {
      PERROR("lock Ninja load admission failed");
    }
    // A changing load need not coincide with a completed job. Poll without
    // owning the admission lock or a FIFO reservation, and notice signals.
    poll(nullptr, 0, 100);
  }
  close(fd);
  return -1;
}

JobLease::JobLease(bool acquire) {
  COLLECT_STATS("jobserver acquisition");
  token_ = AcquireKatiJobToken(acquire);
}

JobLease::~JobLease() {
  ReleaseKatiJobToken(token_);
}

ProcessLease::ProcessLease() {
  auto& admission = SessionService<ProcessAdmission>();
  std::unique_lock<std::mutex> lock(admission.mutex);
  admission.StartJobserver();
  const int limit = std::max(1, g_flags.num_jobs);
  while (GetBuildSignal() == 0) {
    if (admission.active < limit) {
      double sample = -1;
      if (g_flags.load_limit >= 0 && admission.active > 0 &&
          !admission.load_warning && getloadavg(&sample, 1) != 1) {
        admission.load_warning = true;
        WARN(
            "omktr: cannot read load average; limiting this invocation to one "
            "process at a time");
      }
      if (LoadAllowsJob(g_flags.load_limit, admission.active, sample)) {
        ++admission.active;
        acquired_ = true;
        return;
      }
    }
    admission.available.wait_for(lock, std::chrono::milliseconds(100));
  }
}
ProcessLease::~ProcessLease() {
  if (!acquired_)
    return;
  auto& admission = SessionService<ProcessAdmission>();
  std::lock_guard<std::mutex> lock(admission.mutex);
  --admission.active;
  admission.available.notify_one();
}
