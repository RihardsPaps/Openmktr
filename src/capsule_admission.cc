// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_admission.h"

#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <new>

#include "capsule_component_snapshot.h"
#include "fileutil.h"
#include "generation.h"
#include "graph_optimization.h"
#include "scoped_fd.h"
#include "session.h"
#include "stats.h"
#include "strutil.h"

namespace capsule_admission {
bool WaitAtTestBarrier(const char* setting) {
  const char* path = getenv(setting);
  if (!path || !*path)
    return true;
  const auto open_fifo = [&](const char* name) {
    const std::string file = std::string(path) + "/" + name;
    const int fd =
        open(file.c_str(), O_RDWR | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
    struct stat info{};
    if (fd >= 0 && (fstat(fd, &info) != 0 || !S_ISFIFO(info.st_mode))) {
      close(fd);
      return -1;
    }
    return fd;
  };
  const int ready = open_fifo("ready"), proceed = open_fifo("continue");
  bool success = false;
  if (ready >= 0 && proceed >= 0 && write(ready, "r", 1) == 1) {
    struct pollfd input = {proceed, POLLIN, 0};
    char byte;
    success = poll(&input, 1, 5000) == 1 && (input.revents & POLLIN) &&
              read(proceed, &byte, 1) == 1 && byte == 'c';
  }
  if (ready >= 0)
    close(ready);
  if (proceed >= 0)
    close(proceed);
  return success;
}

namespace {
constexpr std::string_view kVersion = "capsule-admission-v12";
constexpr std::string_view kAttemptVersion = "capsule-attempt-v1";
constexpr size_t kSummaryLimit = 8192;
constexpr size_t kAttemptLimit = 32 * 1024;
constexpr size_t kAttemptGroups = 6;
constexpr size_t kEpochLimit = 80;
constexpr size_t kModelStagingLimit = 768 * 1024;
size_t ModelLimit() {
  const char* value = getenv("OMKTR_TEST_MODEL_LIMIT");
  if (!value || !*value)
    return kMiB;
  size_t limit = 0;
  const auto end = value + strlen(value);
  const auto parsed = std::from_chars(value, end, limit);
  return parsed.ec == std::errc() && parsed.ptr == end ? std::min(limit, kMiB)
                                                       : kMiB;
}

using ModelReservationBudget = capsule_arena::ComponentSnapshot::Budget;
const std::shared_ptr<ModelReservationBudget>& ModelBudget() {
  static const auto budget =
      std::make_shared<ModelReservationBudget>(ModelLimit());
  return budget;
}

static_assert(512 * 1024 + 4 * kAttemptLimit + 4 * kSummaryLimit <
              kModelStagingLimit);
static_assert(sizeof(Policy) < kModelStagingLimit);
static_assert(kCalibrationNodes * PATH_MAX <= kCalibrationLimit);
constexpr uint64_t kCountLimit = 200000;
static_assert(Horizon(0) == 1 && Horizon(7) == 8 && Horizon(8) == 8);
static_assert(Pays(12, 0, 10, 0, 0, 1));
static_assert(!Pays(11, 0, 10, 0, 0, 8));
static_assert(Pays(12, 2, 9, 0, 0, 2));
static_assert(ObservedPays(10, 2, 10, 0, 0, 0, 0, 1));
static_assert(!ObservedPays(10, 2, 10, 1, 0, 0, 0, 1));
static_assert(!ObservedPays(kMaxTime, 1, 0, 0, 0, 0, 0, 1));
static_assert(OwnedBudget{kAcceptedLimit, kLedgerLimit, kSidecarLimit,
                          kDraftLimit, kOldOwnerLimit}
                  .Fits());
static_assert(!OwnedBudget{0, 0, 0, kDraftLimit + 1, 0}.Fits());
constexpr std::array<uint64_t Profile::*, 16> kFields = {
    &Profile::nodes,
    &Profile::edges,
    &Profile::preparations,
    &Profile::owned_bytes,
    &Profile::ordinary_ns,
    &Profile::capture_ns,
    &Profile::admission_ns,
    &Profile::refresh_ns,
    &Profile::materialization_ns,
    &Profile::ordinary_materialization_ns,
    &Profile::miss_acquisition_ns,
    &Profile::miss_optional_ns,
    &Profile::horizon,
    &Profile::calibration_cpu_ns,
    &Profile::calibration_wall_ns,
    &Profile::target_scope_class,
};
constexpr std::array<uint64_t, kFields.size()> kLimits = {
    kCountLimit, kCountLimit, kCountLimit, kAcceptedLimit,
    kMaxTime,    kMaxTime,    kMaxTime,    kMaxTime,
    kMaxTime,    kMaxTime,    kMaxTime,    kMaxTime,
    8,           kMaxTime,    kMaxTime,    1,
};
constexpr std::array<uint64_t CaptureSummary::*, 12> kCaptureFields = {
    &CaptureSummary::packet_nodes,
    &CaptureSummary::packet_edges,
    &CaptureSummary::facts,
    &CaptureSummary::boundaries,
    &CaptureSummary::preparations,
    &CaptureSummary::record_wire_bytes,
    &CaptureSummary::graph_nodes,
    &CaptureSummary::graph_edges,
    &CaptureSummary::graph_roots,
    &CaptureSummary::graph_actions,
    &CaptureSummary::graph_observations,
    &CaptureSummary::graph_trace_bytes,
};
constexpr std::array<uint64_t, kCaptureFields.size()> kCaptureLimits = {
    kCountLimit, kCountLimit,    kCountLimit, kCountLimit,
    kCountLimit, kAcceptedLimit, kCountLimit, kCountLimit,
    kCountLimit, kCountLimit,    kCountLimit, kAcceptedLimit,
};

bool SameProfile(const Profile& a, const Profile& b) {
  if (a.epoch != b.epoch || a.attempted != b.attempted ||
      a.ordinary_source_generation != b.ordinary_source_generation ||
      a.ordinary_source_manifest != b.ordinary_source_manifest ||
      a.has_ordinary_source_manifest != b.has_ordinary_source_manifest ||
      a.coverage != b.coverage || a.complete_cost != b.complete_cost ||
      a.checked_capture != b.checked_capture ||
      a.ordinary_clean != b.ordinary_clean)
    return false;
  for (const auto field : kFields)
    if (a.*field != b.*field)
      return false;
  for (const auto field : kCaptureFields)
    if (a.capture.*field != b.capture.*field)
      return false;
  return true;
}

uint64_t Now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

uint64_t ThreadCpu() {
  timespec time{};
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &time))
    return 0;
  return static_cast<uint64_t>(time.tv_sec) * 1000000000 + time.tv_nsec;
}

size_t WorkloadClass(const Profile& profile) {
  const size_t nodes = std::min<uint64_t>(7, profile.nodes / 32);
  const size_t edges = std::min<uint64_t>(7, profile.edges / 32);
  const size_t preparations = std::min<uint64_t>(3, profile.preparations);
  return (nodes * 8 + edges) * 4 + preparations;
}

bool ValidEpoch(std::string_view epoch) {
  if (epoch == "initial" || epoch == "legacy")
    return true;
  return epoch.size() >= 3 && epoch.size() <= kEpochLimit &&
         epoch.substr(0, 2) == "g-" &&
         epoch.find_first_not_of(
             "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-"
             "_") == std::string_view::npos;
}

// This independent cache is deliberately a partial observation: the cost of
// writing it is measured after the record itself and is not folded into the
// persisted sample. It cannot establish complete costs or admission authority.
struct CompletedObservation {
  uint64_t schema = 1;
  uint64_t partial = 1;
  uint64_t key_size = 0, generation_size = 0;
  std::array<char, kCompatibilityLimit> key{};
  std::array<char, kEpochLimit> generation{};
  std::array<uint64_t, 8> manifest{};
  uint64_t nodes = 0, edges = 0, preparations = 0;
  uint64_t ordinary_ns = 0, materialization_ns = 0, capture_ns = 0;
  uint64_t publication_tail_ns = 0;
  uint64_t refresh_ns = 0, optional_miss_ns = 0, observation_read_ns = 0;
  uint64_t checksum = 0;
};
static_assert(sizeof(CompletedObservation) < kSummaryLimit);
static_assert(sizeof(CompletedObservation) ==
              4 * sizeof(uint64_t) + kCompatibilityLimit + kEpochLimit +
                  8 * sizeof(uint64_t) + 10 * sizeof(uint64_t) +
                  sizeof(uint64_t));
static_assert(offsetof(CompletedObservation, checksum) + sizeof(uint64_t) ==
              sizeof(CompletedObservation));

uint64_t ObservationChecksum(const CompletedObservation& sample) {
  return GraphHash({reinterpret_cast<const char*>(&sample),
                    offsetof(CompletedObservation, checksum)});
}

std::array<uint64_t, 8> ObservationIdentity(const struct stat& st) {
#if defined(__APPLE__)
  const auto mt = st.st_mtimespec;
  const auto ct = st.st_ctimespec;
#else
  const auto mt = st.st_mtim;
  const auto ct = st.st_ctim;
#endif
  return {static_cast<uint64_t>(st.st_dev),  static_cast<uint64_t>(st.st_ino),
          static_cast<uint64_t>(st.st_mode), static_cast<uint64_t>(st.st_size),
          static_cast<uint64_t>(mt.tv_sec),  static_cast<uint64_t>(mt.tv_nsec),
          static_cast<uint64_t>(ct.tv_sec),  static_cast<uint64_t>(ct.tv_nsec)};
}

bool ParseObservationIdentity(std::string_view text,
                              std::array<uint64_t, 8>* result) {
  if (!result)
    return false;
  for (size_t i = 0; i < result->size(); ++i) {
    const size_t separator = text.find(':');
    if ((i + 1 == result->size()) != (separator == std::string_view::npos))
      return false;
    const auto field = text.substr(0, separator);
    if (field.empty())
      return false;
    if (i >= 4) {
      int64_t value = 0;
      const auto parsed =
          std::from_chars(field.data(), field.data() + field.size(), value);
      if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size())
        return false;
      (*result)[i] = static_cast<uint64_t>(value);
    } else {
      uint64_t value = 0;
      const auto parsed =
          std::from_chars(field.data(), field.data() + field.size(), value);
      if (parsed.ec != std::errc{} || parsed.ptr != field.data() + field.size())
        return false;
      (*result)[i] = value;
    }
    if (separator != std::string_view::npos)
      text.remove_prefix(separator + 1);
  }
  return true;
}

// Call while holding the generation writer lock or after pinning the checked
// selected advice. The current pointer and manifest must name the same files.
bool ObservationManifest(int root,
                         std::string_view generation,
                         std::array<uint64_t, 8>* identity,
                         bool require_current = true,
                         int* retained_lease = nullptr) {
  if (!identity || !ValidEpoch(generation) || generation == "initial" ||
      generation == "legacy")
    return false;
  if (require_current) {
    char current[kEpochLimit + 1] = {};
    const ssize_t size = readlinkat(root, "current", current, sizeof(current));
    if (size < 0 || std::string_view(current, size) != generation)
      return false;
  }
  char name[kEpochLimit + 1] = {};
  memcpy(name, generation.data(), generation.size());
  const int directory =
      openat(root, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (directory < 0)
    return false;
  ScopedFd owned_directory(directory);
  struct stat directory_stat{}, named_directory{};
  if (fstat(directory, &directory_stat) != 0 ||
      fstatat(root, name, &named_directory, AT_SYMLINK_NOFOLLOW) != 0 ||
      !S_ISDIR(named_directory.st_mode) ||
      directory_stat.st_dev != named_directory.st_dev ||
      directory_stat.st_ino != named_directory.st_ino)
    return false;
  // Historical samples are useful only while their actual source generation
  // remains protected from collection during this validation.
  const int lease =
      require_current ? -1
                      : openat(directory, ".lease",
                               O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  ScopedFd owned_lease(lease);
  struct stat lease_stat{};
  if (!require_current &&
      (lease < 0 || fstat(lease, &lease_stat) != 0 ||
       !S_ISREG(lease_stat.st_mode) || flock(lease, LOCK_SH | LOCK_NB) != 0))
    return false;
  const int manifest = openat(directory, "manifest",
                              O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  ScopedFd owned_manifest(manifest);
  struct stat before{}, named{}, after{};
  const bool valid =
      manifest >= 0 && fstat(manifest, &before) == 0 &&
      S_ISREG(before.st_mode) &&
      fstatat(directory, "manifest", &named, AT_SYMLINK_NOFOLLOW) == 0 &&
      fstat(manifest, &after) == 0 &&
      ObservationIdentity(before) == ObservationIdentity(named) &&
      ObservationIdentity(before) == ObservationIdentity(after) &&
      fstatat(root, name, &named_directory, AT_SYMLINK_NOFOLLOW) == 0 &&
      S_ISDIR(named_directory.st_mode) &&
      directory_stat.st_dev == named_directory.st_dev &&
      directory_stat.st_ino == named_directory.st_ino &&
      (require_current ||
       (fstatat(directory, ".lease", &named, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(named.st_mode) && named.st_dev == lease_stat.st_dev &&
        named.st_ino == lease_stat.st_ino));
  if (valid)
    *identity = ObservationIdentity(before);
  if (valid && retained_lease && lease >= 0)
    *retained_lease = owned_lease.release();
  return valid;
}

constexpr char kObservationName[] = ".admission-observation-v1";
constexpr char kRetainedObservationName[] = ".admission-retained-v1";

bool WriteCompletedObservation(const GenerationTransaction& generation,
                               std::string_view key,
                               const Profile& profile,
                               uint64_t tail_ns,
                               bool retained,
                               uint64_t observation_read_ns) {
  const std::string_view directory(generation.directory());
  const size_t slash = directory.rfind('/');
  const std::string_view name = directory.substr(slash + 1);
  if (slash == std::string_view::npos || !ValidEpoch(name) ||
      name.size() > kEpochLimit || key.empty() ||
      key.size() > kCompatibilityLimit ||
      (!retained &&
       (std::string_view(profile.ordinary_source_generation) != name ||
        !profile.ordinary_clean || !profile.ordinary_ns ||
        !profile.ordinary_materialization_ns)) ||
      (retained && (!profile.checked_capture || !profile.admission_ns ||
                    !profile.refresh_ns || !profile.materialization_ns)) ||
      !tail_ns || observation_read_ns > kMaxTime ||
      !generation.ObservationManifestCurrent())
    return false;
  const int root =
      open(generation.root().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root < 0)
    return false;
  ScopedFd owned_root(root);
  CompletedObservation sample{};
  // Schema 3/4 records were written only with the preactivation manifest
  // identity and the fd-relative publication checks in place.
  sample.schema = retained ? 4 : 3;
  sample.key_size = key.size();
  sample.generation_size = name.size();
  memcpy(sample.key.data(), key.data(), key.size());
  memcpy(sample.generation.data(), name.data(), name.size());
  sample.nodes = profile.nodes;
  sample.edges = profile.edges;
  sample.preparations = profile.preparations;
  sample.ordinary_ns = retained ? profile.admission_ns : profile.ordinary_ns;
  sample.materialization_ns = retained ? profile.materialization_ns
                                       : profile.ordinary_materialization_ns;
  sample.capture_ns = profile.capture_ns;
  sample.publication_tail_ns = tail_ns;
  sample.refresh_ns = retained ? profile.refresh_ns : 0;
  sample.optional_miss_ns = retained ? profile.miss_optional_ns : 0;
  sample.observation_read_ns = observation_read_ns;
  bool valid = ObservationManifest(root, name, &sample.manifest) &&
               generation.ObservationManifestMatches(sample.manifest) &&
               generation.ObservationManifestCurrent();
  sample.checksum = ObservationChecksum(sample);
  char temporary[96];
  int file = -1;
  for (unsigned attempt = 0; valid && attempt < 16 && file < 0; ++attempt) {
    const int length = snprintf(temporary, sizeof(temporary),
                                ".admission-observation-%ld-%u.tmp",
                                static_cast<long>(getpid()), attempt);
    if (length < 0 || static_cast<size_t>(length) >= sizeof(temporary))
      break;
    file = openat(root, temporary,
                  O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file < 0 && errno != EEXIST)
      break;
  }
  if (file < 0)
    return false;
  valid = WriteGraphBytes(
              file, {reinterpret_cast<const char*>(&sample), sizeof(sample)}) &&
          fsync(file) == 0;
  if (close(file) != 0)
    valid = false;
  std::array<uint64_t, 8> manifest{};
  valid = valid && ObservationManifest(root, name, &manifest) &&
          manifest == sample.manifest &&
          generation.ObservationManifestCurrent() &&
          renameat(root, temporary, root,
                   retained ? kRetainedObservationName : kObservationName) == 0;
  if (!valid)
    unlinkat(root, temporary, 0);
  else if (fsync(root) != 0 || !ObservationManifest(root, name, &manifest) ||
           !generation.ObservationManifestMatches(manifest) ||
           !generation.ObservationManifestCurrent()) {
    unlinkat(root, retained ? kRetainedObservationName : kObservationName, 0);
    valid = false;
  }
  return valid;
}

enum class ObservationRead { kMissing, kRejected, kMatched };

ObservationRead ReadCompletedObservation(
    std::string_view advice,
    std::string_view key,
    const Profile& profile,
    const std::array<uint64_t, 8>& checked_current_manifest,
    uint64_t* publication_tail_ns,
    bool retained,
    int* history_lease = nullptr,
    uint64_t* source_capture_ns = nullptr,
    std::array<uint64_t, 8>* source_manifest = nullptr,
    uint64_t* source_read_ns = nullptr) {
  if (!publication_tail_ns || (history_lease && *history_lease != -1))
    return ObservationRead::kRejected;
  *publication_tail_ns = 0;
  const size_t advice_slash = advice.rfind('/');
  if (advice_slash == std::string_view::npos)
    return ObservationRead::kRejected;
  const std::string_view directory = advice.substr(0, advice_slash);
  const size_t directory_slash = directory.rfind('/');
  if (directory_slash == std::string_view::npos || directory_slash >= PATH_MAX)
    return ObservationRead::kRejected;
  const std::string_view current_generation =
      directory.substr(directory_slash + 1);
  const std::string_view generation =
      retained ? current_generation
               : std::string_view(profile.ordinary_source_generation);
  char root_path[PATH_MAX];
  memcpy(root_path, directory.data(), directory_slash);
  root_path[directory_slash] = '\0';
  const int root = open(root_path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root < 0)
    return ObservationRead::kRejected;
  ScopedFd owned_root(root);
  std::array<uint64_t, 8> current_manifest{};
  if (!ObservationManifest(root, current_generation, &current_manifest) ||
      current_manifest != checked_current_manifest)
    return ObservationRead::kRejected;
  const bool historical = !retained && generation != current_generation;
  std::array<uint64_t, 8> source_before{};
  const auto& expected =
      historical ? profile.ordinary_source_manifest : checked_current_manifest;
  int lease = -1;
  if ((historical && !profile.has_ordinary_source_manifest) ||
      (!retained && !history_lease) ||
      !ObservationManifest(root, generation, &source_before, retained,
                           retained ? nullptr : &lease))
    return ObservationRead::kRejected;
  ScopedFd pending_lease(lease);
  if (source_before != expected)
    return ObservationRead::kRejected;
  const int file =
      openat(root, retained ? kRetainedObservationName : kObservationName,
             O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (file < 0) {
    const int error = errno;
    return error == ENOENT ? ObservationRead::kMissing
                           : ObservationRead::kRejected;
  }
  CompletedObservation sample{};
  struct stat before{}, after{}, named{};
  bool valid = fstat(file, &before) == 0 && S_ISREG(before.st_mode) &&
               before.st_nlink == 1 &&
               before.st_size == static_cast<off_t>(sizeof(sample));
  char* bytes = reinterpret_cast<char*>(&sample);
  size_t remaining = sizeof(sample);
  while (valid && remaining) {
    const ssize_t count = HANDLE_EINTR(read(file, bytes, remaining));
    if (count <= 0) {
      valid = false;
      break;
    }
    bytes += count;
    remaining -= static_cast<size_t>(count);
  }
  valid = valid && fstat(file, &after) == 0 &&
          fstatat(root, retained ? kRetainedObservationName : kObservationName,
                  &named, AT_SYMLINK_NOFOLLOW) == 0 &&
          ObservationIdentity(before) == ObservationIdentity(after) &&
          ObservationIdentity(before) == ObservationIdentity(named);
  close(file);
  std::array<uint64_t, 8> manifest{};
  valid =
      valid && sample.schema == (retained ? 4u : 3u) && sample.partial == 1 &&
      sample.key_size <= sample.key.size() &&
      sample.generation_size <= sample.generation.size() &&
      std::string_view(sample.key.data(), sample.key_size) == key &&
      std::string_view(sample.generation.data(), sample.generation_size) ==
          generation &&
      sample.checksum == ObservationChecksum(sample) &&
      (retained ||
       (profile.ordinary_clean &&
        std::string_view(profile.ordinary_source_generation) == generation)) &&
      sample.nodes == profile.nodes && sample.edges == profile.edges &&
      sample.preparations == profile.preparations &&
      sample.ordinary_ns ==
          (retained ? profile.admission_ns : profile.ordinary_ns) &&
      sample.materialization_ns ==
          (retained ? profile.materialization_ns
                    : profile.ordinary_materialization_ns) &&
      sample.capture_ns <= kMaxTime &&
      ((!retained && generation != current_generation) ||
       sample.capture_ns == profile.capture_ns) &&
      sample.refresh_ns == (retained ? profile.refresh_ns : 0) &&
      sample.optional_miss_ns == (retained ? profile.miss_optional_ns : 0) &&
      sample.observation_read_ns <= kMaxTime &&
      (!retained || (profile.checked_capture && sample.refresh_ns)) &&
      sample.ordinary_ns && sample.materialization_ns &&
      sample.publication_tail_ns && sample.publication_tail_ns <= kMaxTime &&
      ObservationManifest(root, generation, &manifest, retained) &&
      manifest == source_before && manifest == expected &&
      manifest == sample.manifest &&
      ObservationManifest(root, current_generation, &current_manifest) &&
      current_manifest == checked_current_manifest;
  if (valid && !retained)
    *history_lease = pending_lease.release();
  if (valid)
    *publication_tail_ns = sample.publication_tail_ns;
  if (valid && source_capture_ns)
    *source_capture_ns = sample.capture_ns;
  if (valid && source_read_ns)
    *source_read_ns = sample.observation_read_ns;
  if (valid && source_manifest)
    *source_manifest = source_before;
  return valid ? ObservationRead::kMatched : ObservationRead::kRejected;
}

bool ReadPrefix(std::string_view* bytes,
                std::string_view* recorded_key,
                std::string_view* epoch,
                const char** reset) {
  std::string_view version;
  if (!ConsumeGraphStringView(bytes, &version))
    return false;
  if (version != kVersion) {
    *reset = "capsule.admission.reset_policy_version";
    return false;
  }
  return ConsumeGraphStringView(bytes, recorded_key) &&
         !recorded_key->empty() &&
         recorded_key->size() <= kCompatibilityLimit &&
         ConsumeGraphStringView(bytes, epoch) && ValidEpoch(*epoch);
}

bool ReadMarkers(std::string_view text, std::bitset<kModelClasses>* markers) {
  if (text.size() != kModelClasses ||
      text.find_first_not_of("01") != std::string_view::npos)
    return false;
  for (size_t i = 0; i < kModelClasses; ++i)
    markers->set(i, text[kModelClasses - 1 - i] == '1');
  return true;
}

struct Attempts {
  std::string_view epoch, key;
  std::bitset<kModelClasses> markers;
};

bool WriteAttempts(const std::string& root,
                   const std::string& path,
                   std::string_view payload) {
  const auto bytes = EncodeGraphCache(payload, GraphDigest(payload));
  const std::string temporary = path + ".next";
  if (unlink(temporary.c_str()) != 0 && errno != ENOENT)
    return false;
  int fd =
      open(temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  if (fd < 0)
    return false;
  bool valid = WriteGraphBytes(fd, bytes) && fsync(fd) == 0;
  if (close(fd) != 0)
    valid = false;
  if (valid)
    valid = rename(temporary.c_str(), path.c_str()) == 0;
  if (!valid) {
    unlink(temporary.c_str());
    return false;
  }
  fd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0)
    return false;
  valid = fsync(fd) == 0;
  close(fd);
  return valid;
}

bool LoadAttempts(const std::string& path,
                  std::string* bytes,
                  std::array<Attempts, kAttemptGroups>* groups,
                  size_t* count) {
  struct stat metadata;
  if (lstat(path.c_str(), &metadata) != 0)
    return errno == ENOENT;
  if (!S_ISREG(metadata.st_mode) || metadata.st_nlink != 1 ||
      !ReadGraphCache(path, bytes, nullptr, nullptr, kAttemptLimit))
    return false;
  std::string_view remaining(*bytes), version;
  if (!ConsumeGraphStringView(&remaining, &version) ||
      version != kAttemptVersion)
    return false;
  while (!remaining.empty()) {
    if (*count == groups->size())
      return false;
    auto& group = (*groups)[(*count)++];
    std::string_view markers;
    if (!ConsumeGraphStringView(&remaining, &group.epoch) ||
        !ValidEpoch(group.epoch) ||
        !ConsumeGraphStringView(&remaining, &group.key) || group.key.empty() ||
        group.key.size() > kCompatibilityLimit ||
        !ConsumeGraphStringView(&remaining, &markers) ||
        !ReadMarkers(markers, &group.markers) || group.markers.none())
      return false;
    for (size_t i = 0; i + 1 < *count; ++i)
      if ((*groups)[i].epoch == group.epoch && (*groups)[i].key == group.key)
        return false;
  }
  return true;
}

bool Decode(std::string_view bytes,
            std::string_view key,
            Profile* profile,
            const char** reset) {
  std::string_view recorded_key, epoch;
  if (!ReadPrefix(&bytes, &recorded_key, &epoch, reset))
    return false;
  if (recorded_key != key) {
    for (const char* field : {"capsule.admission.changed_store_schema",
                              "capsule.admission.changed_workspace",
                              "capsule.admission.changed_runtime",
                              "capsule.admission.changed_options",
                              "capsule.admission.changed_demand",
                              "capsule.admission.changed_environment",
                              "capsule.admission.changed_workspace_owner",
                              "capsule.admission.changed_workspace_owner",
                              "capsule.admission.changed_workspace_owner"}) {
      std::string_view prior, current;
      if (!ConsumeGraphStringView(&recorded_key, &prior) ||
          !ConsumeGraphStringView(&key, &current))
        return false;
      if (prior != current) {
        RecordStatCounter(field);
        *reset = "capsule.admission.reset_compatibility";
        break;
      }
    }
    return false;
  }
  const auto read_number = [&](uint64_t* result, uint64_t limit) {
    std::string_view field;
    if (!ConsumeGraphStringView(&bytes, &field) || field.empty() ||
        (field.size() > 1 && field.front() == '0'))
      return false;
    const auto parsed =
        std::from_chars(field.data(), field.data() + field.size(), *result);
    return parsed.ec == std::errc() &&
           parsed.ptr == field.data() + field.size() && *result <= limit;
  };
  Profile result;
  for (size_t i = 0; i < kFields.size(); ++i)
    if (!read_number(&(result.*kFields[i]), kLimits[i]))
      return false;
  for (size_t i = 0; i < kCaptureFields.size(); ++i)
    if (!read_number(&(result.capture.*kCaptureFields[i]), kCaptureLimits[i]))
      return false;
  std::string_view ordinary_source, ordinary_manifest;
  if (!ConsumeGraphStringView(&bytes, &ordinary_source) ||
      ordinary_source.size() > kEpochLimit ||
      !ConsumeGraphStringView(&bytes, &ordinary_manifest) ||
      (!ordinary_manifest.empty() &&
       !ParseObservationIdentity(ordinary_manifest,
                                 &result.ordinary_source_manifest)))
    return false;
  result.has_ordinary_source_manifest = !ordinary_manifest.empty();
  if (result.horizon == 0 || bytes.size() != 4 + kModelClasses ||
      bytes.find_first_not_of("01") != std::string_view::npos)
    return false;
  result.coverage = bytes[0] == '1';
  result.complete_cost = bytes[1] == '1';
  result.checked_capture = bytes[2] == '1';
  result.ordinary_clean = bytes[3] == '1';
  if ((result.ordinary_clean &&
       (ordinary_source.size() < 3 || ordinary_source.substr(0, 2) != "g-" ||
        !ValidEpoch(ordinary_source))) ||
      (!result.ordinary_clean &&
       (!ordinary_source.empty() || result.has_ordinary_source_manifest)))
    return false;
  result.ordinary_source_generation.assign(ordinary_source);
  if (!ReadMarkers(bytes.substr(4), &result.attempted))
    return false;
  result.epoch.assign(epoch);
  *profile = result;
  return true;
}
}  // namespace

// Calibration markers live in a mapped, precharged table. The table tracks
// attempt identity only; it does not certify complete memory or cost coverage.
struct Policy::ModelState {
  explicit ModelState(
      std::shared_ptr<capsule_arena::MappedReservationMemoryResource> resource)
      : resource(std::move(resource)) {}
  void Reset() { entries.fill(false); }
  void Load(const std::bitset<kModelClasses>& bits) {
    for (size_t i = 0; i < entries.size(); ++i)
      entries[i] = bits.test(i);
  }
  void Merge(const std::bitset<kModelClasses>& bits) {
    for (size_t i = 0; i < entries.size(); ++i)
      entries[i] = entries[i] || bits.test(i);
  }
  bool Test(size_t index) const { return entries[index]; }
  void Set(size_t index) { entries[index] = true; }
  std::bitset<kModelClasses> Snapshot() const {
    std::bitset<kModelClasses> result;
    for (size_t i = 0; i < entries.size(); ++i)
      result.set(i, entries[i]);
    return result;
  }
  std::shared_ptr<capsule_arena::MappedReservationMemoryResource> resource;
  std::array<bool, kModelClasses> entries{};
};

Policy::~Policy() {
  if (ordinary_history_lease_ >= 0)
    close(ordinary_history_lease_);
}

bool Policy::Begin(const std::string& store,
                   std::string_view key,
                   bool forced,
                   bool nonresident) {
  forced_ = forced;
  model_.reset();
  key_.clear();
  if (ordinary_history_lease_ >= 0)
    close(ordinary_history_lease_);
  ordinary_history_lease_ = -1;
  ordinary_observation_tail_ns_ = 0;
  ordinary_observation_capture_ns_ = 0;
  ordinary_observation_read_ns_ = 0;
  retained_observation_read_ns_ = 0;
  retained_measurement_ = {};
  retained_sample_bound_ = false;
  ordinary_observation_matched_ = false;
  observed_ordinary_manifest_ = {};
  const auto decline = [forced](const char* reason) {
    RecordStatCounter(reason);
    if (!forced)
      RecordStatCounter("capsule.admission.skipped_acquisition");
    return false;
  };
  if (key.empty() || key.size() > kCompatibilityLimit ||
      store.size() > PATH_MAX)
    return decline("capsule.admission.reset_key_budget");
  try {
    // The model's one MiB ceiling is shared between all live model owners.
    // A ticket covers allocator bookkeeping; mapped pages are charged before
    // allocation and stay charged until the last owner releases the resource.
    const auto& model_budget = ModelBudget();
    auto ticket = model_budget->ReserveExact(4096);
    if (!ticket)
      return decline("capsule.admission.model_capacity_refused");
    auto resource =
        capsule_arena::MappedReservationMemoryResource::Create(ticket, kMiB);
    model_ = std::allocate_shared<ModelState>(
        capsule_arena::SharedResourceAllocator<ModelState>(resource), resource);
    RecordStatMaximum("capsule.admission.model_registered_reserved_bytes",
                      model_budget->retained_bytes());
    store_ = store;
    key_ = key;
    OwnedBudget reserve;
    reserve.sidecars = kMiB;
    if (!reserve.Fits())
      return decline("capsule.admission.refused_budget");
    const std::string root = ReadGenerationAdvicePath(store);
    const std::string sidecar = root + ".chunk-paged-admission";
    std::string bytes;
    GraphCacheIo io;
    if (!ReadGraphCache(sidecar, &bytes, nullptr, &io, kSummaryLimit) ||
        !(owner_ = PinCommittedGenerationPage(sidecar, io.file_identity)))
      return decline("capsule.admission.reset_no_checked_summary");
    RecordStatCounter("capsule.admission.summary_read_bytes", io.read_bytes);
    const char* reset = "capsule.admission.reset_invalid_summary";
    if (!Decode(bytes, key, &previous_, &reset))
      return decline(reset);
    std::array<uint64_t, 8> checked_current_manifest{};
    const uint64_t owner_start = Now();
    const bool checked_observation_owner =
        nonresident &&
        ParseObservationIdentity(CheckedArtifactGenerationManifest(
                                     sidecar, io.file_identity, owner_),
                                 &checked_current_manifest);
    const uint64_t owner_end = Now();
    const uint64_t owner_ns = nonresident && owner_end >= owner_start &&
                                      owner_end - owner_start <= kMaxTime
                                  ? owner_end - owner_start
                                  : 0;
    if (checked_observation_owner) {
      const uint64_t started = Now();
      const auto observation = ReadCompletedObservation(
          root, key, previous_, checked_current_manifest,
          &ordinary_observation_tail_ns_, false, &ordinary_history_lease_,
          &ordinary_observation_capture_ns_, &observed_ordinary_manifest_);
      ordinary_observation_matched_ = observation == ObservationRead::kMatched;
      const uint64_t finished = Now();
      const uint64_t ordinary_read =
          finished >= started && finished - started <= kMaxTime
              ? finished - started
              : 0;
      ordinary_observation_read_ns_ =
          owner_ns <= kMaxTime - ordinary_read ? owner_ns + ordinary_read : 0;
      try {
        RecordStatCounter("capsule.admission.observation_owner_check_ns",
                          owner_ns);
        RecordStatCounter("capsule.admission.observation_read_ns",
                          ordinary_observation_read_ns_);
        if (observation == ObservationRead::kMatched)
          RecordStatCounter("capsule.admission.observation_matched_tail_ns",
                            ordinary_observation_tail_ns_);
        if (observation == ObservationRead::kMatched)
          RecordStatCounter("capsule.admission.observation_seed_capture_ns",
                            ordinary_observation_capture_ns_);
        if (observation == ObservationRead::kMatched &&
            ordinary_history_lease_ >= 0)
          RecordStatCounter("capsule.admission.observation_history_leased");
        RecordStatCounter(observation == ObservationRead::kMatched
                              ? "capsule.admission.observation_matched"
                          : observation == ObservationRead::kMissing
                              ? "capsule.admission.observation_missing"
                              : "capsule.admission.observation_rejected");
      } catch (...) {
      }
      uint64_t retained_tail = 0, retained_source_read = 0;
      const uint64_t retained_start = Now();
      const auto retained = ReadCompletedObservation(
          root, key, previous_, checked_current_manifest, &retained_tail, true,
          nullptr, nullptr, nullptr, &retained_source_read);
      const uint64_t retained_end = Now();
      retained_observation_read_ns_ =
          retained_end >= retained_start &&
                  retained_end - retained_start <= kMaxTime
              ? retained_end - retained_start
              : 0;
      if (retained == ObservationRead::kMatched) {
        retained_measurement_ = {
            previous_.admission_ns,       previous_.refresh_ns,
            previous_.materialization_ns, previous_.capture_ns,
            previous_.miss_optional_ns,   retained_tail,
            retained_source_read,         true};
      }
      try {
        RecordStatCounter(
            retained == ObservationRead::kMatched
                ? "capsule.admission.retained_observation_matched"
            : retained == ObservationRead::kMissing
                ? "capsule.admission.retained_observation_missing"
                : "capsule.admission.retained_observation_rejected");
        if (retained == ObservationRead::kMatched) {
          RecordStatCounter("capsule.admission.retained_observation_tail_ns",
                            retained_tail);
          RecordStatCounter(
              "capsule.admission.retained_observation_admission_ns",
              previous_.admission_ns);
          RecordStatCounter("capsule.admission.retained_observation_refresh_ns",
                            previous_.refresh_ns);
          RecordStatCounter(
              "capsule.admission.retained_observation_materialization_ns",
              previous_.materialization_ns);
          RecordStatCounter("capsule.admission.retained_observation_capture_ns",
                            previous_.capture_ns);
          RecordStatCounter("capsule.admission.retained_observation_miss_ns",
                            previous_.miss_optional_ns);
          RecordStatCounter(
              "capsule.admission.retained_observation_previous_read_ns",
              retained_source_read);
        }
        RecordStatCounter("capsule.admission.retained_observation_read_ns",
                          retained_observation_read_ns_);
      } catch (...) {
      }
    } else if (nonresident) {
      RecordStatCounter("capsule.admission.observation_owner_refused");
    }
    source_generation_ =
        std::filesystem::path(root).parent_path().filename().string();
    current_.horizon = Horizon(previous_.horizon);
    model_->Load(previous_.attempted);
    if (forced)
      return true;
    if (previous_.nodes <= kCalibrationNodes && previous_.preparations == 0)
      return decline("capsule.admission.ordinary_cheap");
    // The serialized bits cannot establish the still-missing shared owner and
    // complete cost receipts on their own.
    return decline("capsule.admission.refused_unknown_ownership");
  } catch (const std::bad_alloc&) {
    return decline("capsule.admission.refused_allocation");
  }
}

std::optional<size_t> Policy::OwnedCapacityBound(size_t limit) const {
  if (owner_)
    return {};
  size_t total = 0;
  if (model_) {
    const size_t model_bytes = model_->resource->reserved_bytes();
    if (model_bytes > limit)
      return {};
    total = model_bytes;
  }
  const auto charge = [&](const std::string& value) {
    constexpr size_t kAllowance = 128;
    if (kAllowance > limit - total ||
        value.capacity() > limit - total - kAllowance)
      return false;
    total += value.capacity() + kAllowance;
    return true;
  };
  if (!charge(key_) || !charge(store_) || !charge(source_generation_))
    return {};
  for (const Profile* profile : {&previous_, &current_, &candidate_source_})
    if (!charge(profile->epoch) || !charge(profile->ordinary_source_generation))
      return {};
  return total;
}

size_t Policy::ProcessModelMarkerBytes() {
  return ModelBudget()->retained_bytes();
}

void Policy::BeginAcquisition() {
  acquisition_attempted_ = true;
  admission_start_ = Now();
}

void Policy::EndAcquisition() {
  current_.admission_ns = std::min(Now() - admission_start_, kMaxTime);
}

void Policy::BeginMaterialization() {
  materialization_start_ = Now();
}

void Policy::EndMaterialization() {
  auto& total = tentative_reuse_ ? current_.materialization_ns
                                 : current_.ordinary_materialization_ns;
  total += std::min(Now() - materialization_start_, kMaxTime - total);
}

void Policy::BeginResolution() {
  if (!has_graph_)
    resolution_start_ = Now();
}

void Policy::EndResolution() {
  if (has_graph_)
    return;
  const auto elapsed = std::min(Now() - resolution_start_, kMaxTime);
  (tentative_reuse_ ? current_.refresh_ns : current_.ordinary_ns) = elapsed;
  if (!tentative_reuse_ && !acquisition_attempted_)
    current_.ordinary_clean = true;
  if (acquisition_attempted_ && !tentative_reuse_) {
    current_.miss_acquisition_ns = current_.admission_ns;
    current_.admission_ns = 0;
    RecordStatCounter("capsule.admission.acquisition_miss");
  }
}

void Policy::BeginOptionalResolution() {
  optional_resolution_start_ = Now();
}

void Policy::EndOptionalResolution(bool accepted) {
  const auto elapsed = std::min(Now() - optional_resolution_start_, kMaxTime);
  if (accepted) {
    tentative_reuse_ = true;
    current_.refresh_ns = elapsed;
  } else {
    current_.miss_optional_ns = elapsed;
    RecordStatCounter("capsule.admission.optional_miss_ns", elapsed);
  }
}

void Policy::Graph(size_t nodes,
                   size_t edges,
                   size_t preparation_complexity,
                   bool empty_target_scope) {
  if (has_graph_)
    return;
  has_graph_ = true;
  current_.nodes = std::min<uint64_t>(nodes, kCountLimit);
  current_.edges = std::min<uint64_t>(edges, kCountLimit);
  current_.preparations =
      std::min<uint64_t>(preparation_complexity, kCountLimit);
  current_.target_scope_class = empty_target_scope ? 1 : 0;
  if (WorkloadClass(previous_) == WorkloadClass(current_)) {
    current_.calibration_cpu_ns = previous_.calibration_cpu_ns;
    current_.calibration_wall_ns = previous_.calibration_wall_ns;
  }
}

bool Policy::BeginCalibration(const GenerationTransaction& generation) {
  if (!active() || !has_graph_ || !model_)
    return false;
  try {
    const std::string name =
        std::string(Basename(store_)) + ".chunk-paged-admission";
    std::string selected, bytes;
    if (!generation.LatestAdvice(name, kSummaryLimit, &selected, &bytes)) {
      RecordStatCounter("capsule.admission.calibration_refused_previous");
      return false;
    }
    std::string_view latest_key, latest_epoch;
    const char* invalid = nullptr;
    std::string_view prefix(bytes);
    const bool has_epoch =
        ReadPrefix(&prefix, &latest_key, &latest_epoch, &invalid);
    if (!bytes.empty() && !has_epoch &&
        (!invalid || std::string_view(invalid) !=
                         "capsule.admission.reset_policy_version")) {
      RecordStatCounter("capsule.admission.calibration_refused_previous");
      return false;
    }
    current_.horizon = 1;
    model_->Reset();
    if (current_.ordinary_clean) {
      const auto source = std::string(Basename(generation.directory()));
      if (source.size() < 3 || source.compare(0, 2, "g-") != 0 ||
          !ValidEpoch(source))
        current_.ordinary_clean = false;
      else
        current_.ordinary_source_generation = source;
    }
    const std::string_view predecessor = selected.empty()
                                             ? std::string_view("initial")
                                             : std::string_view(selected);
    current_.epoch.assign(predecessor);
    if (has_epoch && latest_key == key_) {
      Profile latest;
      if (!Decode(bytes, key_, &latest, &invalid)) {
        current_.epoch.clear();
        RecordStatCounter("capsule.admission.calibration_refused_previous");
        return false;
      }
      current_.epoch = latest.epoch;
      current_.horizon = Horizon(latest.horizon);
      model_->Load(latest.attempted);
      const bool same_selected = source_generation_.size() > 2 &&
                                 source_generation_.compare(0, 2, "g-") == 0 &&
                                 selected == source_generation_;
      const bool comparable =
          same_selected && SameProfile(previous_, latest) &&
          current_.target_scope_class == 1 && latest.target_scope_class == 1 &&
          latest.checked_capture && latest.nodes > 64 &&
          ((latest.capture.packet_nodes && latest.capture.record_wire_bytes) ||
           (latest.capture.graph_nodes && latest.capture.graph_trace_bytes));
      if (comparable) {
        candidate_source_ = latest;
        retained_sample_bound_ = retained_measurement_.matched;
        if (ordinary_observation_matched_) {
          candidate_source_.ordinary_source_manifest =
              observed_ordinary_manifest_;
          candidate_source_.has_ordinary_source_manifest = true;
        }
        imported_class_ = true;
        imported_ordinary_ =
            ordinary_observation_matched_ && tentative_reuse_ &&
            latest.ordinary_clean && latest.ordinary_ns &&
            latest.ordinary_materialization_ns && current_.admission_ns &&
            current_.refresh_ns && current_.materialization_ns;
      }
      if (same_selected && ordinary_observation_matched_ &&
          current_.target_scope_class == 1 && latest.target_scope_class == 1 &&
          !latest.checked_capture && latest.ordinary_clean &&
          latest.ordinary_source_generation == selected && !tentative_reuse_ &&
          latest.nodes > kCalibrationNodes && latest.nodes == current_.nodes &&
          latest.edges == current_.edges &&
          latest.preparations == current_.preparations && latest.ordinary_ns &&
          latest.ordinary_materialization_ns) {
        candidate_source_ = latest;
        candidate_source_.ordinary_source_manifest =
            observed_ordinary_manifest_;
        candidate_source_.has_ordinary_source_manifest = true;
        imported_clean_seed_ = true;
      }
    }
    const std::string path = generation.root() + "/.admission-attempts";
    std::string journal;
    std::array<Attempts, kAttemptGroups> groups;
    size_t count = 0;
    if (!LoadAttempts(path, &journal, &groups, &count)) {
      current_.epoch.clear();
      RecordStatCounter("capsule.admission.calibration_refused_journal");
      return false;
    }
    // An omitted detailed profile cannot establish that an attempted class
    // belongs to an older compatibility epoch.
    for (size_t i = 0; !has_epoch && i < count; ++i)
      if (groups[i].key == key_)
        model_->Merge(groups[i].markers);
    auto end = std::remove_if(
        groups.begin(), groups.begin() + count, [&](const Attempts& group) {
          return group.epoch != predecessor && group.epoch != latest_epoch &&
                 (has_epoch || group.key != key_);
        });
    auto group = std::find_if(groups.begin(), end, [&](const Attempts& item) {
      return item.epoch == current_.epoch && item.key == key_;
    });
    if (group != end)
      model_->Merge(group->markers);
    if (forced_ || acquisition_attempted_ || tentative_reuse_ ||
        (current_.nodes <= kCalibrationNodes && current_.preparations == 0) ||
        FilesystemEffectsActive())
      return false;
    const size_t workload = WorkloadClass(current_);
    if (model_->Test(workload))
      return false;
    if (group == end) {
      if (end == groups.end()) {
        RecordStatCounter("capsule.admission.calibration_refused_markers");
        return false;
      }
      *end++ = {current_.epoch, key_, {}};
    }
    group->markers.set(workload);
    size_t reserved = 0;
    for (auto entry = groups.begin(); entry != end; ++entry)
      reserved += entry->markers.count();
    if (reserved > kModelClasses) {
      RecordStatCounter("capsule.admission.calibration_refused_markers");
      return false;
    }
    calibration_cpu_start_ = ThreadCpu();
    if (!calibration_cpu_start_)
      return false;
    calibration_wall_start_ = Now();
    std::string payload;
    AppendGraphString(kAttemptVersion, &payload);
    for (auto entry = groups.begin(); entry != end; ++entry) {
      AppendGraphString(entry->epoch, &payload);
      AppendGraphString(entry->key, &payload);
      AppendGraphString(entry->markers.to_string(), &payload);
    }
    if (payload.size() > kAttemptLimit ||
        !WriteAttempts(generation.root(), path, payload)) {
      RecordStatCounter("capsule.admission.calibration_refused_journal");
      EndCalibration();
      return false;
    }
    model_->Set(workload);
    RecordStatCounter("capsule.admission.calibration_reserved");
    RecordStatCounter("capsule.admission.calibration_attempt");
    return true;
  } catch (const std::bad_alloc&) {
    current_.epoch.clear();
    RecordStatCounter("capsule.admission.calibration_refused_journal");
    return false;
  }
}

bool Policy::CalibrateNode(const std::string& path) {
  if (calibration_nodes_ == kCalibrationNodes || FilesystemEffectsActive())
    return false;
  const auto cpu = ThreadCpu();
  if (cpu < calibration_cpu_start_ ||
      cpu - calibration_cpu_start_ >= kCalibrationDeadline ||
      Now() - calibration_wall_start_ >= kCalibrationDeadline)
    return false;
  ++calibration_nodes_;
  if (path.size() >= PATH_MAX ||
      path.size() + 1 > kCalibrationLimit - calibration_bytes_)
    return true;
  calibration_bytes_ += path.size() + 1;
  // Adoption also needs fresh output kinds. Keep these sample reads out of
  // regeneration dependencies and the complete refresh estimate.
  struct stat metadata;
  const bool present = stat(path.c_str(), &metadata) == 0;
  ++calibration_probes_;
  calibration_present_ += present;
  return true;
}

void Policy::EndCalibration() {
  const auto cpu = ThreadCpu();
  current_.calibration_cpu_ns =
      cpu >= calibration_cpu_start_
          ? std::min(cpu - calibration_cpu_start_, kMaxTime)
          : 0;
  if (!cpu)
    RecordStatCounter("capsule.admission.calibration_clock_failed");
  current_.calibration_wall_ns =
      std::min(Now() - calibration_wall_start_, kMaxTime);
  RecordStatCounter("capsule.admission.calibration_nodes", calibration_nodes_);
  RecordStatCounter("capsule.admission.calibration_probes",
                    calibration_probes_);
  RecordStatCounter("capsule.admission.calibration_present",
                    calibration_present_);
  RecordStatCounter("capsule.admission.calibration_probe_bytes",
                    calibration_bytes_);
  RecordStatCounter("capsule.admission.calibration_cpu_ns",
                    current_.calibration_cpu_ns);
  RecordStatCounter("capsule.admission.calibration_wall_ns",
                    current_.calibration_wall_ns);
  if (current_.calibration_cpu_ns > kCalibrationDeadline)
    RecordStatCounter("capsule.admission.calibration_cpu_overshoot_ns",
                      current_.calibration_cpu_ns - kCalibrationDeadline);
  if (current_.calibration_wall_ns > kCalibrationDeadline)
    RecordStatCounter("capsule.admission.calibration_wall_overshoot_ns",
                      current_.calibration_wall_ns - kCalibrationDeadline);
  if (current_.calibration_cpu_ns > kCalibrationDeadline ||
      current_.calibration_wall_ns > kCalibrationDeadline)
    RecordStatCounter("capsule.admission.calibration_deadline_overshoot");
}

void Policy::BeginCapture() {
  capture_start_ = Now();
}

void Policy::EndCapture(const CaptureSummary* summary) {
  current_.capture_ns = std::min(Now() - capture_start_, kMaxTime);
  if (summary) {
    current_.capture = *summary;
    current_.checked_capture = true;
  }
}

void Policy::BeginPublicationTail() {
  publication_tail_start_ = active() ? Now() : 0;
}

void Policy::CompletePublicationTail(const GenerationTransaction& generation,
                                     bool nonresident) {
  if (!publication_tail_start_)
    return;
  const uint64_t end = Now();
  const bool clock_valid = end >= publication_tail_start_ &&
                           end - publication_tail_start_ <= kMaxTime;
  const uint64_t elapsed =
      end >= publication_tail_start_
          ? std::min(end - publication_tail_start_, kMaxTime)
          : 0;
  publication_tail_start_ = 0;
  // Diagnostics must not turn an already published generation into a failed
  // request. This is an invocation-wide observation, not component authority.
  try {
    RecordStatCounter("capsule.admission.publication_tail_ns", elapsed);
    RecordStatCounter("capsule.admission.publication_completed");
    RecordStatCounter(
        finalized_whole_reuse_ ? "capsule.admission.publication_whole_reuse"
        : tentative_reuse_     ? "capsule.admission.publication_unqualified"
                               : "capsule.admission.publication_ordinary");
  } catch (...) {
  }
  // A successful nonresident ordinary or finalized whole-reuse request may
  // produce a partial record. Its write/sync cost is observed separately.
  if (!clock_valid || !nonresident || !summary_staged_ ||
      (tentative_reuse_ ? !finalized_whole_reuse_ : !current_.ordinary_clean))
    return;
  // Start at the tail boundary, so this also includes the diagnostic work
  // between completion and the actual cache write.
  const uint64_t write_start = end;
  bool written = false;
  try {
    if (ordinary_observation_read_ns_ <=
        kMaxTime - retained_observation_read_ns_)
      written = WriteCompletedObservation(
          generation, key_, current_, elapsed, finalized_whole_reuse_,
          ordinary_observation_read_ns_ + retained_observation_read_ns_);
  } catch (...) {
  }
  const uint64_t write_end = Now();
  try {
    RecordStatCounter(
        finalized_whole_reuse_
            ? (written ? "capsule.admission.retained_observation_written"
                       : "capsule.admission.retained_observation_write_refused")
            : (written ? "capsule.admission.observation_written"
                       : "capsule.admission.observation_write_refused"));
    RecordStatCounter("capsule.admission.observation_write_ns",
                      write_end >= write_start ? write_end - write_start : 0);
  } catch (...) {
  }
}

void Policy::FinalizeEmission(size_t aggregate,
                              size_t packet,
                              size_t ordinary,
                              bool whole_aggregate,
                              size_t request_sidecar_bytes) {
  RecordStatCounter("capsule.admission.emitted_aggregate_roots", aggregate);
  // The request-local reading is included in the process sidecar pool.
  RecordStatMaximum("capsule.admission.request_sidecar_owned_bytes",
                    request_sidecar_bytes);
  OwnedBudget known;
  const size_t process_sidecars = BuildSession::ProcessRequestSidecarBytes();
  const size_t model_bytes = ProcessModelMarkerBytes();
  const bool sidecars_fit =
      model_bytes <= kMiB && process_sidecars <= kSidecarLimit - model_bytes;
  if (sidecars_fit) {
    known.sidecars = process_sidecars + model_bytes;
    RecordStatMaximum("capsule.admission.sidecar_and_model_reserved_bytes",
                      known.sidecars);
  }
  RecordStatCounter("capsule.admission.emitted_arena_roots", 0);
  RecordStatCounter("capsule.admission.emitted_packet_facades", packet);
  RecordStatCounter("capsule.admission.emitted_ordinary_nodes", ordinary);
  finalized_whole_reuse_ = sidecars_fit && known.Fits() && tentative_reuse_ &&
                           whole_aggregate && aggregate == 1 && !packet &&
                           !ordinary;
  if (finalized_whole_reuse_)
    RecordStatCounter("capsule.admission.final_whole_reuse");
  else if (tentative_reuse_)
    RecordStatCounter("capsule.admission.final_reuse_unqualified");
}

void Policy::Publish() {
  summary_staged_ = false;
  if (!active() || !has_graph_ || current_.epoch.empty() || !model_)
    return;
  current_.attempted = model_->Snapshot();
  if (tentative_reuse_ && !finalized_whole_reuse_) {
    RecordStatCounter("capsule.admission.unqualified_acquisition_ns",
                      current_.admission_ns);
    RecordStatCounter("capsule.admission.unqualified_resolution_ns",
                      current_.refresh_ns);
    RecordStatCounter("capsule.admission.unqualified_materialization_ns",
                      current_.materialization_ns);
    current_.admission_ns = current_.refresh_ns = current_.materialization_ns =
        0;
  }
  if (imported_clean_seed_ && !tentative_reuse_ && current_.checked_capture &&
      current_.capture.graph_nodes == current_.nodes &&
      current_.capture.graph_edges == current_.edges &&
      current_.capture.graph_roots == 1 &&
      current_.capture.graph_actions == 1 &&
      current_.capture.graph_observations &&
      current_.capture.graph_trace_bytes &&
      current_.nodes == candidate_source_.nodes &&
      current_.edges == candidate_source_.edges &&
      current_.preparations == candidate_source_.preparations) {
    RecordStatCounter("capsule.admission.instrumented_resolution_ns",
                      current_.ordinary_ns);
    RecordStatCounter("capsule.admission.instrumented_materialization_ns",
                      current_.ordinary_materialization_ns);
    current_.ordinary_ns = candidate_source_.ordinary_ns;
    current_.ordinary_materialization_ns =
        candidate_source_.ordinary_materialization_ns;
    current_.ordinary_clean = true;
    current_.ordinary_source_generation =
        candidate_source_.ordinary_source_generation;
    current_.ordinary_source_manifest =
        candidate_source_.ordinary_source_manifest;
    current_.has_ordinary_source_manifest =
        candidate_source_.has_ordinary_source_manifest;
    RecordStatCounter("capsule.admission.clean_seed_class_matched");
  }
  bool matching_capture = current_.checked_capture && imported_class_;
  for (const auto field : kCaptureFields)
    matching_capture &=
        current_.capture.*field == candidate_source_.capture.*field;
  if (!matching_capture) {
    imported_class_ = false;
    imported_ordinary_ = false;
  } else {
    RecordStatCounter("capsule.admission.checked_class_preserved");
    RecordStatCounter("capsule.admission.observed_resolution_nodes",
                      current_.nodes);
    RecordStatCounter("capsule.admission.observed_resolution_edges",
                      current_.edges);
    current_.nodes = candidate_source_.nodes;
    current_.edges = candidate_source_.edges;
    current_.preparations = candidate_source_.preparations;
    if (finalized_whole_reuse_ && imported_ordinary_) {
      current_.ordinary_ns = candidate_source_.ordinary_ns;
      current_.ordinary_materialization_ns =
          candidate_source_.ordinary_materialization_ns;
      current_.ordinary_clean = candidate_source_.ordinary_clean;
      current_.ordinary_source_generation =
          candidate_source_.ordinary_source_generation;
      current_.ordinary_source_manifest =
          candidate_source_.ordinary_source_manifest;
      current_.has_ordinary_source_manifest =
          candidate_source_.has_ordinary_source_manifest;
    } else {
      imported_ordinary_ = false;
    }
  }
  if (imported_ordinary_) {
    const uint64_t saved =
        current_.ordinary_ns + current_.ordinary_materialization_ns;
    const uint64_t cost = current_.admission_ns + current_.refresh_ns +
                          current_.materialization_ns +
                          current_.miss_optional_ns + current_.capture_ns;
    RecordStatCounter("capsule.admission.cost_candidate_matched");
    RecordStatCounter("capsule.admission.cost_candidate_unqualified");
    if (retained_sample_bound_) {
      // These matched wall-time partitions omit owner release and the cost of
      // writing the post-commit observation, so they cannot authorize Auto.
      RecordStatCounter("capsule.admission.partial_pair_bound");
      RecordStatCounter(
          "capsule.admission.partial_pair_global_scope_unmeasured");
      RecordStatCounter("capsule.admission.partial_pair_ordinary_ns",
                        current_.ordinary_ns);
      RecordStatCounter(
          "capsule.admission.partial_pair_ordinary_materialization_ns",
          current_.ordinary_materialization_ns);
      RecordStatCounter(
          "capsule.admission.partial_pair_retained_acquisition_ns",
          retained_measurement_.admission_ns);
      RecordStatCounter("capsule.admission.partial_pair_retained_refresh_ns",
                        retained_measurement_.refresh_ns);
      RecordStatCounter(
          "capsule.admission.partial_pair_retained_materialization_ns",
          retained_measurement_.materialization_ns);
      RecordStatCounter("capsule.admission.partial_pair_retained_capture_ns",
                        retained_measurement_.capture_ns);
      RecordStatCounter("capsule.admission.partial_pair_retained_miss_ns",
                        retained_measurement_.optional_miss_ns);
      RecordStatCounter(
          "capsule.admission.partial_pair_retained_publication_ns",
          retained_measurement_.publication_tail_ns);
      RecordStatCounter("capsule.admission.partial_pair_retained_read_ns",
                        retained_measurement_.observation_read_ns);
    }
    RecordStatCounter("capsule.admission.candidate_saved_work_ns", saved);
    RecordStatCounter("capsule.admission.candidate_reuse_cost_ns", cost);
    RecordStatCounter("capsule.admission.candidate_recurring_capture_ns",
                      current_.capture_ns);
    RecordStatCounter("capsule.admission.candidate_previous_capture_ns",
                      candidate_source_.capture_ns);
    RecordStatCounter("capsule.admission.candidate_ordinary_seed_capture_ns",
                      ordinary_observation_capture_ns_);
    RecordStatCounter("capsule.admission.candidate_previous_miss_ns",
                      candidate_source_.miss_acquisition_ns +
                          candidate_source_.miss_optional_ns);
    if (candidate_source_.complete_cost && current_.complete_cost &&
        ObservedPays(current_.ordinary_ns, current_.ordinary_materialization_ns,
                     current_.admission_ns, current_.refresh_ns,
                     current_.materialization_ns, current_.capture_ns,
                     current_.miss_optional_ns, current_.horizon))
      RecordStatCounter("capsule.admission.cost_candidate_profitable");
  }
  RecordStatCounter("capsule.admission.policy_version", 12);
  RecordStatCounter("capsule.admission.empty_target_scope_class",
                    current_.target_scope_class);
  RecordStatCounter("capsule.admission.horizon", current_.horizon);
  RecordStatCounter("capsule.admission.nodes", current_.nodes);
  RecordStatCounter("capsule.admission.edges", current_.edges);
  if (current_.checked_capture) {
    RecordStatCounter("capsule.admission.summary_checked_capture");
    RecordStatCounter("capsule.admission.packet_nodes",
                      current_.capture.packet_nodes);
    RecordStatCounter("capsule.admission.packet_edges",
                      current_.capture.packet_edges);
    RecordStatCounter("capsule.admission.facts", current_.capture.facts);
    RecordStatCounter("capsule.admission.boundaries",
                      current_.capture.boundaries);
    RecordStatCounter("capsule.admission.preparation_templates",
                      current_.capture.preparations);
    RecordStatCounter("capsule.admission.record_wire_bytes",
                      current_.capture.record_wire_bytes);
    RecordStatCounter("capsule.admission.graph_nodes",
                      current_.capture.graph_nodes);
    RecordStatCounter("capsule.admission.graph_edges",
                      current_.capture.graph_edges);
    RecordStatCounter("capsule.admission.graph_roots",
                      current_.capture.graph_roots);
    RecordStatCounter("capsule.admission.graph_actions",
                      current_.capture.graph_actions);
    RecordStatCounter("capsule.admission.graph_observations",
                      current_.capture.graph_observations);
    RecordStatCounter("capsule.admission.graph_trace_bytes",
                      current_.capture.graph_trace_bytes);
  }
  RecordStatCounter("capsule.admission.preparations", current_.preparations);
  RecordStatCounter("capsule.admission.ordinary_ns", current_.ordinary_ns);
  RecordStatCounter("capsule.admission.ordinary_sample_clean",
                    current_.ordinary_clean ? 1 : 0);
  RecordStatCounter("capsule.admission.ordinary_materialization_ns",
                    current_.ordinary_materialization_ns);
  RecordStatCounter("capsule.admission.miss_acquisition_ns",
                    current_.miss_acquisition_ns);
  RecordStatCounter("capsule.admission.miss_optional_ns",
                    current_.miss_optional_ns);
  RecordStatCounter(
      finalized_whole_reuse_ ? "capsule.admission.recurring_capture_ns"
      : tentative_reuse_     ? "capsule.admission.unqualified_capture_ns"
                             : "capsule.admission.sunk_capture_ns",
      current_.capture_ns);
  RecordStatCounter("capsule.admission.observed_acquisition_ns",
                    current_.admission_ns);
  RecordStatCounter("capsule.admission.observed_optional_resolution_ns",
                    current_.refresh_ns);
  RecordStatCounter("capsule.admission.observed_materialization_ns",
                    current_.materialization_ns);
  RecordStatCounter("capsule.admission.calibration_markers",
                    current_.attempted.count());
  RecordStatCounter("capsule.admission.model_staging_limit_bytes",
                    kModelStagingLimit);
  try {
    std::string bytes;
    AppendGraphString(kVersion, &bytes);
    AppendGraphString(key_, &bytes);
    AppendGraphString(current_.epoch, &bytes);
    for (const auto field : kFields)
      AppendGraphString(std::to_string(current_.*field), &bytes);
    for (const auto field : kCaptureFields)
      AppendGraphString(std::to_string(current_.capture.*field), &bytes);
    AppendGraphString(current_.ordinary_source_generation, &bytes);
    std::string source_manifest;
    if (current_.has_ordinary_source_manifest) {
      for (size_t i = 0; i < current_.ordinary_source_manifest.size(); ++i) {
        if (i)
          source_manifest += ':';
        source_manifest +=
            i < 4 ? std::to_string(current_.ordinary_source_manifest[i])
                  : std::to_string(static_cast<int64_t>(
                        current_.ordinary_source_manifest[i]));
      }
    }
    AppendGraphString(source_manifest, &bytes);
    bytes += current_.coverage ? '1' : '0';
    bytes += current_.complete_cost ? '1' : '0';
    bytes += current_.checked_capture ? '1' : '0';
    bytes += current_.ordinary_clean ? '1' : '0';
    bytes += current_.attempted.to_string();
    if (bytes.size() <= kSummaryLimit &&
        WriteGenerationAdviceBounded(store_ + ".chunk-paged-admission", bytes,
                                     kModelStagingLimit, kDraftLimit)) {
      summary_staged_ = true;
      RecordStatCounter("capsule.admission.summary_staged");
    }
  } catch (const std::bad_alloc&) {
    RecordStatCounter("capsule.admission.summary_refused_allocation");
  }
}
}  // namespace capsule_admission
