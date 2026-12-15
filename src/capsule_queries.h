// FORK MODIFICATION NOTICE (2026)
// Keep input keys in the ledger index and track invalidation on cells.
// Keep a single input projection and verification path.
// Remove the unshipped ledger wire format and its unused input metadata.
// Expose allocation uncertainty to bounded scoped safety callers.
// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_QUERIES_H_
#define CAPSULE_QUERIES_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "capsule_arena.h"
#include "capsule_component_snapshot.h"
#include "observation.h"

class Evaluator;

namespace capsule_arena {
enum class ResolutionEventKind { kFact, kOperation };
// Validate the whole compact order before invoking the visitor. Each byte
// consumes the next entry of the corresponding producer-local array.
bool VisitResolutionEventOrder(
    std::string_view order,
    size_t fact_count,
    size_t operation_count,
    const std::function<bool(ResolutionEventKind, size_t)>& visitor);

// Structural inspection flags. This is a value, not an execution certificate.
// The invocation-wide guard and current node/export checks still decide safety.
struct SafetySummary {
  bool any_automatic = false;
  bool enumeration = false;
  bool io = false;
  bool dynamic = false;
  bool automatic_dynamic = false;
  bool conservative = false;
  bool automatic_freshness = false;
  bool references_make = false;
  bool may_recurse = false;
  bool observable_message = false;
};
// Canonical bytes for one independently acquired global binding.
std::string GlobalBindingBytes(std::string_view name,
                               std::string_view descriptor);
bool GlobalBindingProjectionAtom(std::string_view name,
                                 std::string_view projection,
                                 std::string* atom);

struct SafetyRead {
  std::string name;
  BindingId projection;
};
struct SafetyCertificate {
  SafetySummary summary;
  std::vector<SafetyRead> reads;
  bool loaded = false;  // Request-local provenance, never encoded.
  std::vector<BindingId> bound_globals;
};

// Session-independent payloads; validation callbacks are never retained. A
// missing/dynamic projection refuses caching, not ordinary inspection.
class SafetyCertificates {
 public:
  using Projection =
      std::function<std::optional<std::string>(std::string_view)>;
  using BoundProjection =
      std::function<bool(std::string_view,
                         BindingId,
                         const std::shared_ptr<const AtomTable>&)>;
  std::vector<uint32_t> Key(const std::vector<std::string_view>& expressions);
  std::optional<SafetySummary> Find(const std::vector<uint32_t>& key,
                                    const Projection& projection,
                                    const BoundProjection& bound = {},
                                    bool fresh_only = false,
                                    bool* loaded = nullptr);
  // Read-only strict-sidecar lookup; no atom interning or legacy fallback.
  // allocation_failed is set only when a caught allocation makes a miss unsure.
  std::optional<SafetySummary> FindBound(
      const std::vector<std::string_view>& expressions,
      const BoundProjection& bound,
      bool* allocation_failed = nullptr) const;
  bool Insert(const std::vector<uint32_t>& key,
              const SafetySummary& summary,
              const std::vector<std::string>& names,
              const Projection& projection);
  std::string Encode() const;
  bool Decode(std::string_view bytes);
  std::optional<size_t> OwnedCapacityBound(size_t limit) const;
  // Caller supplies the strict original graph atom owner after Store has
  // checked the committed manifest, namespace and generation reference.
  void StageGlobalBindings(AtomTable::Builder& graph_atoms) const;
  std::optional<std::string> EncodeBound(
      const std::shared_ptr<const AtomTable>& graph_atoms) const;
  bool DecodeBound(std::string_view bytes,
                   std::shared_ptr<const AtomTable> graph_atoms);

 private:
  std::optional<std::string> EncodeRow(
      const std::vector<uint32_t>& key,
      const SafetyCertificate& certificate) const;
  AtomTable::Builder atoms_{nullptr, 8 * 1024 * 1024};
  std::map<std::vector<uint32_t>, std::vector<SafetyCertificate>> certificates_;
  size_t count_ = 0;
  size_t names_bytes_ = 0;
  std::shared_ptr<const AtomTable> bound_atoms_;
};

// Scan a bounded strict sidecar without constructing the general certificate
// table. The caller pins the wire to the same checked graph/atom owner.
// allocation_failed distinguishes a caught allocation from a checked miss.
bool FindBoundScopedSafetyWire(
    std::string_view wire,
    const std::vector<std::string_view>& expressions,
    const std::shared_ptr<const AtomTable>& graph_atoms,
    const SafetyCertificates::BoundProjection& bound,
    bool* allocation_failed = nullptr);

enum class InputKind : uint8_t {
  kExists,
  kFileKind,
  kProvider,
  kReadlink,
  kDirectory,
  kContent,
  kFreshness,
  kOutputReceipt,
  kRule,
  kBinding,
  kEnvironment,
};
enum class Domain : uint8_t {
  kCatalogue,
  kScope,
  kEnvironment,
  kNamespace,
  kContent,
  kFreshness,
  kCount,
};
struct DependencyId {
  uint32_t index = 0;
  bool query = false;
  bool operator<(DependencyId other) const {
    return query != other.query ? query < other.query : index < other.index;
  }
  bool operator==(DependencyId other) const {
    return query == other.query && index == other.index;
  }
};
struct QueryEdge {
  DependencyId dependency;
  uint32_t observed_result = 0;
};
struct InputCell {
  InputKind kind;
  Domain domain;
  std::string_view canonical_key;  // Borrowed from the stable input index.
  uint32_t exact_value_id = 0;
  // Checked only when equal to the ledger's current input revision. Beginning
  // a request expires all facts in constant time without touching each cell.
  uint64_t checked_at = 0;
};
struct InputProjection {
  InputKind kind;
  Domain domain;
  std::string key;
  std::string value;
  std::optional<std::string> path;
};
struct QueryCell {
  uint32_t result_id = 0;
  uint64_t verified_at = 0;
  uint64_t changed_at = 0;
  uint32_t domains = 0;
  std::vector<QueryEdge> ordered_dependency_edges;
  bool dirty = true;
  uint64_t complete_trace_generation = 0;
};

// Owned semantic values and edges only. Authoritative callbacks are supplied by
// the fresh request; a ledger never retains a closure into a BuildSession.
class QueryLedger {
 public:
  static constexpr size_t kByteLimit = 32 * 1024 * 1024;
  explicit QueryLedger(
      size_t byte_limit = kByteLimit,
      std::shared_ptr<ComponentSnapshot::Reservation> charge = {});
  QueryLedger(const QueryLedger&) = delete;
  QueryLedger& operator=(const QueryLedger&) = delete;
  class Reads;
  using Recompute = std::function<std::optional<std::string>(uint32_t, Reads&)>;
  using CurrentInput =
      std::function<std::optional<std::string>(const InputCell&)>;
  using CurrentMembership =
      std::function<std::optional<bool>(const ObservationRecord&)>;
  struct Counters {
    uint64_t changed_inputs = 0;
    uint64_t recomputations = 0;
    uint64_t recomputed_equal = 0;
    uint64_t visited_edges = 0;
    uint64_t domain_cutoffs = 0;
    uint64_t physical_changes = 0;
    uint64_t dirty_queries = 0;
    uint64_t pruned_components = 0;
  };
  // A new request makes external input values unchecked. Current projections
  // must be supplied before verification. Recompute callbacks are pure and
  // cannot mutate inputs or begin revisions while verification is active.
  bool BeginRevision();
  DependencyId SetInput(InputKind kind,
                        Domain domain,
                        std::string_view key,
                        std::string_view exact_value);
  DependencyId Query(std::string_view key);
  DependencyId Observe(const ObservationRecord& record);
  static std::optional<InputProjection> ProjectObservation(
      const ObservationRecord& record);
  static std::optional<std::string> RefreshRuntimeObservation(
      const InputCell& input,
      const Evaluator* evaluator,
      const CurrentMembership& membership = {},
      ObservationReadMonitor* monitor = nullptr);
  std::optional<std::string_view> Verify(DependencyId query,
                                         const Recompute& recompute,
                                         const CurrentInput& current = {});
  // Owned-capacity upper bound, including container/index overhead. Refusal is
  // conservative; obsolete values remain charged until the ledger is replaced.
  size_t owned_bytes() const { return owned_bytes_ + scoped_domain_bytes_; }
  bool BindGeneration(std::shared_ptr<const void> owner, uint64_t generation);
  bool AttachComponent(uint64_t component, DependencyId query);
  enum class ScopedDomainKind { kDirectory, kMappedProvider };
  // Derive a bounded scan-only plan from the owner's complete checked trace.
  // A plan contains no current validation authority.
  void TrackScopedDomain(uint64_t component, ScopedDomainKind kind);
  // Borrow the current capture only during these calls. The stored ledger
  // always owns its exact values and dependency identities.
  struct ChildRead {
    DependencyId query;
    std::string_view exact_result;
  };
  using OrderedRead =
      std::variant<std::reference_wrapper<const InputProjection>, ChildRead>;
  struct QueryCapture {
    DependencyId query;
    std::string_view value;
    std::vector<OrderedRead> reads;
  };
  DependencyId SeedQuery(const std::shared_ptr<const void>& owner,
                         uint64_t generation,
                         std::string_view key,
                         std::string_view retained_value,
                         const std::vector<OrderedRead>& reads,
                         bool complete_trace);
  // Import one historical result and its complete ordered trace from a checked
  // generation. Historical facts are never marked current by this operation.
  bool SeedComponent(uint64_t component,
                     const std::shared_ptr<const void>& owner,
                     uint64_t generation,
                     std::string_view key,
                     std::string_view retained_value,
                     const std::vector<InputProjection>& reads,
                     bool complete_trace);
  // Install the exact trace from an authoritative live resolution. The
  // resolver records the capture epoch before it reads any dependencies.
  bool ReplaceComponent(uint64_t component,
                        const std::shared_ptr<const void>& owner,
                        uint64_t generation,
                        std::string_view value,
                        const std::vector<InputProjection>& reads,
                        uint64_t capture_epoch);
  // Captures are ordered children first, and every child read must name an
  // earlier capture in this same batch.
  bool ReplaceQueries(const std::shared_ptr<const void>& owner,
                      uint64_t generation,
                      const std::vector<QueryCapture>& captures,
                      uint64_t capture_epoch);
  struct ComponentResult {
    std::shared_ptr<const void> owner;
    uint64_t generation = 0;
    uint64_t component = 0;
    uint64_t changed_at = 0;
    std::string value;
    bool changed = false;
  };
  std::optional<ComponentResult> VerifyComponent(
      uint64_t component,
      const std::shared_ptr<const void>& owner,
      uint64_t generation,
      const Recompute& recompute,
      const CurrentInput& current = {},
      ObservationReadMonitor* monitor = nullptr,
      const std::function<bool()>& complete_provider = {});
  bool ReconcileObservations(const ObservationReadMonitor::Changes& changes);
  // A monitor can report a physical path; only its indexed projections become
  // unchecked. Semantic propagation still waits for ordinary re-observation.
  void DiscoverPath(std::string_view path);
  const InputCell* Input(DependencyId id) const;
  const QueryCell* Cell(DependencyId id) const;
  const std::set<uint32_t>& Dependants(DependencyId id) const;
  uint64_t revision() const { return revision_; }
  const Counters& counters() const { return counters_; }

  class Reads {
   public:
    std::optional<std::string_view> Read(DependencyId id);
    // Authoritative recomputation can discover new reads. Their fresh exact
    // projection is inserted and recorded in this trace, without retaining the
    // request callback or exposing arbitrary mutation of other memo cells.
    std::optional<std::string_view> Observe(const ObservationRecord& record);
    std::optional<std::string_view> Project(const InputProjection& input);

   private:
    friend class QueryLedger;
    Reads(QueryLedger* ledger,
          const Recompute* recompute,
          const CurrentInput* current,
          size_t depth,
          std::shared_ptr<ComponentSnapshot::Reservation> scratch)
        : ledger_(ledger),
          recompute_(recompute),
          current_(current),
          depth_(depth),
          scratch_(std::move(scratch)) {}
    QueryLedger* ledger_;
    const Recompute* recompute_;
    const CurrentInput* current_;
    size_t depth_;
    std::shared_ptr<ComponentSnapshot::Reservation> scratch_;
    bool complete_ = true;
    uint32_t domains_ = 0;
    std::vector<QueryEdge> edges_;
  };

 private:
  std::optional<uint32_t> VerifyId(DependencyId id,
                                   const Recompute& recompute,
                                   const CurrentInput& current,
                                   size_t depth);
  QueryEdge InternInput(InputKind kind,
                        Domain domain,
                        std::string_view key,
                        std::string_view value,
                        bool historical);
  bool UpdateInput(uint32_t index, uint32_t value, bool record_stats = true);
  DependencyId SetInputImpl(InputKind kind,
                            Domain domain,
                            std::string_view key,
                            std::string_view value);
  DependencyId ObserveImpl(const ObservationRecord& record);
  std::optional<QueryEdge> SeedInput(const InputProjection& read);
  bool IndexPath(DependencyId input, std::string_view path);
  bool IndexDirectory(uint32_t id);
  void RetireScopedDomains(uint32_t query);
  bool Charge(size_t bytes);
  bool TraceCurrent(const std::vector<QueryEdge>& edges) const;
  using ReverseIndex = std::map<DependencyId, std::set<uint32_t>>;
  std::set<DependencyId> StageTraceMemberships(
      DependencyId id,
      const std::vector<QueryEdge>& edges,
      ReverseIndex* additions) const;
  void PublishReverseEdges(ReverseIndex* additions);
  void InstallTrace(DependencyId id,
                    uint32_t result,
                    std::vector<QueryEdge> edges,
                    uint32_t domains,
                    const std::set<DependencyId>& staged_memberships);
  void DirtyDependants(DependencyId id, bool record_stats = true);
  uint32_t Value(std::string_view bytes);
  uint32_t Domains(DependencyId id) const;
  std::shared_ptr<ComponentSnapshot::Reservation> charge_;
  std::vector<InputCell> inputs_;
  std::vector<QueryCell> queries_;
  std::map<std::pair<InputKind, std::string>, uint32_t> input_index_;
  std::map<std::string, uint32_t, std::less<>> query_index_;
  std::map<std::string, uint32_t, std::less<>> values_;
  // Stable map-key pointers, never evaluator/session objects.
  std::vector<const std::string*> value_index_;
  ReverseIndex reverse_;
  std::set<uint32_t> visiting_;
  std::array<uint64_t, static_cast<size_t>(Domain::kCount)> last_changed_{};
  uint64_t last_query_change_ = 0;
  uint64_t last_trace_domain_change_ = 0;
  std::array<size_t, static_cast<size_t>(Domain::kCount)> unchecked_{};
  std::array<size_t, static_cast<size_t>(Domain::kCount)> input_counts_{};
  std::map<std::string, std::set<uint32_t>, std::less<>> path_index_;
  // Derived from typed keys. The entries are discovery hints within the
  // checked resolution namespace and carry no serialized coverage authority.
  std::map<std::string, std::set<uint32_t>, std::less<>> directory_paths_;
  struct ScopedDomainPlan {
    uint64_t generation = 0;
    ScopedDomainKind kind = ScopedDomainKind::kDirectory;
    size_t ordered_edges = 0;
    size_t bytes = 0;
    std::shared_ptr<ComponentSnapshot::Reservation> charge;
    std::vector<uint32_t> queries;
    std::vector<QueryEdge> inputs;
  };
  struct ComponentCell {
    DependencyId query;
    uint32_t accepted_result = 0;
    ScopedDomainPlan scoped_domain;
  };
  std::map<uint64_t, ComponentCell> components_;
  // Query trace changes retire only domains that included that query.
  std::map<uint32_t, std::set<uint64_t>> scoped_domain_users_;
  size_t scoped_domain_bytes_ = 0;
  bool discovery_overflow_ = false;
  std::weak_ptr<const void> owner_;
  uint64_t generation_ = 0;
  uint64_t input_revision_ = 1;
  uint64_t filesystem_epoch_ = 0;
  bool filesystem_epoch_known_ = false;
  size_t owned_bytes_ = 4096;
  size_t byte_limit_;
  uint64_t revision_ = 1;
  Counters counters_;
};

}  // namespace capsule_arena
#endif
