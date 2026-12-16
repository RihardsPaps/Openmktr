// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#ifndef MONITOR_H_
#define MONITOR_H_
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

// A transport success is not a coverage proof; check fallback_reason.
struct MonitorCursor {
  std::string instance_id;
  uint64_t sequence = 0;
  uint64_t mount_epoch = 0;
};
struct CoverageLease {
  std::string lease_id;
  std::vector<std::string> roots;
  // An explicit class is required; no class currently authorizes skipping
  // ordinary validation until the mount and requester contract is verified.
  std::vector<std::string> path_classes;
  uint64_t coverage_generation = 0;
};
struct ChangedPath {
  uint64_t root_id = 0;
  std::string relative_path;
  uint32_t mask = 0;
  uint64_t sequence = 0;
};
struct ChangeBatch {
  MonitorCursor cursor;
  uint64_t coverage_generation = 0;
  std::vector<ChangedPath> paths;
  std::string fallback_reason;
};
struct ObservationInterval {
  uint64_t coverage_generation = 0;
  MonitorCursor before_cursor;
  MonitorCursor after_cursor;
  bool complete_dependency_set = false;
  bool started = false;
  bool finished = false;
  bool affected = false;
  // True when the supplied footprint is incomplete or some path has a
  // specific coverage gap. Mount/class-wide fallback remains ordinary.
  bool uncovered = false;
  std::vector<std::string> path_fallback_reasons;
  std::string fallback_reason;
  // Changes since the caller's prior cursor must be reconciled separately;
  // the before barrier must not silently advance past them.
  std::vector<ChangedPath> prior_changes;
};

// Paths are relative to the corresponding lease root. kMonitorExternalRoot
// instead identifies an absolute path outside the subscription, including a
// query that may cover the monitor control namespace. It is always fallback.
// A directory-membership dependency must include the directory itself.
constexpr uint64_t kMonitorExternalRoot = UINT64_MAX;
struct MonitorDependency {
  uint64_t root_id = 0;
  std::string relative_path;
};

struct MonitorPathCoverage {
  std::string fallback_reason;
};

bool SubscribeForCapsules(const std::vector<std::string>& roots,
                          CoverageLease* lease,
                          ChangeBatch* initial);
bool SubscribeForCapsules(const std::vector<std::string>& roots,
                          const std::vector<std::string>& path_classes,
                          CoverageLease* lease,
                          ChangeBatch* initial);
bool ChangesSince(const CoverageLease& lease,
                  const MonitorCursor& cursor,
                  bool synchronize,
                  ChangeBatch* batch);
bool ReleaseSubscription(const CoverageLease& lease);
bool CheckMonitorCoverage(const CoverageLease& lease,
                          const std::vector<MonitorDependency>& dependencies,
                          std::vector<MonitorPathCoverage>* coverage);
bool BeginMonitorObservation(const CoverageLease& lease,
                             const MonitorCursor& cursor,
                             ObservationInterval* interval);
bool EndMonitorObservation(const CoverageLease& lease,
                           const std::vector<MonitorDependency>& dependencies,
                           bool complete_dependency_set,
                           ObservationInterval* interval,
                           ChangeBatch* changes);

// Parent-owned worker fence. A receipt records only observed barriers; it is
// not proof that child-supplied facts or namespace coverage are authoritative.
struct MonitorChildReceipt {
  std::string lease_id;
  uint64_t coverage_generation = 0;
  MonitorCursor before;
  MonitorCursor after;
};
struct MonitorAdoptionResult {
  ObservationInterval interval;
  ChangeBatch changes;
  // No deployed namespace/content class has qualified continuous coverage.
  bool ordinary_validation_required = true;
};
bool EncodeMonitorChildReceipt(const MonitorChildReceipt& receipt,
                               std::string* encoded);
bool DecodeMonitorChildReceipt(std::string_view encoded,
                               MonitorChildReceipt* receipt);
class MonitorAdoptionFence {
 public:
  MonitorAdoptionFence() = default;
  ~MonitorAdoptionFence();
  MonitorAdoptionFence(const MonitorAdoptionFence&) = delete;
  MonitorAdoptionFence& operator=(const MonitorAdoptionFence&) = delete;
  bool Begin(const std::vector<std::string>& roots,
             const std::vector<std::string>& path_classes);
  // The forked child must disown its copy before it can unwind normally.
  void DisownAfterFork();
  bool CaptureChildAfterReads(MonitorChildReceipt* receipt) const;
  bool FinishAfterChild(const MonitorChildReceipt& receipt,
                        const std::vector<MonitorDependency>& dependencies,
                        bool complete_dependency_set,
                        MonitorAdoptionResult* result);

 private:
  CoverageLease lease_;
  ObservationInterval interval_;
  bool started_ = false;
  bool owns_lease_ = false;
  bool finished_ = false;
};

int MonitorCommand(const std::string& action);
// A socket is only a hint to try monitored validation, never freshness proof.
bool MonitorSocketPresent();
bool MonitorSnapshot(const std::vector<std::string>& paths,
                     std::vector<std::string>* identities,
                     std::vector<double>* timestamps,
                     std::string* checkpoint);
bool MonitorCheckpointValid(const std::string& checkpoint);
#endif
