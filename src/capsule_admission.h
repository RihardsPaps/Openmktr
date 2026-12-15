// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_ADMISSION_H_
#define CAPSULE_ADMISSION_H_

#include <array>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

class GenerationAdviceOwner;
class GenerationTransaction;

namespace capsule_admission {

// Test-only FIFO rendezvous for races around publication and adoption.
bool WaitAtTestBarrier(const char* setting);

constexpr size_t kMiB = 1024 * 1024;
constexpr size_t kAcceptedLimit = 128 * kMiB;
constexpr size_t kLedgerLimit = 32 * kMiB;
constexpr size_t kSidecarLimit = 16 * kMiB;
constexpr size_t kDraftLimit = 16 * kMiB;
constexpr size_t kOldOwnerLimit = 64 * kMiB;
constexpr size_t kTotalLimit = 256 * kMiB;
constexpr size_t kCalibrationNodes = 64;
constexpr size_t kCalibrationLimit = 8 * kMiB;
constexpr uint64_t kCalibrationDeadline = 20 * 1000 * 1000;
constexpr size_t kModelClasses = 256;
constexpr size_t kCompatibilityLimit = 4096;

// Reserve before bringing any optional owner into the request. Charge shared
// owners in the category that first introduces them; unknown charges refuse.
struct OwnedBudget {
  size_t accepted = 0, ledger = 0, sidecars = 0, draft = 0, old_owner = 0;

  constexpr bool Fits() const {
    return accepted <= kAcceptedLimit && ledger <= kLedgerLimit &&
           sidecars <= kSidecarLimit && draft <= kDraftLimit &&
           old_owner <= kOldOwnerLimit &&
           accepted + ledger + sidecars + draft + old_owner <= kTotalLimit;
  }
};

constexpr unsigned Horizon(unsigned previous) {
  return previous >= 8 ? 8 : previous + 1;
}

// All observations on the wire are capped at one hour, so scaling by
// horizon and comparing at the inclusive 6/5 threshold cannot overflow.
constexpr uint64_t kMaxTime = 3600ULL * 1000000000ULL;
constexpr bool Pays(uint64_t ordinary,
                    uint64_t capture,
                    uint64_t admission,
                    uint64_t refresh,
                    uint64_t materialization,
                    unsigned horizon) {
  if (horizon < 1 || horizon > 8 || ordinary > kMaxTime || capture > kMaxTime ||
      admission > kMaxTime || refresh > kMaxTime || materialization > kMaxTime)
    return false;
  const auto savings = ordinary * horizon;
  const auto cost = capture + (admission + refresh + materialization) * horizon;
  return savings && savings * 5 >= cost * 6;
}

// Capture of the ordinary seed is sunk. A retained publication's capture and
// failed optional work recur with each future use and belong in refresh.
constexpr bool ObservedPays(uint64_t ordinary,
                            uint64_t ordinary_materialization,
                            uint64_t admission,
                            uint64_t refresh,
                            uint64_t materialization,
                            uint64_t recurring_capture,
                            uint64_t optional_miss,
                            unsigned horizon) {
  if (ordinary > kMaxTime || ordinary_materialization > kMaxTime - ordinary ||
      refresh > kMaxTime || recurring_capture > kMaxTime - refresh ||
      optional_miss > kMaxTime - refresh - recurring_capture)
    return false;
  return Pays(ordinary + ordinary_materialization, 0, admission,
              refresh + recurring_capture + optional_miss, materialization,
              horizon);
}

struct CaptureSummary {
  uint64_t packet_nodes = 0, packet_edges = 0, facts = 0, boundaries = 0;
  uint64_t preparations = 0, record_wire_bytes = 0;
  uint64_t graph_nodes = 0, graph_edges = 0, graph_roots = 0;
  uint64_t graph_actions = 0, graph_observations = 0, graph_trace_bytes = 0;
};

struct Profile {
  uint64_t nodes = 0, edges = 0, preparations = 0, owned_bytes = 0;
  CaptureSummary capture;
  uint64_t ordinary_ns = 0, capture_ns = 0, admission_ns = 0;
  uint64_t refresh_ns = 0, materialization_ns = 0;
  uint64_t ordinary_materialization_ns = 0;
  uint64_t miss_acquisition_ns = 0, miss_optional_ns = 0;
  uint64_t horizon = 1;
  uint64_t calibration_cpu_ns = 0, calibration_wall_ns = 0;
  uint64_t target_scope_class = 0;
  std::bitset<kModelClasses> attempted;
  std::string epoch;
  std::string ordinary_source_generation;
  std::array<uint64_t, 8> ordinary_source_manifest{};
  bool has_ordinary_source_manifest = false;
  bool coverage = false, complete_cost = false, checked_capture = false;
  bool ordinary_clean = false;
};

class Policy {
 public:
  Policy() = default;
  ~Policy();
  Policy(const Policy&) = delete;
  Policy& operator=(const Policy&) = delete;
  bool Begin(const std::string& store,
             std::string_view key,
             bool forced,
             bool nonresident);
  void BeginAcquisition();
  void EndAcquisition();
  void TentativeReuse() { tentative_reuse_ = true; }
  void FinalizeEmission(size_t aggregate,
                        size_t packet,
                        size_t ordinary,
                        bool whole_aggregate,
                        size_t request_sidecar_bytes);
  void BeginMaterialization();
  void EndMaterialization();
  void BeginResolution();
  void EndResolution();
  void BeginOptionalResolution();
  void EndOptionalResolution(bool accepted);
  void Graph(size_t nodes,
             size_t edges,
             size_t preparation_complexity,
             bool empty_target_scope);
  bool BeginCalibration(const GenerationTransaction& generation);
  bool CalibrateNode(const std::string& path);
  void EndCalibration();
  void BeginCapture();
  void EndCapture(const CaptureSummary* summary);
  void Publish();
  // The advice summary is staged before the generation is committed. Keep
  // this tail separate from its samples and mark it only on successful return.
  void BeginPublicationTail();
  void CompletePublicationTail(const GenerationTransaction& generation,
                               bool nonresident);
  bool active() const { return !key_.empty(); }
  // Compaction must account even empty strings that retain capacity. A pinned
  // generation owner has a separate lifetime and is not covered here.
  std::optional<size_t> OwnedCapacityBound(size_t limit) const;
  static size_t ProcessModelMarkerBytes();

 private:
  struct ModelState;
  std::shared_ptr<ModelState> model_;
  std::string key_, store_, source_generation_;
  Profile previous_, current_, candidate_source_;
  std::shared_ptr<const GenerationAdviceOwner> owner_;
  uint64_t resolution_start_ = 0, capture_start_ = 0;
  uint64_t optional_resolution_start_ = 0;
  uint64_t admission_start_ = 0, materialization_start_ = 0;
  uint64_t publication_tail_start_ = 0;
  // Matched post-commit ordinary observation and the current read cost are
  // partial evidence only; neither grants admission or owner coverage.
  uint64_t ordinary_observation_tail_ns_ = 0;
  uint64_t ordinary_observation_capture_ns_ = 0;
  uint64_t ordinary_observation_read_ns_ = 0;
  uint64_t retained_observation_read_ns_ = 0;
  std::array<uint64_t, 8> observed_ordinary_manifest_{};
  int ordinary_history_lease_ = -1;
  struct RetainedMeasurement {
    uint64_t admission_ns = 0, refresh_ns = 0, materialization_ns = 0;
    uint64_t capture_ns = 0, optional_miss_ns = 0, publication_tail_ns = 0;
    uint64_t observation_read_ns = 0;
    bool matched = false;
  } retained_measurement_;
  uint64_t calibration_cpu_start_ = 0, calibration_wall_start_ = 0;
  size_t calibration_nodes_ = 0, calibration_bytes_ = 0;
  size_t calibration_probes_ = 0, calibration_present_ = 0;
  bool has_graph_ = false, tentative_reuse_ = false, forced_ = false;
  bool acquisition_attempted_ = false;
  bool imported_class_ = false;
  bool imported_clean_seed_ = false;
  bool imported_ordinary_ = false;
  bool retained_sample_bound_ = false;
  bool ordinary_observation_matched_ = false;
  bool finalized_whole_reuse_ = false;
  bool summary_staged_ = false;
};

}  // namespace capsule_admission
#endif
