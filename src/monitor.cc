// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "monitor.h"
#include "recursive_cache.h"

#include <algorithm>
#include <functional>

#include <stdlib.h>
#include <unistd.h>

#include <charconv>
#include <cstdio>
#include <cstring>

#include "fileutil.h"
#include "flags.h"
#include "graph_optimization.h"
#include "scoped_fd.h"

namespace {
bool Number(std::string_view text, uint64_t* out) {
  if (text.empty())
    return false;
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), *out);
  return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size();
}
}  // namespace

#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/time.h>
#include <sys/un.h>
#include <time.h>

#include <cerrno>
#include <deque>
#include <map>
#include <set>

namespace {
constexpr char kSocket[] = ".openmktr/monitor.sock";
constexpr size_t kLimit = 16 * 1024 * 1024;

bool Transfer(int fd, void* buffer, size_t length, bool send_data) {
  char* bytes = static_cast<char*>(buffer);
  while (length) {
    ssize_t n = send_data ? send(fd, bytes, length, MSG_NOSIGNAL)
                          : recv(fd, bytes, length, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    bytes += n;
    length -= n;
  }
  return true;
}

bool Send(int fd, const std::string& data) {
  if (data.size() > kLimit)
    return false;
  uint32_t size = data.size();
  return Transfer(fd, &size, sizeof(size), true) &&
         Transfer(fd, const_cast<char*>(data.data()), size, true);
}

bool Receive(int fd, std::string* data) {
  uint32_t size;
  if (!Transfer(fd, &size, sizeof(size), false) || size > kLimit)
    return false;
  data->resize(size);
  return Transfer(fd, data->data(), size, false);
}

int Connect() {
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  timeval timeout{2, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  strcpy(address.sun_path, kSocket);
  if (connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

bool Request(const std::string& request, std::string* response) {
  ScopedFd fd(Connect());
  return fd.get() >= 0 && Send(fd.get(), request) &&
         Receive(fd.get(), response);
}

// Compare process context on every request. This is supplemental evidence,
// not proof that the context remained unchanged between requests.
bool ProcessContext(pid_t pid, std::string* result) {
  const std::string base = "/proc/" + std::to_string(pid) + "/";
  result->clear();
  for (const char* name : {"ns/mnt", "root", "cwd"}) {
    char value[PATH_MAX];
    ssize_t n = readlink((base + name).c_str(), value, sizeof(value));
    if (n <= 0 || n == sizeof(value))
      return false;
    AppendGraphString(std::string(value, n), result);
  }
  for (const char* name : {"status", "attr/current"}) {
    int fd = open((base + name).c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      return false;
    std::string contents;
    char buffer[4096];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0 &&
           contents.size() + n <= 65536)
      contents.append(buffer, n);
    close(fd);
    if (n != 0)
      return false;
    if (!strcmp(name, "status")) {
      for (const char* key :
           {"Uid:", "Gid:", "Groups:", "CapInh:", "CapPrm:", "CapEff:",
            "CapBnd:", "CapAmb:", "NoNewPrivs:", "Seccomp:"}) {
        size_t pos = contents.find(std::string("\n") + key);
        if (pos == std::string::npos)
          return false;
        size_t end = contents.find('\n', ++pos);
        AppendGraphString(contents.substr(pos, end - pos), result);
      }
    } else {
      AppendGraphString(contents, result);
    }
  }
  return true;
}

// Track each root's path-resolution chain, including permission-bearing
// ancestors. Identity snapshots supplement notifications and are not a
// substitute for continuous namespace coverage.
bool RootIdentity(const std::vector<std::string>& roots,
                  std::string* result,
                  const std::function<bool()>& expired = {}) {
  result->clear();
  for (const auto& root : roots) {
    std::string path = root;
    for (;;) {
      if (expired && expired())
        return false;
      struct stat st{};
      if (lstat(path.c_str(), &st) < 0 || !S_ISDIR(st.st_mode))
        return false;
      AppendGraphString(path, result);
      AppendGraphString(std::to_string(st.st_dev), result);
      AppendGraphString(std::to_string(st.st_ino), result);
      AppendGraphString(std::to_string(st.st_mode), result);
      AppendGraphString(std::to_string(st.st_uid), result);
      AppendGraphString(std::to_string(st.st_gid), result);
      if (result->size() > 32 * 1024 * 1024)
        return false;
      if (path == "/")
        break;
      size_t slash = path.rfind('/');
      path = slash == 0 ? "/" : path.substr(0, slash);
    }
  }
  return true;
}

bool SameNamespace(int pinned, pid_t peer) {
  struct stat held{}, current{};
  const std::string path = "/proc/" + std::to_string(peer) + "/ns/mnt";
  return fstat(pinned, &held) == 0 && stat(path.c_str(), &current) == 0 &&
         held.st_dev == current.st_dev && held.st_ino == current.st_ino;
}

bool CapsuleNumber(std::string_view* view, uint64_t* result) {
  std::string_view value;
  return ConsumeGraphStringView(view, &value) && Number(value, result);
}

bool SupportedFilesystem(const std::string& path) {
  struct statfs fs;
  return statfs(path.c_str(), &fs) == 0 &&
         (fs.f_type == 0xef53 || fs.f_type == 0x58465342 ||
          fs.f_type == 0x9123683e || fs.f_type == 0x01021994);
}

bool Below(std::string_view path, std::string_view root) {
  return path.size() > root.size() && path[root.size()] == '/' &&
         path.substr(0, root.size()) == root;
}

bool PathsIntersect(std::string_view a, std::string_view b) {
  return a.empty() || b.empty() || a == b || Below(a, b) || Below(b, a);
}

bool SafeRelativePath(std::string_view path, bool event = false) {
  if ((!path.empty() && path.front() == '/') ||
      path.find('\0') != std::string::npos ||
      (!event && path.size() >= PATH_MAX))
    return false;
  size_t start = 0;
  while (start < path.size()) {
    size_t end = path.find('/', start);
    const auto component = path.substr(start, end - start);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (end == std::string::npos)
      return true;
    start = end + 1;
    if (start == path.size())
      return event;
  }
  return true;
}

bool SafeDependency(const MonitorDependency& dependency, size_t root_count) {
  if (dependency.root_id == kMonitorExternalRoot) {
    std::string_view path = dependency.relative_path;
    return !path.empty() && path.front() == '/' &&
           SafeRelativePath(path.substr(1));
  }
  return dependency.root_id < root_count &&
         SafeRelativePath(dependency.relative_path);
}

class Server {
  // Nested work shares the outer operation's deadline and cannot clear it.
  struct DeadlineScope {
    explicit DeadlineScope(Server* server) : server(server) {
      if (server->deadline_active_) {
        ready = true;
      } else if (clock_gettime(CLOCK_MONOTONIC, &server->deadline_) == 0) {
        server->deadline_.tv_sec += 2;
        server->deadline_active_ = true;
        owned = ready = true;
      }
    }
    ~DeadlineScope() {
      if (owned)
        server->deadline_active_ = false;
    }
    Server* server;
    bool owned = false;
    bool ready = false;
  };

 public:
  bool Start() {
    char root[PATH_MAX];
    if (!getcwd(root, sizeof(root)))
      return false;
    root_ = root;
    timespec started;
    if (clock_gettime(CLOCK_MONOTONIC, &started) < 0)
      return false;
    instance_ = std::to_string(getpid()) + ":" +
                std::to_string(started.tv_sec) + ":" +
                std::to_string(started.tv_nsec);
    instance_base_ = instance_;
    lock_ = open(".openmktr/monitor.lock",
                 O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    struct flock lock{};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    if (lock_ < 0 || fcntl(lock_, F_SETLK, &lock) < 0)
      return false;
    // A bounded opt-in fault hook for deterministic gap tests.
    const char* test_limit = getenv("OMKTR_MONITOR_TEST_JOURNAL_LIMIT");
    if (test_limit) {
      uint64_t parsed;
      if (Number(test_limit, &parsed) && parsed > 0 && parsed <= 65536)
        journal_limit_ = parsed;
    }
    const char* test_watch_limit = getenv("OMKTR_MONITOR_TEST_WATCH_LIMIT");
    if (test_watch_limit) {
      uint64_t parsed;
      if (Number(test_watch_limit, &parsed) && parsed > 0 &&
          parsed <= 32 * 1024 * 1024)
        watch_limit_ = parsed;
    }
    events_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    {
      DeadlineScope deadline(this);
      if (!deadline.ready || events_ < 0 || !Watch(root_))
        return false;
      Drain();
      if (uncertain_ || DeadlineExpired())
        return false;
    }
    // The control directory is private and on the same inotify instance.
    char control[] = "/tmp/openmktr-monitor-XXXXXX";
    char* made = mkdtemp(control);
    if (made) {
      control_path_ = made;
      if (control_path_.compare(0, root_.size() + 1, root_ + '/') != 0 &&
          control_path_ != root_) {
        control_fd_ =
            open(made, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        struct stat pinned{}, named{};
        if (control_fd_ >= 0 && fstat(control_fd_, &pinned) == 0 &&
            lstat(made, &named) == 0 && S_ISDIR(pinned.st_mode) &&
            pinned.st_uid == geteuid() && (pinned.st_mode & 0777) == 0700 &&
            pinned.st_dev == named.st_dev && pinned.st_ino == named.st_ino) {
          std::string pinned_path =
              "/proc/self/fd/" + std::to_string(control_fd_);
          control_watch_ = inotify_add_watch(
              events_, pinned_path.c_str(), IN_CREATE | IN_DELETE | IN_ONLYDIR);
        }
      }
    }
    monitor_namespace_fd_ = open("/proc/self/ns/mnt", O_RDONLY | O_CLOEXEC);
    mount_fd_ = open("/proc/self/mounts", O_RDONLY | O_CLOEXEC);
    if (mount_fd_ >= 0) {
      pollfd baseline{mount_fd_, POLLPRI, 0};
      if (poll(&baseline, 1, 0) < 0 ||
          (baseline.revents & (POLLERR | POLLHUP | POLLNVAL))) {
        close(mount_fd_);
        mount_fd_ = -1;
      }
    }
    socket_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    strcpy(address.sun_path, kSocket);
    unlink(kSocket);
    if (socket_ < 0 ||
        bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) <
            0 ||
        chmod(kSocket, 0600) < 0 || listen(socket_, 8) < 0)
      return false;
    return true;
  }

  void Run() {
    bool stop = false;
    while (!stop) {
      pollfd waiters[] = {{uncertain_ ? -1 : events_, POLLIN, 0},
                          {socket_, POLLIN, 0},
                          {mount_fd_, POLLPRI, 0}};
      if (poll(waiters, 3, -1) < 0) {
        if (errno == EINTR)
          continue;
        break;
      }
      MountResult(waiters[2].revents);
      ServiceDrain();
      if (!(waiters[1].revents & POLLIN))
        continue;
      int fd = accept4(socket_, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0)
        continue;
      timeval timeout{2, 0};
      setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
      setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
      std::string request, response = "fallback";
      if (Receive(fd, &request)) {
        ServiceDrain();
        if (request == "status") {
          response =
              uncertain_ ? "running; validation fallback required" : "ready";
          response += " pid=" + std::to_string(getpid());
        } else if (request == "stop") {
          response = "stopped";
          stop = true;
        } else if (request.compare(0, 11, "checkpoint:") == 0) {
          if (!uncertain_ && request.substr(11) == Checkpoint())
            response = "stable";
        } else if (request.compare(0, 11, "capsule-v1:") == 0) {
          ucred peer{};
          socklen_t size = sizeof(peer);
          if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) == 0 &&
              size == sizeof(peer))
            response = CapsuleRequest(request.substr(11), peer.pid);
        } else if (!uncertain_) {
          const uint64_t sequence = sequence_;
          {
            DeadlineScope deadline(this);
            response = !deadline.ready              ? "fallback"
                       : request == cached_request_ ? cached_response_
                                                    : Snapshot(request);
            if (deadline.ready && DeadlineExpired())
              response = "fallback";
          }
          ServiceDrain();
          if (uncertain_ || sequence != sequence_) {
            response = "fallback";
          } else if (response != "fallback") {
            cached_request_ = request;
            cached_response_ = response;
          }
        }
        Send(fd, response);
      }
      close(fd);
    }
    unlink(kSocket);
    if (control_fd_ >= 0)
      close(control_fd_);
    if (mount_fd_ >= 0)
      close(mount_fd_);
    if (monitor_namespace_fd_ >= 0)
      close(monitor_namespace_fd_);
    if (!control_path_.empty())
      rmdir(control_path_.c_str());
  }

 private:
  // An event flood must not prevent serving the socket forever. If draining
  // exceeds the service budget, invalidate coverage and service requests in
  // fallback mode until an explicit reset; never infer that the queue is empty.
  void ServiceDrain() {
    if (uncertain_)
      return;
    if (clock_gettime(CLOCK_MONOTONIC, &deadline_) < 0) {
      LoseCoverage();
      return;
    }
    deadline_.tv_nsec += 100 * 1000 * 1000;
    if (deadline_.tv_nsec >= 1000000000) {
      ++deadline_.tv_sec;
      deadline_.tv_nsec -= 1000000000;
    }
    deadline_active_ = true;
    if (getenv("OMKTR_MONITOR_TEST_SERVICE_DEADLINE"))
      deadline_.tv_sec = 0;
    Drain();
    deadline_active_ = false;
  }

  void LoseCoverage() {
    if (!uncertain_)
      ++coverage_generation_;
    uncertain_ = true;
  }

  bool DeadlineExpired() {
    if (!deadline_active_)
      return false;
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0 ||
        now.tv_sec > deadline_.tv_sec ||
        (now.tv_sec == deadline_.tv_sec && now.tv_nsec >= deadline_.tv_nsec)) {
      LoseCoverage();
      return true;
    }
    return false;
  }

  bool Identity(const std::vector<std::string>& roots,
                std::string* result,
                const char* phase) {
    return RootIdentity(roots, result, [this, phase] {
      const char* test = getenv("OMKTR_MONITOR_TEST_IDENTITY_DEADLINE");
      if (!identity_fault_injected_ && test && !strcmp(test, phase)) {
        identity_fault_injected_ = true;
        deadline_.tv_sec = 0;
      }
      return DeadlineExpired();
    });
  }

  // Closing the old descriptor discards its queued events and prevents a
  // recycled watch descriptor from being confused with an old object. All
  // old cursors and legacy checkpoints are invalidated by the new instance.
  // Active leases must be reacquired; their roots are not retained as watches.
  bool ResetWatches() {
    DeadlineScope deadline(this);
    if (!reset_fault_injected_ && deadline_active_ &&
        getenv("OMKTR_MONITOR_TEST_RESET_DEADLINE")) {
      reset_fault_injected_ = true;
      deadline_.tv_sec = 0;
    }
    if (!deadline.ready || DeadlineExpired()) {
      LoseCoverage();
      return false;
    }
    if (events_ >= 0)
      close(events_);
    events_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    control_watch_ = -1;
    ++coverage_generation_;
    instance_ = instance_base_ + ":r" + std::to_string(++reset_count_);
    sequence_ = 0;
    journal_.clear();
    journal_bytes_ = 0;
    journal_dropped_through_ = 0;
    watches_.clear();
    directories_.clear();
    watch_bytes_ = 0;
    cached_request_.clear();
    cached_response_.clear();
    if (DeadlineExpired())
      return false;
    uncertain_ = false;
    if (events_ < 0 || control_fd_ < 0) {
      LoseCoverage();
      return false;
    }
    const std::string pinned = "/proc/self/fd/" + std::to_string(control_fd_);
    control_watch_ = inotify_add_watch(events_, pinned.c_str(),
                                       IN_CREATE | IN_DELETE | IN_ONLYDIR);
    if (DeadlineExpired() || control_watch_ < 0 || !Watch(root_)) {
      LoseCoverage();
      return false;
    }
    Drain();
    return !uncertain_ && !DeadlineExpired();
  }

  void MountResult(short events) {
    if (events & POLLPRI) {
      ++mount_epoch_;
      ++coverage_generation_;
    }
    if ((events & (POLLHUP | POLLNVAL)) ||
        ((events & POLLERR) && !(events & POLLPRI))) {
      if (!(events & POLLPRI))
        ++coverage_generation_;
      close(mount_fd_);
      mount_fd_ = -1;
    }
  }

  void CheckMount() {
    if (mount_fd_ < 0)
      return;
    pollfd observer{mount_fd_, POLLPRI, 0};
    int result = poll(&observer, 1, 0);
    if (result < 0) {
      if (errno != EINTR)
        MountResult(POLLNVAL);
    } else {
      MountResult(observer.revents);
    }
  }

  struct JournalEvent {
    uint64_t sequence;
    uint32_t mask;
    std::string path;
  };

  static std::string EligibilityReason(
      const std::vector<std::string>& classes) {
    for (const auto& path_class : classes) {
      if (path_class != "namespace")
        return "class requires strong validation";
    }
    return "mount and process context coverage unverified";
  }

  // This response deliberately carries a fallback until the process context
  // and mount-operation coverage contract are independently demonstrated.
  std::string Batch(const std::string& reason,
                    uint64_t since,
                    const std::vector<std::string>& roots) {
    if (DeadlineExpired())
      return "fallback";
    std::string result;
    AppendGraphString("capsule-batch-v1", &result);
    AppendGraphString(instance_, &result);
    AppendGraphString(std::to_string(sequence_), &result);
    AppendGraphString(std::to_string(mount_epoch_), &result);
    AppendGraphString(std::to_string(coverage_generation_), &result);
    // Preflight the bounded reply, skipping the ordered prefix already
    // acknowledged by the caller. Aliases may share a sequence number.
    const auto first =
        std::upper_bound(journal_.begin(), journal_.end(), since,
                         [](uint64_t sequence, const JournalEvent& event) {
                           return sequence < event.sequence;
                         });
    size_t count = 0, bytes = 0;
    for (auto it = first; it != journal_.end(); ++it) {
      for (const auto& root : roots) {
        if (DeadlineExpired())
          return "fallback";
        if (it->path != root && !Below(it->path, root))
          continue;
        bytes += it->path.size() + 96;
        if (++count > 65536 || bytes > 8 * 1024 * 1024) {
          AppendGraphString("batch limit", &result);
          AppendGraphString("0", &result);
          return result;
        }
      }
    }
    AppendGraphString(reason, &result);
    AppendGraphString(std::to_string(count), &result);
    for (auto it = first; it != journal_.end(); ++it) {
      const auto& event = *it;
      for (size_t i = 0; i < roots.size(); ++i) {
        if (DeadlineExpired())
          return "fallback";
        const auto& root = roots[i];
        if (event.path != root && !Below(event.path, root))
          continue;
        AppendGraphString(std::to_string(i), &result);
        AppendGraphString(
            event.path == root
                ? ""
                : std::string_view(event.path).substr(root.size() + 1),
            &result);
        AppendGraphString(std::to_string(event.mask), &result);
        AppendGraphString(std::to_string(event.sequence), &result);
      }
    }
    return DeadlineExpired() ? "fallback" : result;
  }

  bool Barrier() {
    if (control_fd_ < 0 || control_watch_ < 0 ||
        getenv("OMKTR_MONITOR_TEST_BARRIER_TIMEOUT"))
      return false;
    DeadlineScope deadline(this);
    if (!deadline.ready || DeadlineExpired())
      return false;
    ++barrier_count_;
    CheckMount();
    const uint64_t generation = coverage_generation_;
    unsigned char random[16];
    int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (random_fd < 0)
      return false;
    size_t have = 0;
    while (have < sizeof(random)) {
      ssize_t n = read(random_fd, random + have, sizeof(random) - have);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        break;
      have += n;
    }
    close(random_fd);
    if (have != sizeof(random))
      return false;
    static const char hex[] = "0123456789abcdef";
    cookie_.clear();
    for (unsigned char byte : random) {
      cookie_ += hex[byte >> 4];
      cookie_ += hex[byte & 15];
    }
    cookie_seen_ = false;
    int fd = openat(control_fd_, cookie_.c_str(),
                    O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
      cookie_.clear();
      return false;
    }
    close(fd);
    while (!cookie_seen_) {
      Drain();
      if (cookie_seen_ || uncertain_)
        break;
      timespec now{};
      if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        LoseCoverage();
        break;
      }
      int64_t remaining = (deadline_.tv_sec - now.tv_sec) * 1000 +
                          (deadline_.tv_nsec - now.tv_nsec) / 1000000;
      if (remaining <= 0) {
        LoseCoverage();
        break;
      }
      pollfd waiter{events_, POLLIN, 0};
      int ready = poll(&waiter, 1, static_cast<int>(remaining));
      if (ready < 0 && errno == EINTR)
        continue;
      if (ready <= 0)
        break;
    }
    bool seen = cookie_seen_ && !uncertain_;
    unlinkat(control_fd_, cookie_.c_str(), 0);
    // Deterministic tests exercise failures discovered after cookie receipt.
    if (barrier_count_ > 1 && getenv("OMKTR_MONITOR_TEST_FINAL_LOSS"))
      LoseCoverage();
    if (barrier_count_ > 1 && getenv("OMKTR_MONITOR_TEST_DRAIN_DEADLINE"))
      deadline_.tv_sec = 0;
    Drain();
    cookie_.clear();
    CheckMount();
    return seen && !uncertain_ && generation == coverage_generation_;
  }

  std::string PathCoverageReason(const std::string& root,
                                 const std::string& relative,
                                 const std::string& path_class) {
    if (DeadlineExpired())
      return "coverage request deadline exceeded";
    if (!SafeRelativePath(relative))
      return "invalid relative path";
    std::string current = root;
    size_t start = 0;
    while (start < relative.size()) {
      if (DeadlineExpired())
        return "coverage request deadline exceeded";
      size_t end = relative.find('/', start);
      const std::string name = relative.substr(start, end - start);
      if (name == ".git")
        return "excluded subtree requires scan";
      current += '/' + name;
      const char* expire = getenv("OMKTR_MONITOR_TEST_COVERAGE_DEADLINE");
      if (!coverage_fault_injected_ && expire && current == expire) {
        coverage_fault_injected_ = true;
        deadline_.tv_sec = 0;
      }
      if (DeadlineExpired())
        return "coverage request deadline exceeded";
      struct stat st{};
      if (lstat(current.c_str(), &st) < 0)
        return "missing or inaccessible path requires scan";
      if (S_ISLNK(st.st_mode))
        return "symlink resolution requires scan";
      if (S_ISREG(st.st_mode) && st.st_nlink > 1)
        return "hardlink alias requires scan";
      if (DeadlineExpired())
        return "coverage request deadline exceeded";
      if (!SupportedFilesystem(current))
        return "unsupported filesystem requires scan";
      if (DeadlineExpired())
        return "coverage request deadline exceeded";
      if (end == std::string::npos)
        break;
      if (!S_ISDIR(st.st_mode) || !directories_.count(current))
        return "uncovered path resolution requires scan";
      start = end + 1;
    }
    if (path_class != "namespace")
      return "class requires strong validation";
    return "mount and process context coverage unverified";
  }

  std::string CapsuleRequest(const std::string& request, pid_t peer) {
    DeadlineScope deadline(this);
    if (!deadline.ready)
      return "fallback";
    std::string_view view(request);
    std::string op, field;
    if (!ConsumeGraphString(&view, &op))
      return "fallback";
    if (op == "capsule-subscribe-v1" || op == "capsule-subscribe-v2") {
      // A timed-out failed subscription has no lease to release. Retry the
      // bounded reset on a later request, never inside its expired budget.
      if (uncertain_ && leases_.empty() && !ResetWatches())
        return "fallback";
      uint64_t count;
      if (!CapsuleNumber(&view, &count) || count == 0 || count > 256 ||
          leases_.size() >= 64)
        return "fallback";
      std::vector<std::string> roots;
      for (uint64_t i = 0; i < count; ++i) {
        if (DeadlineExpired())
          return "fallback";
        if (!ConsumeGraphString(&view, &field) || field.empty() ||
            field[0] != '/' || field == "/" ||
            field.find('\0') != std::string::npos)
          return "fallback";
        char resolved[PATH_MAX];
        if (!realpath(field.c_str(), resolved) || field != resolved ||
            !SupportedFilesystem(field) || PathsIntersect(control_path_, field))
          return "fallback";
        roots.push_back(field);
      }
      std::vector<std::string> classes(count, "namespace");
      if (op == "capsule-subscribe-v2") {
        uint64_t class_count;
        if (!CapsuleNumber(&view, &class_count) || class_count != count)
          return "fallback";
        for (uint64_t i = 0; i < class_count; ++i) {
          if (!ConsumeGraphString(&view, &field) ||
              (field != "namespace" && field != "content" &&
               field != "freshness" && field != "receipt"))
            return "fallback";
          classes[i] = field;
        }
      }
      if (!view.empty())
        return "fallback";
      std::string context;
      if (!ProcessContext(peer, &context))
        return "fallback";
      std::string identity;
      if (!Identity(roots, &identity, "subscribe-before"))
        return "fallback";
      size_t lease_size = context.size() + identity.size() + 512;
      for (size_t i = 0; i < roots.size(); ++i)
        lease_size += roots[i].size() + classes[i].size() + 256;
      if (lease_size > 32 * 1024 * 1024 - lease_bytes_)
        return "fallback";
      if (uncertain_)
        return "fallback";
      for (const auto& root : roots) {
        if (!Watch(root)) {
          LoseCoverage();
          ResetWatches();
          return "fallback";
        }
      }
      if (!Barrier()) {
        ResetWatches();
        return "fallback";
      }
      std::string after_context, after_identity;
      if (!ProcessContext(peer, &after_context) || context != after_context ||
          !Identity(roots, &after_identity, "subscribe-after") ||
          identity != after_identity) {
        ResetWatches();
        return "fallback";
      }
      const std::string ns_path = "/proc/" + std::to_string(peer) + "/ns/mnt";
      ScopedFd ns_fd(open(ns_path.c_str(), O_RDONLY | O_CLOEXEC));
      if (ns_fd.get() < 0 || !SameNamespace(ns_fd.get(), peer) ||
          monitor_namespace_fd_ < 0 ||
          !SameNamespace(monitor_namespace_fd_, getpid()) ||
          !SameNamespace(monitor_namespace_fd_, peer)) {
        ResetWatches();
        return "fallback";
      }
      std::string batch = Batch(EligibilityReason(classes), sequence_, roots);
      if (batch == "fallback" || DeadlineExpired()) {
        ResetWatches();
        return "fallback";
      }
      std::string id = instance_ + ":" + std::to_string(++next_lease_);
      leases_.emplace(
          id, Lease{std::move(roots), std::move(classes), std::move(context),
                    std::move(identity), coverage_generation_, std::move(ns_fd),
                    lease_size});
      lease_bytes_ += lease_size;
      std::string response;
      AppendGraphString("capsule-lease-v1", &response);
      AppendGraphString(id, &response);
      response += batch;
      if (DeadlineExpired()) {
        leases_.erase(id);
        lease_bytes_ -= lease_size;
        ResetWatches();
        return "fallback";
      }
      return response;
    }
    if (!ConsumeGraphString(&view, &field))
      return "fallback";
    const auto found = leases_.find(field);
    if (found == leases_.end())
      return "fallback";
    const Lease& lease = found->second;
    if (op == "capsule-release-v1") {
      if (!view.empty())
        return "fallback";
      lease_bytes_ -= lease.bytes;
      leases_.erase(found);
      return ResetWatches() && !DeadlineExpired() ? "released" : "fallback";
    }
    if (op == "capsule-coverage-v1") {
      uint64_t count;
      if (!CapsuleNumber(&view, &count) || count > 1024 || uncertain_ ||
          lease.generation != coverage_generation_ ||
          !SameNamespace(lease.ns.get(), peer) || monitor_namespace_fd_ < 0 ||
          !SameNamespace(monitor_namespace_fd_, peer))
        return "fallback";
      std::string context, identity;
      if (!ProcessContext(peer, &context) || context != lease.context ||
          !RootIdentity(lease.roots, &identity,
                        [this] { return DeadlineExpired(); }) ||
          identity != lease.identity)
        return "fallback";
      std::string response;
      AppendGraphString("capsule-coverage-v1", &response);
      AppendGraphString(std::to_string(count), &response);
      for (uint64_t i = 0; i < count; ++i) {
        if (DeadlineExpired())
          return "fallback";
        uint64_t root_id;
        std::string relative;
        if (!CapsuleNumber(&view, &root_id) ||
            !ConsumeGraphString(&view, &relative))
          return "fallback";
        if (root_id == kMonitorExternalRoot) {
          if (relative.empty() || relative.front() != '/' ||
              !SafeRelativePath(std::string_view(relative).substr(1)))
            return "fallback";
          AppendGraphString(
              relative == "/" || PathsIntersect(control_path_, relative)
                  ? "monitor control namespace requires scan"
                  : "outside subscribed roots requires scan",
              &response);
        } else {
          if (root_id >= lease.roots.size())
            return "fallback";
          AppendGraphString(PathCoverageReason(lease.roots[root_id], relative,
                                               lease.classes[root_id]),
                            &response);
        }
      }
      if (!view.empty())
        return "fallback";
      if (!coverage_empty_fault_injected_ && count == 0 &&
          getenv("OMKTR_MONITOR_TEST_EMPTY_COVERAGE_DEADLINE")) {
        coverage_empty_fault_injected_ = true;
        deadline_.tv_sec = 0;
      }
      return DeadlineExpired() ? "fallback" : response;
    }
    if (op == "capsule-changes-v1") {
      std::string_view instance, sync;
      uint64_t sequence, epoch;
      if (!ConsumeGraphStringView(&view, &instance) || instance != instance_ ||
          !CapsuleNumber(&view, &sequence) || !CapsuleNumber(&view, &epoch) ||
          !ConsumeGraphStringView(&view, &sync) || !view.empty() ||
          (sync != "0" && sync != "1") || sequence > sequence_)
        return "fallback";
      if (!mount_fault_injected_ && getenv("OMKTR_MONITOR_TEST_MOUNT_EVENT")) {
        mount_fault_injected_ = true;
        MountResult(POLLPRI);
      }
      if (!mount_fault_injected_ && getenv("OMKTR_MONITOR_TEST_MOUNT_LOSS")) {
        mount_fault_injected_ = true;
        // Exercise the actual invalid descriptor result. No fd can be opened
        // between this close and the synchronous poll in CheckMount().
        if (mount_fd_ >= 0 && close(mount_fd_) == 0)
          CheckMount();
      }
      if (epoch != mount_epoch_)
        return Batch("mount epoch changed", sequence, lease.roots);
      if (uncertain_)
        return Batch("watch coverage lost", sequence, lease.roots);
      if (coverage_generation_ != lease.generation)
        return Batch("coverage generation changed", sequence, lease.roots);
      if (!SameNamespace(lease.ns.get(), peer))
        return Batch("requester namespace changed", sequence, lease.roots);
      if (monitor_namespace_fd_ < 0 ||
          !SameNamespace(monitor_namespace_fd_, getpid()) ||
          !SameNamespace(monitor_namespace_fd_, peer))
        return Batch("monitor namespace changed", sequence, lease.roots);
      std::string context;
      if (!ProcessContext(peer, &context) || context != lease.context)
        return Batch("requester context changed", sequence, lease.roots);
      std::string identity;
      if (!Identity(lease.roots, &identity, "changes-before") ||
          identity != lease.identity)
        return Batch("root resolution changed", sequence, lease.roots);
      if (sync == "1" && !Barrier())
        return "fallback";
      if (uncertain_)
        return Batch("watch coverage lost", sequence, lease.roots);
      if (epoch != mount_epoch_)
        return Batch("mount epoch changed", sequence, lease.roots);
      if (!ProcessContext(peer, &context) || context != lease.context ||
          !SameNamespace(lease.ns.get(), peer) ||
          !Identity(lease.roots, &identity, "changes-after") ||
          identity != lease.identity)
        return Batch("requester or root resolution changed", sequence,
                     lease.roots);
      if (sequence < journal_dropped_through_)
        return Batch("journal gap", sequence, lease.roots);
      return Batch(EligibilityReason(lease.classes), sequence, lease.roots);
    }
    return "fallback";
  }

  std::string Checkpoint() const {
    return instance_ + ':' + std::to_string(sequence_);
  }

  bool RegisterWatch(int wd, const std::string& path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) < 0)
      return false;
    const auto identity = std::make_pair(st.st_dev, st.st_ino);
    if (conflict_ && path == conflict_)
      watches_[wd].identity = {0, 0};
    const auto found = watches_.find(wd);
    if (found != watches_.end() && found->second.identity != identity)
      return false;
    if (found != watches_.end() && found->second.aliases.count(path))
      return true;
    // Charge registry nodes, identity and allocator overhead as well as path
    // bytes.
    if (path.size() + 512 > watch_limit_ - watch_bytes_)
      return false;
    watch_bytes_ += path.size() + 512;
    auto& watch = watches_[wd];
    watch.identity = identity;
    watch.aliases.insert(path);
    return true;
  }

  bool Watch(const std::string& directory) {
    if (DeadlineExpired())
      return false;
    if (auto it = directories_.find(directory); it != directories_.end()) {
      struct stat current{};
      return lstat(directory.c_str(), &current) == 0 &&
             it->second == std::make_pair(current.st_dev, current.st_ino);
    }
    if (directories_.size() >= 100000)
      return false;
    constexpr uint32_t mask = IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                              IN_MOVED_TO | IN_ATTRIB | IN_MODIFY |
                              IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF;
    int wd =
        inotify_add_watch(events_, directory.c_str(),
                          mask | IN_ONLYDIR | IN_DONT_FOLLOW | IN_MASK_ADD);
    if (wd < 0)
      return false;
    if (!RegisterWatch(wd, directory))
      return false;
    if (mask_witness_ && directory == mask_witness_) {
      int alias_wd = inotify_add_watch(
          events_, directory.c_str(),
          IN_ATTRIB | IN_ONLYDIR | IN_DONT_FOLLOW | IN_MASK_ADD);
      if (alias_wd < 0 || !RegisterWatch(alias_wd, directory))
        return false;
    }
    if (removed_witness_ && directory == removed_witness_) {
      if (inotify_rm_watch(events_, wd) < 0)
        return false;
      int next_wd =
          inotify_add_watch(events_, directory.c_str(),
                            mask | IN_ONLYDIR | IN_DONT_FOLLOW | IN_MASK_ADD);
      if (next_wd < 0 || !RegisterWatch(next_wd, directory))
        return false;
    }
    if (fail_crawl_ && directory == fail_crawl_)
      return false;
    if (expire_crawl_ && directory == expire_crawl_ && deadline_active_)
      deadline_.tv_sec = 0;
    if (crawl_witness_ && directory == crawl_witness_) {
      std::string path = directory + "/monitor-crawl-witness";
      int fd = open(path.c_str(),
                    O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd < 0)
        return false;
      close(fd);
    }
    DIR* stream = opendir(directory.c_str());
    if (!stream)
      return false;
    bool ok = true;
    while (dirent* entry = readdir(stream)) {
      if (DeadlineExpired()) {
        ok = false;
        break;
      }
      if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..") ||
          !strcmp(entry->d_name, ".git"))
        continue;
      std::string path = directory + '/' + entry->d_name;
      struct stat st;
      if (lstat(path.c_str(), &st) < 0) {
        ok = false;
        break;
      }
      if (S_ISDIR(st.st_mode) && !Watch(path)) {
        ok = false;
        break;
      }
    }
    closedir(stream);
    struct stat after{};
    if (ok && (lstat(directory.c_str(), &after) < 0 ||
               watches_.at(wd).identity !=
                   std::make_pair(after.st_dev, after.st_ino)))
      ok = false;
    if (ok && directory.size() + 256 > watch_limit_ - watch_bytes_)
      ok = false;
    if (ok) {
      watch_bytes_ += directory.size() + 256;
      directories_[directory] = std::make_pair(after.st_dev, after.st_ino);
    }
    return ok;
  }

  void Drain() {
    alignas(inotify_event) char buffer[65536];
    for (;;) {
      if (DeadlineExpired())
        return;
      ssize_t n = read(events_, buffer, sizeof(buffer));
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        if (n < 0 && errno != EAGAIN)
          LoseCoverage();
        return;
      }
      cached_request_.clear();
      cached_response_.clear();
      bool prior_event = false;
      for (size_t offset = 0; offset < static_cast<size_t>(n);) {
        if (DeadlineExpired())
          return;
        const auto* event =
            reinterpret_cast<const inotify_event*>(buffer + offset);
        offset += sizeof(*event) + event->len;
        if (event->wd != control_watch_ && !drain_fault_injected_ &&
            !leases_.empty() && prior_event && drain_fault_ &&
            !strcmp(drain_fault_, "event")) {
          drain_fault_injected_ = true;
          deadline_.tv_sec = 0;
        }
        if (DeadlineExpired())
          return;
        if (event->wd != control_watch_)
          prior_event = true;
        if (event->wd == control_watch_) {
          if ((event->mask & IN_CREATE) && event->len && cookie_ == event->name)
            cookie_seen_ = true;
          if ((event->mask &
               (IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)) ||
              !event->len || cookie_ != event->name)
            LoseCoverage();
          continue;
        }
        ++sequence_;
        auto watched = watches_.find(event->wd);
        if (watched == watches_.end() && !(event->mask & IN_Q_OVERFLOW))
          LoseCoverage();
        if (watched != watches_.end()) {
          for (const auto& alias : watched->second.aliases) {
            if (!drain_fault_injected_ && !leases_.empty() && drain_fault_ &&
                !strcmp(drain_fault_, "alias")) {
              drain_fault_injected_ = true;
              deadline_.tv_sec = 0;
            }
            if (DeadlineExpired())
              return;
            std::string path = alias;
            if (event->len && *event->name)
              path += '/' + std::string(event->name);
            journal_bytes_ += path.size() + 32;
            journal_.push_back({sequence_, event->mask, std::move(path)});
            while (journal_.size() > journal_limit_ ||
                   journal_bytes_ > 8 * 1024 * 1024) {
              if (DeadlineExpired())
                return;
              journal_dropped_through_ = journal_.front().sequence;
              journal_bytes_ -= journal_.front().path.size() + 32;
              journal_.pop_front();
            }
          }
        }
        if ((event->mask & IN_ISDIR) &&
            (event->mask & (IN_DELETE | IN_MOVED_FROM)))
          LoseCoverage();
        if (event->mask & (IN_Q_OVERFLOW | IN_UNMOUNT | IN_IGNORED |
                           IN_DELETE_SELF | IN_MOVE_SELF))
          LoseCoverage();
        if ((event->mask & IN_ISDIR) &&
            (event->mask & (IN_CREATE | IN_MOVED_TO))) {
          if (watched == watches_.end()) {
            LoseCoverage();
          } else {
            // Copy aliases incrementally: Watch may extend the registry.
            std::vector<std::string> aliases;
            for (const auto& alias : watched->second.aliases) {
              if (DeadlineExpired())
                return;
              aliases.push_back(alias);
            }
            for (const auto& alias : aliases) {
              if (DeadlineExpired())
                return;
              if (!Watch(alias + '/' + event->name))
                LoseCoverage();
            }
          }
        }
      }
    }
  }

  std::string Snapshot(const std::string& request) {
    std::string_view view(request);
    std::string path, response;
    AppendGraphString("snapshot2", &response);
    AppendGraphString(Checkpoint(), &response);
    while (!view.empty()) {
      if (DeadlineExpired())
        return "fallback";
      if (!ConsumeGraphString(&view, &path) ||
          path.find('\0') != std::string::npos)
        return "fallback";
      std::string absolute =
          path.empty() || path.front() != '/' ? root_ + '/' + path : path;
      char resolved[PATH_MAX];
      if (!realpath(absolute.c_str(), resolved))
        return "fallback";
      // A symlink or .. may cross uncovered namespaces; ordinary validation
      // remains authoritative for those paths, external files and hard links.
      if (absolute != resolved || !Below(absolute, root_))
        return "fallback";
      const auto slash = absolute.rfind('/');
      if (!directories_.count(absolute.substr(0, slash)))
        return "fallback";
      struct stat st;
      if (lstat(absolute.c_str(), &st) < 0 || !S_ISREG(st.st_mode) ||
          st.st_nlink != 1 || !SupportedFilesystem(absolute))
        return "fallback";
      // Inode watches also catch writes through aliases outside this tree.
      constexpr uint32_t mask = IN_ATTRIB | IN_MODIFY | IN_CLOSE_WRITE |
                                IN_DELETE_SELF | IN_MOVE_SELF;
      int inode_watch = inotify_add_watch(events_, absolute.c_str(),
                                          mask | IN_DONT_FOLLOW | IN_MASK_ADD);
      if (inode_watch < 0)
        return "fallback";
      if (!RegisterWatch(inode_watch, absolute)) {
        LoseCoverage();
        return "fallback";
      }
      AppendGraphString(GetFileIdentity(absolute), &response);
      char time[64];
      snprintf(time, sizeof(time), "%.17g", GetTimestampFromStat(st));
      AppendGraphString(time, &response);
      if (response.size() > kLimit)
        return "fallback";
    }
    return response;
  }

  int events_ = -1, socket_ = -1, lock_ = -1;
  int control_fd_ = -1, control_watch_ = -1, mount_fd_ = -1;
  int monitor_namespace_fd_ = -1;
  std::string control_path_, cookie_;
  bool cookie_seen_ = false;
  uint64_t next_lease_ = 0, mount_epoch_ = 0, coverage_generation_ = 1;
  uint64_t reset_count_ = 0;
  struct Lease {
    std::vector<std::string> roots, classes;
    std::string context, identity;
    uint64_t generation;
    ScopedFd ns;
    size_t bytes;
  };
  std::map<std::string, Lease> leases_;
  size_t lease_bytes_ = 0;
  std::deque<JournalEvent> journal_;
  size_t journal_bytes_ = 0, journal_limit_ = 65536;
  uint64_t journal_dropped_through_ = 0;
  bool uncertain_ = false;
  bool mount_fault_injected_ = false;
  bool coverage_fault_injected_ = false;
  bool coverage_empty_fault_injected_ = false;
  // The detached server keeps one environment for all watches and events.
  const char* const conflict_ = getenv("OMKTR_MONITOR_TEST_WD_CONFLICT");
  const char* const mask_witness_ = getenv("OMKTR_MONITOR_TEST_MASK_WITNESS");
  const char* const removed_witness_ =
      getenv("OMKTR_MONITOR_TEST_REMOVED_WATCH");
  const char* const fail_crawl_ = getenv("OMKTR_MONITOR_TEST_FAIL_CRAWL");
  const char* const expire_crawl_ = getenv("OMKTR_MONITOR_TEST_CRAWL_DEADLINE");
  const char* const crawl_witness_ = getenv("OMKTR_MONITOR_TEST_CRAWL_EVENT");
  const char* const drain_fault_ =
      getenv("OMKTR_MONITOR_TEST_DRAIN_INNER_DEADLINE");
  bool drain_fault_injected_ = false;
  bool reset_fault_injected_ = false;
  bool identity_fault_injected_ = false;
  bool deadline_active_ = false;
  timespec deadline_{};
  uint64_t barrier_count_ = 0;
  uint64_t sequence_ = 0;
  std::string root_, instance_, instance_base_, cached_request_,
      cached_response_;
  using IdentityKey = std::pair<dev_t, ino_t>;
  struct DirectoryWatch {
    IdentityKey identity;
    std::set<std::string> aliases;
  };
  std::map<int, DirectoryWatch> watches_;
  size_t watch_bytes_ = 0, watch_limit_ = 32 * 1024 * 1024;
  std::map<std::string, IdentityKey> directories_;
};
}  // namespace

namespace {
bool ParseBatch(std::string_view* view, ChangeBatch* batch) {
  ChangeBatch parsed;
  std::string_view magic;
  uint64_t count;
  if (!ConsumeGraphStringView(view, &magic) || magic != "capsule-batch-v1" ||
      !ConsumeGraphString(view, &parsed.cursor.instance_id) ||
      !CapsuleNumber(view, &parsed.cursor.sequence) ||
      !CapsuleNumber(view, &parsed.cursor.mount_epoch) ||
      !CapsuleNumber(view, &parsed.coverage_generation) ||
      !ConsumeGraphString(view, &parsed.fallback_reason) ||
      !CapsuleNumber(view, &count) || count > 65536)
    return false;
  for (uint64_t i = 0; i < count; ++i) {
    ChangedPath path;
    uint64_t mask;
    if (!CapsuleNumber(view, &path.root_id) ||
        !ConsumeGraphString(view, &path.relative_path) ||
        !CapsuleNumber(view, &mask) || mask > UINT32_MAX ||
        !CapsuleNumber(view, &path.sequence))
      return false;
    path.mask = static_cast<uint32_t>(mask);
    parsed.paths.push_back(std::move(path));
  }
  if (!view->empty())
    return false;
  *batch = std::move(parsed);
  return true;
}
}  // namespace

bool SubscribeForCapsules(const std::vector<std::string>& roots,
                          CoverageLease* lease,
                          ChangeBatch* initial) {
  return SubscribeForCapsules(
      roots, std::vector<std::string>(roots.size(), "namespace"), lease,
      initial);
}

bool SubscribeForCapsules(const std::vector<std::string>& roots,
                          const std::vector<std::string>& path_classes,
                          CoverageLease* lease,
                          ChangeBatch* initial) {
  if (!lease || !initial || roots.empty() || roots.size() > 256 ||
      roots.size() != path_classes.size())
    return false;
  std::string request = "capsule-v1:", response;
  AppendGraphString("capsule-subscribe-v2", &request);
  AppendGraphString(std::to_string(roots.size()), &request);
  for (const auto& root : roots)
    AppendGraphString(root, &request);
  AppendGraphString(std::to_string(path_classes.size()), &request);
  for (const auto& path_class : path_classes)
    AppendGraphString(path_class, &request);
  if (!Request(request, &response))
    return false;
  std::string_view view(response);
  std::string_view magic;
  CoverageLease parsed;
  if (!ConsumeGraphStringView(&view, &magic) || magic != "capsule-lease-v1" ||
      !ConsumeGraphString(&view, &parsed.lease_id) ||
      !ParseBatch(&view, initial))
    return false;
  parsed.roots = roots;
  parsed.path_classes = path_classes;
  parsed.coverage_generation = initial->coverage_generation;
  *lease = std::move(parsed);
  return true;
}

bool ChangesSince(const CoverageLease& lease,
                  const MonitorCursor& cursor,
                  bool synchronize,
                  ChangeBatch* batch) {
  if (!batch)
    return false;
  std::string request = "capsule-v1:", response;
  AppendGraphString("capsule-changes-v1", &request);
  AppendGraphString(lease.lease_id, &request);
  AppendGraphString(cursor.instance_id, &request);
  AppendGraphString(std::to_string(cursor.sequence), &request);
  AppendGraphString(std::to_string(cursor.mount_epoch), &request);
  AppendGraphString(synchronize ? "1" : "0", &request);
  if (!Request(request, &response))
    return false;
  std::string_view view(response);
  ChangeBatch parsed;
  if (!ParseBatch(&view, &parsed) ||
      parsed.cursor.instance_id != cursor.instance_id ||
      parsed.cursor.sequence < cursor.sequence)
    return false;
  uint64_t previous = cursor.sequence;
  for (const auto& path : parsed.paths) {
    if (path.root_id >= lease.roots.size() ||
        path.sequence <= cursor.sequence || path.sequence < previous ||
        path.sequence > parsed.cursor.sequence ||
        !SafeRelativePath(path.relative_path, true))
      return false;
    previous = path.sequence;
  }
  if (parsed.coverage_generation != lease.coverage_generation &&
      parsed.fallback_reason.empty())
    parsed.fallback_reason = "coverage generation changed";
  *batch = std::move(parsed);
  return true;
}

bool ReleaseSubscription(const CoverageLease& lease) {
  std::string request = "capsule-v1:", response;
  AppendGraphString("capsule-release-v1", &request);
  AppendGraphString(lease.lease_id, &request);
  return Request(request, &response) && response == "released";
}

bool CheckMonitorCoverage(const CoverageLease& lease,
                          const std::vector<MonitorDependency>& dependencies,
                          std::vector<MonitorPathCoverage>* coverage) {
  if (!coverage || dependencies.size() > 1024)
    return false;
  std::string request = "capsule-v1:", response;
  AppendGraphString("capsule-coverage-v1", &request);
  AppendGraphString(lease.lease_id, &request);
  AppendGraphString(std::to_string(dependencies.size()), &request);
  for (const auto& dependency : dependencies) {
    if (!SafeDependency(dependency, lease.roots.size()))
      return false;
    AppendGraphString(std::to_string(dependency.root_id), &request);
    AppendGraphString(dependency.relative_path, &request);
  }
  if (!Request(request, &response))
    return false;
  std::string_view view(response);
  std::string_view magic;
  uint64_t count;
  if (!ConsumeGraphStringView(&view, &magic) ||
      magic != "capsule-coverage-v1" || !CapsuleNumber(&view, &count) ||
      count != dependencies.size())
    return false;
  std::vector<MonitorPathCoverage> parsed(count);
  for (auto& path : parsed) {
    if (!ConsumeGraphString(&view, &path.fallback_reason) ||
        path.fallback_reason.empty())
      return false;
  }
  if (!view.empty())
    return false;
  *coverage = std::move(parsed);
  return true;
}

bool BeginMonitorObservation(const CoverageLease& lease,
                             const MonitorCursor& cursor,
                             ObservationInterval* interval) {
  if (!interval)
    return false;
  *interval = ObservationInterval();
  ChangeBatch before;
  if (!ChangesSince(lease, cursor, true, &before)) {
    interval->fallback_reason = "before barrier unavailable";
    return false;
  }
  interval->started = true;
  interval->coverage_generation = before.coverage_generation;
  interval->before_cursor = std::move(before.cursor);
  interval->fallback_reason = std::move(before.fallback_reason);
  interval->prior_changes = std::move(before.paths);
  return true;
}

// Any ancestor relationship is conservatively treated as an intersection:
// an event at a child may change a parent's membership, while an ancestor event
// can change resolution of a descendant. Different roots may alias, so they
// also require ordinary validation rather than assuming disjointness.
bool EndMonitorObservation(const CoverageLease& lease,
                           const std::vector<MonitorDependency>& dependencies,
                           bool complete_dependency_set,
                           ObservationInterval* interval,
                           ChangeBatch* changes) {
  if (!interval || !changes || !interval->started || interval->finished)
    return false;
  interval->finished = true;
  interval->complete_dependency_set = complete_dependency_set;
  if (!ChangesSince(lease, interval->before_cursor, true, changes)) {
    interval->fallback_reason = "after barrier unavailable";
    return false;
  }
  interval->after_cursor = changes->cursor;
  if (changes->coverage_generation != interval->coverage_generation ||
      changes->cursor.mount_epoch != interval->before_cursor.mount_epoch)
    interval->fallback_reason = "observation coverage changed";
  if (!changes->fallback_reason.empty())
    interval->fallback_reason = changes->fallback_reason;
  if (!complete_dependency_set) {
    interval->uncovered = true;
    interval->fallback_reason = "incomplete dependency set";
  }
  for (const auto& dependency : dependencies) {
    if (!SafeDependency(dependency, lease.roots.size())) {
      interval->uncovered = true;
      interval->fallback_reason = "invalid dependency path";
      return false;
    }
    if (!interval->affected)
      interval->affected =
          std::any_of(changes->paths.begin(), changes->paths.end(),
                      [&](const ChangedPath& event) {
                        return event.root_id != dependency.root_id ||
                               PathsIntersect(dependency.relative_path,
                                              event.relative_path);
                      });
  }
  if (interval->affected)
    interval->fallback_reason = "dependency changed during observation";
  std::vector<MonitorPathCoverage> coverage;
  if (!CheckMonitorCoverage(lease, dependencies, &coverage)) {
    interval->uncovered = true;
    interval->fallback_reason = "path coverage unavailable";
    return false;
  }
  for (const auto& path : coverage) {
    interval->path_fallback_reasons.push_back(path.fallback_reason);
    if (path.fallback_reason !=
            "mount and process context coverage unverified" &&
        path.fallback_reason != "class requires strong validation")
      interval->uncovered = true;
    if (!path.fallback_reason.empty() && interval->fallback_reason.empty())
      interval->fallback_reason = path.fallback_reason;
  }
  // Eligibility is checked after the read, and this implementation has no
  // complete continuous context proof. Never grant a retroactive certificate.
  if (interval->fallback_reason.empty())
    interval->fallback_reason = "observation requires ordinary validation";
  return true;
}

bool MonitorSocketPresent() {
  struct stat st;
  return stat(kSocket, &st) == 0 && S_ISSOCK(st.st_mode);
}

int MonitorCommand(const std::string& action) {
  if (action == "start" && !EnsureStateDirectory())
    return 2;
  std::string response;
  if (Request(action == "start" ? "status" : action, &response)) {
    printf("monitor: %s\n", response.c_str());
    return 0;
  }
  if (action != "start") {
    printf("monitor: stopped\n");
    return action == "stop" ? 0 : 1;
  }
  int ready[2];
  if (pipe(ready) < 0)
    return 1;
  pid_t child = fork();
  if (child == 0) {
    close(ready[0]);
    setsid();
    umask(0077);
    // Tests can collect diagnostics from the detached process.
    int diagnostic_fd = -1;
    const char* diagnostic_path = getenv("OMKTR_MONITOR_TEST_LOG_PATH");
    if (diagnostic_path && diagnostic_path[0] == '/') {
      diagnostic_fd =
          open(diagnostic_path,
               O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (diagnostic_fd >= 0)
        dup2(diagnostic_fd, STDERR_FILENO);
    }
    Server server;
    char success = server.Start() ? 1 : 0;
    if (write(ready[1], &success, 1) != 1)
      _exit(1);
    close(ready[1]);
    if (!success)
      _exit(1);
    int null = open("/dev/null", O_RDWR);
    for (int fd : {0, 1})
      dup2(null, fd);
    if (diagnostic_fd < 0)
      dup2(null, STDERR_FILENO);
    if (diagnostic_fd > 2)
      close(diagnostic_fd);
    if (null > 2)
      close(null);
    server.Run();
    if (diagnostic_fd >= 0) {
      fprintf(stderr, "monitor-diagnostics: clean shutdown\n");
      fflush(stderr);
    }
    _exit(0);
  }
  close(ready[1]);
  char success = 0;
  pollfd waiter{ready[0], POLLIN, 0};
  if (child > 0 && poll(&waiter, 1, 30000) > 0) {
    if (read(ready[0], &success, 1) != 1)
      success = 0;
  }
  close(ready[0]);
  printf("monitor: %s\n", success ? "ready" : "could not establish watches");
  return success ? 0 : 1;
}

bool MonitorSnapshot(const std::vector<std::string>& paths,
                     std::vector<std::string>* identities,
                     std::vector<double>* timestamps,
                     std::string* checkpoint) {
  if (!g_flags.GraphOptimizationEnabled("monitor"))
    return false;
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd)))
    return false;
  const std::string prefix = std::string(cwd) + '/';
  std::vector<size_t> covered;
  identities->assign(paths.size(), "");
  timestamps->assign(paths.size(), -1);
  std::string request, response;
  for (size_t i = 0; i < paths.size(); ++i) {
    const std::string& path = paths[i];
    if (!path.empty() &&
        (path.front() != '/' || path.compare(0, prefix.size(), prefix) == 0)) {
      AppendGraphString(path, &request);
      covered.push_back(i);
    } else {
      (*identities)[i] = GetFileIdentity(path);
      (*timestamps)[i] = GetTimestamp(path);
    }
  }
  if (covered.empty())
    return false;
  if (!Request(request, &response))
    return false;
  std::string_view view(response);
  std::string_view magic;
  if (!ConsumeGraphStringView(&view, &magic) || magic != "snapshot2" ||
      !ConsumeGraphString(&view, checkpoint))
    return false;
  for (size_t i : covered) {
    std::string identity, time;
    if (!ConsumeGraphString(&view, &identity) ||
        !ConsumeGraphString(&view, &time))
      return false;
    char* end;
    double stamp = strtod(time.c_str(), &end);
    if (*end)
      return false;
    (*identities)[i] = std::move(identity);
    (*timestamps)[i] = stamp;
  }
  return view.empty();
}

bool MonitorCheckpointValid(const std::string& checkpoint) {
  std::string response;
  return Request("checkpoint:" + checkpoint, &response) && response == "stable";
}
#else
bool SubscribeForCapsules(const std::vector<std::string>&,
                          CoverageLease*,
                          ChangeBatch*) {
  return false;
}
bool SubscribeForCapsules(const std::vector<std::string>&,
                          const std::vector<std::string>&,
                          CoverageLease*,
                          ChangeBatch*) {
  return false;
}
bool ChangesSince(const CoverageLease&,
                  const MonitorCursor&,
                  bool,
                  ChangeBatch*) {
  return false;
}
bool ReleaseSubscription(const CoverageLease&) {
  return false;
}
bool CheckMonitorCoverage(const CoverageLease&,
                          const std::vector<MonitorDependency>&,
                          std::vector<MonitorPathCoverage>*) {
  return false;
}
bool BeginMonitorObservation(const CoverageLease&,
                             const MonitorCursor&,
                             ObservationInterval*) {
  return false;
}
bool EndMonitorObservation(const CoverageLease&,
                           const std::vector<MonitorDependency>&,
                           bool,
                           ObservationInterval*,
                           ChangeBatch*) {
  return false;
}
bool MonitorSocketPresent() {
  return false;
}
int MonitorCommand(const std::string&) {
  fprintf(stderr, "filesystem monitoring requires Linux\n");
  return 2;
}
bool MonitorSnapshot(const std::vector<std::string>&,
                     std::vector<std::string>*,
                     std::vector<double>*,
                     std::string*) {
  return false;
}
bool MonitorCheckpointValid(const std::string&) {
  return false;
}
#endif

namespace {
bool ContinuousAdoptionBatch(const CoverageLease& lease,
                             const MonitorCursor& before,
                             const ChangeBatch& batch) {
  return batch.coverage_generation == lease.coverage_generation &&
         batch.cursor.instance_id == before.instance_id &&
         batch.cursor.mount_epoch == before.mount_epoch &&
         batch.cursor.sequence >= before.sequence &&
         (batch.fallback_reason.empty() ||
          batch.fallback_reason == "class requires strong validation" ||
          batch.fallback_reason ==
              "mount and process context coverage unverified");
}
bool ReceiptNumber(std::string_view* input, uint64_t* value) {
  std::string_view text;
  if (!ConsumeGraphStringView(input, &text) || text.empty() ||
      (text.size() > 1 && text.front() == '0'))
    return false;
  return Number(text, value);
}
bool ReceiptShape(const MonitorChildReceipt& receipt) {
  return !receipt.lease_id.empty() && receipt.lease_id.size() <= 256 &&
         receipt.coverage_generation && !receipt.before.instance_id.empty() &&
         receipt.before.instance_id.size() <= 128 &&
         receipt.before.instance_id == receipt.after.instance_id &&
         receipt.before.mount_epoch == receipt.after.mount_epoch &&
         receipt.after.sequence >= receipt.before.sequence;
}
}  // namespace

bool EncodeMonitorChildReceipt(const MonitorChildReceipt& receipt,
                               std::string* encoded) {
  if (!encoded || !ReceiptShape(receipt))
    return false;
  std::string result;
  for (const auto& field :
       {std::string("monitor-child-receipt-v1"), receipt.lease_id,
        std::to_string(receipt.coverage_generation), receipt.before.instance_id,
        std::to_string(receipt.before.sequence),
        std::to_string(receipt.before.mount_epoch), receipt.after.instance_id,
        std::to_string(receipt.after.sequence),
        std::to_string(receipt.after.mount_epoch)})
    AppendGraphString(field, &result);
  if (result.size() > 4096)
    return false;
  *encoded = std::move(result);
  return true;
}

bool DecodeMonitorChildReceipt(std::string_view input,
                               MonitorChildReceipt* receipt) {
  if (!receipt || input.size() > 4096)
    return false;
  std::string_view schema, lease, before, after;
  MonitorChildReceipt parsed;
  if (!ConsumeGraphStringView(&input, &schema) ||
      schema != "monitor-child-receipt-v1" ||
      !ConsumeGraphStringView(&input, &lease) || lease.size() > 256 ||
      !ReceiptNumber(&input, &parsed.coverage_generation) ||
      !ConsumeGraphStringView(&input, &before) || before.size() > 128 ||
      !ReceiptNumber(&input, &parsed.before.sequence) ||
      !ReceiptNumber(&input, &parsed.before.mount_epoch) ||
      !ConsumeGraphStringView(&input, &after) || after.size() > 128 ||
      !ReceiptNumber(&input, &parsed.after.sequence) ||
      !ReceiptNumber(&input, &parsed.after.mount_epoch) || !input.empty())
    return false;
  parsed.lease_id = lease;
  parsed.before.instance_id = before;
  parsed.after.instance_id = after;
  if (!ReceiptShape(parsed))
    return false;
  *receipt = std::move(parsed);
  return true;
}

MonitorAdoptionFence::~MonitorAdoptionFence() {
  if (owns_lease_) {
    try {
      ReleaseSubscription(lease_);
    } catch (...) {
      // A best-effort subscription release cannot terminate its caller.
    }
  }
}
bool MonitorAdoptionFence::Begin(const std::vector<std::string>& roots,
                                 const std::vector<std::string>& path_classes) {
  if (started_ || owns_lease_)
    return false;
  ChangeBatch initial;
  if (!SubscribeForCapsules(roots, path_classes, &lease_, &initial))
    return false;
  owns_lease_ = true;
  if (!ContinuousAdoptionBatch(lease_, initial.cursor, initial) ||
      !BeginMonitorObservation(lease_, initial.cursor, &interval_)) {
    ReleaseSubscription(lease_);
    owns_lease_ = false;
    return false;
  }
  ChangeBatch before;
  before.cursor = interval_.before_cursor;
  before.coverage_generation = interval_.coverage_generation;
  before.fallback_reason = interval_.fallback_reason;
  if (!ContinuousAdoptionBatch(lease_, initial.cursor, before)) {
    ReleaseSubscription(lease_);
    owns_lease_ = false;
    return false;
  }
  started_ = true;
  return true;
}
void MonitorAdoptionFence::DisownAfterFork() {
  owns_lease_ = false;
}
bool MonitorAdoptionFence::CaptureChildAfterReads(
    MonitorChildReceipt* receipt) const {
  if (!started_ || finished_ || !receipt)
    return false;
  ChangeBatch batch;
  if (!ChangesSince(lease_, interval_.before_cursor, true, &batch) ||
      !ContinuousAdoptionBatch(lease_, interval_.before_cursor, batch))
    return false;
  *receipt = {lease_.lease_id, lease_.coverage_generation,
              interval_.before_cursor, batch.cursor};
  return true;
}
bool MonitorAdoptionFence::FinishAfterChild(
    const MonitorChildReceipt& receipt,
    const std::vector<MonitorDependency>& dependencies,
    bool complete_dependency_set,
    MonitorAdoptionResult* result) {
  if (!started_ || !owns_lease_ || finished_ || !result)
    return false;
  finished_ = true;
  *result = {};
  if (!ReceiptShape(receipt) || receipt.lease_id != lease_.lease_id ||
      receipt.coverage_generation != lease_.coverage_generation ||
      receipt.before.instance_id != interval_.before_cursor.instance_id ||
      receipt.before.sequence != interval_.before_cursor.sequence ||
      receipt.before.mount_epoch != interval_.before_cursor.mount_epoch)
    return false;
  const bool ended =
      EndMonitorObservation(lease_, dependencies, complete_dependency_set,
                            &interval_, &result->changes);
  result->interval = interval_;
  if (!ended ||
      !ContinuousAdoptionBatch(lease_, interval_.before_cursor,
                               result->changes) ||
      receipt.after.sequence > result->changes.cursor.sequence)
    return false;
  // Transport success never authorizes reuse without the strong checks.
  result->ordinary_validation_required = true;
  return true;
}
