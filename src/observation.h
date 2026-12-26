// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef OBSERVATION_H_
#define OBSERVATION_H_
#include <sys/stat.h>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "monitor.h"

class Evaluator;
enum class ObservationKind {
  File,
  Glob,
  NativeFind,
  Metadata,
  Intern,
  Readlink,
  SelectionMembership,
  ResolutionChild,
  ResolutionScope,
  Exists,
  FileKind,
  Provider,
  SelectionAvailability,
  MappedProvider,
  Content,
  OutputReceipt,
  DirectoryMembership
};
inline constexpr size_t kObservedContentLimit = 64 * 1024;

// Shared only across pure implicit-rule queries in one filesystem epoch.
struct ProjectionContexts {
  std::string absolute;
  std::string relative;
};

struct ObservationRecord {
  ObservationKind kind = ObservationKind::Intern;
  std::vector<std::string> fields;
  std::string Encode() const;
  size_t EncodedSize() const;
  size_t AccountedBytes() const;
  static bool Decode(std::string_view bytes, ObservationRecord* record);
  bool Validate(std::string* accepted = nullptr,
                bool observe_metadata = false,
                ProjectionContexts* contexts = nullptr) const;
  // Re-read the semantic projection with ordinary APIs. The returned record
  // carries the same lexical key/context, never the old expected answer.
  bool Refresh(ObservationRecord* current,
               ProjectionContexts* contexts = nullptr) const;
};

// The checked resolver subset is one literal directory and a basename
// wildcard. Existing Glob observations keep their legacy representation.
bool IsDirectoryMembershipPattern(std::string_view pattern);
bool DirectoryMembershipChildMatches(std::string_view pattern,
                                     std::string_view basename);
bool ValidDirectoryMembership(const ObservationRecord& record);
bool VisitCurrentDirectoryMembership(
    std::string_view pattern,
    std::string_view expected_context,
    const std::function<bool(const ObservationRecord&)>& visit);

// Non-recording raw facts for one resolver. BeginRegion binds the filesystem
// namespace; effects invalidate all facts. Expected answers are compared by
// each caller, never used as the key of a cached successful validation.
class ObservationFactValidator {
 public:
  uint64_t BeginRegion();
  bool Validate(const ObservationRecord& record);

 private:
  uint64_t region_revision_ = 0;
  std::string namespace_;
  uint64_t epoch_ = 0;
  bool reusable_ = false;
  std::unordered_map<std::string, std::string> metadata_;
  std::unordered_map<std::string, std::vector<std::string>> links_;
};

// Child occurrences retain ordering while sharing immutable proof storage.
// Counts/bytes describe the expanded transcript, so nesting cannot evade
// limits.
struct ObservationBlock {
  struct Item {
    ObservationRecord record;
    std::shared_ptr<const ObservationBlock> child;
  };
  static constexpr size_t kByteLimit = 1024 * 1024;
  static constexpr size_t kRecordLimit = 8192;
  static constexpr size_t kDepthLimit = 64;
  std::vector<Item> items;
  size_t bytes = 0, records = 0, depth = 1;
  bool Append(ObservationRecord record);
  bool Visit(
      const std::function<bool(const ObservationRecord&)>& visitor) const;
};

// Ordered observations of a pure resolution region. Effects invalidate the
// whole region; overflow falls back to ordinary resolution without caching.
class ObservationLog {
 public:
  // A caller with an independent complete purity proof may capture automatic
  // reads that the generic evaluator conservatively classifies as barriers.
  explicit ObservationLog(bool propagate = true, bool require_epoch = true);
  // Aggregate-only streaming capture. The borrowed consumer must enforce its
  // own complete ordered schema and byte/count budget. Nested blocks refuse.
  using AggregateStream = std::function<bool(const ObservationRecord&)>;
  explicit ObservationLog(AggregateStream* aggregate_stream);
  ~ObservationLog();
  ObservationLog(const ObservationLog&) = delete;
  ObservationLog& operator=(const ObservationLog&) = delete;
  bool valid() const;
  const std::vector<ObservationRecord>& records() const;
  std::shared_ptr<const ObservationBlock> block() const;
  static bool Active();
  static bool Recording();
  // A checked immutable adoption program can retain its old evidence while
  // monitoring effects, without capturing the same transcript again.
  bool DisableRecording();
  static void Record(ObservationRecord record);
  static void RecordBlock(std::shared_ptr<const ObservationBlock> block);
  static void Invalidate();

 private:
  ObservationLog* previous_;
  uint64_t epoch_;
  bool valid_;
  bool propagate_;
  bool require_epoch_;
  bool recording_ = true;
  AggregateStream* aggregate_stream_ = nullptr;
  ObservationBlock block_;
  mutable std::shared_ptr<const ObservationBlock> shared_;
  mutable std::vector<ObservationRecord> records_;
};

// Request-local bracketing: the before barrier precedes creation of the log,
// so pre-subscription facts can never acquire this interval retroactively.
struct CapturedObservations {
  std::shared_ptr<const ObservationBlock> facts;
  ObservationInterval interval;
  ChangeBatch changes;
  std::optional<MonitorCursor> next_cursor;
  bool prior_reconciled = false;
  bool ordinary_validation_required = true;
};
class MonitoredObservations {
 public:
  using Reconcile = std::function<bool(const std::vector<ChangedPath>&)>;
  MonitoredObservations(const CoverageLease& lease,
                        const MonitorCursor& cursor,
                        const Reconcile& reconcile = {});
  MonitoredObservations(CoverageLease&&,
                        const MonitorCursor&,
                        const Reconcile& = {}) = delete;
  ~MonitoredObservations();
  MonitoredObservations(const MonitoredObservations&) = delete;
  MonitoredObservations& operator=(const MonitoredObservations&) = delete;
  // The resolver owns the complete dependency footprint. Omitting a dependency
  // is never repaired by inspecting an already-read file after subscription.
  std::optional<CapturedObservations> Finish(
      const std::vector<MonitorDependency>& dependencies,
      bool complete_dependency_set,
      const Reconcile& reconcile = {});

 private:
  const CoverageLease& lease_;
  ObservationInterval interval_;
  std::unique_ptr<ObservationLog> log_;
  uint64_t epoch_ = 0;
  bool began_ = false;
  bool prior_reconciled_ = false;
  bool finished_ = false;
};

// One request owns this lease. An unavailable monitor still uses the normal
// read. Strict journal observations never waive ordinary validation.
class ObservationReadMonitor {
 public:
  explicit ObservationReadMonitor(const Evaluator* evaluator = nullptr);
  ~ObservationReadMonitor();
  ObservationReadMonitor(const ObservationReadMonitor&) = delete;
  ObservationReadMonitor& operator=(const ObservationReadMonitor&) = delete;
  // A provider refresh also returns the actual ordered primitive probes made
  // inside this interval. Ordinary single-path reads leave the block empty.
  using Refresh = std::function<bool(ObservationRecord*,
                                     std::shared_ptr<const ObservationBlock>*)>;
  struct Changes {
    std::set<std::string> paths;
    bool incomplete = false;
    bool empty() const { return paths.empty() && !incomplete; }
  };
  // Reconcile before and after a group of ordinary reads. The consumer
  // applies these paths before accepting the group's result.
  Changes Reconcile();
  // Discard journal authority for this request and re-read facts normally.
  void UseOrdinaryOnly();
  // A VPATH mutation or a different evaluator catalogue invalidates this
  // request-local subscription; it never stores the evaluator pointer.
  bool CheckEvaluator(const Evaluator* evaluator);
  bool Read(const ObservationRecord& query,
            ObservationRecord* current,
            const Refresh& refresh);
  static bool Supports(const ObservationRecord& query);

 private:
  void OpenLease();
  void RememberChanges(const std::vector<ChangedPath>& changes);
  std::optional<CoverageLease> lease_;
  std::vector<std::string> roots_;
  std::string provider_catalogue_;
  uint64_t vpath_revision_ = 0;
  bool has_evaluator_ = false;
  MonitorCursor cursor_;
  Changes changes_;
  size_t changes_bytes_ = 0;
  bool attempted_ = false;
  bool continuous_ = false;
  bool context_invalid_ = false;
  bool ordinary_only_ = false;
  bool root_limit_exceeded_ = false;
};

void CaptureFileObservation(const std::string& path,
                            bool exists,
                            const struct stat& metadata,
                            int error);
// Includes lexical resolution context. An empty result refuses certification.
std::string ObservationResolutionContext(std::string_view path);
void CaptureProjectionObservation(ObservationKind kind,
                                  const std::string& path,
                                  std::string value,
                                  int error);
void CaptureProviderObservation(std::string_view lexical,
                                std::string_view resolved,
                                std::string_view ordered_search);
#endif
