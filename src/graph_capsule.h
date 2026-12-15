// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef GRAPH_CAPSULE_H_
#define GRAPH_CAPSULE_H_

#include "capsule_admission.h"

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>
#include "capsule_arena.h"
#include "capsule_component_snapshot.h"
#include "capsule_graph.h"
#include "capsule_sequence.h"
#include "emission_cache.h"
#include "observation.h"

struct DepNode;
class Evaluator;
class Symbol;
class CommandEvaluator;
namespace capsule_arena {
class SafetyCertificates;
struct TypedAtomNamespace;
}  // namespace capsule_arena
struct Command;
struct RuntimeRecipeProfile;
struct EmissionRecord;
class GenerationAdviceOwner;
struct GenerationComponentOrigin;
namespace resolved_graph {
class ContextTable;
struct Node;
struct ChildQuery;
}  // namespace resolved_graph
namespace graph_capsule {
struct RetainedSafetyDraft;

std::unique_ptr<capsule_arena::ComponentSnapshot::Source>
OpenCommittedComponentPage(
    const std::string& path,
    std::function<bool(size_t, const std::string&)> check,
    size_t owned_bytes);
// A Boolean result of the ordinary implicit prerequisite feasibility search.
// The owned transcript keeps the selected branch's actual reads and Interns.
std::optional<ObservationRecord> CaptureSelectionAvailability(
    std::string_view output,
    std::string_view rule,
    bool available,
    const ObservationBlock& trace);
bool VisitSelectionAvailability(
    const ObservationRecord& record,
    const std::function<bool(const ObservationRecord&)>& visitor);

// The effective source chosen by ResolveVpathInput after the kind guards.
// The catalogue and namespace are authority. The primitive reads are its tape.
struct MappedProvider {
  std::string_view owner, lexical, context, scope, catalogue, resolved;
  static std::optional<MappedProvider> Read(const ObservationRecord& record);
  bool SameInput(const MappedProvider& other) const;
  std::optional<ObservationRecord> Capture(const ObservationBlock& tape) const;
  static bool Visit(
      const ObservationRecord& record,
      const std::function<bool(const ObservationRecord&)>& visitor);
};

// This is a terminal consumer packet, not a serialized DepNode. An interior
// producer has no evaluator pointers, Vars, or current-session Symbol IDs.
// Dictionary references belong to the packet store's checked immutable owner.
struct Operation {
  enum class Kind { kIntern, kScope, kChild, kBoundary };
  Kind kind;
  std::string value;  // intern dictionary reference or canonical decimal index
  std::string request;  // checked kind/index/ChildQuery for an interior edge
  std::shared_ptr<const resolved_graph::ChildQuery> child_query = {};
  std::shared_ptr<const ObservationRecord> scope_event = {};
  size_t index = 0;
};
struct FactSlot {
  std::shared_ptr<const ObservationRecord> record;
  size_t index;
  enum class Probe { kMembership, kMetadata, kMissing, kReadlink, kProjection };
  Probe probe = Probe::kMembership;
  std::array<uint64_t, 8> metadata{};
  int64_t link_size = -1;
  int link_error = 0;
  static std::shared_ptr<const FactSlot> Compile(
      std::shared_ptr<const ObservationRecord> record,
      size_t index);
  bool MatchesFilesystem() const;
};
struct Producer {
  struct FactRead {
    size_t index;  // Own fact occurrence or private child producer.
    bool child;
  };
  std::array<std::string, 4> names;  // output, lexical, VPATH, pattern
  std::string flags, scope, selected_rule, key, output_kind, result_identity;
  std::string file, line, rule_file, rule_line;
  std::array<std::vector<std::string>, 3> inputs;
  std::vector<std::string> implicit_inputs;
  std::vector<Operation> operations;
  std::vector<std::string> facts;
  std::vector<FactRead> fact_reads;
  // One byte per observed event. 'f' and 'o' consume the next fact or
  // operation respectively. The checked Record owns both arrays.
  std::string event_order;
  // Checked store-local slots, never encoded. Strong owners keep decoded
  // immutable facts alive; request-local certificates use these exact slots.
  std::vector<std::shared_ptr<const FactSlot>> checked_facts;
  // Prepared/runtime state, publication instructions and emitted fragments are
  // owned exact records, shared through immutable dictionary references.
  std::string preparation, emission;
  std::string definitions;
  std::shared_ptr<const EmissionRecord> emission_consumer;
  bool leaf = false;
  bool implicit = false;
};
std::string EncodeProducerObservable(const Producer& producer,
                                     const resolved_graph::Node& semantic);
struct BoundaryFamily {
  size_t id;
};  // Pure store-local identity; never persisted.
struct Boundary {
  std::string kind, index;
  std::string raw, query, parent, context, used, edge, producer, interface;
  std::string final_interface;
  std::shared_ptr<const BoundaryFamily> family = {};
  std::string_view final_bytes;
};
struct Record {
  static constexpr size_t kLimit = 2 * 1024 * 1024;
  static constexpr size_t kProducerLimit = 8192;
  std::string key, catalogue, incoming_scope, effective_scope;
  std::shared_ptr<const resolved_graph::ContextTable> checked_owner;
  bool references_checked =
      false;  // Transient checked namespace, never encoded.
  std::vector<Producer> producers;  // preorder; zero is the boundary root
  std::vector<Boundary> boundaries;
  // Recipe preparation is postorder, Ninja emission preorder. Keeping the
  // two operation orders explicit avoids moving effects across boundaries.
  std::vector<size_t> preparation_order;
  // Exact external fact read order across the private producer traversal.
  // Older packets did not persist this sequence and cannot seed a query.
  std::vector<std::string> ordered_facts;
  bool ordered_facts_complete = false;
  bool mixed_facts_complete = false;
  bool event_order_complete = false;
  bool selection_availability = false;  // Checked record only.
  bool mapped_provider = false;         // Checked record only.
  uint64_t capture_epoch = 0;           // Request-local only; never serialized.
  bool capture_epoch_valid = false;
  std::string Encode() const;
  static bool Decode(std::string_view bytes, Record* result);
};
std::optional<size_t> RecordCapacityBound(
    const Record& record,
    const resolved_graph::ContextTable* expected_owner,
    size_t limit);

// A tuple and its atom IDs are valid only in this immutable generation. The
// record handle retains the generation and its checked dictionary owner.
struct ArenaGeneration {
  std::shared_ptr<const capsule_arena::AtomTable> atoms;
  std::shared_ptr<const capsule_arena::AtomTable> graph_atoms;
  std::shared_ptr<const capsule_arena::TypedAtomNamespace> typed_atom_owner;
  // Exact strict sidecar read from this publication; optional and bounded.
  std::shared_ptr<const std::string> scoped_safety_wire;
  std::map<capsule_arena::ResolutionKey, std::string> targets;
  std::set<capsule_arena::ResolutionKey> paged_keys;
  // Request-delta generations retain their exact predecessor and replace
  // only touched target slots. Existing graph pages keep their old owner.
  std::shared_ptr<const ArenaGeneration> parent;
  std::shared_ptr<const GenerationAdviceOwner> publication_owner;
  std::set<std::string, std::less<>> replaced_targets;
  size_t depth = 0;
  // Strict same-origin aggregate root authority. Borrowed graphs do not
  // inherit these entries without a separately checked current selector.
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      paged_root_charge;
  std::vector<std::pair<capsule_arena::NameId, uint32_t>> paged_roots;
  std::string launch_environment_id;
  std::string launch_environment_bytes;

  const std::string* FindTarget(const capsule_arena::ResolutionKey& key) const {
    const auto found = targets.find(key);
    if (found != targets.end())
      // A delta tuple is not yet paired to the exact immutable packet key.
      // Its record remains available through the ordinary checked key path.
      return parent ? nullptr : &found->second;
    const auto* inherited = parent ? parent->FindTarget(key) : nullptr;
    return inherited && !replaced_targets.count(*inherited) ? inherited
                                                            : nullptr;
  }
  bool HasPagedKey(const capsule_arena::ResolutionKey& key) const {
    const auto name =
        graph_atoms ? graph_atoms->Get(key.name) : std::string_view();
    if (!name.empty() && replaced_targets.count(name))
      return false;
    return paged_keys.count(key) || (parent && parent->HasPagedKey(key));
  }

  std::string_view LaunchEnvironment(std::string_view id) const {
    return id == launch_environment_id
               ? std::string_view(launch_environment_bytes)
               : std::string_view();
  }
};
using ArenaLease = std::shared_ptr<const ArenaGeneration>;
struct RecordHandle {
  ArenaLease generation;
  std::shared_ptr<const Record> record;
  explicit operator bool() const { return generation && record; }
};

inline constexpr size_t kTypedRootLimit = 8;
// The shared accepted-owner pool uses partial grants; verify before allocation.
std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> AcceptedBudget();
std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> OldOwnerBudget();
bool BoundedAggregateEnabled();

struct DirectComponentLease {
  std::shared_ptr<const capsule_arena::ComponentSnapshot> index;
  capsule_arena::ComponentSnapshot::Lease root;
  capsule_arena::ResolutionKey key;
  bool structural_root = false;
  ArenaLease arena;
  std::string graph_source, graph_identity;
  uint32_t source_ordinal = 0;
  uint32_t structural_roots = 0;
  size_t index_owner_bytes = 0;
  size_t page_owner_bytes = 0;
  std::shared_ptr<const GenerationComponentOrigin> origin;
  std::string component_catalog_identity;
  std::shared_ptr<const capsule_arena::TypedAtomNamespace> typed_atom_owner;
  explicit operator bool() const { return index && root.page; }
};

using DirectComponentSet =
    std::map<std::string, DirectComponentLease, std::less<>>;

struct TypedRetirementReceipt {
  size_t pages = 0, bytes = 0;
};

// The authority fills this only after query/fact/reference preflight. These
// pointers are fresh invocation bindings, never serialized. One boundary facade
// can therefore hand a whole packet to Ninja without interior DepNodes or Vars.
struct PreparedConsumer;
struct PreparedTemplate;
struct PreparedReplayPlan;
struct ValueOnlyNameCertificate;
struct PreparationName;
using PreparationHandle = std::shared_ptr<const PreparedConsumer>;
struct PreparationAuthority {
  const PreparedConsumer* program = nullptr;
  uint64_t effect_epoch = 0;
};
struct AggregateRootRequest {
  explicit AggregateRootRequest(std::pmr::memory_resource* storage)
      : source_views(storage), fragments(storage) {}
  ArenaLease lease;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      recipe_descriptor_draft;
  DirectComponentLease snapshot;
  capsule_arena::SnapshotHandle snapshot_root, snapshot_action, snapshot_source;
  capsule_arena::GraphHandle root, action;
  std::pmr::vector<capsule_arena::NodeView> source_views;
  std::pmr::vector<std::shared_ptr<const EmissionRecord>> fragments;
  std::shared_ptr<const PreparedReplayPlan> replay_plan;
  std::shared_ptr<const ValueOnlyNameCertificate> value_only_names;
  uint64_t recipe_epoch = 0, effect_epoch = 0;
  std::function<bool()> preflight;
  std::function<void(CommandEvaluator*)> prelude_transition;
  std::function<DepNode*()> materialize_selection_companion;
  // Checked scoped single-root fallback before publication.
  std::function<DepNode*()> materialize_scoped;

  std::shared_ptr<const void> DemandOwner() const {
    if (snapshot)
      return snapshot.root.page;
    return root.owner;
  }
  uint64_t DemandGeneration() const {
    return snapshot ? 1 : root.owner->generation();
  }
};
// One immutable multi-root DAG, including ordered private edges and shared
// boundary vertices. Request bindings and readiness never live in this owner.
struct Family {
  struct Edge {
    bool child;
    uint32_t index;
  };
  struct Span {
    size_t begin, end;
  };
  struct Root {
    std::shared_ptr<const Record> record;
    std::vector<Span> producers;
    std::vector<uint32_t> boundaries;
    std::vector<uint32_t> unique_boundaries;
  };
  std::vector<Root> roots;
  capsule_arena::Sequence<Edge> edges;
  std::vector<const Boundary*> boundary_contracts;
  std::vector<std::vector<uint32_t>> roots_by_boundary;
};
std::optional<size_t> FamilyCapacityBound(
    const Family& family,
    const resolved_graph::ContextTable* expected_owner,
    size_t limit);
struct FamilyRequest {
  std::shared_ptr<const Family> owner;
  std::vector<DepNode*> nodes;
  std::vector<uint32_t> remaining;
  std::vector<bool> leaf;
  std::vector<bool> ninja_leaf_done;
  uint64_t region = 0, vpath = 0;
  uint64_t contract_region = 0, contract_inventory = 0;
  size_t binding_revision = 0, contract_revision = 0;
  std::vector<bool> valid_roots;
};
class BoundaryBindings {
 public:
  void resize(size_t count) { local_.resize(count); }
  void Share(std::shared_ptr<FamilyRequest> request, size_t root) {
    request_ = std::move(request);
    root_ = root;
  }
  size_t size() const {
    return request_ ? request_->owner->roots[root_].boundaries.size()
                    : local_.size();
  }
  DepNode*& operator[](size_t index) {
    return request_
               ? request_
                     ->nodes[request_->owner->roots[root_].boundaries[index]]
               : local_[index];
  }
  DepNode* operator[](size_t index) const {
    return const_cast<BoundaryBindings*>(this)->operator[](index);
  }

 private:
  std::shared_ptr<FamilyRequest> request_;
  size_t root_ = 0;
  std::vector<DepNode*> local_;
};
struct Adopted {
  DepNode* root = nullptr;
  std::shared_ptr<const Record> record;
  std::shared_ptr<const Record> retained_source;
  ArenaLease arena_owner;
  std::optional<capsule_arena::ResolutionKey> arena_key;
  std::shared_ptr<const resolved_graph::ContextTable> values;
  BoundaryBindings boundaries;
  std::shared_ptr<FamilyRequest> family;
  size_t family_root = 0;
  bool lazy_edges = false;
  std::pmr::vector<std::shared_ptr<const EmissionRecord>> fragments;
  std::vector<PreparationHandle> preparations;
  mutable std::vector<PreparationAuthority> preparation_authority;
  std::function<void()> materialize;
  std::function<bool()> still_current;
  std::optional<uint64_t> selection_effect_epoch;
  bool invalidated = false;
};
PreparationHandle OpenPreparation(
    const std::string& id,
    std::shared_ptr<const resolved_graph::ContextTable> values);
// Parses a self-contained static preparation from a pinned graph atom into a
// private exact dictionary. It grants no current demand, fact or replay proof.
bool ValidateSnapshotPreparation(
    const std::shared_ptr<const capsule_arena::ArenaSnapshot>& page,
    uint32_t ordinal);
// Typed selected replay borrows the immutable template and scope directly.
// Its exact graph owner must match the live replay demand.
std::shared_ptr<const PreparedTemplate> OpenTypedPreparedTemplate(
    const capsule_arena::GraphHandle& graph,
    const std::shared_ptr<std::pmr::memory_resource>& storage);
std::shared_ptr<const PreparedTemplate> OpenTypedPreparedTemplate(
    const std::shared_ptr<const capsule_arena::ArenaSnapshot>& page,
    uint32_t ordinal,
    const std::shared_ptr<std::pmr::memory_resource>& storage);

bool ValidatePreparation(
    const PreparationHandle& handle,
    std::vector<std::pair<std::string, bool>>* durability = nullptr);
const std::vector<std::string>& RuntimeContexts(
    const PreparationHandle& handle);
void ReplayPreparation(const PreparationHandle& handle,
                       Evaluator* evaluator,
                       std::string_view scope = {},
                       const PreparationAuthority* authority = nullptr);
std::string SealPreparation(std::string_view encoded,
                            resolved_graph::ContextTable* values);
bool ObjectsCurrent(const Record& packet,
                    const resolved_graph::ContextTable& values,
                    std::pmr::vector<std::shared_ptr<const EmissionRecord>>*
                        fragments = nullptr,
                    std::vector<PreparationHandle>* preparations = nullptr,
                    const Adopted* checked = nullptr,
                    bool check_files = true);

// Append-only checked data/dictionary segments plus a small reachable index.
// Payload objects and root membership are separate: deleting a root writes a
// tombstone instead of rewriting unrelated payloads. Compaction is explicit
// and bounded; generation leases retain previous segment readers.
class Store {
 public:
  static constexpr size_t kLimit = 128 * 1024 * 1024;
  static constexpr size_t kRootLimit = 4096;
  static constexpr size_t kSegmentLimit = 20;
  static DirectComponentLease OpenDirectComponent(
      const std::string& path,
      const std::string& identity,
      const std::string& globals,
      std::string_view target,
      size_t budget = kLimit,
      const DirectComponentSet* resident = nullptr,
      DirectComponentSet* opened = nullptr);
  bool PrepareDirectComponents(const std::vector<Symbol>& targets);
  DirectComponentLease OpenDirectComponent(std::string_view target) const;
  bool RetainDirectComponent(const DirectComponentLease& lease,
                             std::string_view target);
  Store(std::string path,
        std::string identity,
        std::string globals,
        std::shared_ptr<resolved_graph::ContextTable> values,
        size_t capture_limit = kLimit - 16 * 1024 * 1024,
        bool acquire_previous = true,
        size_t raw_payload_limit = capsule_admission::kAcceptedLimit);
  ~Store();
  Store(const Store&) = delete;
  Store& operator=(const Store&) = delete;
  std::string_view Find(std::string_view target) const;
  bool Retain(std::string_view target,
              std::shared_ptr<const Record> checked = {});
  void Forget(std::string_view target);
  bool Replace(std::string target, const Record& record);
  bool Save();
  std::optional<capsule_admission::CaptureSummary> SummarizeAdmission() const;
  const std::shared_ptr<resolved_graph::ContextTable>& values() const;
  size_t loaded_records() const;
  capsule_arena::SafetyCertificates& SafetyCertificates();
  void MarkComponentSafetyDirty();
  bool HoldScopedSafetyCharge(
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge);
  void ReleaseScopedSafetyCharge(
      const std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>&
          charge);
  std::shared_ptr<const capsule_arena::SafetyCertificates> BoundSafety(
      const ArenaLease& lease) const;
  // Optional capture may attach bounded ordinary safety binding atoms before
  // freezing the original graph owner.
  void StageSafetyBindings(
      capsule_arena::AtomTable::Builder& graph_atoms) const;
  ArenaLease AcquireArena() const;
  RecordHandle FindArena(const ArenaLease& lease,
                         const capsule_arena::ResolutionKey& key);
  // Structural advice only: callers must still validate the complete request
  // and safety authority before consuming any node or emission.
  void StagePagedGraph(
      std::shared_ptr<const capsule_arena::GraphPages> graph,
      std::string_view launch_environment_id = {},
      std::vector<std::pair<capsule_arena::NameId, uint32_t>> roots = {},
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
          root_charge = {},
      std::string owned_launch = {},
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
          launch_charge = {});
  // Retain only the already checked single-root aggregate and its owners.
  // This does not stage or publish a reference by itself.
  bool RetainBoundedAggregate(const ArenaLease& lease,
                              const capsule_arena::GraphHandle& root,
                              std::string_view launch_environment_id);
  // Structural authority only; caller must independently prove current
  // demand, ownership, facts and safety before consuming this graph.
  std::optional<capsule_arena::GraphHandle> FindPagedRoot(
      const ArenaLease& lease,
      const capsule_arena::AtomTable* owner,
      capsule_arena::NameId name) const;
  std::shared_ptr<const capsule_arena::GraphPages> PagedGraph() const;
  void StageArenaKey(const capsule_arena::ResolutionKey& key,
                     std::string target);
  std::shared_ptr<const Record> OpenRecord(std::string_view target);
  void PrepareFactBatch(const std::vector<std::string>& targets);
  bool NeedsLiveResolution(std::string_view target) const;
  struct CurrentProducerFacts {
    std::string observable;
    std::string output_kind;
    std::shared_ptr<const ObservationBlock> ordered;
    uint64_t epoch;
  };
  using CurrentProducer = std::function<std::optional<CurrentProducerFacts>(
      const Record&,
      size_t,
      const resolved_graph::ChildQuery&)>;
  // The checked interior pattern producer has one exact private input.
  static const Operation* PrivateSelectedInput(const Record& record,
                                               size_t producer);
  enum class SelectedProjection {
    kRule,
    kScope,
    kMappedScope,
    kVpathCatalogue
  };
  using CurrentSelectedProjection =
      std::function<std::optional<std::string>(SelectedProjection,
                                               std::string_view)>;
  using CurrentAvailability =
      std::function<std::optional<ObservationRecord>(std::string_view,
                                                     std::string_view)>;
  using CurrentMappedProvider =
      std::function<std::optional<ObservationRecord>(const MappedProvider&)>;
  // A recomputing caller consumes the replacement, when present, for proof
  // and replay. Keep the original handle for Store retention.
  std::optional<bool> FactsCurrent(
      const Record& record,
      uint64_t region,
      const std::function<bool(const FactSlot&)>& validate,
      const CurrentProducer& recompute = {},
      std::shared_ptr<const Record>* replacement = nullptr,
      const CurrentSelectedProjection& projection = {},
      const CurrentAvailability& availability = {},
      const CurrentMappedProvider& provider = {});
  struct VpathFacts {
    std::shared_ptr<const ObservationBlock> primitives;
    uint64_t epoch;
  };
  struct VpathBoundaryFacts {
    std::string producer;
    std::string interface;
    std::string context;
    uint64_t epoch;
    std::shared_ptr<const ObservationBlock> primitives;
  };
  using CurrentVpathBoundary =
      std::function<std::optional<VpathBoundaryFacts>(const Boundary&)>;
  std::optional<VpathFacts> CheckVpathFacts(
      const Record& record,
      const Evaluator& evaluator,
      const std::function<bool(const FactSlot&)>& validate,
      const CurrentVpathBoundary& current_boundary = {},
      bool mapped_verified = false) const;
  bool BindFamily(const Record& record, Adopted* adopted);
  // The quiescent worker loads pure owned bytes, never an evaluator. Each fork
  // gets a fresh BuildSession and validates the current namespace and
  // semantics.
  static bool PrimeResident(const std::string& path,
                            std::string* ordinary_reason = nullptr);
  // A value counts changed or removed typed pages. Zero is unchanged.
  static std::optional<size_t> AdoptTypedResidentDelta(
      std::string_view base,
      std::string_view payload,
      std::string_view manifest_identity,
      const std::shared_ptr<const GenerationAdviceOwner>& publication,
      TypedRetirementReceipt* retirement = nullptr);
  static bool ResidentRequest();
  static bool ResidentReadOnly();
  // Without qualified journal coverage, expire every external fact before
  // each subsequent request; no execution status grants success authority.
  static bool ReconcileResident();
  // Only a worker acquisition fork publishes refreshed advice. The quiescent
  // parent's seed remains immutable and available if that publication fails.
  static void AcquireResident(std::string_view delta_base = {});
  // Worker-only sparse transfer. Capture is called after successful graph
  // publication in the request child; admission is performed by the
  // quiescent parent against its exact resident base. False leaves it intact.
  static bool CaptureResidentDelta(std::string_view base,
                                   std::string_view published,
                                   std::string_view manifest_identity,
                                   std::string* bytes);
  static bool StageResidentDelta();
  static bool AdoptResidentDelta(
      std::string_view base,
      std::string_view bytes,
      std::shared_ptr<const GenerationAdviceOwner> publication_owner,
      std::string* reason);

 private:
  struct Impl;
  Store();
  std::unique_ptr<Impl> impl_;
};
struct ResolutionCapture {
  std::string key, incoming_scope;
  std::shared_ptr<const resolved_graph::Node> node;
  bool own_scope = false;
  std::optional<capsule_arena::ResolutionKey> arena_key;
  uint64_t effect_epoch = 0;
  bool effect_epoch_valid = false;
  std::optional<unsigned> source_kind;
  // FinishGeneration scratch. Zero means unreferenced, SIZE_MAX means shared.
  size_t parent = 0;
  size_t packet_index = SIZE_MAX;
};
struct RecipeCapture {
  std::string encoded;
  std::vector<std::string> interns;
  std::string definitions;
};
struct Session {
  bool enabled = false;
  bool ordinary_worker = false;
  // A fresh ordinary request may prove canonical recipe identity without
  // opening or consuming a retained graph.
  bool ordinary_recipe_proof = false;
  bool resident_delta_saved = false;
  bool resident_delta_staged = false;
  bool empty_implicit_catalogue = false;
  std::shared_ptr<const RetainedSafetyDraft> retained_safety_draft;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> snapshot_budget;
  // Acquisition is separate from adoption. Bound drafts before query traces,
  // metadata atoms or preparation programs can be allocated.
  static constexpr size_t kCaptureRoots = 512;
  static constexpr size_t kCaptureNodes = 8192;
  size_t capture_roots = 0;
  size_t capture_nodes = 0;
  std::map<std::string, std::shared_ptr<PreparationName>, std::less<>>
      preparation_names;
  std::map<std::string, std::shared_ptr<const std::string>, std::less<>>
      preparation_read_sets;
  Evaluator* evaluator = nullptr;
  uint64_t recipe_epoch = 0;
  std::string invocation, model_invocation, globals, catalogue;
  std::map<std::string, std::string, std::less<>> global_definitions;
  std::map<std::string, bool, std::less<>> definition_certificates;
  std::shared_ptr<resolved_graph::ContextTable> values;
  std::shared_ptr<Store> store;
  capsule_admission::Policy admission;
  std::map<const DepNode*, ResolutionCapture> resolutions;
  std::map<const DepNode*, RecipeCapture> preparations;
  std::map<const DepNode*, EmissionRecord> emissions;
  std::vector<DepNode*> roots;
  // Actual ordered demand roots, distinct from the bounded legacy packet set.
  std::vector<DepNode*> demand_roots;
  std::vector<DepNode*> all_nodes;
  std::vector<DepNode*> aggregate_island_nodes;
  std::vector<DepNode*> aggregate_island_roots;
  bool mixed_selection_demand = false;
  std::set<const DepNode*> aggregate_actions;
  // Captured at the authoritative Build boundary; it is never an admission
  // certificate until the current request independently reconstructs it.
  std::map<const DepNode*, std::string> aggregate_action_proofs;
  std::map<const DepNode*, std::string> aggregate_action_traces;
  std::set<std::string> output_names;
  uint64_t inventory_revision = 0;
  // Narrow ordinary-only witness; retained/tagged/mixed/recursive graphs do
  // not produce it. It is request-local and checked again at Save.
  bool ordinary_demand_complete = false;
  uint64_t ordinary_demand_inventory = 0, ordinary_demand_recipe = 0,
           ordinary_demand_effect = 0;
  std::vector<std::string> ordinary_demand_roots;
  std::set<std::string> ordinary_rule_outputs;
  std::vector<std::shared_ptr<Adopted>> accepted;
  std::map<std::pair<const resolved_graph::ContextTable*, std::string>,
           PreparationHandle>
      preparation_views;
  std::vector<std::shared_ptr<void>> builder_owners;
};
Session& Current();
bool Enabled();
bool Capturing(const DepNode* node);
bool AggregateCaptureActive();
bool AggregateCaptureConfigured();
void PrepareAggregateCapture();
void SetInvocation(std::string bytes, std::string model_bytes);
bool GlobalContext(Evaluator* evaluator, std::string* bytes);
std::string Interface(const DepNode& node,
                      bool complete,
                      std::string_view edge = {});
bool FrontendSafe(const DepNode& node, Evaluator* evaluator);
bool FrontendDemandSafe(const std::vector<std::unique_ptr<DepNode>>& nodes,
                        Evaluator* evaluator);
void CapturePreparation(const DepNode& node,
                        CommandEvaluator* evaluator,
                        const std::string& directory,
                        RuntimeRecipeProfile* profile,
                        std::vector<Command>* commands);
void FinishGeneration();
}  // namespace graph_capsule
#endif
