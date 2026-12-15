// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef FACT_STATS_H_
#define FACT_STATS_H_

#include <cstdint>
#include <string_view>

enum class ObservationKind;
struct ObservationRecord;
namespace capsule_arena {
enum class InputKind : uint8_t;
}

// Record outcomes at checked boundaries, keeping each scope separate.
// Slot and ledger checks have local deduplication. Aggregate trace checks
// count each visited occurrence, including checks repeated during preflight.
void RecordFactCheck(const char* route,
                     capsule_arena::InputKind kind,
                     bool completed);
void RecordFactCheck(const char* route, ObservationKind kind, bool completed);
void RecordFactLedgerDispatch(bool journal);
void RecordFactLedgerOutcome(bool journal, bool checked);

// Count logical observations. Workspace spellings and checked contexts
// belong to separate comparison scopes.
enum class FactCensusRoute { kOrdinary, kScan, kJournal, kJournalFallback };
class ScopedFactCensusRoute {
 public:
  explicit ScopedFactCensusRoute(FactCensusRoute route);
  ~ScopedFactCensusRoute();
  ScopedFactCensusRoute(const ScopedFactCensusRoute&) = delete;
  ScopedFactCensusRoute& operator=(const ScopedFactCensusRoute&) = delete;

 private:
  FactCensusRoute previous_;
};

bool FactCensusEnabled() noexcept;
uint64_t NewFactCensusCatalogue() noexcept;
void RecordFactObservation(ObservationKind kind,
                           std::string_view spelling,
                           bool checked,
                           std::string_view qualifier = {}) noexcept;
void RecordFactObservationInContext(ObservationKind kind,
                                    std::string_view spelling,
                                    std::string_view context,
                                    bool checked) noexcept;
void RecordFactObservation(const ObservationRecord& record,
                           bool checked) noexcept;
void RecordScanFactCheck(const char* site,
                         const ObservationRecord& record,
                         bool checked,
                         uint64_t catalogue = 0);

#endif  // FACT_STATS_H_
