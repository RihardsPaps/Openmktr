// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "graph_capsule.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <deque>
#include <filesystem>
#include <functional>
#include <type_traits>
#include <unordered_set>
#include <variant>
#include "capsule_atom_store.h"
#include "capsule_component_snapshot.h"
#include "capsule_queries.h"
#include "capsule_snapshot.h"
#include "capsule_worker_delta.h"
#include "command.h"
#include "eval.h"
#include "expr.h"
#include "fact_stats.h"
#include "fileutil.h"
#include "flags.h"
#include "generation.h"
#include "graph_optimization.h"
#include "recipe_state.h"
#include "resolved_graph.h"
#include "reuse_attribution.h"
#include "session.h"
#include "stats.h"

namespace {
constexpr size_t kRequestSidecarLimit =
    capsule_admission::kSidecarLimit - capsule_admission::kMiB;

std::shared_ptr<capsule_arena::ComponentSnapshot::Budget>
RequestSidecarProcessBudget() {
  static auto budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          kRequestSidecarLimit);
  return budget;
}

size_t RequestSidecarLimit() {
  // Marker contents let tests tighten the same pool between otherwise
  // identical invocations, including failures partway through multi-root
  // staging.
  const char* marker = getenv("OMKTR_TEST_REQUEST_SIDECAR_MARKER");
  if (!marker)
    return kRequestSidecarLimit;
  const int fd = open(marker, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return kRequestSidecarLimit;
  char text[32];
  const ssize_t count = read(fd, text, sizeof(text));
  close(fd);
  if (count <= 0 || count == static_cast<ssize_t>(sizeof(text)))
    return kRequestSidecarLimit;
  size_t value;
  auto parsed = std::from_chars(text, text + count, value);
  return parsed.ec == std::errc() && parsed.ptr == text + count
             ? std::min(value, kRequestSidecarLimit)
             : kRequestSidecarLimit;
}
}  // namespace

struct BuildSession::RequestSidecarBudget {
  std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          RequestSidecarLimit(),
          RequestSidecarProcessBudget());
};

std::shared_ptr<std::pmr::memory_resource> BuildSession::NewRequestSidecar() {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  if (!request_sidecars_)
    request_sidecars_ = std::make_shared<RequestSidecarBudget>();
  // A page allows for the ticket and its control bookkeeping. The existing
  // resource separately charges its own mapping and all actual data pages.
  constexpr size_t kTicketCapacity = 4096;
  auto ticket = request_sidecars_->budget->ReserveExact(kTicketCapacity);
  if (!ticket)
    throw std::bad_alloc();
  auto scope = capsule_arena::MappedReservationMemoryResource::Create(ticket);
  RecordStatCounter("capsule.request_sidecar.opened_scopes");
  return scope;
}

size_t BuildSession::RequestSidecarBytes() const {
  std::lock_guard<std::recursive_mutex> lock(mutex_);
  return request_sidecars_ ? request_sidecars_->budget->retained_bytes() : 0;
}

size_t BuildSession::ProcessRequestSidecarBytes() {
  return RequestSidecarProcessBudget()->retained_bytes();
}

namespace graph_capsule {
namespace {
using View = std::string_view;

std::array<View, 9> BoundaryKey(View scope, const Boundary& boundary) {
  return {scope,
          boundary.query,
          boundary.context,
          boundary.used,
          boundary.edge,
          boundary.producer,
          boundary.interface,
          boundary.final_interface,
          boundary.kind == "2" ? "validate" : "inherit"};
}
constexpr std::string_view kCapsuleEmissionKey = "terminal-capsule-fragment-v1";
bool Field(View* input, std::string* value) {
  return ConsumeGraphString(input, value) && value->size() <= Record::kLimit;
}
bool List(View* input,
          std::vector<std::string>* values,
          size_t limit = Record::kProducerLimit * 8) {
  View list;
  if (!ConsumeGraphStringView(input, &list))
    return false;
  while (!list.empty()) {
    std::string value;
    if (values->size() == limit || !Field(&list, &value))
      return false;
    values->push_back(std::move(value));
  }
  return true;
}
void List(const std::vector<std::string>& values, std::string* output) {
  std::string list;
  for (const auto& value : values)
    AppendGraphString(value, &list);
  AppendGraphString(list, output);
}
bool Number(View text, size_t limit, size_t* result) {
  return resolved_graph::Number(text, limit, result);
}
// Graph-only publications have no ordinary tuple index.
constexpr char kEmptyIndexWire[] =
    "\x0e\0\0\0\0\0\0\0"
    "arena-index-v2";
constexpr View kEmptyIndex(kEmptyIndexWire, sizeof(kEmptyIndexWire) - 1);

bool DecodePagedLaunch(View input, View* id, View* bytes) {
  View schema;
  return ConsumeGraphStringView(&input, &schema) &&
         schema == "paged-launch-environment-v1" &&
         ConsumeGraphStringView(&input, id) && !id->empty() &&
         id->size() <= 512 && ConsumeGraphStringView(&input, bytes) &&
         input.empty();
}

struct PagedManifest {
  View schema, atoms, node_names, edge_names, graph_index;
  size_t nodes, edges, boundaries;

  bool Decode(View input, View identity) {
    View safety, saved;
    const auto count = [&](size_t* value) {
      View text;
      return ConsumeGraphStringView(&input, &text) &&
             Number(text, UINT32_MAX, value);
    };
    if (!ConsumeGraphStringView(&input, &schema) ||
        (schema != "paged-graph-manifest-v2" &&
         schema != "paged-graph-manifest-v3" &&
         schema != "paged-graph-manifest-v4" &&
         schema != "paged-graph-manifest-v5") ||
        !count(&nodes) || !nodes || !count(&edges) || !count(&boundaries) ||
        !ConsumeGraphStringView(&input, &safety) || safety != "unknown" ||
        !ConsumeGraphStringView(&input, &atoms) ||
        !ConsumeGraphStringView(&input, &node_names) ||
        !ConsumeGraphStringView(&input, &edge_names))
      return false;
    if ((schema == "paged-graph-manifest-v4" ||
         schema == "paged-graph-manifest-v5") &&
        !ConsumeGraphStringView(&input, &graph_index))
      return false;
    if (schema == "paged-graph-manifest-v5" &&
        (!ConsumeGraphStringView(&input, &saved) || saved != identity))
      return false;
    return input.empty();
  }
};

template <class PageName>
void EncodePagedManifest(const capsule_arena::GraphPages& graph,
                         View binding,
                         View index,
                         View identity,
                         size_t node_pages,
                         size_t edge_pages,
                         PageName name,
                         std::pmr::string* result) {
  AppendGraphString("paged-graph-manifest-v5", result);
  for (size_t count :
       {graph.node_count(), graph.edge_count(), graph.boundary_count()}) {
    char digits[32];
    const auto end = std::to_chars(digits, digits + sizeof(digits), count).ptr;
    AppendGraphString(View(digits, end - digits), result);
  }
  AppendGraphString("unknown", result);
  AppendGraphString(binding, result);
  size_t begin = 0;
  for (size_t count : {node_pages, edge_pages}) {
    uint64_t bytes = 0;
    for (size_t i = begin; i < begin + count; ++i)
      bytes += sizeof(uint64_t) + name(i).size();
    char length[8];
    StoreGraphUint64(bytes, length);
    result->append(length, sizeof(length));
    for (size_t i = begin; i < begin + count; ++i)
      AppendGraphString(name(i), result);
    begin += count;
  }
  AppendGraphString(index, result);
  AppendGraphString(identity, result);
}

struct CapacityMeter {
  size_t limit, total = 0;
  bool Add(size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  }
  template <class StringType>
  bool String(const StringType& value) {
    return Add(value.capacity(), 1) && Add(1, 128);
  }
  bool Strings(const std::vector<std::string>& values) {
    if (!Add(values.capacity(), sizeof(std::string)))
      return false;
    for (const auto& value : values)
      if (!String(value))
        return false;
    return true;
  }
  bool Observation(const std::shared_ptr<const ObservationRecord>& record) {
    return !record ||
           (Add(1, sizeof(ObservationRecord) + 512) && Strings(record->fields));
  }
  bool Fact(const std::shared_ptr<const FactSlot>& fact) {
    return !fact ||
           (Add(1, sizeof(FactSlot) + 512) && Observation(fact->record));
  }
  bool Emission(const std::shared_ptr<const EmissionRecord>& value) {
    if (!value)
      return true;
    if (!Add(1, sizeof(EmissionRecord) + 512))
      return false;
    for (const auto* field :
         {&value->target, &value->key, &value->rule_key, &value->rule_name,
          &value->recipe_owner, &value->pinned, &value->pinned_command,
          &value->launch_environment_id})
      if (!String(*field))
        return false;
    if (!String(value->rule) || !String(value->edge) ||
        !Strings(value->dependencies) || !Strings(value->depfiles) ||
        !Strings(value->interns) ||
        !Add(value->publications.capacity(), sizeof(EmissionPublication)) ||
        !Add(value->replacements.capacity(), sizeof(EmissionReplacement)))
      return false;
    for (const auto& item : value->publications)
      if (!String(item.base) || !String(item.bytes) || !String(item.path))
        return false;
    for (const auto& item : value->replacements)
      if (!String(item.text))
        return false;
    return true;
  }
};
}  // namespace

std::optional<size_t> RecordCapacityBound(
    const Record& record,
    const resolved_graph::ContextTable* expected_owner,
    size_t limit) {
  if (record.checked_owner && record.checked_owner.get() != expected_owner)
    return {};
  CapacityMeter meter{limit};
  if (!meter.Add(1, sizeof(Record) + 4096))
    return {};
  for (const auto* field : {&record.key, &record.catalogue,
                            &record.incoming_scope, &record.effective_scope})
    if (!meter.String(*field))
      return {};
  if (!meter.Add(record.producers.capacity(), sizeof(Producer)) ||
      !meter.Add(record.boundaries.capacity(), sizeof(Boundary)) ||
      !meter.Add(record.preparation_order.capacity(), sizeof(size_t)) ||
      !meter.Strings(record.ordered_facts))
    return {};
  for (const auto& producer : record.producers) {
    for (const auto& name : producer.names)
      if (!meter.String(name))
        return {};
    for (const auto* field :
         {&producer.flags, &producer.scope, &producer.selected_rule,
          &producer.key, &producer.output_kind, &producer.result_identity,
          &producer.file, &producer.line, &producer.rule_file,
          &producer.rule_line, &producer.event_order, &producer.preparation,
          &producer.emission, &producer.definitions})
      if (!meter.String(*field))
        return {};
    for (const auto& inputs : producer.inputs)
      if (!meter.Strings(inputs))
        return {};
    if (!meter.Strings(producer.implicit_inputs) ||
        !meter.Strings(producer.facts) ||
        !meter.Add(producer.operations.capacity(), sizeof(Operation)) ||
        !meter.Add(producer.fact_reads.capacity(),
                   sizeof(Producer::FactRead)) ||
        !meter.Add(producer.checked_facts.capacity(),
                   sizeof(producer.checked_facts[0])) ||
        !meter.Emission(producer.emission_consumer))
      return {};
    for (const auto& fact : producer.checked_facts)
      if (!meter.Fact(fact))
        return {};
    for (const auto& operation : producer.operations) {
      if (!meter.String(operation.value) || !meter.String(operation.request) ||
          !meter.Observation(operation.scope_event))
        return {};
      if (operation.child_query) {
        if (!meter.Add(1, sizeof(resolved_graph::ChildQuery) + 512))
          return {};
        const auto& query = *operation.child_query;
        for (const auto* field :
             {&query.raw, &query.query, &query.parent, &query.used,
              &query.context, &query.edge, &query.producer, &query.interface})
          if (!meter.String(*field))
            return {};
      }
    }
  }
  for (const auto& boundary : record.boundaries) {
    for (const auto* field :
         {&boundary.kind, &boundary.index, &boundary.raw, &boundary.query,
          &boundary.parent, &boundary.context, &boundary.used, &boundary.edge,
          &boundary.producer, &boundary.interface, &boundary.final_interface})
      if (!meter.String(*field))
        return {};
    if (boundary.family && !meter.Add(1, sizeof(BoundaryFamily) + 512))
      return {};
  }
  return meter.total;
}

std::optional<size_t> FamilyCapacityBound(
    const Family& family,
    const resolved_graph::ContextTable* expected_owner,
    size_t limit) {
  CapacityMeter meter{limit};
  if (!meter.Add(1, sizeof(Family) + 4096) ||
      !meter.Add(family.roots.capacity(), sizeof(Family::Root)) ||
      !meter.Add(family.boundary_contracts.capacity(),
                 sizeof(const Boundary*)) ||
      !meter.Add(family.roots_by_boundary.capacity(),
                 sizeof(std::vector<uint32_t>)))
    return {};
  const auto edges = family.edges.OwnedCapacityBound(limit - meter.total);
  if (!edges || !meter.Add(*edges, 1))
    return {};
  for (const auto& roots : family.roots_by_boundary)
    if (!meter.Add(roots.capacity(), sizeof(uint32_t)) || !meter.Add(1, 128))
      return {};
  for (const auto& root : family.roots) {
    if (!meter.Add(root.producers.capacity(), sizeof(Family::Span)) ||
        !meter.Add(root.boundaries.capacity(), sizeof(uint32_t)) ||
        !meter.Add(root.unique_boundaries.capacity(), sizeof(uint32_t)) ||
        !meter.Add(3, 128))
      return {};
    if (root.record) {
      const auto record = RecordCapacityBound(*root.record, expected_owner,
                                              limit - meter.total);
      if (!record || !meter.Add(*record, 1))
        return {};
    }
  }
  return meter.total;
}

std::string EncodeProducerObservable(const Producer& producer,
                                     const resolved_graph::Node& semantic) {
  std::string observable;
  AppendGraphString("producer-observable-v1", &observable);
  for (const auto& name : producer.names)
    AppendGraphString(name, &observable);
  for (const auto* field :
       {&producer.flags, &producer.scope, &producer.selected_rule,
        &producer.file, &producer.line, &producer.rule_file,
        &producer.rule_line})
    AppendGraphString(*field, &observable);
  AppendGraphString(producer.implicit ? "implicit" : "explicit", &observable);
  for (const auto& inputs : producer.inputs)
    List(inputs, &observable);
  List(producer.implicit_inputs, &observable);
  for (const auto& command : semantic.commands)
    for (const auto* field : {&command.file, &command.line, &command.bytes})
      AppendGraphString(*field, &observable);
  for (const auto& group : semantic.queries) {
    std::string children;
    for (const auto& child : group)
      for (const auto* field : {&child.edge, &child.producer, &child.interface})
        AppendGraphString(*field, &children);
    AppendGraphString(children, &observable);
  }
  return observable;
}

std::string Record::Encode() const {
  std::string result;
  const bool mixed = ordered_facts_complete && mixed_facts_complete;
  const bool events = mixed && event_order_complete;
  if (events) {
    size_t remaining = ObservationBlock::kRecordLimit;
    for (const auto& producer : producers) {
      if (producer.event_order.size() > remaining)
        return {};
      remaining -= producer.event_order.size();
    }
  }
  for (View value : {View(events                   ? "terminal-capsule-v5"
                          : mixed                  ? "terminal-capsule-v4"
                          : ordered_facts_complete ? "terminal-capsule-v3"
                                                   : "terminal-capsule-v2"),
                     View(key), View(catalogue), View(incoming_scope),
                     View(effective_scope)})
    AppendGraphString(value, &result);
  std::string nodes;
  for (const Producer& node : producers) {
    std::string encoded;
    for (const auto& name : node.names)
      AppendGraphString(name, &encoded);
    for (const auto* field :
         {&node.flags, &node.scope, &node.selected_rule, &node.key, &node.file,
          &node.line, &node.rule_file, &node.rule_line, &node.output_kind,
          &node.result_identity})
      AppendGraphString(*field, &encoded);
    for (const auto& list : node.inputs)
      List(list, &encoded);
    List(node.implicit_inputs, &encoded);
    std::string operations;
    for (const Operation& operation : node.operations) {
      AppendGraphString(operation.kind == Operation::Kind::kIntern  ? "i"
                        : operation.kind == Operation::Kind::kScope ? "s"
                        : operation.kind == Operation::Kind::kChild ? "c"
                                                                    : "b",
                        &operations);
      AppendGraphString(operation.value, &operations);
      AppendGraphString(operation.request, &operations);
    }
    AppendGraphString(operations, &encoded);
    List(node.facts, &encoded);
    if (mixed) {
      std::string reads;
      for (const auto& read : node.fact_reads) {
        AppendGraphString(read.child ? "c" : "f", &reads);
        AppendGraphString(std::to_string(read.index), &reads);
      }
      AppendGraphString(reads, &encoded);
    }
    if (events)
      AppendGraphString(node.event_order, &encoded);
    AppendGraphString(node.preparation, &encoded);
    AppendGraphString(node.emission, &encoded);
    AppendGraphString(node.definitions, &encoded);
    AppendGraphString(node.leaf ? "leaf" : "action", &encoded);
    AppendGraphString(node.implicit ? "implicit" : "explicit", &encoded);
    AppendGraphString(encoded, &nodes);
  }
  AppendGraphString(nodes, &result);
  std::string boundary_bytes;
  for (const Boundary& boundary : boundaries) {
    std::string encoded;
    for (const auto* field :
         {&boundary.kind, &boundary.index, &boundary.raw, &boundary.query,
          &boundary.parent, &boundary.context, &boundary.used, &boundary.edge,
          &boundary.producer, &boundary.interface, &boundary.final_interface})
      AppendGraphString(*field, &encoded);
    AppendGraphString(encoded, &boundary_bytes);
  }
  AppendGraphString(boundary_bytes, &result);
  std::string order;
  for (size_t index : preparation_order)
    AppendGraphString(std::to_string(index), &order);
  AppendGraphString(order, &result);
  if (ordered_facts_complete)
    List(ordered_facts, &result);
  return result;
}

bool Record::Decode(View input, Record* output) {
  ReuseAttribution attribution("capsule.cost.packet_decode");
  if (g_flags.capsule_arena_snapshot)
    RecordStatCounter("capsule.snapshot.legacy_record_decodes");
  if (input.size() > kLimit)
    return false;
  Record record;
  std::string schema;
  if (!Field(&input, &schema) ||
      (schema != "terminal-capsule-v2" && schema != "terminal-capsule-v3" &&
       schema != "terminal-capsule-v4" && schema != "terminal-capsule-v5") ||
      !Field(&input, &record.key) || record.key.empty() ||
      !Field(&input, &record.catalogue) ||
      !Field(&input, &record.incoming_scope) ||
      !Field(&input, &record.effective_scope))
    return false;
  View nodes, boundaries, order;
  if (!ConsumeGraphStringView(&input, &nodes) ||
      !ConsumeGraphStringView(&input, &boundaries) ||
      !ConsumeGraphStringView(&input, &order))
    return false;
  record.event_order_complete = schema == "terminal-capsule-v5";
  record.mixed_facts_complete =
      record.event_order_complete || schema == "terminal-capsule-v4";
  if (schema == "terminal-capsule-v3" || record.mixed_facts_complete) {
    if (!List(&input, &record.ordered_facts,
              record.event_order_complete ? ObservationBlock::kRecordLimit
                                          : kProducerLimit * 8))
      return false;
    record.ordered_facts_complete = true;
  }
  if (!input.empty())
    return false;
  std::set<std::string> outputs;
  size_t event_room = ObservationBlock::kRecordLimit;
  while (!nodes.empty()) {
    if (record.producers.size() == kProducerLimit)
      return false;
    View node_bytes;
    Producer node;
    if (!ConsumeGraphStringView(&nodes, &node_bytes))
      return false;
    for (auto& name : node.names)
      if (!Field(&node_bytes, &name))
        return false;
    if (node.names[0].empty() || node.names[0] != node.names[1] ||
        !outputs.insert(node.names[0]).second)
      return false;
    for (auto* field :
         {&node.flags, &node.scope, &node.selected_rule, &node.key, &node.file,
          &node.line, &node.rule_file, &node.rule_line, &node.output_kind,
          &node.result_identity})
      if (!Field(&node_bytes, field))
        return false;
    size_t number;
    if (node.flags.size() != 14 ||
        node.flags.find_first_not_of("01") != std::string::npos ||
        node.scope.empty() || node.result_identity.empty() ||
        node.key.empty() ||
        (node.output_kind != "regular" && node.output_kind != "missing" &&
         node.output_kind != "other") ||
        !resolved_graph::Line(node.line, &number) ||
        !resolved_graph::Line(node.rule_line, &number))
      return false;
    for (auto& list : node.inputs)
      if (!List(&node_bytes, &list))
        return false;
    if (!List(&node_bytes, &node.implicit_inputs))
      return false;
    View operations;
    if (!ConsumeGraphStringView(&node_bytes, &operations))
      return false;
    const size_t operation_limit =
        record.event_order_complete ? event_room : kProducerLimit * 8;
    while (!operations.empty()) {
      std::string kind, value, request;
      if (node.operations.size() == operation_limit ||
          !Field(&operations, &kind) || !Field(&operations, &value) ||
          !Field(&operations, &request) || value.empty() ||
          (kind != "i" && kind != "s" && kind != "c" && kind != "b"))
        return false;
      node.operations.push_back({kind == "i"   ? Operation::Kind::kIntern
                                 : kind == "s" ? Operation::Kind::kScope
                                 : kind == "c" ? Operation::Kind::kChild
                                               : Operation::Kind::kBoundary,
                                 std::move(value), std::move(request)});
    }
    std::string kind, implicit;
    if (!List(&node_bytes, &node.facts,
              record.event_order_complete ? event_room - node.operations.size()
                                          : kProducerLimit * 8))
      return false;
    if (record.mixed_facts_complete) {
      View reads;
      if (!ConsumeGraphStringView(&node_bytes, &reads))
        return false;
      const size_t read_limit = record.event_order_complete
                                    ? node.facts.size() + node.operations.size()
                                    : kProducerLimit * 8;
      while (!reads.empty()) {
        View read_kind, index;
        size_t parsed;
        if (node.fact_reads.size() == read_limit ||
            !ConsumeGraphStringView(&reads, &read_kind) ||
            (read_kind != "c" && read_kind != "f") ||
            !ConsumeGraphStringView(&reads, &index) ||
            !Number(index, kProducerLimit * 8, &parsed))
          return false;
        node.fact_reads.push_back({parsed, read_kind == "c"});
      }
    }
    if (record.event_order_complete) {
      View events;
      if (!ConsumeGraphStringView(&node_bytes, &events) ||
          events.size() > event_room)
        return false;
      using capsule_arena::ResolutionEventKind;
      size_t next_read = 0;
      const bool matches = capsule_arena::VisitResolutionEventOrder(
          events, node.facts.size(), node.operations.size(),
          [&](ResolutionEventKind event, size_t index) {
            const bool child = event == ResolutionEventKind::kOperation;
            if (child) {
              const auto& operation = node.operations[index];
              if (operation.kind != Operation::Kind::kChild)
                return true;
              if (!Number(operation.value, kProducerLimit - 1, &index))
                return false;
            }
            if (next_read == node.fact_reads.size())
              return false;
            const auto& read = node.fact_reads[next_read++];
            return read.child == child && read.index == index;
          });
      if (!matches || next_read != node.fact_reads.size())
        return false;
      node.event_order.assign(events);
      event_room -= events.size();
    }
    if (!Field(&node_bytes, &node.preparation) ||
        !Field(&node_bytes, &node.emission) ||
        !Field(&node_bytes, &node.definitions) || !Field(&node_bytes, &kind) ||
        (kind != "leaf" && kind != "action") ||
        !Field(&node_bytes, &implicit) ||
        (implicit != "implicit" && implicit != "explicit") ||
        !node_bytes.empty())
      return false;
    node.leaf = kind == "leaf";
    node.implicit = implicit == "implicit";
    if (node.leaf && (!node.preparation.empty() ||
                      (node.flags[0] == '0' && !node.emission.empty())))
      return false;
    record.producers.push_back(std::move(node));
  }
  if (record.producers.empty())
    return false;
  if (record.ordered_facts_complete) {
    std::vector<std::string> facts;
    for (const auto& producer : record.producers)
      facts.insert(facts.end(), producer.facts.begin(), producer.facts.end());
    auto ordered = record.ordered_facts;
    std::sort(facts.begin(), facts.end());
    std::sort(ordered.begin(), ordered.end());
    if (facts != ordered)
      return false;
  }
  while (!boundaries.empty()) {
    if (record.boundaries.size() == kProducerLimit * 8)
      return false;
    View bytes;
    Boundary boundary;
    if (!ConsumeGraphStringView(&boundaries, &bytes))
      return false;
    for (auto* field :
         {&boundary.kind, &boundary.index, &boundary.raw, &boundary.query,
          &boundary.parent, &boundary.context, &boundary.used, &boundary.edge,
          &boundary.producer, &boundary.interface, &boundary.final_interface})
      if (!Field(&bytes, field))
        return false;
    size_t group, position;
    if (!Number(boundary.kind, 2, &group) ||
        !Number(boundary.index, kProducerLimit * 8, &position) ||
        !bytes.empty() || boundary.raw.empty() || boundary.query.empty() ||
        boundary.producer.empty() || boundary.interface.empty())
      return false;
    record.boundaries.push_back(std::move(boundary));
  }
  std::vector<size_t> depths(record.producers.size());
  std::vector<size_t> parents(record.producers.size()),
      positions(record.producers.size(), record.producers.size());
  for (size_t i = 0; i < record.producers.size(); ++i) {
    const Producer& node = record.producers[i];
    std::array<size_t, 3> occurrences{};
    for (const Operation& operation : node.operations) {
      if (operation.kind == Operation::Kind::kIntern ||
          operation.kind == Operation::Kind::kScope) {
        if (!operation.request.empty())
          return false;
        continue;
      }
      size_t index;
      const bool child = operation.kind == Operation::Kind::kChild;
      const size_t count =
          child ? record.producers.size() : record.boundaries.size();
      if (!count || !Number(operation.value, count - 1, &index))
        return false;
      if (child) {
        View request(operation.request), encoded;
        std::string group, position;
        size_t kind, occurrence;
        resolved_graph::ChildQuery query;
        if (!Field(&request, &group) || !Number(group, 2, &kind) ||
            !Field(&request, &position) ||
            !Number(position, kProducerLimit * 8, &occurrence) ||
            !ConsumeGraphStringView(&request, &encoded) || !request.empty() ||
            !resolved_graph::ChildQuery::Decode(encoded, &query) ||
            query.parent != node.names[0] ||
            query.producer != record.producers[index].names[0] ||
            occurrence != occurrences[kind]++)
          return false;
        if (index <= i || (parents[index] && parents[index] != i + 1) ||
            depths[i] >= 64)
          return false;
        parents[index] = i + 1;
        depths[index] = depths[i] + 1;
      } else {
        size_t kind, occurrence;
        const auto& boundary = record.boundaries[index];
        if (!operation.request.empty() || boundary.parent != node.names[0] ||
            !Number(boundary.kind, 2, &kind) ||
            !Number(boundary.index, kProducerLimit * 8, &occurrence) ||
            occurrence != occurrences[kind]++)
          return false;
      }
    }
    for (size_t kind = 0; kind < 3; ++kind)
      if (occurrences[kind] != node.inputs[kind].size())
        return false;
  }
  for (size_t i = 1; i < parents.size(); ++i)
    if (!parents[i])
      return false;
  if (record.mixed_facts_complete) {
    for (const auto& producer : record.producers) {
      size_t next_fact = 0;
      auto operation = producer.operations.begin();
      const auto skip_to_child = [&] {
        while (operation != producer.operations.end() &&
               operation->kind != Operation::Kind::kChild)
          ++operation;
      };
      for (const auto& read : producer.fact_reads) {
        if (!read.child) {
          if (read.index != next_fact++ || read.index >= producer.facts.size())
            return false;
          continue;
        }
        skip_to_child();
        size_t child;
        if (operation == producer.operations.end() ||
            !Number(operation->value, record.producers.size() - 1, &child) ||
            child != read.index)
          return false;
        ++operation;
      }
      skip_to_child();
      if (next_fact != producer.facts.size() ||
          operation != producer.operations.end())
        return false;
    }
    size_t next_fact = 0;
    std::vector<bool> visited(record.producers.size());
    const auto flatten = [&](const auto& self, size_t index) -> bool {
      if (visited[index])
        return true;
      visited[index] = true;
      const auto& producer = record.producers[index];
      for (const auto& read : producer.fact_reads) {
        if (read.child) {
          if (!self(self, read.index))
            return false;
        } else if (next_fact == record.ordered_facts.size() ||
                   producer.facts[read.index] !=
                       record.ordered_facts[next_fact++]) {
          return false;
        }
      }
      return true;
    };
    if (!flatten(flatten, 0) || next_fact != record.ordered_facts.size())
      return false;
  }
  while (!order.empty()) {
    View field;
    size_t index;
    if (!ConsumeGraphStringView(&order, &field) ||
        !Number(field, record.producers.size() - 1, &index) ||
        positions[index] != record.producers.size() ||
        record.producers[index].preparation.empty())
      return false;
    positions[index] = record.preparation_order.size();
    record.preparation_order.push_back(index);
  }
  for (size_t i = 0; i < record.producers.size(); ++i) {
    if (!record.producers[i].preparation.empty() &&
        positions[i] == record.producers.size())
      return false;
    for (const Operation& operation : record.producers[i].operations) {
      size_t child;
      if (operation.kind == Operation::Kind::kChild &&
          Number(operation.value, record.producers.size() - 1, &child) &&
          !record.producers[i].preparation.empty() &&
          !record.producers[child].preparation.empty() &&
          positions[child] >= positions[i])
        return false;
    }
  }
  *output = std::move(record);
  return true;
}
}  // namespace graph_capsule

namespace graph_capsule {
namespace fs = std::filesystem;
namespace {
constexpr size_t kAvailabilityReads = 64;
constexpr size_t kAvailabilityBytes = 32 * 1024;

bool AvailabilityRead(const ObservationRecord& read) {
  if (read.kind == ObservationKind::Intern)
    return read.fields.size() == 1 && !read.fields[0].empty() &&
           read.fields[0].find('\0') == std::string::npos;
  return (read.kind == ObservationKind::Exists ||
          read.kind == ObservationKind::FileKind ||
          read.kind == ObservationKind::Readlink ||
          read.kind == ObservationKind::Provider ||
          read.kind == ObservationKind::DirectoryMembership ||
          read.kind == ObservationKind::SelectionMembership) &&
         capsule_arena::QueryLedger::ProjectObservation(read).has_value() &&
         (read.kind != ObservationKind::Readlink ||
          read.fields[2] != std::to_string(PATH_MAX));
}

template <class Number>
bool Decimal(std::string_view text, Number* output) {
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), *output);
  return parsed.ec == std::errc() && parsed.ptr == text.data() + text.size() &&
         std::to_string(*output) == text;
}
}  // namespace

std::optional<ObservationRecord> CaptureSelectionAvailability(
    std::string_view output,
    std::string_view rule,
    bool available,
    const ObservationBlock& trace) {
  ObservationRecord record{
      ObservationKind::SelectionAvailability,
      {std::string(output), std::string(rule), available ? "1" : "0"}};
  size_t bytes = output.size() + rule.size();
  if (trace.records == 0 || trace.records > kAvailabilityReads ||
      !trace.Visit([&](const ObservationRecord& read) {
        if (!AvailabilityRead(read))
          return false;
        auto encoded = read.Encode();
        bytes += encoded.size();
        if (bytes > kAvailabilityBytes)
          return false;
        record.fields.push_back(std::move(encoded));
        return true;
      }))
    return {};
  return record;
}

bool VisitSelectionAvailability(
    const ObservationRecord& record,
    const std::function<bool(const ObservationRecord&)>& visitor) {
  const auto& fields = record.fields;
  if (record.kind != ObservationKind::SelectionAvailability ||
      fields.size() < 4 || fields.size() > 3 + kAvailabilityReads ||
      fields[0].empty() || fields[1].empty() ||
      fields[0].find('\0') != std::string::npos ||
      fields[1].find('\0') != std::string::npos ||
      (fields[2] != "0" && fields[2] != "1"))
    return false;
  size_t bytes = fields[0].size() + fields[1].size();
  for (size_t i = 3; i < fields.size(); ++i) {
    ObservationRecord read;
    bytes += fields[i].size();
    if (bytes > kAvailabilityBytes ||
        !ObservationRecord::Decode(fields[i], &read) ||
        !AvailabilityRead(read) || !visitor(read))
      return false;
  }
  return true;
}

std::optional<MappedProvider> MappedProvider::Read(
    const ObservationRecord& record) {
  const auto& f = record.fields;
  if (record.kind != ObservationKind::MappedProvider || f.size() < 7 ||
      f.size() > 70 || f[0].empty() || f[1].empty() || f[2].empty() ||
      f[3].empty() || f[4].empty() || f[0].find('\0') != std::string::npos ||
      f[1].find('\0') != std::string::npos ||
      f[5].find('\0') != std::string::npos)
    return {};
  return MappedProvider{f[0], f[1], f[2], f[3], f[4], f[5]};
}

bool MappedProvider::SameInput(const MappedProvider& other) const {
  return owner == other.owner && lexical == other.lexical &&
         context == other.context && scope == other.scope &&
         catalogue == other.catalogue;
}

namespace {
bool MappedProviderRead(const ObservationRecord& read) {
  return ((read.kind == ObservationKind::Exists ||
           read.kind == ObservationKind::FileKind) &&
          read.fields.size() == 4) ||
         (read.kind == ObservationKind::Readlink && read.fields.size() == 5 &&
          read.fields[2] != std::to_string(PATH_MAX));
}
}  // namespace

std::optional<ObservationRecord> MappedProvider::Capture(
    const ObservationBlock& tape) const {
  ObservationRecord record{
      ObservationKind::MappedProvider,
      {std::string(owner), std::string(lexical), std::string(context),
       std::string(scope), std::string(catalogue), std::string(resolved)}};
  bool summary = false;
  if (tape.records > 65 || !tape.Visit([&](const ObservationRecord& read) {
        if (read.kind == ObservationKind::Provider) {
          if (summary || read.fields.size() != 4 || read.fields[0] != lexical ||
              read.fields[1] != context || read.fields[2] != resolved ||
              read.fields[3] != catalogue)
            return false;
          summary = true;
          return true;
        }
        if (!MappedProviderRead(read))
          return false;
        record.fields.push_back(read.Encode());
        return true;
      }) ||
      !summary || !Visit(record, [](const auto&) { return true; }))
    return {};
  return record;
}

bool MappedProvider::Visit(
    const ObservationRecord& record,
    const std::function<bool(const ObservationRecord&)>& visitor) {
  if (!Read(record))
    return false;
  size_t bytes = 0;
  for (size_t i = 0; i < record.fields.size(); ++i) {
    const auto& field = record.fields[i];
    if (field.size() > 32 * 1024 - bytes)
      return false;
    bytes += field.size();
    if (i < 6)
      continue;
    ObservationRecord read;
    if (!ObservationRecord::Decode(field, &read) || !MappedProviderRead(read) ||
        !visitor(read))
      return false;
  }
  return true;
}

std::shared_ptr<const FactSlot> FactSlot::Compile(
    std::shared_ptr<const ObservationRecord> record,
    size_t index) {
  auto slot = std::make_shared<FactSlot>();
  slot->record = std::move(record);
  slot->index = index;
  const auto& fields = slot->record->fields;
  if (slot->record->kind == ObservationKind::SelectionMembership)
    return slot;
  if (slot->record->kind == ObservationKind::SelectionAvailability)
    return VisitSelectionAvailability(*slot->record,
                                      [](const auto&) { return true; })
               ? slot
               : nullptr;
  if (slot->record->kind == ObservationKind::MappedProvider)
    return MappedProvider::Visit(*slot->record,
                                 [](const auto&) { return true; })
               ? slot
               : nullptr;
  if ((slot->record->kind == ObservationKind::Exists ||
       slot->record->kind == ObservationKind::FileKind ||
       slot->record->kind == ObservationKind::Provider) &&
      fields.size() == 4) {
    slot->probe = Probe::kProjection;
    return slot;
  }
  if (slot->record->kind == ObservationKind::Metadata && fields.size() == 2) {
    if (fields[1] == "missing") {
      slot->probe = Probe::kMissing;
      return slot;
    }
    slot->probe = Probe::kMetadata;
    std::string_view rest(fields[1]);
    for (size_t i = 0; i < 8; ++i) {
      const auto end = rest.find(':');
      const auto field = rest.substr(0, end);
      if (i < 3) {
        if (!Decimal(field, &slot->metadata[i]))
          return {};
      } else {
        int64_t value;
        if (!Decimal(field, &value))
          return {};
        slot->metadata[i] = static_cast<uint64_t>(value);
      }
      if ((i == 7) != (end == std::string_view::npos))
        return {};
      if (end != std::string_view::npos)
        rest.remove_prefix(end + 1);
    }
    return slot;
  }
  if (slot->record->kind == ObservationKind::Readlink && fields.size() == 5 &&
      fields[1] == std::to_string(PATH_MAX) &&
      Decimal(fields[2], &slot->link_size) &&
      Decimal(fields[3], &slot->link_error) && slot->link_size >= -1 &&
      slot->link_size <= PATH_MAX &&
      (slot->link_error == 0 || slot->link_error == EINVAL ||
       slot->link_error == ENOENT || slot->link_error == ENOTDIR) &&
      (slot->link_size < 0
           ? slot->link_error != 0 && fields[4].empty()
           : slot->link_error == 0 &&
                 fields[4].size() == static_cast<size_t>(slot->link_size))) {
    slot->probe = Probe::kReadlink;
    return slot;
  }
  return {};
}
bool FactSlot::MatchesFilesystem() const {
  const uint64_t epoch = FilesystemObservationEpoch();
  if (FilesystemEffectsActive())
    return false;
  bool accepted = false;
  const auto& fields = record->fields;
  if (probe == Probe::kProjection) {
    accepted = record->Validate(nullptr, ObservationLog::Active());
  } else if (probe == Probe::kMetadata || probe == Probe::kMissing) {
    struct stat current;
    const bool observing = ObservationLog::Active();
    RecordStatCounter(observing ? "capsule.fact.raw_stat_requests"
                                : "capsule.fact.snapshot_stat_requests");
    const bool exists = observing ? stat(fields[0].c_str(), &current) == 0
                                  : ObserveFile(fields[0].c_str(), &current);
    const int error = exists ? 0 : errno;
    if (probe == Probe::kMissing) {
      accepted = !exists && (error == ENOENT || error == ENOTDIR);
    } else if (exists) {
#if defined(__APPLE__)
      const auto mt = current.st_mtimespec;
      const auto ct = current.st_ctimespec;
#else
      const auto mt = current.st_mtim;
      const auto ct = current.st_ctim;
#endif
      // Exactly the eight fields of GetFileIdentityFromStat, with signed
      // fields represented modulo 2^64 after checked canonical decimal decode.
      const std::array<uint64_t, 8> actual = {
          static_cast<uint64_t>(current.st_dev),
          static_cast<uint64_t>(current.st_ino),
          static_cast<uint64_t>(current.st_mode),
          static_cast<uint64_t>(current.st_size),
          static_cast<uint64_t>(mt.tv_sec),
          static_cast<uint64_t>(mt.tv_nsec),
          static_cast<uint64_t>(ct.tv_sec),
          static_cast<uint64_t>(ct.tv_nsec)};
      accepted = actual == metadata;
    }
  } else if (probe == Probe::kReadlink) {
    char bytes[PATH_MAX];
    RecordStatCounter("capsule.fact.snapshot_readlink_requests");
    const ssize_t size =
        ObservationLog::Active()
            ? readlink(fields[0].c_str(), bytes, sizeof(bytes))
            : ObserveReadlink(fields[0].c_str(), bytes, sizeof(bytes));
    const int error = size < 0 ? errno : 0;
    accepted = size == link_size && error == link_error &&
               (size < 0 || std::string_view(bytes, size) == fields[4]);
  }
  return accepted && epoch == FilesystemObservationEpoch() &&
         !FilesystemEffectsActive();
}

std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> AcceptedBudget() {
  static auto shared =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          capsule_admission::kAcceptedLimit);
  auto& request = Current().snapshot_budget;
  if (!request)
    request = shared;
  return request;
}

std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> OldOwnerBudget() {
  static auto shared =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          capsule_admission::kOldOwnerLimit);
  return shared;
}

bool BoundedAggregateEnabled() {
  return g_flags.capsule_full_context && !g_flags.capsule_arena_snapshot &&
         g_flags.capsule_validation == Flags::CapsuleValidation::kScan &&
         g_flags.capsule_refresh == Flags::CapsuleRefresh::kRestart &&
         g_flags.capsule_admission == Flags::CapsuleAdmission::kForced &&
         !Store::ResidentRequest();
}
static bool GraphChargeInBudget(const void* owner, const void* budget) {
  const auto* charge =
      static_cast<const capsule_arena::ComponentSnapshot::Reservation*>(owner);
  return charge && charge->IsSealedForBudget(budget);
}

namespace {
constexpr size_t kRawPayloadOverhead = 512;

std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> LedgerBudget() {
  static auto budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          capsule_admission::kLedgerLimit);
  return budget;
}

struct RawPayloadAccount {
  explicit RawPayloadAccount(
      size_t ceiling,
      std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> shared = {})
      : ceiling(ceiling), shared(std::move(shared)) {
    if (this->shared) {
      overhead = this->shared->ReserveExact(kRawPayloadOverhead);
    }
  }

  bool valid() const {
    return !shared || (overhead && overhead->bytes() == kRawPayloadOverhead);
  }

  bool Reserve(size_t charge) {
    size_t current = bytes.load(std::memory_order_relaxed);
    while (current <= ceiling && charge <= ceiling - current) {
      if (bytes.compare_exchange_weak(current, current + charge,
                                      std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  void Release(size_t charge) {
    bytes.fetch_sub(charge, std::memory_order_relaxed);
  }

  const size_t ceiling;
  std::atomic<size_t> bytes{kRawPayloadOverhead};
  std::shared_ptr<capsule_arena::ComponentSnapshot::Budget> shared;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> overhead;
};

struct RawPayload {
  RawPayload(
      std::shared_ptr<RawPayloadAccount> account,
      size_t charge,
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> shared)
      : account(std::move(account)),
        charge(charge),
        shared(std::move(shared)) {}
  ~RawPayload() {
    std::string().swap(data);
    account->Release(charge);
  }
  std::shared_ptr<RawPayloadAccount> account;
  size_t charge;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> shared;
  std::string data;
};
std::optional<size_t> ResidentTypedBytes(const DirectComponentSet& set,
                                         size_t limit);
}  // namespace

struct Store::Impl {
  DirectComponentSet request_direct;
  bool compatible_component_atoms = false;
  bool compact_typed_atoms = false;
  DirectComponentSet retained_direct;
  DirectComponentSet resident_direct;
  std::string typed_staged_target;
  uint32_t typed_staged_roots = 0;
  capsule_arena::SafetyCertificates safety;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      scoped_safety_charge;
  bool component_safety_dirty = false;
  std::shared_ptr<const capsule_arena::SafetyCertificates> bound_safety;
  std::shared_ptr<const std::string> bound_safety_wire;
  static constexpr size_t kBoundSafetyWireLimit = 2 * 1024 * 1024;
  static constexpr size_t kBoundSafetyDecodeBudget = 64 * 1024 * 1024;
  static constexpr size_t kBoundSafetyEncodeBudget = 64 * 1024 * 1024;
  std::string arena_bytes;
  std::string arena_index_bytes;
  std::map<capsule_arena::ResolutionKey, std::string> arena_staged;
  ArenaLease arena_generation;
  ArenaLease retained_bounded_aggregate;
  std::shared_ptr<const capsule_arena::GraphPages> paged_graph;
  std::shared_ptr<const GenerationAdviceOwner> paged_graph_owner;
  std::shared_ptr<const capsule_arena::GraphPages> staged_paged_graph;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      staged_paged_root_charge;
  capsule_arena::PagedRootIndex staged_paged_roots;
  bool admission_graph_staged = false;
  bool admission_reference_staged = false;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      staged_launch_charge;
  std::string staged_launch_environment;
  std::string paged_manifest_source, paged_manifest_identity;
  size_t arena_staged_bytes = 0;
  std::shared_ptr<RawPayloadAccount> raw_payload_account;
  struct Segment {
    std::string name, source, identity;
    std::shared_ptr<const std::string> bytes;
  };
  std::string path, identity, globals, source, root_identity;
  std::string global_name;
  std::shared_ptr<resolved_graph::ContextTable> values;
  std::vector<Segment> segments;
  std::map<std::string, View, std::less<>> previous;
  std::map<std::string, std::string> changed;
  std::map<std::string, std::shared_ptr<const std::string>, std::less<>>
      resident_delta_roots;
  size_t resident_delta_bytes = 0;
  std::vector<std::string> resident_removed;
  bool resident_removed_complete = false;
  std::set<std::string> resident_tombstones;
  std::map<std::string, std::shared_ptr<const Record>, std::less<>> checked;
  std::map<std::string, std::shared_ptr<const FactSlot>, std::less<>> facts;
  struct FactProgram {
    struct ProducerRequest {
      uint32_t query;
      size_t producer;
      const resolved_graph::ChildQuery* incoming;
      capsule_arena::DependencyId selected_input;
      size_t selection_probe_fact = SIZE_MAX;
    };
    static constexpr uint64_t kGeneration = 1;
    std::vector<std::shared_ptr<const FactSlot>> facts;
    std::vector<std::vector<uint32_t>> roots_by_fact;
    std::map<const Record*, uint32_t> roots;
    std::map<std::string, uint32_t, std::less<>> names;
    std::shared_ptr<Family> family = std::make_shared<Family>();
    std::vector<bool> ledger_roots;
    std::vector<bool> mixed_roots;
    std::vector<std::vector<ProducerRequest>> producer_requests;
    bool family_complete = true;
  };
  std::shared_ptr<const FactProgram> fact_program;
  struct PendingTrace {
    std::shared_ptr<const Record> record;
    size_t charge;
    uint64_t epoch;
    size_t availability;
    size_t mapped_provider;
  };
  std::map<const Record*, PendingTrace> current_traces;
  size_t current_trace_bytes = 0;
  void ForgetCurrentTrace(const Record* record) {
    const auto found = current_traces.find(record);
    if (found != current_traces.end()) {
      current_trace_bytes -= found->second.charge;
      current_traces.erase(found);
    }
  }
  std::shared_ptr<capsule_arena::QueryLedger> fact_ledger;
  std::unique_ptr<ObservationReadMonitor> fact_monitor;
  pid_t fact_ledger_pid = 0;
  uint64_t ledger_region = 0;
  std::set<uint32_t> replaced_fact_roots;
  std::vector<bool> refused_fact_roots;
  struct PureRefusal {
    uint64_t region = 0;
    uint64_t effect = 0;
    uint64_t recipe = 0;
  };
  std::vector<PureRefusal> pure_refusals;
  std::vector<uint32_t> required_facts;
  std::vector<bool> demanded_roots, valid_roots;
  uint64_t fact_region = 0;
  std::shared_ptr<FamilyRequest> family_request;
  std::map<std::string, std::shared_ptr<const BoundaryFamily>>
      boundary_families;
  std::set<std::string, std::less<>> reachable;
  std::map<std::string, std::shared_ptr<const EmissionRecord>> emissions;
  std::set<std::string, std::less<>> launch_environments;
  std::unique_ptr<Segment> global_segment;
  std::shared_ptr<OffsetSnapshot> native;
  std::map<std::string, std::shared_ptr<const std::string>, std::less<>>
      native_roots;
  size_t total = 0, next = 0, root_bytes = 0;
  bool capacity_accounting = false;
  size_t capture_limit = kLimit - 16 * 1024 * 1024;
  bool valid = false;

  // Optional compaction cannot assume encoded byte counts cover decoded
  // records and indexes. Unknown page/monitor owners refuse this receipt.
  std::optional<size_t> CompiledCapacityBound(size_t limit,
                                              const char** failure) const {
    *failure = "compiled-direct-owners";
    if (!request_direct.empty() || !retained_direct.empty() ||
        !resident_direct.empty() || !staged_paged_roots.empty())
      return {};
    *failure = "compiled-native";
    if (native || !native_roots.empty())
      return {};
    *failure = "compiled-paged";
    if (paged_graph || paged_graph_owner || retained_bounded_aggregate ||
        staged_paged_graph || staged_paged_root_charge || staged_launch_charge)
      return {};
    *failure = "compiled-monitor";
    if (fact_monitor)
      return {};
    *failure = "compiled-traces";
    if (!current_traces.empty())
      return {};
    *failure = "compiled-staged";
    if (!arena_staged.empty())
      return {};
    *failure = "compiled-raw-owners";
    const auto& accepted = Current().snapshot_budget;
    if (!raw_payload_account || !accepted ||
        raw_payload_account->shared != accepted ||
        !raw_payload_account->valid())
      return {};
    const size_t raw_owned =
        raw_payload_account->bytes.load(std::memory_order_relaxed);
    // In the quiescent parent, any other accepted ticket has an owner that
    // this legacy compaction receipt cannot bound.
    if (raw_owned > raw_payload_account->ceiling ||
        accepted->retained_bytes() != raw_owned)
      return {};
    CapacityMeter meter{limit};
    constexpr size_t kRawAccountOverhead =
        sizeof(RawPayloadAccount) +
        sizeof(capsule_arena::ComponentSnapshot::Budget) + 1024;
    if (!meter.Add(raw_owned, 1) || !meter.Add(1, kRawAccountOverhead))
      return {};
    *failure = "compiled-base";
    auto map_nodes = [&](const auto& map) {
      using Map = std::decay_t<decltype(map)>;
      return meter.Add(map.size(), sizeof(typename Map::value_type) + 128);
    };
    auto record = [&](const std::shared_ptr<const Record>& value) {
      if (!value)
        return false;
      const auto charge =
          RecordCapacityBound(*value, values.get(), limit - meter.total);
      return charge && meter.Add(*charge, 1);
    };
    auto segment = [&](const Segment& value) {
      return meter.String(value.name) && meter.String(value.source) &&
             meter.String(value.identity) && value.bytes &&
             meter.String(*value.bytes) && meter.Add(1, 512);
    };
    if (!meter.Add(1, sizeof(Impl) + 4096))
      return {};
    for (const auto* field :
         {&typed_staged_target, &arena_bytes, &arena_index_bytes,
          &staged_launch_environment, &paged_manifest_source,
          &paged_manifest_identity, &path, &identity, &globals, &source,
          &root_identity, &global_name})
      if (!meter.String(*field))
        return {};
    if (!meter.Add(segments.capacity(), sizeof(Segment)) ||
        !meter.Add(staged_paged_roots.capacity(),
                   sizeof(capsule_arena::PagedRootIndex::value_type)) ||
        !meter.Strings(resident_removed) || !map_nodes(previous) ||
        !map_nodes(changed) || !map_nodes(resident_delta_roots) ||
        !map_nodes(resident_tombstones) || !map_nodes(checked) ||
        !map_nodes(facts) || !map_nodes(boundary_families) ||
        !map_nodes(reachable) || !map_nodes(launch_environments) ||
        !map_nodes(emissions) || !map_nodes(replaced_fact_roots) ||
        !meter.Add(refused_fact_roots.capacity(), 1) ||
        !meter.Add(pure_refusals.capacity(), sizeof(PureRefusal)) ||
        !meter.Add(required_facts.capacity(), sizeof(uint32_t)) ||
        !meter.Add(demanded_roots.capacity(), 1) ||
        !meter.Add(valid_roots.capacity(), 1))
      return {};
    if (global_segment && !segment(*global_segment))
      return {};
    for (const auto& item : segments)
      if (!segment(item))
        return {};
    *failure = "compiled-view-owner";
    const auto view_in = [](View view, const std::string& owner) {
      const uintptr_t start = reinterpret_cast<uintptr_t>(owner.data());
      const uintptr_t pointer = reinterpret_cast<uintptr_t>(view.data());
      return pointer >= start && pointer - start <= owner.size() &&
             view.size() <= owner.size() - (pointer - start);
    };
    for (const auto& item : previous) {
      bool retained = false;
      for (const auto& part : segments)
        if (part.bytes && view_in(item.second, *part.bytes)) {
          retained = true;
          break;
        }
      if (!retained) {
        const auto found = resident_delta_roots.find(item.first);
        retained = found != resident_delta_roots.end() && found->second &&
                   view_in(item.second, *found->second);
      }
      if (!retained || !meter.String(item.first))
        return {};
    }
    *failure = "compiled-records";
    for (const auto& item : changed)
      if (!meter.String(item.first) || !meter.String(item.second))
        return {};
    for (const auto& item : resident_delta_roots)
      if (!meter.String(item.first) || !item.second ||
          !meter.String(*item.second) || !meter.Add(1, 512))
        return {};
    for (const auto& item : resident_tombstones)
      if (!meter.String(item))
        return {};
    for (const auto& item : checked)
      if (!meter.String(item.first) || !record(item.second))
        return {};
    for (const auto& item : facts)
      if (!meter.String(item.first) || !meter.Fact(item.second))
        return {};
    for (const auto& item : boundary_families)
      if (!meter.String(item.first) || !item.second ||
          !meter.Add(1, sizeof(BoundaryFamily) + 512))
        return {};
    for (const auto& item : reachable)
      if (!meter.String(item))
        return {};
    for (const auto& item : launch_environments)
      if (!meter.String(item))
        return {};
    for (const auto& item : emissions)
      if (!meter.String(item.first) || !item.second ||
          !meter.Emission(item.second))
        return {};
    if (fact_program) {
      *failure = "compiled-program";
      const auto& program = *fact_program;
      if (!meter.Add(1, sizeof(FactProgram) + 4096) ||
          !meter.Add(program.facts.capacity(), sizeof(program.facts[0])) ||
          !meter.Add(program.roots_by_fact.capacity(),
                     sizeof(std::vector<uint32_t>)) ||
          !map_nodes(program.roots) || !map_nodes(program.names) ||
          !meter.Add(program.ledger_roots.capacity(), 1) ||
          !meter.Add(program.mixed_roots.capacity(), 1) ||
          !meter.Add(program.producer_requests.capacity(),
                     sizeof(std::vector<FactProgram::ProducerRequest>)))
        return {};
      for (const auto& item : program.facts)
        if (!meter.Fact(item))
          return {};
      for (const auto& item : program.roots_by_fact)
        if (!meter.Add(item.capacity(), sizeof(uint32_t)) || !meter.Add(1, 128))
          return {};
      for (const auto& item : program.names)
        if (!meter.String(item.first))
          return {};
      for (const auto& item : program.producer_requests)
        if (!meter.Add(item.capacity(), sizeof(FactProgram::ProducerRequest)) ||
            !meter.Add(1, 128))
          return {};
      if (!program.family)
        return {};
      *failure = "compiled-family-root";
      for (const auto& item : program.roots) {
        bool owned = false;
        for (const auto& root : program.family->roots)
          if (root.record.get() == item.first) {
            owned = true;
            break;
          }
        if (!owned)
          return {};
      }
      const auto family = FamilyCapacityBound(*program.family, values.get(),
                                              limit - meter.total);
      *failure = "compiled-family";
      if (!family || !meter.Add(*family, 1))
        return {};
    }
    if (family_request) {
      *failure = "compiled-family-request";
      if (!fact_program || family_request->owner != fact_program->family ||
          !meter.Add(1, sizeof(FamilyRequest) + 4096) ||
          !meter.Add(family_request->nodes.capacity(), sizeof(DepNode*)) ||
          !meter.Add(family_request->remaining.capacity(), sizeof(uint32_t)) ||
          !meter.Add(family_request->leaf.capacity(), 1) ||
          !meter.Add(family_request->ninja_leaf_done.capacity(), 1) ||
          !meter.Add(family_request->valid_roots.capacity(), 1))
        return {};
    }
    return meter.total;
  }

  bool OwnName(const std::string& name) const {
    const auto base = fs::path(path).filename().string();
    return name.size() < 255 &&
           name.compare(0, base.size() + 7, base + ".chunk-") == 0 &&
           name.find('/') == std::string::npos &&
           name.find('\\') == std::string::npos &&
           name.find('\0') == std::string::npos;
  }
  std::shared_ptr<const std::string> ReadOwnedPayload(const std::string& file,
                                                      size_t payload_limit,
                                                      GraphCacheIo* io) const {
    struct stat metadata;
    if (lstat(file.c_str(), &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_size < 0 ||
        static_cast<uint64_t>(metadata.st_size) > payload_limit + 128)
      return {};
    payload_limit =
        std::min(payload_limit, static_cast<size_t>(metadata.st_size));
    // Reserve the supported libc++ string's growth and the shared control
    // block before the decoder can resize its payload. Keep the actual
    // capacity charge until the final aliasing reader releases it.
    const size_t bound = 2 * payload_limit + kRawPayloadOverhead;
    if (!raw_payload_account || !raw_payload_account->valid() ||
        (capacity_accounting &&
         (total > raw_payload_account->ceiling ||
          bound > raw_payload_account->ceiling - total)) ||
        !raw_payload_account->Reserve(bound)) {
      RecordStatCounter("capsule.admission.raw_payload_budget_refused");
      return {};
    }
    std::shared_ptr<RawPayload> owner;
    try {
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> shared;
      if (raw_payload_account->shared) {
        shared = raw_payload_account->shared->ReserveExact(bound);
        if (!shared) {
          raw_payload_account->Release(bound);
          return {};
        }
      }
      owner = std::make_shared<RawPayload>(raw_payload_account, bound,
                                           std::move(shared));
      RecordStatMaximum(
          "capsule.admission.raw_payload_reserved_peak",
          raw_payload_account->bytes.load(std::memory_order_relaxed));
      owner->data.reserve(payload_limit);
      if (!ReadGraphCache(file, &owner->data, nullptr, io, payload_limit))
        return {};
      const size_t charge = owner->data.capacity() + 1 + kRawPayloadOverhead;
      if (charge > bound)
        return {};
      if (owner->shared && !owner->shared->Reduce(charge))
        return {};
      owner->account->Release(bound - charge);
      owner->charge = charge;
      RecordStatMaximum(
          "capsule.admission.raw_payload_owned_peak",
          raw_payload_account->bytes.load(std::memory_order_relaxed));
      return std::shared_ptr<const std::string>(owner, &owner->data);
    } catch (const std::bad_alloc&) {
      if (!owner)
        raw_payload_account->Release(bound);
      return {};
    }
  }

  bool Read(const std::string& name,
            Segment* result,
            size_t payload_limit = 16 * 1024 * 1024,
            const std::string& directory = {}) {
    if (!OwnName(name))
      return false;
    const auto file = ((directory.empty() ? fs::path(source).parent_path()
                                          : fs::path(directory)) /
                       name)
                          .string();
    GraphCacheIo io;
    auto bytes =
        ReadOwnedPayload(file, std::min(payload_limit, kLimit - total), &io);
    if (!bytes)
      return false;
    const size_t charge = capacity_accounting
                              ? bytes->capacity() + name.capacity() +
                                    file.capacity() +
                                    io.file_identity.capacity() +
                                    sizeof(Segment) + kRawPayloadOverhead + 128
                              : bytes->size();
    if (charge > kLimit - total)
      return false;
    total += charge;
    RecordStatCounter("capsule.store.loaded_bytes", io.read_bytes);
    *result = {name, file, io.file_identity, std::move(bytes)};
    return true;
  }
  void Reject() {
    safety = capsule_arena::SafetyCertificates();
    bound_safety.reset();
    bound_safety_wire.reset();
    arena_bytes.clear();
    arena_index_bytes.clear();
    arena_generation.reset();
    retained_bounded_aggregate.reset();
    paged_graph.reset();
    paged_graph_owner.reset();
    staged_paged_graph.reset();
    capsule_arena::PagedRootIndex().swap(staged_paged_roots);
    staged_paged_root_charge.reset();
    paged_manifest_source.clear();
    paged_manifest_identity.clear();
    previous.clear();
    segments.clear();
    global_segment.reset();
    native.reset();
    native_roots.clear();
    values = std::make_shared<resolved_graph::ContextTable>();
    total = 0;
    root_bytes = 0;
    valid = false;
  }
  bool DecodeArenaIndex(
      const std::shared_ptr<const capsule_arena::AtomTable>& owner,
      View encoded,
      bool strict_schema,
      bool require_current_target,
      size_t budget,
      size_t* owned,
      std::map<capsule_arena::ResolutionKey, std::string>* output) {
    std::map<capsule_arena::ResolutionKey, std::string> parsed;
    View index(encoded), schema;
    if (!index.empty() && !ConsumeGraphStringView(&index, &schema))
      return false;
    if (strict_schema && schema != "arena-index-v2")
      return false;
    // v1 was observational and could associate a tuple before its packet
    // was captured. Never promote that association into authority.
    if (schema == "arena-index-v1")
      index = {};
    else if (!schema.empty() && schema != "arena-index-v2")
      return false;
    while (!index.empty()) {
      if (parsed.size() == kRootLimit)
        return false;
      View fields[9];
      for (auto& field : fields)
        if (!ConsumeGraphStringView(&index, &field))
          return false;
      size_t n[8];
      for (size_t i = 0; i < 8; ++i)
        if (!Number(fields[i], UINT32_MAX, &n[i]) || !n[i])
          return false;
      capsule_arena::ResolutionKey key{
          {static_cast<uint32_t>(n[0])}, {static_cast<uint32_t>(n[1])},
          {static_cast<uint32_t>(n[2])}, {static_cast<uint32_t>(n[3])},
          {static_cast<uint32_t>(n[4])}, static_cast<uint32_t>(n[5]),
          static_cast<uint32_t>(n[6]),   static_cast<uint32_t>(n[7])};
      if (fields[8].empty() ||
          (require_current_target && !previous.count(fields[8])) ||
          !owner->Contains(key.name) || !owner->Contains(key.incoming) ||
          owner->Get(key.name) != fields[8] || !owner->Contains(key.rule) ||
          !owner->Contains(key.inputs) || !owner->Contains(key.candidates) ||
          !owner->Contains(capsule_arena::CandidateSetId{key.used_rules}) ||
          !owner->Contains(capsule_arena::CandidateSetId{key.ownership}) ||
          !owner->Contains(capsule_arena::CandidateSetId{key.options}))
        return false;
      // Own a tree node and target string only after checking their charge.
      constexpr size_t kTupleEntry = 256;
      if (budget < kTupleEntry ||
          fields[8].size() > (budget - kTupleEntry) / 2 ||
          !parsed.emplace(key, fields[8]).second)
        return false;
      const size_t charge = kTupleEntry + fields[8].size() * 2;
      budget -= charge;
      *owned += charge;
    }
    *output = std::move(parsed);
    return true;
  }
  bool DecodeArena() {
    if (!arena_bytes.empty()) {
      auto owner = capsule_arena::AtomTable::Decode(arena_bytes);
      auto generation = std::make_shared<ArenaGeneration>();
      size_t index_owned = 0;
      if (!owner || !values->SetArenaBase(owner) ||
          !DecodeArenaIndex(owner, arena_index_bytes, false, true,
                            kLimit - total, &index_owned, &generation->targets))
        return false;
      generation->atoms = std::move(owner);
      arena_generation = std::move(generation);
      total += index_owned;
      RecordStatCounter("capsule.arena.loaded_namespaces");
    }
    return true;
  }
  std::shared_ptr<const capsule_arena::SafetyCertificates> LoadBoundSafety(
      const std::string& graph_directory,
      const std::shared_ptr<const GenerationAdviceOwner>& origin,
      const std::shared_ptr<const capsule_arena::AtomTable>& graph_atoms,
      size_t room,
      std::shared_ptr<const std::string>* wire) try {
    if (room < kBoundSafetyDecodeBudget + kBoundSafetyWireLimit)
      return {};
    const auto name =
        fs::path(path).filename().string() + ".chunk-paged-safety";
    const size_t initial_total = total;
    struct RestoreReadCharge {
      size_t& total;
      size_t original;
      ~RestoreReadCharge() { total = original; }
    } restore{total, initial_total};
    Segment segment;
    if (!Read(name, &segment, kBoundSafetyWireLimit, graph_directory) ||
        PinCommittedGenerationPage(segment.source, segment.identity) != origin)
      return {};
    auto decoded = std::make_shared<capsule_arena::SafetyCertificates>();
    if (segment.bytes->capacity() > room - kBoundSafetyDecodeBudget ||
        !decoded->DecodeBound(*segment.bytes, graph_atoms))
      return {};
    restore.original += kBoundSafetyDecodeBudget + segment.bytes->capacity();
    *wire = std::move(segment.bytes);
    return decoded;
  } catch (const std::bad_alloc&) {
    return {};
  }
  bool LoadPagedGraph() try {
    const bool bounded = g_flags.ArenaCapsules() && BoundedAggregateEnabled();
    constexpr size_t kScratch = 16 * 1024 * 1024;
    auto scratch =
        bounded ? GenerationDraftBudget()->ReserveExact(kScratch) : nullptr;
    if (bounded && !scratch)
      return false;
    const std::string name =
        fs::path(path).filename().string() + ".chunk-paged-manifest";
    const size_t initial_total = total;
    bool admitted = false;
    struct RestoreOnRefusal {
      size_t* total;
      size_t initial;
      bool* admitted;
      ~RestoreOnRefusal() {
        if (!*admitted)
          *total = initial;
      }
    } restore{&total, initial_total, &admitted};
    std::string file = (fs::path(source).parent_path() / name).string();
    struct stat st;
    std::string graph_directory;
    Segment selector;
    std::shared_ptr<const GenerationAdviceOwner> selector_owner;
    std::string origin_manifest_identity;
    if (lstat(file.c_str(), &st) != 0) {
      if (errno != ENOENT)
        return false;
      const std::string ref_name =
          fs::path(path).filename().string() + ".chunk-paged-ref";
      const auto ref_path = fs::path(source).parent_path() / ref_name;
      if (lstat(ref_path.c_str(), &st) != 0)
        return errno == ENOENT;
      Segment reference;
      if (!Read(ref_name, &reference, 8192))
        return false;
      const auto reference_owner =
          PinCommittedGenerationPage(reference.source, reference.identity);
      const std::string selector_name =
          fs::path(path).filename().string() + ".chunk-paged-selector";
      if (!reference_owner || !Read(selector_name, &selector, kSelectorLimit))
        return false;
      selector_owner =
          PinCommittedGenerationPage(selector.source, selector.identity);
      if (selector_owner != reference_owner)
        return false;
      file = ActivateGenerationGraphReference(
          reference.source, reference.identity, &origin_manifest_identity);
      if (file.empty() || fs::path(file).filename() != name)
        return false;
      graph_directory = fs::path(file).parent_path().string();
    }
    Segment manifest;
    if (!Read(name, &manifest, 4 * 1024 * 1024, graph_directory))
      return false;
    auto page_owner =
        PinCommittedGenerationPage(manifest.source, manifest.identity);
    if (!page_owner)
      return false;
    PagedManifest meta;
    if (!meta.Decode(*manifest.bytes, identity))
      return false;
    const size_t nodes = meta.nodes, edges = meta.edges;
    const size_t node_pages =
        (nodes + capsule_arena::GraphPages::kPageNodes - 1) /
        capsule_arena::GraphPages::kPageNodes;
    const size_t edge_pages =
        (edges + capsule_arena::GraphPages::kPageEdges - 1) /
        capsule_arena::GraphPages::kPageEdges;
    if (node_pages > 256 || edge_pages > 256 - node_pages ||
        nodes > kLimit / (25 * 4) || edges > kLimit / (5 * 4))
      return false;
    const size_t node_wire = nodes * 25 * 4;
    const size_t edge_wire = edges * 5 * 4;
    const size_t headers = (node_pages + edge_pages) * 8;
    if (edge_wire > kLimit - node_wire ||
        headers > kLimit - node_wire - edge_wire)
      return false;
    const size_t wire = node_wire + edge_wire + headers;
    const std::string page_prefix =
        fs::path(path).filename().string() + ".chunk-paged-";
    if (wire > kLimit - total || 128 * 1024 > kLimit - total - wire)
      return false;
    std::array<View, 256> pages;
    {
      size_t page_index = 0;
      // This set is bounded to 256 names and dies before atom acquisition.
      std::set<View> seen;
      auto names_valid = [&](View names, size_t expected) {
        size_t count = 0;
        while (!names.empty()) {
          View item;
          if (++count > expected || !ConsumeGraphStringView(&names, &item) ||
              item.size() <= page_prefix.size() || item.size() >= 255 ||
              item.substr(0, page_prefix.size()) != page_prefix ||
              !seen.insert(item).second)
            return false;
          for (char c : item.substr(page_prefix.size()))
            if (c < '0' || c > '9')
              return false;
          pages[page_index++] = item;
        }
        return count == expected;
      };
      if (!names_valid(meta.node_names, node_pages) ||
          !names_valid(meta.edge_names, edge_pages))
        return false;
    }
    const size_t atom_limit =
        std::min(capsule_admission::kAcceptedLimit, kLimit - total);
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> atom_charge;
    std::shared_ptr<capsule_arena::MappedReservationMemoryResource>
        atom_resource;
    if (bounded && nodes > 3) {
      if (atom_limit < 4096)
        return false;
      atom_charge = AcceptedBudget()->ReserveExact(4096);
      if (!atom_charge || meta.schema == "paged-graph-manifest-v2")
        return false;
      atom_resource = capsule_arena::MappedReservationMemoryResource::Create(
          atom_charge, atom_limit);
    }
    std::shared_ptr<const capsule_arena::AtomTable> graph_atoms;
    if (meta.schema == "paged-graph-manifest-v2") {
      if (!arena_generation || meta.atoms != arena_bytes)
        return false;
      graph_atoms = arena_generation->atoms;
    } else {
      capsule_arena::AtomStoreReceipt receipt;
      auto acquired = capsule_arena::AtomStore::Load(
          *manifest.bytes, manifest.source, manifest.identity,
          atom_charge ? atom_limit : kLimit - total, &receipt, {}, nullptr,
          atom_charge, atom_resource);
      if (!acquired.atoms || acquired.generation != page_owner ||
          receipt.owned_capacity_bytes > kLimit - total)
        return false;
      if (atom_charge && (!receipt.owned_capacity_bytes ||
                          receipt.owned_capacity_bytes != atom_charge->bytes()))
        return false;
      if (atom_charge)
        RecordStatMaximum("capsule.paged.packed_atom_owned_bytes",
                          receipt.owned_capacity_bytes);
      total += receipt.owned_capacity_bytes;
      graph_atoms = std::move(acquired.atoms);
      RecordStatCounter("capsule.paged.decoded_atoms", receipt.decoded_atoms);
    }
    const auto allocation = capsule_arena::GraphPages::AdmissionBytes(
        nodes, edges, graph_atoms->payload_bytes());
    // Both encoded input pages and decoded pages coexist during acquisition.
    if (!allocation || *allocation < graph_atoms->payload_bytes())
      return false;
    const size_t graph_allocation =
        meta.schema != "paged-graph-manifest-v2"
            ? *allocation - graph_atoms->payload_bytes()
            : *allocation;
    if (graph_allocation > kLimit - total ||
        wire > kLimit - total - graph_allocation)
      return false;
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> graph_charge;
    if (atom_charge) {
      if (wire > kScratch || manifest.bytes->capacity() > kScratch - wire ||
          1024 * 1024 > kScratch - wire - manifest.bytes->capacity())
        return false;
      const auto bound = capsule_arena::GraphPages::ConstructionCapacityBound(
          nodes, edges, kScratch);
      if (!bound)
        return false;
      graph_charge = AcceptedBudget()->ReserveExact(*bound);
      if (!graph_charge || !graph_charge->SealAgainstTransfer())
        return false;
    }
    capsule_arena::GraphPages::Builder builder(
        graph_atoms, meta.boundaries, graph_charge,
        graph_charge ? GraphChargeInBudget : nullptr);
    for (size_t i = 0; i < node_pages + edge_pages; ++i) {
      const bool node = i < node_pages;
      const size_t page_size = node ? capsule_arena::GraphPages::kPageNodes
                                    : capsule_arena::GraphPages::kPageEdges;
      const size_t remaining =
          node ? nodes - i * page_size : edges - (i - node_pages) * page_size;
      const size_t expected = std::min(page_size, remaining);
      const size_t max_wire = 8 + expected * (node ? 25 : 5) * 4;
      Segment page;
      if (!Read(std::string(pages[i]), &page, max_wire, graph_directory) ||
          PinCommittedGenerationPage(page.source, page.identity) !=
              page_owner ||
          !(node ? builder.AddNodePage(*page.bytes, expected)
                 : builder.AddEdgePage(*page.bytes, expected)))
        return false;
      if (g_flags.capsule_arena_snapshot)
        RecordStatCounter("capsule.snapshot.native_graph_pages");
    }
    auto graph = builder.Freeze();
    if (!graph || graph->node_count() != nodes ||
        graph->edge_count() != edges ||
        graph->estimated_bytes() < graph_atoms->payload_bytes())
      return false;
    if (graph_charge) {
      const auto owned = graph->OwnedCapacityBound(graph_charge->bytes());
      if (owned)
        RecordStatMaximum("capsule.paged.graph_capacity_bound_bytes", *owned);
      if (!owned || !graph_charge->Reduce(*owned))
        return false;
    }
    const size_t graph_owned =
        meta.schema != "paged-graph-manifest-v2"
            ? graph->estimated_bytes() - graph_atoms->payload_bytes()
            : graph->estimated_bytes();
    if (graph_owned > kLimit - total)
      return false;
    const bool strict = meta.schema == "paged-graph-manifest-v5";
    const bool borrowed = !graph_directory.empty();
    // A v3 selector retains the one complete root of its checked physical
    // graph. Older selectors describe selected records, not the graph's root
    // set, and must continue to leave this index unavailable.
    bool borrowed_complete_root = false;
    if (borrowed && strict && selector.bytes) {
      View selected(*selector.bytes), selected_schema;
      if (!ConsumeGraphStringView(&selected, &selected_schema))
        return false;
      borrowed_complete_root = selected_schema == "paged-graph-selector-v3";
      if (borrowed_complete_root && (!bounded || nodes <= 3))
        return false;
    }
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        paged_root_charge;
    capsule_arena::PagedRootIndex paged_roots;
    if (strict && (!borrowed || borrowed_complete_root)) {
      const std::string root_name =
          fs::path(path).filename().string() + ".chunk-paged-root-index";
      const auto root_path =
          fs::path(manifest.source).parent_path() / root_name;
      if (lstat(root_path.c_str(), &st) == 0) {
        Segment index;
        const size_t available = kLimit - total - graph_owned;
        if (!Read(root_name, &index,
                  std::min<size_t>(available, 2 * 1024 * 1024),
                  graph_directory) ||
            PinCommittedGenerationPage(index.source, index.identity) !=
                page_owner ||
            total > kLimit - graph_owned ||
            index.bytes->size() > kLimit - total - graph_owned)
          return false;
        if (bounded && nodes > 3) {
          const size_t reserve_room = kLimit - total - graph_owned;
          const std::string_view wire = *index.bytes;
          if (wire.size() < 8 || wire.substr(0, 4) != "PRI1")
            return false;
          uint32_t count = 0;
          for (unsigned i = 0; i < 4; ++i)
            count |=
                static_cast<uint32_t>(static_cast<unsigned char>(wire[4 + i]))
                << (8 * i);
          if (!count || count > nodes || reserve_room < 512 ||
              static_cast<size_t>(count) >
                  (reserve_room - 512) /
                      (2 * sizeof(capsule_arena::PagedRootIndex::value_type)))
            return false;
          const size_t reserve =
              static_cast<size_t>(count) * 2 *
                  sizeof(capsule_arena::PagedRootIndex::value_type) +
              512;
          paged_root_charge = AcceptedBudget()->ReserveExact(reserve);
          if (!paged_root_charge || !paged_root_charge->SealAgainstTransfer())
            return false;
        }
        auto decoded = capsule_arena::DecodePagedRootIndex(
            *index.bytes, *graph, kLimit - total - graph_owned);
        if (!decoded || (borrowed_complete_root && decoded->size() != 1) ||
            decoded->capacity() >
                (kLimit - total - graph_owned) /
                    sizeof(capsule_arena::PagedRootIndex::value_type))
          return false;
        const size_t retained =
            decoded->capacity() *
            sizeof(capsule_arena::PagedRootIndex::value_type);
        if (paged_root_charge && (paged_root_charge->bytes() < 512 ||
                                  retained > paged_root_charge->bytes() - 512 ||
                                  !paged_root_charge->Reduce(retained + 512)))
          return false;
        if (paged_root_charge && 512 > kLimit - total - graph_owned - retained)
          return false;
        total += retained + (paged_root_charge ? 512 : 0);
        paged_roots = std::move(*decoded);
        RecordStatCounter("capsule.paged.loaded_roots", paged_roots.size());
      } else if (errno != ENOENT || borrowed_complete_root) {
        return false;
      }
    }
    size_t room = kLimit - total - graph_owned;
    auto current_atoms = graph_atoms;
    std::map<capsule_arena::ResolutionKey, std::string> graph_targets;
    size_t graph_index_owned = 0;
    if (strict &&
        !DecodeArenaIndex(graph_atoms, meta.graph_index, true, !borrowed, room,
                          &graph_index_owned, &graph_targets))
      return false;
    room -= graph_index_owned;
    std::map<capsule_arena::ResolutionKey, std::string> selected_targets;
    size_t selected_owned = 0;
    if (borrowed && strict) {
      View input(*selector.bytes), schema, semantic_identity, origin, index;
      if (!ConsumeGraphStringView(&input, &schema) ||
          !ConsumeGraphStringView(&input, &semantic_identity) ||
          semantic_identity != identity ||
          !ConsumeGraphStringView(&input, &origin) ||
          !ConsumeGraphStringView(&input, &index) ||
          !DecodeArenaIndex(graph_atoms, index, true, true, room,
                            &selected_owned, &selected_targets))
        return false;
      room -= selected_owned;
      if (schema == "paged-graph-selector-v2" ||
          schema == "paged-graph-selector-v3") {
        View binding;
        if (origin != origin_manifest_identity ||
            !ConsumeGraphStringView(&input, &binding) || !input.empty())
          return false;
        if (schema == "paged-graph-selector-v3" &&
            (!binding.empty() || index != kEmptyIndex))
          return false;
        if (!binding.empty()) {
          capsule_arena::AtomStoreReceipt receipt;
          auto append = capsule_arena::AtomStore::LoadAppend(
              graph_atoms, *selector.bytes, identity, selector.source,
              selector_owner, manifest.source, manifest.identity, room,
              &receipt);
          if (!append.atoms || append.generation != selector_owner ||
              receipt.owned_capacity_bytes > room)
            return false;
          room -= receipt.owned_capacity_bytes;
          total += receipt.owned_capacity_bytes;
          current_atoms = std::move(append.atoms);
          RecordStatCounter("capsule.paged.decoded_append_atoms",
                            receipt.decoded_atoms);
        }
      } else if (schema != "paged-graph-selector-v1" ||
                 origin != manifest.identity || !input.empty()) {
        return false;
      }
    }
    std::map<capsule_arena::ResolutionKey, std::string> current_targets;
    size_t current_index_owned = 0;
    if (!arena_generation && borrowed && strict &&
        !DecodeArenaIndex(current_atoms, arena_index_bytes, false, true, room,
                          &current_index_owned, &current_targets))
      return false;
    room -= current_index_owned;
    std::string launch_id, launch_bytes;
    if (strict) {
      const std::string launch_name =
          fs::path(path).filename().string() + ".chunk-paged-launch";
      const auto launch_path =
          fs::path(manifest.source).parent_path() / launch_name;
      if (lstat(launch_path.c_str(), &st) == 0) {
        Segment launch;
        if (!Read(launch_name, &launch, std::min(room / 3, kSelectorLimit),
                  graph_directory) ||
            PinCommittedGenerationPage(launch.source, launch.identity) !=
                page_owner)
          return false;
        View id, bytes;
        StaticLaunchEnvironment decoded;
        if (!DecodePagedLaunch(*launch.bytes, &id, &bytes) ||
            !DecodeStaticLaunchEnvironment(bytes, &decoded))
          return false;
        room -= launch.bytes->size() * 3;
        launch_id.assign(id);
        launch_bytes.assign(bytes);
        total += launch_id.capacity() + launch_bytes.capacity();
      } else if (errno != ENOENT) {
        return false;
      }
    }
    std::set<capsule_arena::ResolutionKey> paged_keys;
    constexpr size_t kPagedKeyCharge = 128;
    for (const auto& [key, target] : graph_targets) {
      // A borrowed index describes the complete origin. Intersect it with
      // the current generation's retained tuples before granting authority.
      if (borrowed) {
        const auto found = selected_targets.find(key);
        if (found == selected_targets.end() || found->second != target)
          continue;
      }
      if (room < kPagedKeyCharge)
        return false;
      room -= kPagedKeyCharge;
      paged_keys.insert(key);
    }
    if (borrowed && strict && paged_keys.size() != selected_targets.size())
      return false;
    std::shared_ptr<const std::string> checked_safety_wire;
    auto checked_safety =
        strict ? LoadBoundSafety(graph_directory, page_owner, graph_atoms, room,
                                 &checked_safety_wire)
               : nullptr;
    RecordStatCounter("capsule.paged.loaded_nodes", nodes);
    total += paged_keys.size() * kPagedKeyCharge;
    if (!arena_generation) {
      auto generation = std::make_shared<ArenaGeneration>();
      if (!values->SetArenaBase(current_atoms))
        return false;
      generation->atoms = current_atoms;
      if (borrowed) {
        generation->targets = std::move(current_targets);
        total += current_index_owned;
      } else {
        generation->targets = std::move(graph_targets);
        total += graph_index_owned;
      }
      generation->paged_keys = std::move(paged_keys);
      arena_generation = std::move(generation);
    } else if (meta.schema != "paged-graph-manifest-v2") {
      if (!values->RebindEquivalentArenaBase(current_atoms))
        return false;
      // DecodeArena created this lease during this still-private Store load;
      // no request can observe it until the constructor returns.
      std::const_pointer_cast<ArenaGeneration>(arena_generation)->atoms =
          current_atoms;
      std::const_pointer_cast<ArenaGeneration>(arena_generation)->paged_keys =
          std::move(paged_keys);
    }
    auto generation =
        std::const_pointer_cast<ArenaGeneration>(arena_generation);
    generation->graph_atoms = graph_atoms;
    generation->publication_owner = page_owner;
    auto old_root_charge = std::move(generation->paged_root_charge);
    generation->paged_roots = std::move(paged_roots);
    generation->paged_root_charge = std::move(paged_root_charge);
    generation->launch_environment_id = std::move(launch_id);
    generation->launch_environment_bytes = std::move(launch_bytes);
    total += graph_owned;
    paged_graph = std::move(graph);
    paged_graph_owner = std::move(page_owner);
    bound_safety = std::move(checked_safety);
    bound_safety_wire = std::move(checked_safety_wire);
    paged_manifest_source = std::move(manifest.source);
    paged_manifest_identity = std::move(manifest.identity);
    admitted = true;
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  bool StageBoundSafety(
      const std::shared_ptr<const capsule_arena::AtomTable>& graph_atoms,
      size_t caller_owned,
      std::vector<std::string>* staged) try {
    constexpr size_t budget = 96 * 1024 * 1024;
    const size_t existing = GenerationAdviceStagedCapacity();
    const bool retain = !component_safety_dirty &&
                        staged_paged_graph == paged_graph && arena_generation &&
                        graph_atoms == arena_generation->graph_atoms &&
                        bound_safety_wire;
    const size_t encode_budget = retain ? 0 : kBoundSafetyEncodeBudget;
    if (GenerationAdviceRemainingArtifactSlots() <= 1 ||
        caller_owned > budget || existing > budget - caller_owned ||
        encode_budget > budget - caller_owned - existing)
      return false;
    // Only a restage of the exact checked graph can reuse its strict wire.
    std::optional<std::string> encoded;
    const std::string* wire = bound_safety_wire.get();
    if (!retain) {
      encoded = safety.EncodeBound(graph_atoms);
      wire = encoded ? &*encoded : nullptr;
    }
    if (!wire || wire->empty() || wire->size() > kBoundSafetyWireLimit ||
        wire->capacity() > budget - caller_owned)
      return false;
    const auto name =
        fs::path(path).filename().string() + ".chunk-paged-safety";
    staged->push_back(name);
    if (!WriteGenerationAdviceBounded(
            name, *wire, caller_owned + wire->capacity(), budget)) {
      staged->pop_back();
      return false;
    }
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  bool StageComponentSnapshot(
      const capsule_arena::GraphPages& graph,
      size_t fixed,
      size_t budget,
      std::vector<std::string>* staged,
      bool allow_retain,
      bool compact_atom_index,
      bool* selective,
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>*
          names_charge) try {
    const size_t used = GenerationAdviceStagedCapacity();
    if (!names_charge || *names_charge || fixed > budget ||
        used > budget - fixed || staged->size() > 256 ||
        path.size() > (budget - used) / 16)
      return false;
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        test_pressure;
    if (getenv("OMKTR_WORKER_TEST_COMPONENT_DRAFT_PRESSURE"))
      test_pressure = GenerationDraftBudget()->Reserve(budget - used);
    auto workspace = GenerationDraftBudget()->Reserve(budget - used);
    const size_t granted = workspace ? workspace->bytes() : 0;
    if (!granted || fixed > granted) {
      if (test_pressure)
        RecordStatCounter("capsule.component.draft_pressure_refused");
      return false;
    }
    // Emission staging and other callers can already own draft tickets. All
    // component scratch and output must fit inside the actual grant.
    if (granted < budget - used)
      RecordStatMaximum("capsule.component.shared_draft_partial_grant",
                        granted);
    budget = used + granted;
    const std::string base =
        fs::path(path).filename().string() + ".chunk-paged-component-";
    const auto launch = values->Get(staged_launch_environment);
    std::shared_ptr<BoundedComponentOrigins> origins;
    const capsule_arena::ComponentSnapshot::RetainDraft retain =
        [&](uint32_t component, std::string_view wire, const uint32_t* nodes,
            size_t count) {
          if (!allow_retain || !compatible_component_atoms ||
              staged_paged_roots.size() < 2 ||
              staged_paged_roots.size() > kTypedRootLimit ||
              Current().aggregate_action_proofs.size() !=
                  staged_paged_roots.size() ||
              count != 3 || graph.boundary_count())
            return false;
          for (size_t i = 0; i < count; ++i) {
            const auto* node = graph.Node(*graph.RefAt(nodes[i]));
            const auto clean =
                resident_direct.find(graph.atoms()->Get(node->names[0]));
            if (clean == resident_direct.end())
              continue;
            const auto& prior = clean->second;
            if (!prior.origin || !prior.origin->owner ||
                prior.origin->depth >= 8 || prior.root.ordinal != i ||
                prior.arena->LaunchEnvironment(staged_launch_environment) !=
                    launch ||
                !prior.root.page->MatchesBoundWire(wire, *graph.atoms()))
              return false;
            char name[256];
            if (!origins || base.size() >= sizeof(name))
              return false;
            memcpy(name, base.data(), base.size());
            const auto encoded = std::to_chars(name + base.size(),
                                               name + sizeof(name), component);
            return encoded.ec == std::errc{} &&
                   origins->Push(std::string_view(name, encoded.ptr - name),
                                 prior.origin);
          }
          return false;
        };
    const size_t scratch_limit = (budget - fixed - used) / 4;
    const long page_value = sysconf(_SC_PAGESIZE);
    if (page_value <= 0 ||
        static_cast<size_t>(page_value) > scratch_limit / 2 ||
        !workspace->Reduce(workspace->bytes() - scratch_limit))
      return false;
    auto scratch_ticket =
        GenerationDraftBudget()->ReserveExact(static_cast<size_t>(page_value));
    if (!scratch_ticket)
      return false;
    auto scratch =
        capsule_arena::MappedReservationMemoryResource::Create(scratch_ticket);
    origins = BoundedComponentOrigins::Create(scratch);
    if (!origins)
      return false;
    capsule_arena::ComponentSnapshot::Bundle bundle(scratch);
    if (!capsule_arena::ComponentSnapshot::Build(graph, scratch_limit, &bundle,
                                                 retain, compact_atom_index,
                                                 scratch.get()) ||
        (allow_retain && !origins->size()) ||
        bundle.index.size() > 2 * 1024 * 1024 ||
        GenerationAdviceRemainingArtifactSlots() <= bundle.pages.size() + 2)
      return false;
    auto published = std::allocate_shared<BoundedAdviceNames>(
        capsule_arena::SharedResourceAllocator<BoundedAdviceNames>(scratch));
    if (scratch_ticket->bytes() > scratch_limit ||
        !workspace->Grow(scratch_limit - scratch_ticket->bytes()))
      return false;
    CapacityMeter draft{budget}, origin_owned{budget}, mapped_output{budget};
    if (!mapped_output.String(bundle.index) ||
        !mapped_output.Add(1, sizeof(BoundedAdviceNames)) ||
        !mapped_output.Add(1, sizeof(BoundedComponentOrigins)) ||
        !mapped_output.Add(bundle.pages.capacity(), sizeof(std::pmr::string)))
      return false;
    for (const auto& page : bundle.pages)
      if (!mapped_output.String(page))
        return false;
    if (!draft.Add(1, fixed) || !draft.Add(1, mapped_output.total) ||
        !draft.Add(1, 8192) || !draft.Add(path.size(), 16))
      return false;
    for (size_t i = 0; i < origins->size(); ++i) {
      const auto& origin = origins->Origin(i);
      const size_t name_bytes = origins->Name(i).size() + 128;
      if (!origin || !origin->owner || !draft.Add(1, name_bytes) ||
          !draft.String(origin->generation) ||
          !draft.String(origin->artifact) ||
          !draft.String(origin->manifest_identity) ||
          !draft.String(origin->file_identity) || !draft.Add(1, 1024) ||
          !origin_owned.Add(1, name_bytes) ||
          !origin_owned.String(origin->generation) ||
          !origin_owned.String(origin->artifact) ||
          !origin_owned.String(origin->manifest_identity) ||
          !origin_owned.String(origin->file_identity) ||
          !origin_owned.Add(1, 1024) ||
          !origin_owned.Add(1, origin->owner->StrictArtifactBytes()) ||
          !draft.Add(1, origin->owner->StrictArtifactBytes()))
        return false;
    }
    if (origins->size() && (!origin_owned.Add(1, 2048 + base.capacity() * 2) ||
                            !draft.Add(1, 2048 + base.capacity() * 2)))
      return false;
    if (bundle.pages.size() + 2 > 256 - staged->size())
      return false;
    staged->reserve(256);
    if (!draft.Add(staged->capacity(), sizeof(std::string)) ||
        !draft.Add(256, 1024) ||
        !draft.Add(bundle.pages.size() + 2, 1024 + base.capacity() * 2))
      return false;
    for (const auto& name : *staged)
      if (!draft.String(name))
        return false;
    const size_t origin_scratch = origins->size() ? 1024 * 1024 : 0;
    if (origin_scratch > budget - used ||
        draft.total > budget - used - origin_scratch ||
        !workspace->Reduce(draft.total - mapped_output.total + origin_scratch))
      return false;
    struct Rollback {
      std::shared_ptr<BoundedAdviceNames> names;
      bool committed = false;
      ~Rollback() {
        if (!committed)
          DiscardStagedGenerationAdvice(*names, names->size());
      }
    } rollback{published};
    auto stage = [&](std::string_view name, View bytes) {
      if (!published->Push(name))
        return false;
      if (WriteGenerationAdviceBounded(name, bytes, draft.total, budget))
        return true;
      published->Pop();
      return false;
    };
    size_t new_pages = 0, new_bytes = 0, retained_bytes = 0;
    for (size_t i = 0; i < bundle.pages.size(); ++i) {
      const auto& page = bundle.pages[i];
      if (page.empty())
        continue;
      std::pmr::string name(base.data(), base.size(), scratch.get());
      const auto suffix = std::to_string(i);
      name.append(suffix.data(), suffix.size());
      if (!stage(name, page))
        return false;
      ++new_pages;
      new_bytes += page.size();
    }
    std::pmr::string index_name(base.data(), base.size(), scratch.get());
    index_name.append("index");
    if (!stage(index_name, bundle.index))
      return false;
    const size_t reused = origins->size();
    for (size_t i = 0; i < reused; ++i)
      retained_bytes += origins->Origin(i)->payload_bytes;
    if (reused) {
      std::pmr::string catalog(base.data(), base.size(), scratch.get());
      catalog.append("origins");
      if (!published->Push(catalog))
        return false;
      auto origins_charge = workspace->Split(origin_owned.total);
      auto validation_charge = workspace->Split(origin_scratch);
      if (!origins_charge || !validation_charge ||
          !StageGenerationComponentOrigins(catalog, origins, draft.total,
                                           budget, origins_charge,
                                           validation_charge)) {
        origins.reset();
        published->Pop();
        return false;
      }
    }
    CapacityMeter names{budget};
    if (!names.Add(staged->capacity(), sizeof(std::string)) ||
        !names.Add(256, 1024) || !names.Add(1, 512))
      return false;
    for (const auto& name : *staged)
      if (!names.String(name))
        return false;
    for (size_t i = 0; i < published->size(); ++i)
      if (!names.Add(1, 512 + 2 * published->At(i).size()))
        return false;
    auto retained_names = workspace->Split(names.total);
    if (!retained_names)
      return false;
    *names_charge = std::move(retained_names);
    for (size_t i = 0; i < published->size(); ++i)
      staged->emplace_back(published->At(i));
    rollback.committed = true;
    *selective = reused != 0;
    try {
      RecordStatCounter("capsule.component.staged_physical_pages", new_pages);
      RecordStatCounter("capsule.component.staged_physical_page_bytes",
                        new_bytes);
      RecordStatCounter("capsule.component.staged_referenced_pages", reused);
      RecordStatCounter("capsule.component.staged_referenced_page_bytes",
                        retained_bytes);
    } catch (const std::bad_alloc&) {
      // Diagnostics cannot undo already staged component pages.
    }
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  bool WriteBoundedPagedGraph() try {
    using namespace capsule_arena;
    const auto& graph = staged_paged_graph;
    auto accepted = AcceptedBudget();
    auto draft = GenerationDraftBudget();
    if (!BoundedAggregateEnabled() || !graph || graph->node_count() <= 3 ||
        paged_graph || !graph->CapacityOwnerInBudget(accepted.get()) ||
        !graph->atoms() ||
        !graph->atoms()->MappedCapacityInBudget(accepted.get()) ||
        !staged_paged_root_charge ||
        !staged_paged_root_charge->IsSealedForBudget(draft.get()) ||
        staged_paged_roots.empty() ||
        (!staged_launch_environment.empty() &&
         (!values || !staged_launch_charge ||
          !staged_launch_charge->IsSealedForBudget(draft.get()))) ||
        !GenerationAdviceEnabled() || identity.size() > 2 * 1024 * 1024)
      return false;
    const size_t slash = path.find_last_of('/');
    const std::string_view filename(
        path.data() + (slash == std::string::npos ? 0 : slash + 1),
        path.size() - (slash == std::string::npos ? 0 : slash + 1));
    if (filename.empty() || filename.size() > 160)
      return false;
    auto scratch = draft->ReserveExact(4096);
    if (!scratch)
      return false;
    auto workspace = MappedReservationMemoryResource::Create(scratch);
    auto names = std::allocate_shared<BoundedAdviceNames>(
        SharedResourceAllocator<BoundedAdviceNames>(workspace));
    struct Rollback {
      std::shared_ptr<BoundedAdviceNames> names;
      size_t owned = 0;
      bool committed = false;
      ~Rollback() {
        if (!committed)
          DiscardStagedGenerationAdvice(*names, owned);
      }
    } rollback{names};
    auto stage = [&](std::string_view name, std::string_view bytes) {
      if (!names->Push(name))
        return false;
      if (!WriteGenerationAdviceStreamingBounded(name, bytes)) {
        names->Pop();
        return false;
      }
      ++rollback.owned;
      RecordStatMaximum("capsule.paged.writer_draft_retained_bytes",
                        draft->retained_bytes());
      return true;
    };
    char key_buffer[32];
    const auto key_end =
        std::to_chars(key_buffer, key_buffer + sizeof(key_buffer), next++);
    if (key_end.ec != std::errc())
      return false;
    const std::string_view key(key_buffer, key_end.ptr - key_buffer);
    std::string unused_binding;
    std::shared_ptr<ComponentSnapshot::Reservation> unused_charge;
    std::pmr::string binding(workspace.get());
    AtomStoreReceipt receipt;
    if (!AtomStore::Stage(*graph->atoms(), path, key, 0, 16 * 1024 * 1024,
                          &unused_binding, &receipt, nullptr, draft,
                          &unused_charge, names.get(), workspace.get(),
                          &binding))
      return false;
    rollback.owned = names->size();
    RecordStatMaximum("capsule.paged.writer_draft_retained_bytes",
                      draft->retained_bytes());
    const size_t node_pages =
        (graph->node_count() + GraphPages::kPageNodes - 1) /
        GraphPages::kPageNodes;
    const size_t edge_pages =
        (graph->edge_count() + GraphPages::kPageEdges - 1) /
        GraphPages::kPageEdges;
    if (node_pages + edge_pages > 256 ||
        GenerationAdviceRemainingArtifactSlots() <
            node_pages + edge_pages + 3 + !staged_launch_environment.empty())
      return false;
    const size_t node_start = names->size();
    for (size_t i = 0; i < node_pages + edge_pages; ++i) {
      auto bytes = i < node_pages
                       ? graph->EncodeNodePage(i, workspace.get())
                       : graph->EncodeEdgePage(i - node_pages, workspace.get());
      std::pmr::string name(filename, workspace.get());
      name.append(".chunk-paged-");
      char digits[32];
      const auto end = std::to_chars(digits, digits + sizeof(digits), next++);
      if (end.ec != std::errc())
        return false;
      name.append(digits, end.ptr);
      if (bytes.empty() || !stage(name, bytes))
        return false;
    }
    const auto index =
        EncodePagedRootIndex(*graph, staged_paged_roots, workspace.get());
    if (index.empty())
      return false;
    std::pmr::string index_name(workspace.get());
    index_name.append(filename);
    index_name.append(".chunk-paged-root-index");
    if (!stage(index_name, index))
      return false;
    std::pmr::string manifest(workspace.get());
    EncodePagedManifest(
        *graph, binding, kEmptyIndex, identity, node_pages, edge_pages,
        [&](size_t i) { return names->At(node_start + i); }, &manifest);
    std::pmr::string manifest_name(workspace.get());
    manifest_name.append(filename);
    manifest_name.append(".chunk-paged-manifest");
    if (!stage(manifest_name, manifest))
      return false;
    if (!staged_launch_environment.empty()) {
      const auto bytes = values->GetPresent(staged_launch_environment);
      if (staged_launch_environment.size() > 512 ||
          bytes.size() > 2 * 1024 * 1024 - 1024)
        return false;
      std::string_view input = bytes, marker, environment, snapshot, prefix,
                       workspace_prefix;
      if (!ConsumeGraphStringView(&input, &marker) ||
          marker != "launch-env-v1" ||
          !ConsumeGraphStringView(&input, &environment) ||
          !ConsumeGraphStringView(&input, &snapshot) || snapshot.empty() ||
          !ConsumeGraphStringView(&input, &prefix) ||
          !ConsumeGraphStringView(&input, &workspace_prefix) || !input.empty())
        return false;
      std::pmr::string launch(workspace.get());
      AppendGraphString("paged-launch-environment-v1", &launch);
      AppendGraphString(staged_launch_environment, &launch);
      AppendGraphString(bytes, &launch);
      std::pmr::string launch_name(workspace.get());
      launch_name.append(filename);
      launch_name.append(".chunk-paged-launch");
      if (!stage(launch_name, launch))
        return false;
    }
    RecordStatCounter("capsule.paged.staged_nodes", graph->node_count());
    RecordStatCounter("capsule.paged.staged_bytes",
                      receipt.staged_capacity_bytes);
    RecordStatMaximum("capsule.paged.writer_scratch_mapped_bytes",
                      workspace->mapped_bytes());
    rollback.committed = true;
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  bool WriteBoundedPagedReference(std::string_view root) try {
    using namespace capsule_arena;
    if (!retained_bounded_aggregate || !paged_graph || !paged_graph_owner ||
        retained_bounded_aggregate != arena_generation ||
        retained_bounded_aggregate->paged_roots.size() != 1 ||
        GenerationAdviceRemainingArtifactSlots() < 2 ||
        identity.size() > 2 * 1024 * 1024)
      return false;
    const size_t slash = path.find_last_of('/');
    const std::string_view filename(
        path.data() + (slash == std::string::npos ? 0 : slash + 1),
        path.size() - (slash == std::string::npos ? 0 : slash + 1));
    if (filename.empty() || filename.size() > 160)
      return false;
    auto charge = GenerationDraftBudget()->ReserveExact(4096);
    if (!charge)
      return false;
    auto workspace = MappedReservationMemoryResource::Create(charge);
    auto names = std::allocate_shared<BoundedAdviceNames>(
        SharedResourceAllocator<BoundedAdviceNames>(workspace));
    struct Rollback {
      std::shared_ptr<BoundedAdviceNames> names;
      bool committed = false;
      ~Rollback() {
        if (!committed)
          DiscardStagedGenerationAdvice(*names, names->size());
      }
    } rollback{names};
    std::string_view origin;
    if (!StageBoundedGenerationGraphReference(
            paged_manifest_source, paged_manifest_identity, paged_graph_owner,
            workspace, charge, names.get(), &origin))
      return false;
    std::pmr::string selector(workspace.get()), selector_name(workspace.get());
    AppendGraphString("paged-graph-selector-v3", &selector);
    AppendGraphString(identity, &selector);
    AppendGraphString(origin, &selector);
    AppendGraphString(kEmptyIndex, &selector);
    AppendGraphString({}, &selector);
    selector_name.append(filename.data(), filename.size());
    selector_name.append(".chunk-paged-selector");
    if (selector.size() > kSelectorLimit || !names->Push(selector_name))
      return false;
    if (!WriteGenerationAdviceBounded(selector_name, selector, 0,
                                      16 * 1024 * 1024)) {
      names->Pop();
      return false;
    }
    if (!WriteGenerationAdvice(path, {root}))
      return false;
    rollback.committed = true;
    try {
      RecordStatCounter("capsule.paged.bounded_reference_staged");
    } catch (const std::bad_alloc&) {
    }
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  bool WritePagedGraph(
      const std::shared_ptr<const capsule_arena::AtomTable>& owner,
      const std::string& atom_bytes,
      const std::string& graph_index) try {
    const auto& graph = staged_paged_graph;
    if (!graph)
      return true;
    constexpr size_t kDraftLimit = capsule_admission::kDraftLimit;
    const bool bounded_multi =
        graph->node_count() > 3 && BoundedAggregateEnabled();
    // Launch decoding has not yet joined the shared draft pool.
    if (bounded_multi && !staged_launch_environment.empty())
      return false;
    // Until temporary staging buffers have individual shared-pool receipts,
    // this full reservation safely prevents nested charged publication.
    auto scratch = bounded_multi
                       ? GenerationDraftBudget()->ReserveExact(kDraftLimit)
                       : nullptr;
    if (bounded_multi && !scratch)
      return false;
    if (!GenerationAdviceEnabled() || !owner || graph->atoms() != owner)
      return false;
    size_t caller_owned = 0;
    auto charge = [&](size_t bytes) {
      if (bytes > kDraftLimit - caller_owned)
        return false;
      caller_owned += bytes;
      return true;
    };
    auto graph_owner =
        [&](const std::shared_ptr<const capsule_arena::GraphPages>& value) {
          if (!value)
            return true;
          const auto graph_bytes =
              value->OwnedCapacityBound(kDraftLimit - caller_owned);
          if (!graph_bytes || !charge(*graph_bytes) || !value->atoms())
            return false;
          // Fully mapped Layer owners already charge this accepted pool.
          // Packed and other owners remain in the draft bound.
          if (value->atoms()->MappedCapacityInBudget(AcceptedBudget().get()))
            return true;
          const auto atoms =
              value->atoms()->OwnedCapacityBound(kDraftLimit - caller_owned);
          return atoms && charge(*atoms);
        };
    if (!graph_owner(graph) ||
        (paged_graph != graph && !graph_owner(paged_graph)) ||
        staged_paged_roots.capacity() >
            (kDraftLimit - caller_owned) /
                sizeof(capsule_arena::PagedRootIndex::value_type) ||
        !charge(staged_paged_roots.capacity() *
                sizeof(capsule_arena::PagedRootIndex::value_type)) ||
        !charge(atom_bytes.capacity()) || !charge(atom_bytes.size()) ||
        !charge(graph_index.capacity()) || !charge(identity.capacity()) ||
        !charge(128 * 1024))
      return false;
    const auto old_owned =
        ResidentTypedBytes(resident_direct, kDraftLimit - caller_owned);
    if (!old_owned || !charge(*old_owned))
      return false;
    std::array<std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>,
               2>
        component_names_charges;
    RecordStatCounter("capsule.paged.owner_staging_bytes", caller_owned);
    std::vector<std::string> staged;
    struct Rollback {
      std::vector<std::string>* names;
      size_t owned = 0;
      bool committed = false;
      ~Rollback() {
        if (!committed)
          DiscardStagedGenerationAdvice(*names, owned);
      }
    } rollback{&staged};
    const auto atom_key = std::to_string(next++);
    // Keep the atom-key increment even on refusal. The reservation above
    // exhausts the pool before AtomStore can reserve its manifest.
    if (bounded_multi)
      return false;
    std::string atom_binding;
    capsule_arena::AtomStoreReceipt receipt;
    const auto typed = compatible_component_atoms &&
                               staged_paged_roots.size() > 1 &&
                               staged_paged_roots.size() <= kTypedRootLimit &&
                               Current().aggregate_action_proofs.size() ==
                                   staged_paged_roots.size()
                           ? resident_direct.begin()->second.typed_atom_owner
                           : nullptr;
    const bool appended =
        typed && capsule_arena::AtomStore::StageTypedAppend(
                     typed, *owner, path, atom_key, caller_owned, kDraftLimit,
                     &atom_binding, &receipt, &staged);
    if (!appended && !capsule_arena::AtomStore::Stage(
                         *owner, path, atom_key, caller_owned, kDraftLimit,
                         &atom_binding, &receipt, &staged))
      return false;
    rollback.owned = staged.size();
    if (appended) {
      RecordStatCounter("capsule.atom.typed_appended", receipt.appended_atoms);
      RecordStatCounter("capsule.atom.typed_append_payload_bytes",
                        receipt.physical_payload_bytes);
      RecordStatCounter("capsule.atom.typed_append_depth", typed->depth + 1);
    } else {
      RecordStatCounter("capsule.atom.packed_payload_bytes",
                        receipt.physical_payload_bytes);
      if (compact_typed_atoms)
        RecordStatCounter("capsule.atom.typed_compactions");
    }
    bool selective = false;
    if (g_flags.capsule_arena_snapshot && compatible_component_atoms) {
      StageComponentSnapshot(*graph, caller_owned + atom_binding.capacity(),
                             kDraftLimit, &staged, true, appended, &selective,
                             &component_names_charges[0]);
      rollback.owned = staged.size();
    }
    // The structural-only direct reader uses the checked component index
    // and does not need a duplicate node/edge mirror when pages are retained.
    const size_t node_pages =
        selective ? 0
                  : (graph->node_count() +
                     capsule_arena::GraphPages::kPageNodes - 1) /
                        capsule_arena::GraphPages::kPageNodes;
    const size_t edge_pages =
        selective ? 0
                  : (graph->edge_count() +
                     capsule_arena::GraphPages::kPageEdges - 1) /
                        capsule_arena::GraphPages::kPageEdges;
    if (GenerationAdviceRemainingArtifactSlots() <
        node_pages + edge_pages + 2 + !staged_launch_environment.empty() +
            !staged_paged_roots.empty())
      return false;  // Leave one slot for the ordinary Store root.
    const size_t node_start = staged.size();
    auto can_encode = [&](size_t length) {
      const size_t staged_bytes = GenerationAdviceStagedCapacity();
      const size_t base = caller_owned + atom_binding.capacity();
      if (base > kDraftLimit || staged_bytes > kDraftLimit - base ||
          length > (kDraftLimit - base - staged_bytes) / 4)
        return false;
      const size_t needed = length * 4 + 8192;
      return needed <= kDraftLimit - base - staged_bytes;
    };
    const auto filename = fs::path(path).filename().string();
    const auto stage = [&](std::string name, const auto& bytes,
                           size_t extra = 0) {
      if (bytes.capacity() > kDraftLimit - caller_owned ||
          atom_binding.capacity() >
              kDraftLimit - caller_owned - bytes.capacity())
        return false;
      const size_t owned =
          caller_owned + atom_binding.capacity() + bytes.capacity();
      if (extra > kDraftLimit - owned)
        return false;
      staged.push_back(std::move(name));
      if (!WriteGenerationAdviceBounded(staged.back(), bytes, owned + extra,
                                        kDraftLimit)) {
        staged.pop_back();
        return false;
      }
      ++rollback.owned;
      return true;
    };
    for (size_t i = 0; i < node_pages + edge_pages; ++i) {
      const bool node = i < node_pages;
      const size_t page_size = node ? capsule_arena::GraphPages::kPageNodes
                                    : capsule_arena::GraphPages::kPageEdges;
      const size_t remaining =
          node ? graph->node_count() - i * page_size
               : graph->edge_count() - (i - node_pages) * page_size;
      if (!can_encode(8 + std::min(page_size, remaining) * (node ? 25 : 5) * 4))
        return false;
      const auto page = node ? graph->EncodeNodePage(i)
                             : graph->EncodeEdgePage(i - node_pages);
      if (page.empty() || page.size() > 2 * 1024 * 1024 ||
          !stage(filename + ".chunk-paged-" + std::to_string(next++), page))
        return false;
    }
    if (!staged_paged_roots.empty()) {
      if (staged_paged_roots.size() > (2 * 1024 * 1024 - 8) / 8)
        return false;
      const size_t bound = 8 + staged_paged_roots.size() * 8;
      if (!can_encode(bound))
        return false;
      const auto index =
          capsule_arena::EncodePagedRootIndex(*graph, staged_paged_roots);
      if (index.empty() || !can_encode(index.size()) ||
          !stage(filename + ".chunk-paged-root-index", index))
        return false;
      RecordStatCounter("capsule.paged.staged_roots",
                        staged_paged_roots.size());
    }
    if (node_pages + edge_pages > 256 || graph_index.size() > 2 * 1024 * 1024 ||
        identity.size() > 2 * 1024 * 1024)
      return false;
    const auto page_name = [&](size_t i) -> View {
      return staged[node_start + i];
    };
    for (size_t i = 0; i < node_pages + edge_pages; ++i)
      if (page_name(i).size() > 255)
        return false;
    const size_t manifest_bound = atom_binding.size() + graph_index.size() +
                                  identity.size() +
                                  (node_pages + edge_pages) * 300 + 512;
    if (!can_encode(manifest_bound))
      return false;
    std::pmr::string manifest(std::pmr::new_delete_resource());
    manifest.reserve(manifest_bound);
    EncodePagedManifest(*graph, atom_binding, graph_index, identity, node_pages,
                        edge_pages, page_name, &manifest);
    if (manifest.size() > manifest_bound ||
        !stage(filename + ".chunk-paged-manifest", manifest))
      return false;
    if (!staged_launch_environment.empty()) {
      const auto bytes = values->Get(staged_launch_environment);
      StaticLaunchEnvironment decoded;
      if (staged_launch_environment.size() > 512 ||
          bytes.size() > kSelectorLimit - 1024 ||
          !can_encode(bytes.size() + 1024) ||
          !DecodeStaticLaunchEnvironment(bytes, &decoded))
        return false;
      std::string launch;
      AppendGraphString("paged-launch-environment-v1", &launch);
      AppendGraphString(staged_launch_environment, &launch);
      AppendGraphString(bytes, &launch);
      if (!stage(filename + ".chunk-paged-launch", launch,
                 manifest.capacity() + bytes.size()))
        return false;
    }

    if (StageBoundSafety(
            owner, caller_owned + manifest.capacity() + atom_binding.capacity(),
            &staged))
      ++rollback.owned;
    if (g_flags.capsule_arena_snapshot && !selective) {
      StageComponentSnapshot(
          *graph, caller_owned + atom_binding.capacity() + manifest.capacity(),
          kDraftLimit, &staged, false, appended, &selective,
          &component_names_charges[1]);
      rollback.owned = staged.size();
    }
    RecordStatCounter("capsule.paged.staged_nodes", graph->node_count());
    RecordStatCounter("capsule.paged.staged_bytes",
                      receipt.staged_capacity_bytes);
    rollback.committed = true;
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
  static constexpr size_t kSelectorLimit = 2 * 1024 * 1024;
  struct PagedReferenceDraft {
    std::vector<std::string> names;
    bool published = false;
    ~PagedReferenceDraft() {
      if (!published)
        Discard();
    }
    void Discard() {
      DiscardStagedGenerationAdvice(names, names.size());
      names.clear();
    }
  };
  bool StageDirectReference(const std::string& root,
                            PagedReferenceDraft* draft) try {
    if (retained_direct.empty() || GenerationAdviceRemainingArtifactSlots() < 3)
      return false;
    const auto& entry = *retained_direct.begin();
    const auto& retained = entry.second;
    constexpr size_t kDirectDraft = 16 * 1024 * 1024;
    CapacityMeter meter{kDirectDraft};
    const auto accepted = ResidentTypedBytes(retained_direct, kDirectDraft);
    if (!accepted || retained.structural_roots > kTypedRootLimit ||
        !meter.Add(1, *accepted + 8192) || !meter.String(identity) ||
        !meter.String(root))
      return false;
    draft->names.reserve(2);
    std::string reference, witness;
    if (!StageGenerationGraphReference(retained.graph_source,
                                       retained.graph_identity, meter.total,
                                       kDirectDraft, &reference, &witness))
      return false;
    draft->names.push_back(std::move(reference));
    std::string selector;
    const bool whole = retained.structural_roots > 1;
    AppendGraphString(
        whole ? "paged-snapshot-selector-v2" : "paged-snapshot-selector-v1",
        &selector);
    AppendGraphString(identity, &selector);
    AppendGraphString(witness, &selector);
    if (!whole) {
      AppendGraphString(entry.first, &selector);
      AppendGraphString(std::to_string(retained.source_ordinal), &selector);
    }
    std::string name =
        fs::path(path).filename().string() + ".chunk-paged-selector";
    if (!WriteGenerationAdviceBounded(
            name, selector, meter.total + selector.capacity(), kDirectDraft)) {
      draft->Discard();
      return false;
    }
    draft->names.push_back(std::move(name));
    return true;
  } catch (const std::bad_alloc&) {
    draft->Discard();
    return false;
  }
  bool FinishSave(View root, PagedReferenceDraft* draft) {
    draft->published = WriteGenerationAdvice(path, {root});
    return draft->published;
  }
  bool Load() {
    ReuseAttribution attribution("capsule.cost.load");
    source = ReadGenerationAdvicePath(path);
    GraphCacheIo io;
    auto bytes = ReadOwnedPayload(source, Record::kLimit, &io);
    if (!bytes)
      return false;
    root_identity = io.file_identity;
    View input(*bytes), names;
    std::string schema, saved_identity, counter, roots;
    size_t root_count = 0;
    if (!Field(&input, &schema))
      return false;
    if (schema == "terminal-capsule-offset-store-v2") {
      std::string directory_name, safety_name, arena_name, index_name;
      if (!g_flags.capsule_offset_snapshot || !Field(&input, &saved_identity) ||
          saved_identity != identity || !Field(&input, &global_name) ||
          !Field(&input, &directory_name) || !Field(&input, &counter) ||
          !Number(counter, INT32_MAX, &next) || !Field(&input, &safety_name) ||
          !Field(&input, &arena_name) || !Field(&input, &index_name) ||
          !input.empty())
        return false;
      global_segment = std::make_unique<Segment>();
      Segment directory;
      if (!Read(global_name, global_segment.get()) ||
          *global_segment->bytes != globals ||
          !Read(directory_name, &directory))
        return false;
      if (!safety_name.empty()) {
        Segment safety_segment;
        if (!Read(safety_name, &safety_segment) ||
            !safety.Decode(*safety_segment.bytes))
          return false;
        RecordStatCounter("capsule.safety.loaded_generations");
      }
      if (!arena_name.empty()) {
        Segment atom_segment;
        if (!Read(arena_name, &atom_segment) ||
            atom_segment.bytes->size() > 8 * 1024 * 1024)
          return false;
        arena_bytes = *atom_segment.bytes;
      }
      if (!index_name.empty()) {
        Segment index_segment;
        if (!Read(index_name, &index_segment) ||
            index_segment.bytes->size() > 8 * 1024 * 1024)
          return false;
        arena_index_bytes = *index_segment.bytes;
      }
      const std::string parent = fs::path(source).parent_path().string();
      const std::string prefix = fs::path(path).filename().string() + ".chunk-";
      native = OffsetSnapshot::Open(
          *directory.bytes,
          [parent, prefix](const std::string& name, std::string* bytes) {
            if (name.size() > 254 || name.compare(0, prefix.size(), prefix) ||
                name.find('/') != std::string::npos ||
                name.find('\\') != std::string::npos ||
                name.find('\0') != std::string::npos)
              return false;
            const auto file = (fs::path(parent) / name).string();
            struct stat st;
            GraphCacheIo io;
            if (lstat(file.c_str(), &st) || !S_ISREG(st.st_mode) ||
                st.st_size < 0 || st.st_size > OffsetSnapshot::kPage + 128 ||
                !ReadGraphCache(file, bytes, nullptr, &io) ||
                bytes->size() > OffsetSnapshot::kPage)
              return false;
            RecordStatCounter("capsule.offset.loaded_page_bytes",
                              io.read_bytes);
            RecordStatCounter("capsule.offset.loaded_pages");
            return true;
          });
      // The snapshot's reported size includes the directory already read
      // above; charge it exactly once alongside the other generation chunks.
      const size_t non_snapshot_bytes = total - directory.bytes->size();
      if (!native || non_snapshot_bytes > kLimit ||
          native->size_bytes() > kLimit - non_snapshot_bytes)
        return false;
      total = non_snapshot_bytes + native->size_bytes();
      auto snapshot = native;
      values->lazy_loader_ = [snapshot](const std::string& id,
                                        std::string* bytes, bool* present) {
        return snapshot->Atom(id, bytes, present);
      };
      for (const auto& root : native->roots())
        previous.emplace(root.first, View());
      if (!DecodeArena())
        return false;
      if (!LoadPagedGraph())
        RecordStatCounter("capsule.paged.load_refused");
      valid = true;
      RecordStatCounter("capsule.offset.index_roots", previous.size());
      return true;
    }
    if (schema != "terminal-capsule-store-v2" ||
        !Field(&input, &saved_identity) || saved_identity != identity ||
        !Field(&input, &global_name) || !Field(&input, &counter) ||
        !Number(counter, INT32_MAX, &next) || !Field(&input, &roots) ||
        !Number(roots, kRootLimit, &root_count) ||
        !ConsumeGraphStringView(&input, &names) || !input.empty())
      return false;
    if (!root_count) {
      if (!global_name.empty() || !names.empty())
        return false;
      if (!g_flags.capsule_arena_snapshot && !LoadPagedGraph())
        RecordStatCounter("capsule.paged.load_refused");
      valid = true;
      return true;
    }
    global_segment = std::make_unique<Segment>();
    if (!Read(global_name, global_segment.get()) ||
        *global_segment->bytes != globals)
      return false;
    std::unordered_set<std::string> unique;
    while (!names.empty()) {
      std::string name;
      Segment segment;
      if (segments.size() == kSegmentLimit || !Field(&names, &name) ||
          !unique.insert(name).second || !Read(name, &segment))
        return false;
      View records(*segment.bytes);
      if (!Field(&records, &schema) || schema != "terminal-capsule-segment-v1")
        return false;
      while (!records.empty()) {
        std::string kind, name;
        View payload;
        if (!Field(&records, &kind) || !Field(&records, &name) ||
            name.empty() || !ConsumeGraphStringView(&records, &payload))
          return false;
        if (kind == "v") {
          std::string dictionary;
          AppendGraphString(name, &dictionary);
          AppendGraphString(payload, &dictionary);
          if (!values->Decode(dictionary))
            return false;
        } else if (kind == "r") {
          if (payload.size() > Record::kLimit ||
              (previous.size() == kRootLimit && !previous.count(name)))
            return false;
          previous.insert_or_assign(std::move(name), payload);
        } else if (kind == "s" && name == "safety-v1") {
          if (!safety.Decode(payload))
            return false;
          RecordStatCounter("capsule.safety.loaded_generations");
        } else if (kind == "a" && name == "atoms-v1") {
          if (payload.size() > 8 * 1024 * 1024)
            return false;
          arena_bytes.assign(payload);
        } else if (kind == "i" && name == "arena-index-v1") {
          if (payload.size() > 8 * 1024 * 1024)
            return false;
          arena_index_bytes.assign(payload);
        } else if (kind == "d" && payload.empty()) {
          previous.erase(name);
        } else {
          return false;
        }
      }
      segments.push_back(std::move(segment));
    }
    for (const auto& entry : previous)
      root_bytes += entry.second.size();
    if (!DecodeArena())
      return false;
    if (!LoadPagedGraph())
      RecordStatCounter("capsule.paged.load_refused");
    valid = previous.size() == root_count;
    return valid;
  }
};

namespace {
class ComponentFileSource : public capsule_arena::ComponentSnapshot::Source {
 public:
  ComponentFileSource(const std::string& path,
                      std::function<bool(size_t, const std::string&)> check,
                      size_t owned_bytes)
      : reader_(path.c_str()),
        check_(std::move(check)),
        owned_bytes_(owned_bytes) {
    if (reader_.ReadHeader(2 * 1024 * 1024))
      size_ = reader_.size();
  }
  size_t size() const override { return size_; }
  size_t owned_bytes() const override { return owned_bytes_; }
  bool Read(char* output, size_t size) override {
    struct stat after{};
    if (!size_ || size != size_ || !reader_.ReadPayload(output) ||
        fstat(reader_.fd(), &after) != 0 ||
        GetFileIdentityFromStat(reader_.before()) !=
            GetFileIdentityFromStat(after))
      return false;
    if (!check_ || !check_(size, GetFileIdentityFromStat(after)))
      return false;
    if (BuildSession::Active()) {
      RecordStatCounter("capsule.component.loaded_pages");
      RecordStatCounter("capsule.component.loaded_bytes",
                        reader_.before().st_size);
    }
    return true;
  }

 private:
  GraphCacheReader reader_;
  std::function<bool(size_t, const std::string&)> check_;
  size_t size_ = 0, owned_bytes_;
};
struct SnapshotTypedNamespaceOwner {
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> reservation;
  std::shared_ptr<const capsule_arena::TypedAtomNamespace> value;
};
struct SnapshotAtomOwner {
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> reservation;
  std::shared_ptr<const capsule_arena::AtomTable> atoms;
};
}  // namespace

std::unique_ptr<capsule_arena::ComponentSnapshot::Source>
OpenCommittedComponentPage(
    const std::string& path,
    std::function<bool(size_t, const std::string&)> check,
    size_t owned_bytes) {
  return std::make_unique<ComponentFileSource>(path, std::move(check),
                                               owned_bytes);
}

static void RecordDirectComponentSelection(size_t selected, size_t catalog) {
  RecordStatCounter("capsule.component.acquisition_selected_roots", selected);
  RecordStatCounter("capsule.component.acquisition_catalog_roots", catalog);
}

DirectComponentLease Store::OpenDirectComponent(
    const std::string& path,
    const std::string& identity,
    const std::string& globals,
    std::string_view requested_target,
    size_t budget,
    const DirectComponentSet* resident,
    DirectComponentSet* opened) try {
  if (budget > kLimit || !budget ||
      (opened && (!requested_target.empty() || !opened->empty())))
    return {};
  const size_t requested_budget = budget;
  auto shared_budget = AcceptedBudget();
  auto acquisition = shared_budget->Reserve(budget);
  if (!acquisition)
    return {};
  budget = acquisition->bytes();
  size_t inputs_bound = 4096 + kRawPayloadOverhead;
  for (const auto value : {std::string_view(path), std::string_view(identity),
                           std::string_view(globals)}) {
    if (inputs_bound > budget || value.size() > (budget - inputs_bound) / 2)
      return {};
    inputs_bound += value.size() * 2;
  }
  Impl state;
  state.capacity_accounting = true;
  state.raw_payload_account = std::make_shared<RawPayloadAccount>(budget);
  state.path = path;
  state.identity = identity;
  state.globals = globals;
  state.source = ReadGenerationAdvicePath(path);
  bool accepted = false;
  struct ReferenceRollback {
    bool previously_active;
    bool* accepted;
    ~ReferenceRollback() {
      if (!previously_active && !*accepted)
        RollbackNewGenerationGraphReference();
    }
  } reference_rollback{GenerationGraphReferenceActive(), &accepted};
  if (fs::path(state.source).filename() != fs::path(path).filename())
    return {};
  const size_t root_fixed = 4096 + kRawPayloadOverhead + state.path.capacity() +
                            state.identity.capacity() +
                            state.globals.capacity() + state.source.capacity();
  if (root_fixed > budget)
    return {};
  std::string root_bytes;
  GraphCacheIo root_io;
  if (!ReadGraphCache(state.source, &root_bytes, nullptr, &root_io,
                      (budget - root_fixed) / 4))
    return {};
  state.total = 2 * root_bytes.capacity() + root_fixed;
  if (state.total > budget)
    return {};
  View root(root_bytes), names;
  std::string schema, saved_identity, global_name, counter, roots;
  size_t next, root_count;
  if (!Field(&root, &schema) || schema != "terminal-capsule-store-v2" ||
      !Field(&root, &saved_identity) || saved_identity != identity ||
      !Field(&root, &global_name) || !Field(&root, &counter) ||
      !Number(counter, INT32_MAX, &next) || !Field(&root, &roots) ||
      !Number(roots, kRootLimit, &root_count) ||
      !ConsumeGraphStringView(&root, &names) || !root.empty())
    return {};
  size_t segments = 0;
  while (!names.empty()) {
    std::string name;
    if (++segments > kSegmentLimit || !Field(&names, &name) ||
        !state.OwnName(name))
      return {};
  }
  const auto root_owner =
      PinGenerationAdviceOwner(state.source, root_io.file_identity);
  if (!root_owner)
    return {};
  Impl::Segment global;
  if (root_count) {
    if (state.total > budget ||
        !state.Read(global_name, &global, budget - state.total) ||
        *global.bytes != globals || state.total > budget ||
        PinGenerationAdviceOwner(global.source, global.identity) != root_owner)
      return {};
  } else if (!global_name.empty() || segments) {
    return {};
  }
  const std::string graph_name =
      fs::path(path).filename().string() + ".chunk-paged-manifest";
  std::string graph_directory, origin_manifest_identity, selector_target;
  std::optional<uint32_t> selected_ordinal;
  bool whole_reference = false;
  const auto graph_path = fs::path(state.source).parent_path() / graph_name;
  struct stat graph_stat{};
  if (lstat(graph_path.c_str(), &graph_stat) != 0) {
    if (errno != ENOENT)
      return {};
    const std::string reference_name =
        fs::path(path).filename().string() + ".chunk-paged-ref";
    const std::string selector_name =
        fs::path(path).filename().string() + ".chunk-paged-selector";
    Impl::Segment reference, selector;
    if (!state.Read(reference_name, &reference,
                    std::min(size_t{8192}, budget - state.total)) ||
        state.total > budget ||
        PinCommittedGenerationPage(reference.source, reference.identity) !=
            root_owner ||
        !state.Read(selector_name, &selector,
                    std::min(size_t{8192}, budget - state.total)) ||
        state.total > budget ||
        PinCommittedGenerationPage(selector.source, selector.identity) !=
            root_owner)
      return {};
    const std::string origin = ActivateGenerationGraphReference(
        reference.source, reference.identity, &origin_manifest_identity);
    if (origin.empty() || fs::path(origin).filename() != graph_name)
      return {};
    graph_directory = fs::path(origin).parent_path().string();
    View selector_input(*selector.bytes), selector_schema, selector_identity,
        witness, selected_name, selected_number;
    size_t ordinal;
    if (!ConsumeGraphStringView(&selector_input, &selector_schema) ||
        (selector_schema != "paged-snapshot-selector-v1" &&
         selector_schema != "paged-snapshot-selector-v2") ||
        !ConsumeGraphStringView(&selector_input, &selector_identity) ||
        selector_identity != identity ||
        !ConsumeGraphStringView(&selector_input, &witness) ||
        witness != origin_manifest_identity)
      return {};
    whole_reference = selector_schema == "paged-snapshot-selector-v2";
    if (!whole_reference) {
      if (!ConsumeGraphStringView(&selector_input, &selected_name) ||
          selected_name.empty() ||
          (!requested_target.empty() && selected_name != requested_target) ||
          !ConsumeGraphStringView(&selector_input, &selected_number) ||
          !Number(selected_number, UINT32_MAX, &ordinal))
        return {};
      selected_ordinal = static_cast<uint32_t>(ordinal);
      selector_target.assign(selected_name);
      requested_target = selector_target;
    }
    if (!selector_input.empty())
      return {};
  }
  Impl::Segment manifest;
  if (!state.Read(graph_name, &manifest,
                  std::min(size_t{4 * 1024 * 1024}, budget - state.total),
                  graph_directory) ||
      state.total > budget)
    return {};
  const auto owner =
      PinCommittedGenerationPage(manifest.source, manifest.identity);
  if (!owner || (graph_directory.empty() && owner != root_owner))
    return {};
  PagedManifest meta;
  if (!meta.Decode(*manifest.bytes, identity) ||
      meta.schema != "paged-graph-manifest-v5")
    return {};
  const size_t nodes = meta.nodes;
  const std::string directory =
      fs::path(manifest.source).parent_path().string();
  const std::string prefix =
      fs::path(path).filename().string() + ".chunk-paged-component-";
  auto origins = std::make_shared<GenerationComponentOrigins>();
  std::string catalog_identity;
  if (!ReadGenerationComponentOrigins(directory + "/" + prefix + "origins",
                                      owner, budget - state.total,
                                      origins.get(), &catalog_identity))
    return {};
  unsigned origin_depth = 0;
  CapacityMeter origin_owner{budget - state.total};
  std::set<const GenerationAdviceOwner*> origin_owners;
  for (const auto& entry : *origins) {
    const auto& origin = entry.second;
    if (!origin_owner.String(entry.first) ||
        !origin_owner.String(origin.generation) ||
        !origin_owner.String(origin.artifact) ||
        !origin_owner.String(origin.manifest_identity) ||
        !origin_owner.String(origin.file_identity) ||
        !origin_owner.Add(1, 1024) ||
        (origin_owners.insert(origin.owner.get()).second &&
         !origin_owner.Add(1, origin.owner->StrictArtifactBytes())))
      return {};
    origin_depth = std::max(origin_depth, origin.depth + 1);
  }
  state.total += origin_owner.total;
  if (!origins->empty() &&
      (root_count || !meta.node_names.empty() || !meta.edge_names.empty()))
    return {};
  if (resident && !resident->empty() && !root_count) {
    const auto& first = resident->begin()->second;
    if (first.graph_source == manifest.source &&
        first.graph_identity == manifest.identity &&
        first.component_catalog_identity == catalog_identity &&
        first.typed_atom_owner && first.typed_atom_owner->Current()) {
      if (opened &&
          (whole_reference || graph_directory.empty() ||
           resident->size() == 1) &&
          (!selected_ordinal ||
           (first.source_ordinal == *selected_ordinal &&
            resident->begin()->first == requested_target))) {
        *opened = *resident;
        RecordDirectComponentSelection(opened->size(), first.structural_roots);
        accepted = true;
        return opened->begin()->second;
      }
      const auto found = resident->find(requested_target);
      if (!opened && found != resident->end() &&
          (!selected_ordinal ||
           found->second.source_ordinal == *selected_ordinal)) {
        RecordStatCounter("capsule.component.resident_roots");
        if (found->second.index->atom_owner() !=
            found->second.root.page->atoms().get())
          RecordStatCounter("capsule.component.resident_retained_page_roots");
        RecordDirectComponentSelection(1, found->second.structural_roots);
        accepted = true;
        return found->second;
      }
    }
  }
  capsule_arena::AtomStoreReceipt receipt;
  const auto known = resident && !resident->empty()
                         ? resident->begin()->second.typed_atom_owner
                         : nullptr;
  GenerationAtomParent atom_publication{
      manifest.source, manifest.identity,
      CheckedArtifactGenerationManifest(manifest.source, manifest.identity,
                                        owner),
      owner};
  auto acquired = capsule_arena::AtomStore::LoadTyped(
      *manifest.bytes, identity, std::move(atom_publication), known,
      budget - state.total, &receipt);
  if (!acquired || receipt.owned_capacity_bytes > budget - state.total) {
    RecordStatCounter("capsule.atom.typed_namespace_refused");
    return {};
  }
  state.total += receipt.owned_capacity_bytes;
  if (1024 > budget - state.total)
    return {};
  state.total += 1024;
  auto namespace_owner = std::make_shared<SnapshotTypedNamespaceOwner>();
  namespace_owner->reservation = acquisition;
  namespace_owner->value = acquired;
  acquired = std::shared_ptr<const capsule_arena::TypedAtomNamespace>(
      namespace_owner, namespace_owner->value.get());
  auto atom_owner = std::make_shared<SnapshotAtomOwner>();
  atom_owner->reservation = acquisition;
  atom_owner->atoms = acquired->atoms;
  auto charged_atoms = std::shared_ptr<const capsule_arena::AtomTable>(
      atom_owner, atom_owner->atoms.get());
  const std::string launch_name =
      fs::path(path).filename().string() + ".chunk-paged-launch";
  Impl::Segment launch;
  if (!state.Read(launch_name, &launch,
                  std::min(size_t{2 * 1024 * 1024}, budget - state.total),
                  graph_directory) ||
      state.total > budget ||
      PinCommittedGenerationPage(launch.source, launch.identity) != owner)
    return {};
  View launch_id, launch_bytes;
  StaticLaunchEnvironment decoded_launch;
  if (!DecodePagedLaunch(*launch.bytes, &launch_id, &launch_bytes) ||
      budget - state.total < 4096 ||
      launch_id.size() > (budget - state.total - 4096) / 2 ||
      launch_bytes.size() >
          (budget - state.total - 4096) / 2 - launch_id.size() ||
      !DecodeStaticLaunchEnvironment(launch_bytes, &decoded_launch))
    return {};
  auto arena = std::make_shared<ArenaGeneration>();
  arena->atoms = charged_atoms;
  arena->graph_atoms = charged_atoms;
  arena->typed_atom_owner = acquired;
  arena->publication_owner = owner;
  arena->launch_environment_id.assign(launch_id);
  arena->launch_environment_bytes.assign(launch_bytes);
  state.total += arena->launch_environment_id.capacity() +
                 arena->launch_environment_bytes.capacity() + sizeof(*arena);
  if (state.total > budget)
    return {};
  size_t safety_wire_charge = 0;
  {
    const size_t before = state.total;
    Impl::Segment safety;
    const std::string name =
        fs::path(path).filename().string() + ".chunk-paged-safety";
    if (state.Read(name, &safety,
                   std::min(size_t{2 * 1024 * 1024}, budget - before),
                   graph_directory) &&
        PinCommittedGenerationPage(safety.source, safety.identity) == owner &&
        safety.bytes->capacity() <= budget - before &&
        budget - before - safety.bytes->capacity() >= 512) {
      safety_wire_charge = safety.bytes->capacity() + 512;
      state.total = before + safety_wire_charge;
      arena->scoped_safety_wire = std::move(safety.bytes);
      RecordStatCounter("capsule.safety.scoped_wire_loaded");
    } else {
      state.total = before;
    }
  }
  std::map<capsule_arena::ResolutionKey, std::string> targets;
  size_t targets_owned = 0;
  if (!state.DecodeArenaIndex(acquired->atoms, meta.graph_index, true, false,
                              budget - state.total, &targets_owned, &targets) ||
      targets_owned > budget - state.total)
    return {};
  state.total += targets_owned;
  auto target = targets.end();
  for (auto it = targets.begin(); it != targets.end(); ++it) {
    if (it->second != requested_target)
      continue;
    if (target != targets.end())
      return {};
    target = it;
  }
  auto selected_name =
      acquired->atoms->FindExact<capsule_arena::NameId>(requested_target);
  if ((!requested_target.empty() && !selected_name) ||
      (requested_target.empty() && root_count) ||
      (target != targets.end() && target->first.name != selected_name))
    return {};
  if (!graph_directory.empty() && target != targets.end())
    return {};
  if (!root_count && target != targets.end())
    return {};
  std::optional<uint32_t> structural_ordinal;
  uint32_t structural_roots = 0;
  capsule_arena::PagedRootIndex selected_roots;
  if (target == targets.end()) {
    const std::string root_index_name =
        fs::path(path).filename().string() + ".chunk-paged-root-index";
    Impl::Segment root_index;
    if (!state.Read(root_index_name, &root_index,
                    std::min(size_t{2 * 1024 * 1024}, budget - state.total),
                    graph_directory) ||
        state.total > budget ||
        PinCommittedGenerationPage(root_index.source, root_index.identity) !=
            owner ||
        root_index.bytes->size() < 8 ||
        root_index.bytes->compare(0, 4, "PRI1") != 0)
      return {};
    const char* raw = root_index.bytes->data();
    auto read32 = [](const char* p) {
      uint32_t value = 0;
      for (unsigned i = 0; i < 4; ++i)
        value |= uint32_t(static_cast<unsigned char>(p[i])) << (i * 8);
      return value;
    };
    const uint32_t count = read32(raw + 4);
    if (!count || count > nodes ||
        (opened &&
         (count > kTypedRootLimit || (selected_ordinal && count != 1))) ||
        (!opened && requested_target.empty() && count != 1) ||
        uint64_t(count) * 8 + 8 != root_index.bytes->size())
      return {};
    structural_roots = count;
    uint32_t previous = 0;
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t name = read32(raw + 8 + size_t(i) * 8);
      const uint32_t ordinal = read32(raw + 12 + size_t(i) * 8);
      if (name <= previous || ordinal >= nodes ||
          !acquired->atoms->Contains(capsule_arena::NameId{name}))
        return {};
      previous = name;
      if (opened) {
        selected_roots.emplace_back(capsule_arena::NameId{name}, ordinal);
        continue;
      }
      if (requested_target.empty()) {
        selected_name = capsule_arena::NameId{name};
        requested_target = acquired->atoms->Get(selected_name);
      }
      if (name == selected_name.index)
        structural_ordinal = ordinal;
    }
    if (!opened &&
        (!structural_ordinal ||
         (selected_ordinal && *selected_ordinal != *structural_ordinal)))
      return {};
  }
  const std::string index_name =
      fs::path(path).filename().string() + ".chunk-paged-component-index";
  Impl::Segment index_segment;
  if (!state.Read(index_name, &index_segment,
                  std::min(size_t{2 * 1024 * 1024}, budget - state.total),
                  graph_directory) ||
      state.total > budget ||
      PinCommittedGenerationPage(index_segment.source,
                                 index_segment.identity) != owner)
    return {};
  auto index = capsule_arena::ComponentSnapshot::OpenIndex(
      *index_segment.bytes, acquired->atoms,
      [directory, prefix, owner, origins, origin_depth](uint32_t component,
                                                        size_t limit)
          -> std::unique_ptr<capsule_arena::ComponentSnapshot::Source> {
        if (limit <= 4096 || directory.size() > (limit - 4096) / 16 ||
            prefix.size() > (limit - 4096) / 16 - directory.size())
          return {};
        const size_t overhead = 4096 + 16 * (directory.size() + prefix.size());
        const std::string name = prefix + std::to_string(component);
        auto [entry, inserted] = origins->try_emplace(name);
        if (inserted)
          entry->second.depth = origin_depth;
        const auto& origin = entry->second;
        const std::string physical =
            origin.owner ? (fs::path(directory).parent_path() /
                            origin.generation / origin.artifact)
                               .string()
                         : (fs::path(directory) / name).string();
        auto check = [physical, directory, name, owner, origins](
                         size_t size, const std::string& identity) {
          auto found = origins->find(name);
          if (found == origins->end() || GetFileIdentity(physical) != identity)
            return false;
          auto& origin = found->second;
          if (origin.owner)
            return origin.file_identity == identity &&
                   origin.payload_bytes == size;
          if (PinCommittedGenerationPage(physical, identity) != owner)
            return false;
          origin.generation = fs::path(directory).filename().string();
          origin.artifact = name;
          origin.manifest_identity =
              GetFileIdentity((fs::path(directory) / "manifest").string());
          origin.file_identity = identity;
          origin.payload_bytes = size;
          origin.owner = owner;
          return true;
        };
        return OpenCommittedComponentPage(physical, std::move(check), overhead);
      },
      budget - state.total, acquisition, requested_budget - state.total,
      acquired->depth || !origins->empty());
  if (!index || index->node_count() != nodes ||
      index->owned_bytes() > budget - state.total)
    return {};
  for (const auto& item : *origins) {
    size_t component;
    if (!HasPrefix(item.first, prefix) ||
        !Number(item.first.substr(prefix.size()), index->component_count() - 1,
                &component) ||
        item.first != prefix + std::to_string(component))
      return {};
  }
  state.total += index->owned_bytes();
  const size_t index_extra = 4096 + (opened ? selected_roots.size() : 1) * 2048;
  if (index_extra > budget - state.total)
    return {};
  state.total += index_extra;
  if (!acquisition->Reduce(state.total))
    return {};
  const size_t index_owner_bytes =
      state.total - receipt.owned_capacity_bytes - safety_wire_charge;
  // Historical namespaces are only needed for a physical page that could not
  // use its already checked resident mapping. Share cold checks per origin.
  std::vector<std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>>
      origin_tickets;
  std::map<std::string_view, std::shared_ptr<const capsule_arena::AtomTable>>
      checked_origins;
  auto open_origin = [&](const GenerationComponentOrigin& origin)
      -> const capsule_arena::AtomTable* {
    const auto found = checked_origins.find(origin.generation);
    if (found != checked_origins.end())
      return found->second.get();
    const auto source =
        (fs::path(directory).parent_path() / origin.generation / graph_name)
            .string();
    const auto id = GetFileIdentity(source);
    if (!origin.owner->OwnsStrictArtifact(source, id)) {
      RecordStatCounter("capsule.component.origin_namespace_refused");
      return nullptr;
    }
    GenerationAtomParent historical{source, id, origin.manifest_identity,
                                    origin.owner};
    auto atoms = capsule_arena::AtomStore::ExactNamespace(acquired, historical,
                                                          identity);
    if (!atoms) {
      auto ticket = shared_budget->Reserve(budget - state.total);
      if (!ticket)
        return nullptr;
      const size_t origin_budget = ticket->bytes();
      if (origin_budget <= 512)
        return nullptr;
      std::string bytes;
      GraphCacheIo io;
      if (!ReadGraphCache(
              source, &bytes, nullptr, &io,
              std::min((origin_budget - 512) / 2, size_t{4 * 1024 * 1024})) ||
          io.file_identity != id || bytes.capacity() > origin_budget - 512) {
        RecordStatCounter("capsule.component.origin_namespace_refused");
        return nullptr;
      }
      capsule_arena::AtomStoreReceipt loaded;
      atoms = capsule_arena::AtomStore::LoadTyped(
          bytes, identity, std::move(historical), acquired,
          origin_budget - 512 - bytes.capacity(), &loaded);
      if (!atoms || loaded.owned_capacity_bytes >
                        origin_budget - 512 - bytes.capacity()) {
        RecordStatCounter("capsule.component.origin_namespace_refused");
        return nullptr;
      }
      std::string().swap(bytes);
      if (!ticket->Reduce(loaded.owned_capacity_bytes))
        return nullptr;
      origin_tickets.push_back(std::move(ticket));
      state.total += loaded.owned_capacity_bytes;
    }
    RecordStatCounter("capsule.component.origin_atom_checks");
    return checked_origins.emplace(origin.generation, atoms->atoms)
        .first->second.get();
  };
  auto open = [&](capsule_arena::NameId name,
                  std::optional<uint32_t> ordinal) -> DirectComponentLease {
    if (ordinal && index->SourceOrdinal(acquired->atoms.get(), name) != ordinal)
      return {};
    const auto component = index->ComponentOrdinal(acquired->atoms.get(), name);
    if (!component)
      return {};
    const std::string artifact = prefix + std::to_string(*component);
    auto physical_origin = origins->find(artifact);
    capsule_arena::ComponentSnapshot::Lease root;
    ArenaLease execution = arena;
    size_t execution_bytes = index_owner_bytes;
    if (resident && physical_origin != origins->end()) {
      const auto old = resident->find(acquired->atoms->Get(name));
      if (old != resident->end() && old->second.origin) {
        const auto& previous = *old->second.origin;
        const auto& next = physical_origin->second;
        if (previous.generation == next.generation &&
            previous.artifact == next.artifact &&
            previous.manifest_identity == next.manifest_identity &&
            previous.file_identity == next.file_identity &&
            previous.payload_bytes == next.payload_bytes &&
            old->second.arena->launch_environment_id ==
                arena->launch_environment_id &&
            old->second.arena->launch_environment_bytes ==
                arena->launch_environment_bytes) {
          root = index->Retain(acquired->atoms.get(), name, old->second.root);
          if (root.page) {
            execution = old->second.arena;
            execution_bytes = old->second.page_owner_bytes;
            RecordStatCounter("capsule.component.retained_open_pages");
          }
        }
      }
    }
    if (!root.page) {
      const capsule_arena::AtomTable* physical_atoms = nullptr;
      if (physical_origin != origins->end()) {
        physical_atoms = open_origin(physical_origin->second);
        if (!physical_atoms)
          return {};
      }
      root = index->Open(acquired->atoms.get(), name, budget - state.total,
                         physical_atoms);
      if (physical_atoms && !root.page)
        RecordStatCounter("capsule.component.origin_ordinal_refused");
      if (!root.page || root.page->atoms() != acquired->atoms ||
          root.page->bytes_owned() > budget - state.total)
        return {};
      state.total += root.page->bytes_owned();
      physical_origin = origins->find(artifact);
    }
    if (root.page->NodeField(root.ordinal, 0) != name.index ||
        physical_origin == origins->end() || !physical_origin->second.owner)
      return {};
    auto physical = std::make_shared<const GenerationComponentOrigin>(
        physical_origin->second);
    RecordStatCounter("capsule.component.direct_roots");
    return {index,
            std::move(root),
            target == targets.end() ? capsule_arena::ResolutionKey{}
                                    : target->first,
            ordinal.has_value(),
            std::move(execution),
            manifest.source,
            manifest.identity,
            ordinal.value_or(0),
            structural_roots,
            index_owner_bytes,
            execution_bytes,
            std::move(physical),
            catalog_identity,
            acquired};
  };
  if (opened) {
    DirectComponentSet selected;
    if (selected_roots.size() != index->component_count())
      return {};
    for (const auto& item : selected_roots) {
      const auto name = acquired->atoms->Get(item.first);
      if (name.empty() || name.size() > 4096 ||
          (selected_ordinal &&
           (*selected_ordinal != item.second || name != requested_target)))
        return {};
      auto lease = open(item.first, item.second);
      if (!lease || !selected.emplace(name, std::move(lease)).second)
        return {};
    }
    if (selected.empty())
      return {};
    *opened = std::move(selected);
    RecordDirectComponentSelection(opened->size(), structural_roots);
    accepted = true;
    return opened->begin()->second;
  }
  auto result = open(selected_name, structural_ordinal);
  accepted = static_cast<bool>(result);
  if (accepted)
    RecordDirectComponentSelection(1, structural_roots);
  return result;
} catch (const std::bad_alloc&) {
  return {};
}

namespace {
std::shared_ptr<Store> resident_store;
bool resident_acquisition = false;
std::string resident_delta_base;
std::map<std::pair<const resolved_graph::ContextTable*, std::string>,
         PreparationHandle>
    resident_preparations;
std::map<std::string, std::shared_ptr<PreparationName>, std::less<>>
    resident_names;
std::map<std::string, std::shared_ptr<const std::string>, std::less<>>
    resident_reads;

std::optional<size_t> PreparationPoolsCapacityBound(
    const resolved_graph::ContextTable* owner,
    const Session& session,
    size_t limit) {
  CapacityMeter meter{limit};
  auto programs = [&](const auto& pool) {
    if (!meter.Add(
            pool.size(),
            sizeof(typename std::decay_t<decltype(pool)>::value_type) + 128))
      return false;
    for (const auto& entry : pool) {
      if (entry.first.first != owner || !meter.String(entry.first.second) ||
          !entry.second)
        return false;
      const auto charge = PreparedConsumerCapacityBound(*entry.second, owner,
                                                        limit - meter.total);
      if (!charge || !meter.Add(*charge, 1))
        return false;
    }
    return true;
  };
  auto names = [&](const auto& pool) {
    if (!meter.Add(
            pool.size(),
            sizeof(typename std::decay_t<decltype(pool)>::value_type) + 128))
      return false;
    for (const auto& entry : pool) {
      if (!meter.String(entry.first) || !entry.second)
        return false;
      const auto charge =
          PreparationNameCapacityBound(*entry.second, limit - meter.total);
      if (!charge || !meter.Add(*charge, 1))
        return false;
    }
    return true;
  };
  auto reads = [&](const auto& pool) {
    if (!meter.Add(
            pool.size(),
            sizeof(typename std::decay_t<decltype(pool)>::value_type) + 128))
      return false;
    for (const auto& entry : pool)
      if (!meter.String(entry.first) || !entry.second ||
          !meter.String(*entry.second) || !meter.Add(1, 512))
        return false;
    return true;
  };
  if (!meter.Add(1, 4096) || !programs(resident_preparations) ||
      !programs(session.preparation_views) || !names(resident_names) ||
      !names(session.preparation_names) || !reads(resident_reads) ||
      !reads(session.preparation_read_sets))
    return {};
  return meter.total;
}

std::optional<size_t> ResidentSessionCapacityBound(
    const resolved_graph::ContextTable* owner,
    const Session& session,
    size_t limit) {
  if ((session.values && session.values.get() != owner) ||
      (session.store && session.store != resident_store) || session.evaluator ||
      session.retained_safety_draft || !session.global_definitions.empty() ||
      !session.definition_certificates.empty() ||
      !session.resolutions.empty() || !session.preparations.empty() ||
      !session.emissions.empty() || !session.roots.empty() ||
      !session.demand_roots.empty() || !session.all_nodes.empty() ||
      !session.aggregate_island_nodes.empty() ||
      !session.aggregate_island_roots.empty() ||
      session.mixed_selection_demand || !session.aggregate_actions.empty() ||
      !session.aggregate_action_proofs.empty() ||
      !session.aggregate_action_traces.empty() || !session.accepted.empty() ||
      !session.builder_owners.empty())
    return {};
  CapacityMeter meter{limit};
  if (!meter.Add(1, sizeof(Session) + 4096) ||
      !meter.String(session.invocation) ||
      !meter.String(session.model_invocation) ||
      !meter.String(session.globals) || !meter.String(session.catalogue) ||
      !meter.Add(session.roots.capacity(), sizeof(DepNode*)) ||
      !meter.Add(session.demand_roots.capacity(), sizeof(DepNode*)) ||
      !meter.Add(session.all_nodes.capacity(), sizeof(DepNode*)) ||
      !meter.Add(session.aggregate_island_nodes.capacity(), sizeof(DepNode*)) ||
      !meter.Add(session.aggregate_island_roots.capacity(), sizeof(DepNode*)) ||
      !meter.Add(session.accepted.capacity(), sizeof(session.accepted[0])) ||
      !meter.Add(session.builder_owners.capacity(),
                 sizeof(session.builder_owners[0])) ||
      !meter.Strings(session.ordinary_demand_roots) ||
      !meter.Add(session.output_names.size(), sizeof(std::string) + 128) ||
      !meter.Add(session.ordinary_rule_outputs.size(),
                 sizeof(std::string) + 128))
    return {};
  for (const auto& name : session.output_names)
    if (!meter.String(name))
      return {};
  for (const auto& name : session.ordinary_rule_outputs)
    if (!meter.String(name))
      return {};
  const auto policy = session.admission.OwnedCapacityBound(limit - meter.total);
  if (!policy || !meter.Add(*policy, 1))
    return {};
  return meter.total;
}

std::optional<size_t> WorkerFlagsCapacityBound(const Flags& flags,
                                               size_t limit) {
  CapacityMeter meter{limit};
  // Pattern internals, invocation-local observers and borrowed option
  // strings have no owned-capacity receipt for a resident worker.
  if (flags.import_root || flags.import_gate || flags.dump_include_graph ||
      flags.dump_variable_assignment_trace || flags.stats_json ||
      flags.timeline_file || flags.timeline || flags.compdb ||
      flags.default_pool || flags.ignore_dirty_pattern ||
      flags.no_ignore_dirty_pattern || flags.ignore_optional_include_pattern ||
      flags.ninja_dir || flags.ninja_suffix || flags.working_dir ||
      !flags.working_dirs.empty() || !flags.traced_variables_pattern.empty() ||
      !flags.makefiles.empty() || !flags.cl_vars.empty() ||
      !meter.Add(1, sizeof(Flags) + 4096) ||
      !meter.String(flags.ninja_jobserver_fifo) ||
      !meter.String(flags.executable_path) ||
      !meter.String(flags.evaluation_context) ||
      !meter.Strings(flags.enabled_graph_optimizations) ||
      !meter.Strings(flags.disabled_graph_optimizations) ||
      !meter.Strings(flags.old_files) || !meter.Strings(flags.what_if_files) ||
      !meter.Strings(flags.include_dirs) ||
      !meter.Strings(flags.command_line_include_dirs) ||
      !meter.Strings(flags.eval_options) || !meter.Strings(flags.writable) ||
      !meter.Add(flags.timeline_args.capacity(), sizeof(int)) ||
      !meter.Add(flags.diagnostic_arg_indices.capacity(), sizeof(int)) ||
      !meter.Add(flags.capsule_admission_arg_indices.capacity(), sizeof(int)) ||
      !meter.Add(flags.working_dirs.capacity(), sizeof(const char*)) ||
      !meter.Add(flags.makefiles.capacity(), sizeof(const char*)) ||
      !meter.Add(flags.targets.capacity(), sizeof(Symbol)) ||
      !meter.Add(flags.cl_vars.capacity(), sizeof(std::string_view)) ||
      !meter.Add(flags.cl_export_names.capacity(), sizeof(std::string_view)) ||
      !meter.Add(flags.traced_variables_pattern.capacity(), sizeof(Pattern)))
    return {};
  return meter.total;
}
}  // namespace

Store::Store(std::string path,
             std::string identity,
             std::string globals,
             std::shared_ptr<resolved_graph::ContextTable> values,
             size_t capture_limit,
             bool acquire_previous,
             size_t raw_payload_limit)
    : impl_(std::make_unique<Impl>()) {
  impl_->path = std::move(path);
  impl_->identity = std::move(identity);
  impl_->globals = std::move(globals);
  impl_->values = std::move(values);
  impl_->capture_limit = std::min(capture_limit, kLimit - 16 * 1024 * 1024);
  if (!acquire_previous) {
    impl_->values->DisableUseTrackingForTypedStore();
    return;
  }
  raw_payload_limit =
      std::min(raw_payload_limit, capsule_admission::kAcceptedLimit);
  if (resident_store && !resident_store->impl_->resident_direct.empty() &&
      resident_store->impl_->path == impl_->path &&
      resident_store->impl_->identity == impl_->identity) {
    impl_->resident_direct = resident_store->impl_->resident_direct;
    if (resident_acquisition && impl_->resident_direct.size() > 1) {
      const auto& prior =
          impl_->resident_direct.begin()->second.typed_atom_owner;
      // Rebase from the current demand at depth or pressure. Existing
      // readers still own their original immutable layers and pages.
      constexpr size_t kAtomPressure = 1024 * 1024;
      if (prior && prior->depth < capsule_arena::kTypedAtomAppendDepth &&
          prior->atoms->payload_bytes() < kAtomPressure && prior->Current()) {
        impl_->compatible_component_atoms =
            impl_->values->SetArenaBase(prior->atoms);
      } else {
        if (prior && prior->depth < capsule_arena::kTypedAtomAppendDepth &&
            prior->atoms->payload_bytes() >= kAtomPressure)
          RecordStatCounter("capsule.atom.typed_pressure_rebases");
        impl_->compact_typed_atoms = true;
      }
    }
    impl_->valid = true;
    impl_->values->DisableUseTrackingForTypedStore();
    return;
  }
  if (resident_store && resident_store->impl_->resident_direct.empty() &&
      resident_store->impl_->raw_payload_account &&
      resident_store->impl_->raw_payload_account->ceiling <=
          raw_payload_limit &&
      resident_store->impl_->path == impl_->path &&
      resident_store->impl_->identity == impl_->identity &&
      resident_store->impl_->globals == impl_->globals) {
    const auto& seed = *resident_store->impl_;
    impl_->values = seed.values;
    impl_->raw_payload_account = seed.raw_payload_account;
    impl_->previous = seed.previous;
    impl_->checked = seed.checked;
    impl_->native = seed.native;
    impl_->native_roots = seed.native_roots;
    impl_->fact_program = seed.fact_program;
    // Resident requests fork from the quiescent seed. The retained semantic
    // trace survives across children, while verification dirties only the
    // child's copy. Same-process users keep the ordinary fallback.
    if (seed.fact_ledger_pid != getpid()) {
      impl_->fact_ledger = seed.fact_ledger;
      impl_->fact_ledger_pid = getpid();
    }
    impl_->arena_bytes = seed.arena_bytes;
    impl_->arena_generation = seed.arena_generation;
    impl_->bound_safety = seed.bound_safety;
    impl_->bound_safety_wire = seed.bound_safety_wire;
    impl_->paged_graph = seed.paged_graph;
    impl_->paged_graph_owner = seed.paged_graph_owner;
    impl_->paged_manifest_source = seed.paged_manifest_source;
    impl_->paged_manifest_identity = seed.paged_manifest_identity;
    const auto safety = seed.safety.Encode();
    if (!safety.empty())
      impl_->safety.Decode(safety);
    if (resident_acquisition) {
      impl_->segments = seed.segments;
      impl_->global_name = seed.global_name;
      if (seed.global_segment)
        impl_->global_segment =
            std::make_unique<Impl::Segment>(*seed.global_segment);
      impl_->source = seed.source;
      impl_->root_identity = seed.root_identity;
      impl_->total = seed.total;
      impl_->next = seed.next;
      impl_->root_bytes = seed.root_bytes;
    }
    impl_->valid = true;
    // Read-only requests publish only their main graph. Acquisition forks stage
    // a current reachable snapshot; the quiescent parent's seed stays frozen.
    Current().preparation_views = resident_preparations;
    Current().preparation_names = resident_names;
    Current().preparation_read_sets = resident_reads;
    RecordStatCounter("capsule.store.resident_records", impl_->previous.size());
    return;
  }
  if (resident_store && resident_store->impl_->raw_payload_account) {
    const auto& older = resident_store->impl_->raw_payload_account;
    if (older->ceiling > raw_payload_limit ||
        older->bytes.load(std::memory_order_relaxed) >
            capsule_admission::kOldOwnerLimit) {
      RecordStatCounter("capsule.admission.raw_old_payload_budget_refused");
      impl_->values->DisableUseTrackingForTypedStore();
      return;
    }
    // A different namespace leaves the seed pinned until the child exits.
    // New raw reads share its account while those old buffers remain live.
    impl_->raw_payload_account = older;
    RecordStatMaximum("capsule.admission.raw_old_payload_bytes",
                      older->bytes.load(std::memory_order_relaxed));
  } else if (raw_payload_limit >= kRawPayloadOverhead) {
    impl_->raw_payload_account = std::make_shared<RawPayloadAccount>(
        raw_payload_limit, AcceptedBudget());
  }
  if (!impl_->Load()) {
    impl_->Reject();
  } else {
    impl_->values->previous_owner_ =
        PinGenerationAdviceOwner(impl_->source, impl_->root_identity);
    RecordStatCounter("capsule.store.loaded_records", impl_->previous.size());
  }
  impl_->values->DisableUseTrackingForTypedStore();
}
Store::Store() : impl_(std::make_unique<Impl>()) {}
Store::~Store() = default;
const std::shared_ptr<resolved_graph::ContextTable>& Store::values() const {
  return impl_->values;
}
size_t Store::loaded_records() const {
  return impl_->previous.size();
}
capsule_arena::SafetyCertificates& Store::SafetyCertificates() {
  return impl_->safety;
}
void Store::MarkComponentSafetyDirty() {
  impl_->component_safety_dirty = true;
}
bool Store::HoldScopedSafetyCharge(
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge) {
  if (!charge || charge->bytes() != 4 * 1024 * 1024 ||
      impl_->scoped_safety_charge)
    return false;
  impl_->scoped_safety_charge = std::move(charge);
  return true;
}
void Store::ReleaseScopedSafetyCharge(
    const std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>&
        charge) {
  if (impl_->scoped_safety_charge == charge)
    impl_->scoped_safety_charge.reset();
}
std::shared_ptr<const capsule_arena::SafetyCertificates> Store::BoundSafety(
    const ArenaLease& lease) const {
  return lease && lease == impl_->arena_generation ? impl_->bound_safety
                                                   : nullptr;
}
void Store::StageSafetyBindings(
    capsule_arena::AtomTable::Builder& graph_atoms) const {
  try {
    impl_->safety.StageGlobalBindings(graph_atoms);
  } catch (const std::bad_alloc&) {
    // The ordinary snapshot remains usable if optional projection stops.
  }
}
ArenaLease Store::AcquireArena() const {
  return impl_->arena_generation;
}
namespace {
constexpr size_t kTypedResidentBudget = 8 * 1024 * 1024;
static_assert(kTypedRootLimit == capsule_worker_delta::kTypedRootLimit);
std::optional<size_t> ResidentTypedBytes(const DirectComponentSet& set,
                                         size_t limit);

void RecordResidentTypedRoot(const DirectComponentLease& lease) {
  RecordStatCounter("capsule.component.resident_roots");
  if (lease.index->atom_owner() != lease.root.page->atoms().get())
    RecordStatCounter("capsule.component.resident_retained_page_roots");
}
}  // namespace

bool Store::PrepareDirectComponents(const std::vector<Symbol>& targets) {
  if (!g_flags.capsule_arena_snapshot || targets.size() < 2 ||
      targets.size() > kTypedRootLimit)
    return false;
  const auto held =
      ResidentTypedBytes(impl_->resident_direct, kTypedResidentBudget);
  if (!held)
    return false;
  DirectComponentSet selected;
  if (!OpenDirectComponent(impl_->path, impl_->identity, impl_->globals, {},
                           kTypedResidentBudget - *held,
                           &impl_->resident_direct, &selected) ||
      targets.size() != selected.size() ||
      !std::all_of(
          targets.begin(), targets.end(),
          [&](Symbol target) { return selected.count(target.str()); }) ||
      !ResidentTypedBytes(selected, kTypedResidentBudget))
    return false;
  impl_->request_direct.swap(selected);
  return true;
}

DirectComponentLease Store::OpenDirectComponent(std::string_view target) const {
  if (!g_flags.capsule_arena_snapshot)
    return {};
  if (!impl_->request_direct.empty()) {
    const auto selected = impl_->request_direct.find(target);
    if (selected == impl_->request_direct.end())
      return {};
    const auto resident = impl_->resident_direct.find(target);
    if (resident != impl_->resident_direct.end() &&
        resident->second.index == selected->second.index)
      RecordResidentTypedRoot(selected->second);
    return selected->second;
  }
  const bool resident = !impl_->resident_direct.empty();
  const auto held =
      ResidentTypedBytes(impl_->resident_direct, kTypedResidentBudget);
  if (!held)
    return {};
  return OpenDirectComponent(impl_->path, impl_->identity, impl_->globals,
                             target,
                             resident ? kTypedResidentBudget - *held : kLimit,
                             &impl_->resident_direct);
}
bool Store::RetainDirectComponent(const DirectComponentLease& lease,
                                  std::string_view target) try {
  if (!lease || !lease.structural_root || !lease.arena ||
      lease.graph_source.empty() || lease.graph_identity.empty() ||
      lease.arena->graph_atoms != lease.root.page->atoms() ||
      capsule_arena::NodeView(capsule_arena::SnapshotHandle{
                                  lease.root.page.get(), lease.root.ordinal})
              .name(0) != target)
    return false;
  if (!impl_->retained_direct.empty()) {
    const auto& first = impl_->retained_direct.begin()->second;
    if (first.graph_source != lease.graph_source ||
        first.graph_identity != lease.graph_identity)
      return false;
  }
  return impl_->retained_direct.emplace(target, lease).second;
} catch (const std::bad_alloc&) {
  return false;
}
void Store::StagePagedGraph(
    std::shared_ptr<const capsule_arena::GraphPages> graph,
    std::string_view launch_environment_id,
    capsule_arena::PagedRootIndex roots,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> root_charge,
    std::string owned_launch,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        launch_charge) {
  if (launch_charge &&
      (owned_launch != launch_environment_id || launch_charge->bytes() < 512 ||
       owned_launch.capacity() > launch_charge->bytes() - 512))
    return;
  impl_->staged_paged_graph = std::move(graph);
  auto old_launch_charge = std::move(impl_->staged_launch_charge);
  if (launch_charge) {
    impl_->staged_launch_environment = std::move(owned_launch);
  } else {
    if (old_launch_charge)
      std::string().swap(impl_->staged_launch_environment);
    impl_->staged_launch_environment.assign(launch_environment_id);
  }
  impl_->staged_launch_charge = std::move(launch_charge);
  auto old_charge = std::move(impl_->staged_paged_root_charge);
  impl_->staged_paged_roots = std::move(roots);
  impl_->staged_paged_root_charge = std::move(root_charge);
}
bool Store::RetainBoundedAggregate(const ArenaLease& lease,
                                   const capsule_arena::GraphHandle& root,
                                   std::string_view launch_environment_id) {
  const auto& state = *impl_;
  const auto accepted = AcceptedBudget();
  if (!BoundedAggregateEnabled() || !lease || lease != state.arena_generation ||
      !root.owner || root.owner != state.paged_graph ||
      root.owner->node_count() <= 3 || !state.paged_graph_owner ||
      !root.owner->CapacityOwnerInBudget(accepted.get()) ||
      !root.owner->atoms() ||
      !root.owner->atoms()->MappedCapacityInBudget(accepted.get()) ||
      lease->graph_atoms != root.owner->atoms() || !lease->paged_root_charge ||
      !lease->paged_root_charge->IsSealedForBudget(accepted.get()) ||
      lease->paged_roots.size() != 1 || launch_environment_id.empty() ||
      lease->LaunchEnvironment(launch_environment_id).empty())
    return false;
  const auto* node = root.Get();
  const auto ordinal = static_cast<uint64_t>(root.ref.page) *
                           capsule_arena::GraphPages::kPageNodes +
                       root.ref.slot;
  if (!node || ordinal > UINT32_MAX ||
      lease->paged_roots.front().first != node->names[0] ||
      lease->paged_roots.front().second != ordinal ||
      state.paged_manifest_source.empty() ||
      state.paged_manifest_identity.empty())
    return false;
  impl_->retained_bounded_aggregate = lease;
  return true;
}
std::optional<capsule_arena::GraphHandle> Store::FindPagedRoot(
    const ArenaLease& lease,
    const capsule_arena::AtomTable* owner,
    capsule_arena::NameId name) const {
  if (!lease || lease != impl_->arena_generation || !impl_->paged_graph ||
      lease->graph_atoms != impl_->paged_graph->atoms() ||
      owner != lease->graph_atoms.get() || !name)
    return {};
  const auto found =
      std::lower_bound(lease->paged_roots.begin(), lease->paged_roots.end(),
                       name.index, [](const auto& entry, uint32_t index) {
                         return entry.first.index < index;
                       });
  if (found == lease->paged_roots.end() || found->first != name)
    return {};
  const auto ref = impl_->paged_graph->RefAt(found->second);
  if (!ref)
    return {};
  return capsule_arena::GraphHandle{impl_->paged_graph, *ref};
}
std::shared_ptr<const capsule_arena::GraphPages> Store::PagedGraph() const {
  return impl_->paged_graph;
}
RecordHandle Store::FindArena(const ArenaLease& lease,
                              const capsule_arena::ResolutionKey& key) {
  if (!lease || lease != impl_->arena_generation)
    return {};
  const auto* found = lease->FindTarget(key);
  if (!found)
    return {};
  auto record = OpenRecord(*found);
  if (!record || !record->references_checked || record->producers.empty() ||
      record->producers[0].names[0] != *found)
    return {};
  RecordStatCounter("capsule.arena.owned_record_hits");
  return {lease, std::move(record)};
}
void Store::StageArenaKey(const capsule_arena::ResolutionKey& key,
                          std::string target) {
  if (impl_->arena_staged.count(key))
    return;
  constexpr size_t kIndexLimit = 8 * 1024 * 1024;
  const size_t charge = target.size() + 8 * 12 + 32;
  if (impl_->arena_staged.size() >= kRootLimit || charge > kIndexLimit ||
      charge > kIndexLimit - impl_->arena_staged_bytes)
    return;
  impl_->arena_staged_bytes += charge;
  impl_->arena_staged.emplace(key, std::move(target));
}
bool Store::ResidentRequest() {
  return static_cast<bool>(resident_store);
}
bool Store::ResidentReadOnly() {
  return ResidentRequest() && !resident_acquisition &&
         resident_store->impl_->resident_direct.empty();
}
bool Store::ReconcileResident() {
  if (!resident_store)
    return false;
  auto& state = *resident_store->impl_;
  try {
    if (state.fact_ledger && !state.fact_ledger->BeginRevision()) {
      state.fact_ledger.reset();
      state.fact_ledger_pid = 0;
    }
  } catch (const std::exception&) {
    // Lost revision authority selects ordinary per-fact validation.
    state.fact_ledger.reset();
    state.fact_ledger_pid = 0;
  }
  return true;
}
void Store::AcquireResident(std::string_view delta_base) {
  resident_acquisition = true;
  resident_delta_base.assign(delta_base);
}
namespace {
bool ResidentTypedNamespace(std::string_view identity) {
  View schema, workspace, binary, options, invocation;
  char cwd[PATH_MAX];
  constexpr std::string_view prefixes[] = {
      "graph-v1 capsule_engine=arena-v1 validation=scan refresh=delta-v1 "
      "admission=forced snapshot=arena-v1",
      "graph-v1 capsule_engine=arena-v1 validation=journal refresh=delta-v1 "
      "admission=forced snapshot=arena-v1",
      "graph-v1 emission_shards=force-v2 capsule_engine=arena-v1 "
      "validation=scan refresh=delta-v1 admission=forced snapshot=arena-v1",
      "graph-v1 emission_shards=force-v2 capsule_engine=arena-v1 "
      "validation=journal refresh=delta-v1 admission=forced snapshot=arena-v1",
  };
  return ConsumeGraphStringView(&identity, &schema) &&
         schema == "terminal-capsules-v1" &&
         ConsumeGraphStringView(&identity, &workspace) &&
         getcwd(cwd, sizeof(cwd)) && workspace == cwd &&
         ConsumeGraphStringView(&identity, &binary) && !binary.empty() &&
         binary == GetFileIdentity(GetExecutablePath()) &&
         ConsumeGraphStringView(&identity, &options) &&
         std::any_of(std::begin(prefixes), std::end(prefixes),
                     [&](std::string_view prefix) {
                       return options == prefix ||
                              (HasPrefix(options, prefix) &&
                               options[prefix.size()] == ' ');
                     }) &&
         ConsumeGraphStringView(&identity, &invocation) &&
         !invocation.empty() && identity.empty();
}

bool ResidentTypedPage(const DirectComponentLease& lease) {
  using namespace capsule_arena;
  if (!lease || !lease.structural_root || !lease.arena ||
      !lease.arena->publication_owner || lease.root.page->node_count() != 3 ||
      lease.root.page->edge_count() != 2 || lease.root.page->boundary_count())
    return false;
  const auto& page = lease.root.page;
  const NodeView root(SnapshotHandle{page.get(), lease.root.ordinal});
  auto next = [&](const NodeView& node, SnapshotHandle* target) {
    size_t edges = 0;
    return node.VisitEdges([&](const NodeEdgeView& edge) {
      if (++edges != 1 || edge.kind || edge.boundary || edge.contract ||
          edge.snapshot_target.owner != page.get() ||
          edge.spelling != NodeView(edge.snapshot_target).name(0))
        return false;
      *target = edge.snapshot_target;
      return true;
    }) && edges == 1;
  };
  SnapshotHandle action, source;
  if ((root.flags() & ~2u) != 9 || !next(root, &action) ||
      !next(NodeView(action), &source) || page->NodeField(source.ordinal, 24))
    return false;
  constexpr uint32_t kHasScope = 1u << 13;
  const uint32_t action_flags = NodeView(action).flags();
  const uint32_t source_flags = NodeView(source).flags();
  if (action_flags == 1) {
    if (source_flags != 0)
      return false;
  } else if (action_flags == (1u | kHasScope)) {
    if (source_flags != 0 && source_flags != kHasScope)
      return false;
    const ScopeId scope{page->NodeField(action.ordinal, 9)};
    if (!scope || !page->atoms()->Contains(scope))
      return false;
    const auto bytes = page->atoms()->Get(scope);
    if (!resolved_graph::BoundedExactScopeBytes(bytes))
      return false;
    if (source_flags == kHasScope) {
      const ScopeId inherited{page->NodeField(source.ordinal, 9)};
      if (!inherited || !page->atoms()->Contains(inherited) ||
          page->atoms()->Get(inherited) != bytes)
        return false;
    }
  } else {
    return false;
  }
  // This is structural seed admission only. The consumer must compare the
  // live exact scope and mutation token before any retained replay.
  return HasPrefix(
             page->atoms()->Get(RuleId{page->NodeField(action.ordinal, 11)}),
             "aggregate-action-v2") &&
         ValidateSnapshotPreparation(page, action.ordinal);
}

std::optional<size_t> ResidentTypedBytes(const DirectComponentSet& set,
                                         size_t limit) {
  CapacityMeter meter{limit};
  std::set<const capsule_arena::ComponentSnapshot*> indexes;
  std::set<const capsule_arena::ArenaSnapshot*> pages;
  std::set<const capsule_arena::AtomTable*> old_atoms;
  std::set<const capsule_arena::TypedAtomNamespace*> typed;
  std::set<const ArenaGeneration*> arenas;
  auto charge = [&](const auto& root) {
    for (auto ns = root; ns && typed.insert(ns.get()).second; ns = ns->base)
      if (!meter.Add(1, ns->own_capacity_bytes))
        return false;
    return true;
  };
  if (!meter.Add(set.size(), sizeof(DirectComponentSet::value_type) + 512))
    return {};
  for (const auto& item : set) {
    const auto& lease = item.second;
    if (!meter.String(item.first) || !meter.String(lease.graph_source) ||
        !meter.String(lease.graph_identity) ||
        !meter.String(lease.component_catalog_identity) ||
        (lease.origin &&
         (!meter.String(lease.origin->generation) ||
          !meter.String(lease.origin->artifact) ||
          !meter.String(lease.origin->manifest_identity) ||
          !meter.String(lease.origin->file_identity) || !meter.Add(1, 512))))
      return {};
    if (!charge(lease.typed_atom_owner) ||
        !charge(lease.arena->typed_atom_owner))
      return {};
    if (arenas.insert(lease.arena.get()).second &&
        lease.arena->scoped_safety_wire &&
        (!meter.String(*lease.arena->scoped_safety_wire) || !meter.Add(1, 384)))
      return {};
    if (indexes.insert(lease.index.get()).second &&
        !meter.Add(1, lease.index_owner_bytes))
      return {};
    if (pages.insert(lease.root.page.get()).second &&
        !meter.Add(1, lease.root.page->bytes_owned()))
      return {};
    if (lease.index->atom_owner() != lease.root.page->atoms().get() &&
        old_atoms.insert(lease.root.page->atoms().get()).second &&
        !meter.Add(1, lease.page_owner_bytes))
      return {};
  }
  return meter.total;
}

// Compare checked typed fields across independent atom namespaces. The shape
// atom embeds old global ordinals, so use the checked local edges and lists
// instead. Mutable observations in the rule bytes remain ordinary advice.
bool SameResidentTypedPage(const DirectComponentLease& previous,
                           const DirectComponentLease& next) {
  const auto& a = *previous.root.page;
  const auto& b = *next.root.page;
  if (previous.root.ordinal != next.root.ordinal ||
      a.node_count() != b.node_count() || a.edge_count() != b.edge_count() ||
      previous.arena->launch_environment_id !=
          next.arena->launch_environment_id ||
      previous.arena->launch_environment_bytes !=
          next.arena->launch_environment_bytes)
    return false;
  auto same_atom = [&](uint32_t first, uint32_t second) {
    if (!first || !second)
      return first == second;
    capsule_arena::AtomKind first_kind, second_kind;
    std::string_view first_value, second_value;
    return a.atoms()->At(first, &first_kind, &first_value) &&
           b.atoms()->At(second, &second_kind, &second_value) &&
           first_kind == second_kind && first_value == second_value;
  };
  for (uint32_t node = 0; node < a.node_count(); ++node) {
    for (unsigned field = 0; field < 25; ++field) {
      if (field == 12)
        continue;
      const auto first = a.NodeField(node, field);
      const auto second = b.NodeField(node, field);
      if ((field >= 6 && field <= 8) || field >= 23) {
        if (first != second)
          return false;
      } else if (!same_atom(first, second)) {
        return false;
      }
    }
  }
  for (uint32_t edge = 0; edge < a.edge_count(); ++edge) {
    if (!same_atom(a.EdgeField(edge, 0), b.EdgeField(edge, 0)) ||
        !same_atom(a.EdgeField(edge, 4), b.EdgeField(edge, 4)))
      return false;
    for (unsigned field = 1; field < 4; ++field)
      if (a.EdgeField(edge, field) != b.EdgeField(edge, field))
        return false;
  }
  return true;
}
}  // namespace

bool Store::PrimeResident(const std::string& path,
                          std::string* ordinary_reason) {
  if (resident_store)
    return false;
  if (ordinary_reason)
    *ordinary_reason = "ordinary-unverified-seed";
  std::string root;
  const std::string source = ReadGenerationAdvicePath(path);
  GraphCacheIo root_io;
  if (!ReadGraphCache(source, &root, nullptr, &root_io, Record::kLimit)) {
    struct stat info;
    if (ordinary_reason && lstat(source.c_str(), &info) != 0 && errno == ENOENT)
      *ordinary_reason = "ordinary-missing-seed";
    return false;
  }
  View bytes(root);
  std::string schema, identity, global;
  if (!Field(&bytes, &schema) ||
      (schema != "terminal-capsule-store-v2" &&
       schema != "terminal-capsule-offset-store-v2") ||
      !Field(&bytes, &identity) || !Field(&bytes, &global))
    return false;
  if (schema == "terminal-capsule-store-v2" && global.empty()) {
    if (!ResidentTypedNamespace(identity))
      return false;
    if (ordinary_reason) {
      View envelope = bytes, names;
      std::string counter, roots;
      size_t next, root_count;
      if (Field(&envelope, &counter) && Number(counter, INT32_MAX, &next) &&
          Field(&envelope, &roots) && Number(roots, kRootLimit, &root_count) &&
          root_count == 0 && ConsumeGraphStringView(&envelope, &names) &&
          names.empty() && envelope.empty() &&
          PinGenerationAdviceOwner(source, root_io.file_identity))
        *ordinary_reason = "ordinary-checked-envelope-no-supported-set";
    }
    DirectComponentSet direct;
    if (!OpenDirectComponent(path, identity, {}, {}, kTypedResidentBudget,
                             nullptr, &direct) ||
        !ResidentTypedBytes(direct, kTypedResidentBudget))
      return false;
    {
      // Preparation checks use a temporary memo. Acquire the graph in the
      // worker's selected advice session before replacing its current flags.
      BuildSession preparation_check;
      if (!std::all_of(direct.begin(), direct.end(), [](const auto& item) {
            return ResidentTypedPage(item.second);
          }))
        return false;
    }
    auto seed = std::shared_ptr<Store>(new Store);
    seed->impl_->path = path;
    seed->impl_->identity = std::move(identity);
    seed->impl_->resident_direct = std::move(direct);
    resident_store = std::move(seed);
    ReleaseGenerationAdviceSelection();
    return true;
  }
  g_flags.capsule_offset_snapshot =
      schema == "terminal-capsule-offset-store-v2";
  // Validate path ownership before reading the global payload. Load performs
  // the full bounded dictionary/index decode and exact namespace comparison.
  Impl checker;
  checker.path = path;
  if (!checker.OwnName(global))
    return false;
  std::string globals;
  if (!ReadGraphCache(
          (fs::path(ReadGenerationAdvicePath(path)).parent_path() / global)
              .string(),
          &globals))
    return false;
  auto seed =
      std::make_shared<Store>(path, identity, globals,
                              std::make_shared<resolved_graph::ContextTable>());
  if (!seed->impl_->valid || seed->impl_->previous.empty())
    return false;
  Current().values = seed->values();
  for (const auto& item : seed->impl_->previous) {
    auto record = seed->OpenRecord(item.first);
    if (!record)
      return false;
    for (const auto& producer : record->producers)
      if (!producer.preparation.empty() &&
          !OpenPreparation(producer.preparation, seed->values()))
        return false;
  }
  std::vector<std::string> targets;
  for (const auto& item : seed->impl_->previous)
    targets.push_back(item.first);
  seed->PrepareFactBatch(targets);
  // No session-local Symbol, Var, DepNode or freshness decision occurs here.
  // The name bindings in this pool are still invalid and bind only in forks.
  resident_preparations = Current().preparation_views;
  resident_names = Current().preparation_names;
  resident_reads = Current().preparation_read_sets;
  resident_store = std::move(seed);
  return true;
}
std::optional<size_t> Store::AdoptTypedResidentDelta(
    std::string_view base,
    std::string_view payload,
    std::string_view manifest_identity,
    const std::shared_ptr<const GenerationAdviceOwner>& publication,
    TypedRetirementReceipt* retirement) try {
  if (retirement)
    *retirement = {};
  capsule_worker_delta::Delta delta;
  if (!publication || !resident_store ||
      resident_store->impl_->resident_direct.empty() ||
      !capsule_worker_delta::Decode(payload, &delta) ||
      delta.typed_target.empty() || delta.base != base)
    return {};
  auto& state = *resident_store->impl_;
  const auto& previous = state.resident_direct;
  const auto& authority = previous.begin()->second;
  if (state.identity != delta.semantics ||
      authority.graph_identity != delta.typed_base)
    return {};
  const auto old_bytes = ResidentTypedBytes(previous, kTypedResidentBudget);
  if (!old_bytes || payload.size() > kTypedResidentBudget - *old_bytes)
    return {};
  const size_t remaining = kTypedResidentBudget - *old_bytes - payload.size();
  BuildSession selection;
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  g_flags.capsule_engine = Flags::CapsuleEngine::kArena;
  g_flags.capsule_arena_snapshot = true;
  g_flags.capsule_refresh = Flags::CapsuleRefresh::kDelta;
  const auto source = ReadGenerationAdvicePath(state.path);
  GraphCacheIo root_io;
  std::string root;
  if (source != delta.published + "/" + std::string(Basename(state.path)) ||
      !ReadGraphCache(source, &root, nullptr, &root_io,
                      std::min(remaining, Record::kLimit)) ||
      root.capacity() > remaining ||
      GetFileIdentity(delta.published + "/manifest") != manifest_identity ||
      !PinGenerationAdviceOwner(source, root_io.file_identity))
    return {};
  DirectComponentSet fresh;
  if (!OpenDirectComponent(state.path, state.identity, {}, {},
                           remaining - root.capacity(), &previous, &fresh) ||
      fresh.size() != delta.typed_roots || !fresh.count(delta.typed_target) ||
      GetFileIdentity(delta.published + "/manifest") != manifest_identity)
    return {};
  const auto& selected = fresh.begin()->second;
  if (selected.graph_source == authority.graph_source &&
      selected.graph_identity == authority.graph_identity &&
      selected.component_catalog_identity ==
          authority.component_catalog_identity)
    return 0;
  if (!ResidentTypedBytes(fresh, remaining - root.capacity()))
    return {};
  size_t dirty = 0, kept = 0;
  for (auto& item : fresh) {
    if (!ResidentTypedPage(item.second))
      return {};
    const auto old = previous.find(item.first);
    if (old == previous.end() ||
        !SameResidentTypedPage(old->second, item.second)) {
      ++dirty;
      continue;
    }
    // The durable origin describes an exact ASN1 file. Equal typed semantics
    // can have different stored ordinal encodings. Keep the freshly opened
    // mapping when its physical layout differs from the old alias.
    if (!item.second.root.page->SamePhysicalLayout(*old->second.root.page))
      continue;
    // Preserve new index authority while retaining the exact charged old page.
    const auto name =
        item.second.index->atoms()->FindExact<capsule_arena::NameId>(
            item.first);
    auto retained = item.second.index->Retain(item.second.index->atom_owner(),
                                              name, old->second.root);
    if (!retained.page)
      continue;
    item.second.root = std::move(retained);
    item.second.arena = old->second.arena;
    item.second.page_owner_bytes = old->second.page_owner_bytes;
    ++kept;
  }
  for (const auto& item : previous)
    dirty += !fresh.count(item.first);
  if (!ResidentTypedBytes(fresh, kTypedResidentBudget))
    return {};
  using Reservation = capsule_arena::ComponentSnapshot::Reservation;
  std::array<std::shared_ptr<Reservation>, kTypedRootLimit> charges;
  std::array<const capsule_arena::ArenaSnapshot*, kTypedRootLimit> retired{};
  size_t retire_count = 0, retire_bytes = 0;
  for (const auto& item : previous) {
    const auto& page = item.second.root.page;
    if (!page)
      return {};
    const bool retained =
        std::any_of(fresh.begin(), fresh.end(), [&](const auto& candidate) {
          return candidate.second.root.page.get() == page.get();
        });
    if (retained || std::find(retired.begin(), retired.begin() + retire_count,
                              page.get()) != retired.begin() + retire_count)
      continue;
    if (retire_count == charges.size())
      return {};
    auto charge = capsule_arena::ComponentSnapshot::Charge(item.second.root);
    if (!charge || charge->bytes() != page->bytes_owned() ||
        page->bytes_owned() > SIZE_MAX - retire_bytes)
      return {};
    retire_bytes += page->bytes_owned();
    retired[retire_count] = page.get();
    charges[retire_count++] = std::move(charge);
  }
  if (!Reservation::TransferAll(charges.data(), retire_count, AcceptedBudget(),
                                OldOwnerBudget()))
    return {};
  state.resident_direct.swap(fresh);
  if (retirement)
    *retirement = {retire_count, retire_bytes};
  try {
    RecordStatCounter("capsule.component.retired_old_pages", retire_count);
    RecordStatCounter("capsule.component.retired_old_bytes", retire_bytes);
    RecordStatCounter("capsule.component.adopted_dirty_pages", dirty);
    RecordStatCounter("capsule.component.adopted_clean_pages", kept);
  } catch (const std::exception&) {
    // Diagnostics cannot undo an already committed resident update.
  }
  return dirty;
} catch (const std::exception&) {
  return {};
}

std::shared_ptr<const Record> Store::OpenRecord(std::string_view target) {
  auto checked = impl_->checked.find(target);
  if (checked != impl_->checked.end())
    return checked->second;
  const auto bytes = Find(target);
  auto record = std::make_shared<Record>();
  if (bytes.empty() || !Record::Decode(bytes, record.get()))
    return {};
  auto reference = [&](std::string_view id) {
    return impl_->values->PreviouslyLoaded(id);
  };
  auto key_references = [&](std::string_view key) {
    while (!key.empty()) {
      std::string_view name, value;
      if (!ConsumeGraphStringView(&key, &name) ||
          !ConsumeGraphStringView(&key, &value))
        return false;
      if ((name == "vpaths" || name == "incoming_scope" ||
           name == "scope_programs" ||
           (name.substr(0, 5) == "rule." && value.substr(0, 7) != "inline:")) &&
          !reference(value))
        return false;
    }
    return true;
  };
  if (!reference(record->incoming_scope) ||
      !reference(record->effective_scope) || !key_references(record->key) ||
      (!record->catalogue.empty() && !reference(record->catalogue)))
    return {};
  for (auto& producer : record->producers) {
    if (!reference(producer.result_identity) || !reference(producer.scope) ||
        producer.scope != record->effective_scope ||
        !key_references(producer.key) ||
        (!producer.selected_rule.empty() &&
         !reference(producer.selected_rule)) ||
        (!producer.preparation.empty() && !reference(producer.preparation)) ||
        (!producer.definitions.empty() && !reference(producer.definitions)) ||
        (!producer.emission.empty() && !reference(producer.emission)))
      return {};
    if (!producer.emission.empty()) {
      auto emission = impl_->emissions.find(producer.emission);
      if (emission == impl_->emissions.end()) {
        auto value = std::make_shared<EmissionRecord>();
        if (!EmissionRecord::Decode(impl_->values->Get(producer.emission),
                                    value.get()))
          return {};
        const auto& environment = value->launch_environment_id;
        if (!environment.empty() &&
            !impl_->launch_environments.count(environment)) {
          StaticLaunchEnvironment checked;
          if (!reference(environment) ||
              impl_->launch_environments.size() == kRootLimit ||
              !DecodeStaticLaunchEnvironment(impl_->values->Get(environment),
                                             &checked))
            return {};
          impl_->launch_environments.insert(environment);
          RecordStatCounter("capsule.emission_environments_compiled");
        }
        emission =
            impl_->emissions.emplace(producer.emission, std::move(value)).first;
        RecordStatCounter("capsule.emission_programs_compiled");
      }
      producer.emission_consumer = emission->second;
    }
    for (auto& operation : producer.operations) {
      if (operation.kind == Operation::Kind::kIntern ||
          operation.kind == Operation::Kind::kScope) {
        if (!reference(operation.value))
          return {};
      } else {
        operation.index = std::stoull(operation.value);
      }
      if (operation.kind == Operation::Kind::kScope) {
        auto scope = std::make_shared<ObservationRecord>();
        if (!ObservationRecord::Decode(impl_->values->Get(operation.value),
                                       scope.get()) ||
            scope->kind != ObservationKind::ResolutionScope ||
            scope->fields.size() != 3 ||
            (scope->fields[0] != "select" && scope->fields[0] != "suffix" &&
             scope->fields[0] != "bind") ||
            (scope->fields[1] != "begin" && scope->fields[1] != "end") ||
            (scope->fields[0] != "suffix" &&
             scope->fields[2] != producer.names[0]))
          return {};
        operation.scope_event = std::move(scope);
      } else if (operation.kind == Operation::Kind::kChild) {
        auto query = std::make_shared<resolved_graph::ChildQuery>();
        View request(operation.request), kind, position, encoded;
        if (!ConsumeGraphStringView(&request, &kind) ||
            !ConsumeGraphStringView(&request, &position) ||
            !ConsumeGraphStringView(&request, &encoded) || !request.empty() ||
            !resolved_graph::ChildQuery::Decode(encoded, query.get()) ||
            !reference(query->context) || !reference(query->interface))
          return {};
        operation.child_query = std::move(query);
      }
    }
    for (const auto& id : producer.facts) {
      auto fact = impl_->facts.find(id);
      if (fact == impl_->facts.end()) {
        auto value = std::make_shared<ObservationRecord>();
        if (!impl_->values->PreviouslyLoaded(id) ||
            !ObservationRecord::Decode(impl_->values->Get(id), value.get()) ||
            (value->kind != ObservationKind::SelectionMembership &&
             value->kind != ObservationKind::Exists &&
             value->kind != ObservationKind::FileKind &&
             value->kind != ObservationKind::Provider &&
             value->kind != ObservationKind::Metadata &&
             value->kind != ObservationKind::Readlink &&
             value->kind != ObservationKind::MappedProvider &&
             value->kind != ObservationKind::SelectionAvailability))
          return {};
        auto compiled =
            FactSlot::Compile(std::move(value), impl_->facts.size());
        if (!compiled)
          return {};
        fact = impl_->facts.emplace(id, std::move(compiled)).first;
        RecordStatCounter("capsule.store.facts_compiled");
      }
      producer.checked_facts.push_back(fact->second);
      if (fact->second->record->kind ==
          ObservationKind::SelectionAvailability) {
        if (!record->event_order_complete || record->catalogue.empty())
          return {};
        record->selection_availability = true;
      }
      if (fact->second->record->kind == ObservationKind::MappedProvider) {
        const auto provider = MappedProvider::Read(*fact->second->record);
        if (record->mapped_provider || !provider ||
            provider->owner != producer.names[0] ||
            &producer != &record->producers.front() ||
            !record->event_order_complete || !record->mixed_facts_complete ||
            record->catalogue.empty())
          return {};
        record->mapped_provider = true;
      }
    }
  }
  record->checked_owner = impl_->values;
  record->references_checked = true;
  for (auto& boundary : record->boundaries) {
    if (!reference(boundary.context) || !reference(boundary.interface) ||
        !reference(boundary.final_interface))
      return {};
    boundary.final_bytes = impl_->values->Get(boundary.final_interface);
    std::string key;
    for (const auto field : BoundaryKey(record->effective_scope, boundary))
      AppendGraphString(field, &key);
    auto family = impl_->boundary_families.find(key);
    if (family == impl_->boundary_families.end())
      family =
          impl_->boundary_families
              .emplace(std::move(key),
                       std::make_shared<const BoundaryFamily>(
                           BoundaryFamily{impl_->boundary_families.size()}))
              .first;
    boundary.family = family->second;
  }
  impl_->checked.emplace(std::string(target), record);
  if (record->event_order_complete)
    RecordStatCounter("capsule.query.opened_ordered_event_packets");
  return record;
}
namespace {
using capsule_arena::DependencyId;
using capsule_arena::Domain;
using capsule_arena::InputKind;
using capsule_arena::InputProjection;
using capsule_arena::QueryLedger;
constexpr std::string_view kPrivateSelectionRule = "private-selection-rule-v1";
constexpr std::string_view kPrivateSelectionScope =
    "private-selection-scope-v1";
constexpr std::string_view kMappedProviderScope = "mapped-provider-scope-v1";
constexpr std::string_view kMappedProviderCatalogue =
    "mapped-provider-catalogue-v1";

std::array<InputProjection, 2> MappedAuthority(const MappedProvider& provider) {
  std::array<InputProjection, 2> result{{
      {InputKind::kBinding,
       Domain::kScope,
       {},
       std::string(provider.scope),
       {}},
      {InputKind::kRule,
       Domain::kCatalogue,
       {},
       std::string(provider.catalogue),
       {}},
  }};
  AppendGraphString(kMappedProviderScope, &result[0].key);
  AppendGraphString(provider.owner, &result[0].key);
  AppendGraphString(kMappedProviderCatalogue, &result[1].key);
  AppendGraphString(provider.owner, &result[1].key);
  return result;
}

std::optional<std::array<InputProjection, 2>> PrivateSelectionProjections(
    const Producer& producer,
    const resolved_graph::ContextTable& values) {
  if (!values.Contains(producer.selected_rule) ||
      !values.Contains(producer.scope))
    return {};
  std::array<InputProjection, 2> result{{
      {InputKind::kRule,
       Domain::kCatalogue,
       {},
       std::string(values.Get(producer.selected_rule)),
       {}},
      {InputKind::kBinding,
       Domain::kScope,
       {},
       std::string(values.Get(producer.scope)),
       {}},
  }};
  AppendGraphString(kPrivateSelectionRule, &result[0].key);
  AppendGraphString(producer.selected_rule, &result[0].key);
  AppendGraphString(kPrivateSelectionScope, &result[1].key);
  AppendGraphString(producer.names[0], &result[1].key);
  return result;
}

std::string MixedFactKey(std::string_view root, std::string_view producer) {
  std::string key("mixed-capsule-query-v1");
  AppendGraphString(root, &key);
  AppendGraphString(producer, &key);
  return key;
}
std::string ProducerQueryValue(View kind, View observable) {
  if (observable.empty() || observable.size() > ObservationBlock::kByteLimit)
    return {};
  std::string value;
  AppendGraphString(kind, &value);
  AppendGraphString(observable, &value);
  return value;
}
struct CurrentProducerTrace {
  std::shared_ptr<const ObservationBlock> owner;
  std::vector<std::shared_ptr<const FactSlot>> facts;
  std::vector<std::variant<const ObservationRecord*, Operation>> operations;
  std::vector<Producer::FactRead> reads;
  std::string order;
};
using SelectionProbeUpdates =
    std::map<std::pair<size_t, size_t>, std::shared_ptr<const FactSlot>>;
std::optional<CurrentProducerTrace> ProjectCurrentProducer(
    const Producer& producer,
    const resolved_graph::ContextTable& values,
    std::shared_ptr<const ObservationBlock> ordered,
    QueryLedger::Reads& reads,
    const Operation* input,
    DependencyId child,
    std::string_view child_value) {
  if (!ordered || ordered->records > ObservationBlock::kRecordLimit ||
      ordered->bytes > ObservationBlock::kByteLimit)
    return {};
  CurrentProducerTrace trace;
  trace.owner = std::move(ordered);
  std::vector<std::variant<InputProjection, DependencyId>> projections;
  if (input) {
    auto authority = PrivateSelectionProjections(producer, values);
    if (!authority)
      return {};
    for (auto& projection : *authority)
      projections.emplace_back(std::move(projection));
  }
  std::vector<std::string_view> scopes;
  for (const auto& operation : producer.operations) {
    if (operation.kind == Operation::Kind::kScope)
      scopes.push_back(values.Get(operation.value));
    else if (&operation != input && operation.kind != Operation::Kind::kIntern)
      return {};
  }
  size_t scope = 0;
  size_t bytes = 0;
  bool saw_child = false;
  const bool valid = trace.owner->Visit([&](const ObservationRecord& fact) {
    if (trace.order.size() == ObservationBlock::kRecordLimit)
      return false;
    if (fact.kind == ObservationKind::Intern) {
      if (fact.fields.size() != 1 || !FindSymbol(fact.fields[0]).IsValid())
        return false;
      trace.operations.push_back(&fact);
      trace.order += 'o';
      return true;
    }
    if (fact.kind == ObservationKind::ResolutionScope) {
      if (scope == scopes.size() || scopes[scope++] != fact.Encode())
        return false;
      trace.operations.push_back(&fact);
      trace.order += 'o';
      return true;
    }
    if (fact.kind == ObservationKind::ResolutionChild) {
      if (!input || saw_child ||
          input->child_query->Event(0, 0).fields != fact.fields)
        return false;
      saw_child = true;
      trace.operations.push_back(*input);
      trace.reads.push_back({input->index, true});
      trace.order += 'o';
      projections.emplace_back(child);
      return true;
    }
    auto projection = QueryLedger::ProjectObservation(fact);
    auto slot = FactSlot::Compile(
        std::shared_ptr<const ObservationRecord>(trace.owner, &fact), SIZE_MAX);
    if (!projection || !slot)
      return false;
    bytes += projection->key.size() + projection->value.size() +
             (projection->path ? projection->path->size() : 0);
    if (bytes > ObservationBlock::kByteLimit)
      return false;
    trace.order += 'f';
    trace.reads.push_back({trace.facts.size(), false});
    trace.facts.push_back(std::move(slot));
    projections.emplace_back(std::move(*projection));
    return true;
  });
  if (!valid || scope != scopes.size() || saw_child != static_cast<bool>(input))
    return {};
  for (const auto& projection : projections) {
    if (const auto* fact = std::get_if<InputProjection>(&projection)) {
      if (!reads.Project(*fact))
        return {};
    } else if (const auto current =
                   reads.Read(std::get<DependencyId>(projection));
               !current || *current != child_value) {
      return {};
    }
  }
  return trace;
}
bool ReplaceProducerFacts(Record* record,
                          const std::map<size_t, CurrentProducerTrace>& traces,
                          const SelectionProbeUpdates& probes,
                          resolved_graph::ContextTable* values) {
  for (const auto& [index, trace] : traces) {
    auto& producer = record->producers[index];
    producer.event_order = trace.order;
    producer.facts.clear();
    producer.checked_facts.clear();
    producer.fact_reads = trace.reads;
    producer.operations.clear();
    for (const auto& event : trace.operations) {
      if (const auto* child = std::get_if<Operation>(&event)) {
        producer.operations.push_back(*child);
        continue;
      }
      const auto* operation = std::get<const ObservationRecord*>(event);
      if (operation->kind == ObservationKind::Intern) {
        auto id = values->Bind(operation->fields[0]);
        if (id.empty())
          return false;
        producer.operations.push_back(
            {Operation::Kind::kIntern, std::move(id), {}});
      } else {
        auto id = values->Bind(operation->Encode());
        if (id.empty())
          return false;
        producer.operations.push_back(
            {Operation::Kind::kScope, std::move(id), {}});
        producer.operations.back().scope_event =
            std::shared_ptr<const ObservationRecord>(trace.owner, operation);
      }
    }
    for (const auto& fact : trace.facts) {
      auto id = values->Bind(fact->record->Encode());
      if (id.empty())
        return false;
      producer.facts.push_back(std::move(id));
      producer.checked_facts.push_back(fact);
    }
  }
  for (const auto& [location, fact] : probes) {
    auto& producer = record->producers[location.first];
    const auto id = values->Bind(fact->record->Encode());
    if (id.empty())
      return false;
    producer.facts[location.second] = id;
    producer.checked_facts[location.second] = fact;
  }
  record->ordered_facts.clear();
  std::vector<bool> seen(record->producers.size());
  const auto flatten = [&](const auto& self, size_t index) -> bool {
    if (seen[index])
      return true;
    seen[index] = true;
    const auto& producer = record->producers[index];
    for (const auto& read : producer.fact_reads)
      if (read.child) {
        if (!self(self, read.index))
          return false;
      } else {
        if (record->ordered_facts.size() == ObservationBlock::kRecordLimit)
          return false;
        record->ordered_facts.push_back(producer.facts[read.index]);
      }
    return true;
  };
  return flatten(flatten, 0);
}

// Builds a transient view over one checked packet. The ledger stores only
// owned values, and each producer refers to the stable intermediate result of
// its actual private child at that position in the trace.
class MixedFactCapture {
 public:
  struct SelectionProbe {
    uint32_t query;
    size_t producer;
    size_t fact;
  };

  bool Build(const Record& record,
             std::string_view root,
             const std::shared_ptr<const void>& owner,
             uint64_t generation,
             QueryLedger* ledger,
             const resolved_graph::ContextTable* draft) {
    if (!record.mixed_facts_complete || record.producers.empty())
      return false;
    queries.resize(record.producers.size());
    results_.resize(record.producers.size());
    const auto* values = draft ? draft : record.checked_owner.get();
    if (record.event_order_complete && !values)
      return false;
    size_t read_count = 0;
    size_t bytes = 0;
    size_t result_bytes = 0;
    for (size_t index = record.producers.size(); index-- > 0;) {
      const auto& producer = record.producers[index];
      auto& result = results_[index];
      result = record.event_order_complete
                   ? ProducerQueryValue(producer.output_kind,
                                        values->Get(producer.result_identity))
                   : producer.result_identity;
      if (result.empty() ||
          result.size() > ObservationBlock::kByteLimit - result_bytes)
        return false;
      result_bytes += result.size();
      if (producer.fact_reads.size() >
          ObservationBlock::kRecordLimit - read_count)
        return false;
      read_count += producer.fact_reads.size();
      std::vector<QueryLedger::OrderedRead> reads;
      reads.reserve(producer.fact_reads.size());
      if (Store::PrivateSelectedInput(record, index)) {
        auto authority = PrivateSelectionProjections(producer, *values);
        if (!authority || read_count > ObservationBlock::kRecordLimit - 2)
          return false;
        read_count += 2;
        for (auto& projection : *authority) {
          bytes += projection.key.size() + projection.value.size();
          if (bytes > ObservationBlock::kByteLimit)
            return false;
          inputs_.push_back(std::move(projection));
          reads.emplace_back(std::cref(inputs_.back()));
        }
      }
      for (const auto& occurrence : producer.fact_reads) {
        if (occurrence.child) {
          if (occurrence.index <= index || occurrence.index >= queries.size() ||
              !queries[occurrence.index].index)
            return false;
          reads.emplace_back(QueryLedger::ChildRead{
              queries[occurrence.index], results_[occurrence.index]});
          continue;
        }
        ObservationRecord decoded;
        const ObservationRecord* fact;
        if (draft) {
          if (occurrence.index >= producer.facts.size() ||
              !ObservationRecord::Decode(
                  draft->Get(producer.facts[occurrence.index]), &decoded))
            return false;
          fact = &decoded;
        } else {
          if (occurrence.index >= producer.checked_facts.size())
            return false;
          fact = producer.checked_facts[occurrence.index]->record.get();
        }
        if (fact->kind == ObservationKind::SelectionAvailability ||
            fact->kind == ObservationKind::MappedProvider) {
          if (!record.event_order_complete || record.catalogue.empty() ||
              !AddSelectionProbe(*fact, root, producer.names[0], index,
                                 occurrence.index, owner, generation, ledger,
                                 draft != nullptr, &read_count, &bytes, &reads))
            return false;
          selection_availability_ |=
              fact->kind == ObservationKind::SelectionAvailability;
          if (fact->kind == ObservationKind::MappedProvider)
            ++mapped_providers_;
          continue;
        }
        auto input = QueryLedger::ProjectObservation(*fact);
        if (!input)
          return false;
        bytes += input->key.size() + input->value.size() +
                 (input->path ? input->path->size() : 0);
        if (bytes > ObservationBlock::kByteLimit)
          return false;
        inputs_.push_back(std::move(*input));
        reads.emplace_back(std::cref(inputs_.back()));
      }
      const auto key = MixedFactKey(root, producer.names[0]);
      auto& query = queries[index];
      if (draft) {
        query = ledger->Query(key);
        captures.push_back({query, result, std::move(reads)});
      } else {
        query = ledger->SeedQuery(owner, generation, key, result, reads, true);
      }
      if (!query.index)
        return false;
    }
    root_query = queries.front();
    return true;
  }

  // A newly decoded draft has no reference-derived Record flags. Use the
  // compound facts that were checked while building this exact capture.
  std::optional<QueryLedger::ScopedDomainKind> ScopedDomain(
      const Record& record) const {
    if (g_flags.capsule_validation != Flags::CapsuleValidation::kScan ||
        !record.event_order_complete || !record.boundaries.empty() ||
        record.catalogue.empty())
      return {};
    if (!mapped_providers_ && selection_availability_)
      return QueryLedger::ScopedDomainKind::kDirectory;
    if (mapped_providers_ == 1 && !selection_availability_ &&
        record.producers.size() == 2 && !record.producers.front().leaf &&
        record.producers.back().leaf)
      return QueryLedger::ScopedDomainKind::kMappedProvider;
    return {};
  }

  DependencyId root_query;
  std::vector<DependencyId> queries;
  std::vector<QueryLedger::QueryCapture> captures;
  std::vector<SelectionProbe> selection_probes;

 private:
  bool AddSelectionProbe(const ObservationRecord& fact,
                         std::string_view root,
                         std::string_view producer,
                         size_t index,
                         size_t position,
                         const std::shared_ptr<const void>& owner,
                         uint64_t generation,
                         QueryLedger* ledger,
                         bool draft,
                         size_t* read_count,
                         size_t* bytes,
                         std::vector<QueryLedger::OrderedRead>* parent) {
    std::vector<QueryLedger::OrderedRead> reads;
    auto add = [&](InputProjection input) {
      *bytes += input.key.size() + input.value.size() +
                (input.path ? input.path->size() : 0);
      if (*bytes > ObservationBlock::kByteLimit)
        return false;
      inputs_.push_back(std::move(input));
      reads.emplace_back(std::cref(inputs_.back()));
      return true;
    };
    const auto observe = [&](const ObservationRecord& read) {
      if (++*read_count > ObservationBlock::kRecordLimit)
        return false;
      if (read.kind == ObservationKind::Intern)
        return true;
      auto input = QueryLedger::ProjectObservation(read);
      return input && add(std::move(*input));
    };
    const bool mapped = fact.kind == ObservationKind::MappedProvider;
    std::string key(mapped ? "mapped-provider-v1" : "implicit-availability-v1");
    AppendGraphString(root, &key);
    AppendGraphString(producer, &key);
    std::string_view answer;
    if (mapped) {
      const auto provider = MappedProvider::Read(fact);
      if (!provider || index != 0 || provider->owner != producer)
        return false;
      for (auto& projection : MappedAuthority(*provider))
        if (!add(std::move(projection)))
          return false;
      if (!MappedProvider::Visit(fact, observe))
        return false;
      for (auto field :
           {provider->lexical, provider->context, provider->catalogue})
        AppendGraphString(field, &key);
      answer = provider->resolved;
    } else {
      if (!VisitSelectionAvailability(fact, observe) || reads.empty())
        return false;
      AppendGraphString(fact.fields[0], &key);
      AppendGraphString(fact.fields[1], &key);
      answer = fact.fields[2];
    }
    AppendGraphString(std::to_string(position), &key);
    selection_probe_results_.emplace_back(answer);
    const std::string_view result = selection_probe_results_.back();
    const auto query =
        draft ? ledger->Query(key)
              : ledger->SeedQuery(owner, generation, key, result, reads, true);
    if (!query.index)
      return false;
    if (draft)
      captures.push_back({query, result, std::move(reads)});
    parent->emplace_back(QueryLedger::ChildRead{query, result});
    selection_probes.push_back({query.index, index, position});
    return true;
  }

  std::deque<InputProjection> inputs_;
  std::deque<std::string> selection_probe_results_;
  std::vector<std::string> results_;
  bool selection_availability_ = false;
  size_t mapped_providers_ = 0;
};
}  // namespace

const Operation* Store::PrivateSelectedInput(const Record& record,
                                             size_t index) {
  if (!index || index >= record.producers.size() ||
      !record.mixed_facts_complete || !record.event_order_complete ||
      record.catalogue.empty() || !record.boundaries.empty() ||
      record.producers.front().implicit)
    return nullptr;
  const auto& producer = record.producers[index];
  if (producer.flags.size() != 14 || producer.flags[0] != '1' ||
      !producer.implicit || producer.leaf || producer.selected_rule.empty() ||
      producer.scope != record.effective_scope || producer.flags[13] != '0' ||
      producer.names[0] != producer.names[1] || !producer.names[2].empty() ||
      producer.names[3].empty() || !producer.implicit_inputs.empty() ||
      producer.inputs[0].size() != 1 || !producer.inputs[1].empty() ||
      !producer.inputs[2].empty())
    return nullptr;
  const auto& root = record.producers.front();
  if (std::none_of(root.operations.begin(), root.operations.end(),
                   [index](const Operation& op) {
                     return op.kind == Operation::Kind::kChild &&
                            op.index == index;
                   }))
    return nullptr;
  const Operation* input = nullptr;
  for (const auto& op : producer.operations) {
    if (op.kind != Operation::Kind::kChild)
      continue;
    if (input || !op.child_query || op.index <= index ||
        op.index >= record.producers.size())
      return nullptr;
    const auto& query = *op.child_query;
    const auto& leaf = record.producers[op.index];
    const auto& name = producer.inputs[0].front();
    std::string empty_used;
    resolved_graph::Strings({}, &empty_used);
    if (!leaf.leaf || leaf.implicit || leaf.flags.empty() ||
        leaf.flags[0] != '0' || leaf.names[0] != name ||
        leaf.names[1] != name || !leaf.names[2].empty() || query.raw != name ||
        query.query != name || query.edge != name || query.producer != name ||
        query.parent != producer.names[0] || query.context != producer.scope ||
        query.used != empty_used)
      return nullptr;
    input = &op;
  }
  return input;
}

void Store::PrepareFactBatch(const std::vector<std::string>& targets) {
  auto& state = *impl_;
  if (!state.fact_program) {
    auto program = std::make_shared<Impl::FactProgram>();
    if (g_flags.ArenaCapsules()) {
      auto charge = LedgerBudget()->ReserveExact(4096);
      if (charge) {
        state.fact_ledger = std::make_shared<capsule_arena::QueryLedger>(
            capsule_admission::kLedgerLimit, std::move(charge));
        if (!state.fact_ledger->BindGeneration(program,
                                               Impl::FactProgram::kGeneration))
          state.fact_ledger.reset();
      }
      state.fact_ledger_pid = getpid();
    }
    capsule_arena::Sequence<Family::Edge>::Builder edges;
    std::map<const FactSlot*, uint32_t> ids;
    for (const auto& target : targets) {
      auto record = OpenRecord(target);
      if (!record || program->roots.count(record.get()))
        continue;
      const uint32_t root = program->roots.size();
      program->roots.emplace(record.get(), root);
      program->names.emplace(target, root);
      Family::Root view;
      view.record = record;
      std::set<uint32_t> boundary_ids;
      for (const auto& boundary : record->boundaries) {
        const uint32_t id = boundary.family->id;
        view.boundaries.push_back(id);
        boundary_ids.insert(id);
        if (program->family->roots_by_boundary.size() <= id)
          program->family->roots_by_boundary.resize(id + 1);
        if (program->family->boundary_contracts.size() <= id)
          program->family->boundary_contracts.resize(id + 1);
        program->family->boundary_contracts[id] = &boundary;
      }
      view.unique_boundaries.assign(boundary_ids.begin(), boundary_ids.end());
      for (uint32_t id : boundary_ids)
        program->family->roots_by_boundary[id].push_back(root);
      for (const auto& producer : record->producers) {
        Family::Span span{edges.size(), 0};
        for (const auto& operation : producer.operations)
          if (operation.kind == Operation::Kind::kChild ||
              operation.kind == Operation::Kind::kBoundary)
            program->family_complete &=
                edges.Append({operation.kind == Operation::Kind::kChild,
                              static_cast<uint32_t>(operation.index)});
        span.end = edges.size();
        view.producers.push_back(span);
      }
      program->family->roots.push_back(std::move(view));
      std::set<uint32_t> membership;
      std::vector<capsule_arena::InputProjection> trace;
      size_t trace_bytes = 0;
      bool complete_trace = state.fact_ledger &&
                            record->ordered_facts_complete &&
                            !record->mixed_facts_complete;
      std::map<std::string, const FactSlot*, std::less<>> trace_facts;
      for (const auto& producer : record->producers) {
        if (producer.checked_facts.size() != producer.facts.size())
          complete_trace = false;
        for (size_t i = 0; i < producer.checked_facts.size(); ++i) {
          const auto& fact = producer.checked_facts[i];
          auto inserted = ids.emplace(fact.get(), ids.size());
          const uint32_t id = inserted.first->second;
          if (inserted.second) {
            program->facts.push_back(fact);
            program->roots_by_fact.emplace_back();
          }
          membership.insert(id);
          if (complete_trace && i < producer.facts.size())
            trace_facts.emplace(producer.facts[i], fact.get());
        }
      }
      for (const auto& id : record->ordered_facts) {
        if (!complete_trace)
          break;
        const auto fact = trace_facts.find(id);
        if (fact == trace_facts.end() ||
            trace.size() == ObservationBlock::kRecordLimit) {
          complete_trace = false;
          break;
        }
        auto read = capsule_arena::QueryLedger::ProjectObservation(
            *fact->second->record);
        if (!read) {
          complete_trace = false;
          break;
        }
        trace_bytes += read->key.size() + read->value.size() +
                       (read->path ? read->path->size() : 0);
        if (trace_bytes > ObservationBlock::kByteLimit) {
          complete_trace = false;
          break;
        }
        trace.push_back(std::move(*read));
      }
      const uint64_t component = static_cast<uint64_t>(root) + 1;
      MixedFactCapture mixed_trace;
      const bool mixed =
          state.fact_ledger && record->mixed_facts_complete &&
          mixed_trace.Build(*record, target, program,
                            Impl::FactProgram::kGeneration,
                            state.fact_ledger.get(), nullptr) &&
          state.fact_ledger->AttachComponent(component, mixed_trace.root_query);
      const auto domain =
          mixed ? mixed_trace.ScopedDomain(*record) : std::nullopt;
      if (domain)
        state.fact_ledger->TrackScopedDomain(component, *domain);
      const bool seeded =
          mixed ||
          (complete_trace && !trace.empty() &&
           state.fact_ledger->SeedComponent(
               component, program, Impl::FactProgram::kGeneration, target,
               record->producers[0].result_identity, trace, complete_trace));
      program->ledger_roots.push_back(seeded);
      program->mixed_roots.push_back(mixed);
      auto& requests = program->producer_requests.emplace_back();
      if (mixed && record->event_order_complete) {
        std::vector<const resolved_graph::ChildQuery*> incoming(
            record->producers.size());
        std::vector<bool> seen(incoming.size());
        for (const auto& producer : record->producers)
          for (const auto& operation : producer.operations)
            if (operation.kind == Operation::Kind::kChild) {
              const size_t index = operation.index;
              incoming[index] =
                  seen[index] ? nullptr : operation.child_query.get();
              seen[index] = true;
            }
        std::vector<bool> selection_probe_producers(record->producers.size());
        for (const auto& read : mixed_trace.selection_probes) {
          requests.push_back(
              {read.query, read.producer, nullptr, {}, read.fact});
          selection_probe_producers[read.producer] = true;
        }
        for (size_t i = 1; i < incoming.size(); ++i) {
          // A changed feasibility result needs the actual producer selection.
          // Leave that to ordinary resolution until it can consume the edited
          // result and its Intern program directly.
          if (!incoming[i] || selection_probe_producers[i])
            continue;
          const auto* input = PrivateSelectedInput(*record, i);
          if (record->producers[i].leaf || input)
            requests.push_back(
                {mixed_trace.queries[i].index, i, incoming[i],
                 input ? mixed_trace.queries[input->index] : DependencyId{}});
        }
        std::sort(requests.begin(), requests.end(),
                  [](const auto& left, const auto& right) {
                    return left.query < right.query;
                  });
      }
      if (mixed)
        RecordStatCounter("capsule.query.mixed_components");
      if (seeded)
        RecordStatCounter("capsule.query.store_seeded_components");
      for (uint32_t id : membership)
        program->roots_by_fact[id].push_back(root);
    }
    if (program->family_complete)
      program->family->edges = std::move(edges).Freeze();
    else
      RecordStatCounter("capsule.family_page_budget_refusals");
    state.fact_program = std::move(program);
    RecordStatCounter("capsule.batch_roots_compiled",
                      state.fact_program->roots.size());
  }
  const auto& program = *state.fact_program;
  state.demanded_roots.assign(program.roots.size(), false);
  state.refused_fact_roots.resize(program.roots.size());
  state.pure_refusals.resize(program.roots.size());
  for (const auto& target : targets) {
    const auto found = program.names.find(target);
    if (found != program.names.end())
      state.demanded_roots[found->second] = true;
  }
  state.required_facts.clear();
  for (uint32_t id = 0; id < program.facts.size(); ++id)
    for (uint32_t root : program.roots_by_fact[id])
      if (state.demanded_roots[root]) {
        state.required_facts.push_back(id);
        break;
      }
  state.fact_region = 0;
  state.ledger_region = 0;
  if (!state.family_request) {
    state.family_request = std::make_shared<FamilyRequest>();
    state.family_request->owner = program.family;
    state.family_request->nodes.resize(
        program.family->roots_by_boundary.size());
    state.family_request->leaf.resize(program.family->roots_by_boundary.size());
    state.family_request->ninja_leaf_done.resize(
        program.family->roots_by_boundary.size());
    state.family_request->remaining.resize(program.family->roots.size());
  }
}

bool Store::NeedsLiveResolution(std::string_view target) const {
  const auto& state = *impl_;
  if (!state.fact_program || state.fact_ledger)
    return false;
  const auto found = state.checked.find(target);
  if (found == state.checked.end() || !found->second->mixed_facts_complete)
    return false;
  const auto root = state.fact_program->roots.find(found->second.get());
  return root != state.fact_program->roots.end() &&
         root->second < state.demanded_roots.size() &&
         state.demanded_roots[root->second];
}

bool Store::BindFamily(const Record& record, Adopted* adopted) {
  auto& state = *impl_;
  if (!state.fact_program || !state.fact_program->family_complete ||
      !state.family_request)
    return false;
  const auto found = state.fact_program->roots.find(&record);
  if (found == state.fact_program->roots.end())
    return false;
  adopted->family = state.family_request;
  adopted->family_root = found->second;
  adopted->boundaries.Share(adopted->family, adopted->family_root);
  return true;
}
std::optional<bool> Store::FactsCurrent(
    const Record& record,
    uint64_t region,
    const std::function<bool(const FactSlot&)>& validate,
    const CurrentProducer& recompute,
    std::shared_ptr<const Record>* replacement,
    const CurrentSelectedProjection& projection,
    const CurrentAvailability& availability,
    const CurrentMappedProvider& provider) {
  if (replacement)
    replacement->reset();
  auto& state = *impl_;
  if (!state.fact_program)
    return {};
  const auto& program = *state.fact_program;
  const auto root = program.roots.find(&record);
  if (root == program.roots.end() || !state.demanded_roots[root->second])
    return {};
  if (state.replaced_fact_roots.count(root->second) ||
      state.refused_fact_roots[root->second])
    return false;
  if (recompute && !replacement)
    return false;
  const uint64_t epoch = FilesystemObservationEpoch();
  const auto* evaluator = Current().evaluator;
  const uint64_t recipe = evaluator ? evaluator->recipe_snapshot_epoch() : 0;
  const auto refusal = state.pure_refusals[root->second];
  if (refusal.region && refusal.region == region && refusal.effect == epoch &&
      refusal.recipe == recipe && !FilesystemEffectsActive()) {
    RecordStatCounter("capsule.query.repeated_pure_refusals");
    return false;
  }
  if (g_flags.ArenaCapsules() && record.mixed_facts_complete &&
      (!state.fact_ledger || !program.mixed_roots[root->second] ||
       ObservationLog::Active())) {
    RecordStatCounter("capsule.query.mixed_ordinary_fallback");
    return false;
  }
  if (state.fact_ledger && program.ledger_roots[root->second] &&
      !ObservationLog::Active()) {
    const bool journal =
        g_flags.capsule_validation == Flags::CapsuleValidation::kJournal;
    const auto& requests = program.producer_requests[root->second];
    if (record.selection_availability &&
        (journal || !availability || !replacement || !evaluator ||
         recipe != Current().recipe_epoch || FilesystemEffectsActive()))
      return false;
    if (record.mapped_provider &&
        (journal || !provider || !replacement || !projection || !evaluator ||
         recipe != Current().recipe_epoch || FilesystemEffectsActive()))
      return false;
    // Scan-mode regions already track local effects and namespace. Strict
    // journal has no continuous coverage and scans every demanded trace.
    if (journal || state.ledger_region != region) {
      if (!state.fact_ledger->BeginRevision())
        return false;
      state.ledger_region = region;
    }
    if (journal && !state.fact_monitor)
      state.fact_monitor =
          std::make_unique<ObservationReadMonitor>(Current().evaluator);
    if (journal)
      state.fact_monitor->CheckEvaluator(Current().evaluator);
    const auto membership =
        [&](const ObservationRecord& query) -> std::optional<bool> {
      auto candidate = std::make_shared<ObservationRecord>(query);
      FactSlot fact{candidate, 0};
      candidate->fields.back() = "1";
      if (validate(fact))
        return true;
      candidate->fields.back() = "0";
      if (validate(fact))
        return false;
      return {};
    };
    const auto current = [&](const capsule_arena::InputCell& input) {
      if (input.kind == InputKind::kRule || input.kind == InputKind::kBinding) {
        View key(input.canonical_key), schema, reference;
        if (ConsumeGraphStringView(&key, &schema) &&
            ((input.kind == InputKind::kRule &&
              (schema == kPrivateSelectionRule ||
               schema == kMappedProviderCatalogue)) ||
             (input.kind == InputKind::kBinding &&
              (schema == kPrivateSelectionScope ||
               schema == kMappedProviderScope)))) {
          if (!projection || !ConsumeGraphStringView(&key, &reference) ||
              reference.empty() || !key.empty())
            return std::optional<std::string>{};
          if (schema == kMappedProviderScope)
            return projection(SelectedProjection::kMappedScope, reference);
          if (schema == kMappedProviderCatalogue)
            return projection(SelectedProjection::kVpathCatalogue, reference);
          return projection(input.kind == InputKind::kRule
                                ? SelectedProjection::kRule
                                : SelectedProjection::kScope,
                            reference);
        }
      }
      RecordStatCounter("capsule.unique_fact_validations");
      return capsule_arena::QueryLedger::RefreshRuntimeObservation(
          input, Current().evaluator, membership, state.fact_monitor.get());
    };
    const bool mixed =
        program.mixed_roots[root->second] && record.event_order_complete;
    const auto& top = record.producers.front();
    const std::string expected =
        mixed
            ? ProducerQueryValue(top.output_kind,
                                 record.checked_owner->Get(top.result_identity))
            : top.result_identity;
    const auto previous = state.current_traces.find(&record);
    if (previous != state.current_traces.end() &&
        (!replacement || previous->second.epoch != epoch ||
         FilesystemEffectsActive())) {
      state.refused_fact_roots[root->second] = true;
      state.ForgetCurrentTrace(&record);
      return false;
    }
    const Record& latest = previous == state.current_traces.end()
                               ? record
                               : *previous->second.record;
    std::function<bool()> complete_provider;
    if (record.mapped_provider) {
      complete_provider = [&] {
        const auto& facts = latest.producers.front().checked_facts;
        const auto found =
            std::find_if(facts.begin(), facts.end(), [](const auto& fact) {
              return fact->record->kind == ObservationKind::MappedProvider;
            });
        if (found == facts.end())
          return false;
        const auto& retained = *(*found)->record;
        const auto mapped = MappedProvider::Read(retained);
        const auto fresh = mapped ? provider(*mapped) : std::nullopt;
        // Individual leaf checks cannot prove the tape included every
        // ordered probe. A fresh complete evaluator walk must agree on the
        // owner, scope, catalogue, winning spelling and entire typed tape.
        return fresh && fresh->kind == retained.kind &&
               fresh->fields == retained.fields;
      };
    }
    constexpr size_t kPendingLimit = Record::kLimit * 2;
    size_t updated_bytes = 0;
    std::map<size_t, CurrentProducerTrace> updated;
    SelectionProbeUpdates probe_updates;
    size_t mapped_updates = 0;
    DependencyId unequal_availability;
    uint32_t previous_availability = 0;
    QueryLedger::Recompute resolve;
    if (mixed && recompute && !journal) {
      resolve = [&](uint32_t query,
                    QueryLedger::Reads& reads) -> std::optional<std::string> {
        const auto found =
            std::lower_bound(requests.begin(), requests.end(), query,
                             [](const auto& request, uint32_t wanted) {
                               return request.query < wanted;
                             });
        if (found == requests.end() || found->query != query)
          return {};
        if (!found->incoming) {
          const auto& old = *latest.producers[found->producer]
                                 .checked_facts[found->selection_probe_fact]
                                 ->record;
          const bool mapped = old.kind == ObservationKind::MappedProvider;
          const auto observe = [&](const ObservationRecord& read) {
            return read.kind == ObservationKind::Intern ||
                   reads.Observe(read).has_value();
          };
          const auto before = mapped ? MappedProvider::Read(old) : std::nullopt;
          if (mapped ? !before || !provider : !availability)
            return {};
          ScopedFactCensusRoute census(FactCensusRoute::kScan);
          struct CompoundCheck {
            const ObservationRecord& record;
            bool completed = false;
            ~CompoundCheck() {
              RecordScanFactCheck("callback", record, completed);
            }
          } check{old};
          std::optional<ObservationRecord> fresh;
          std::string_view prior_result, next_result;
          if (mapped) {
            fresh = provider(*before);
            RecordStatCounter("capsule.query.mapped_provider_recomputations");
            const auto after =
                fresh ? MappedProvider::Read(*fresh) : std::nullopt;
            if (!after || !before->SameInput(*after))
              return {};
            for (const auto& projection : MappedAuthority(*after))
              if (!reads.Project(projection))
                return {};
            if (!MappedProvider::Visit(*fresh, observe))
              return {};
            prior_result = before->resolved;
            next_result = after->resolved;
          } else {
            fresh = availability(old.fields[0], old.fields[1]);
            RecordStatCounter("capsule.query.availability_recomputations");
            if (!fresh || fresh->fields.size() < 4 ||
                fresh->fields[0] != old.fields[0] ||
                fresh->fields[1] != old.fields[1] ||
                !VisitSelectionAvailability(*fresh, observe))
              return {};
            prior_result = old.fields[2];
            next_result = fresh->fields[2];
          }
          if (epoch != FilesystemObservationEpoch() ||
              FilesystemEffectsActive())
            return {};
          const std::string result(next_result);
          if (result != prior_result) {
            if (!mapped) {
              unequal_availability = {query, true};
              previous_availability =
                  state.fact_ledger->Cell(unequal_availability)->result_id;
            }
            RecordStatCounter(mapped ? "capsule.query.mapped_provider_changed"
                                     : "capsule.query.availability_changed");
            check.completed = true;
            return result;
          }
          const size_t charge = fresh->EncodedSize() * 4 + 256;
          if (charge >
              kPendingLimit - state.current_trace_bytes - updated_bytes)
            return {};
          auto fact = FactSlot::Compile(
              std::make_shared<ObservationRecord>(std::move(*fresh)), SIZE_MAX);
          if (!fact)
            return {};
          probe_updates.insert_or_assign(
              std::make_pair(found->producer, found->selection_probe_fact),
              std::move(fact));
          updated_bytes += charge;
          mapped_updates += mapped;
          RecordStatCounter(mapped ? "capsule.query.mapped_provider_equal"
                                   : "capsule.query.availability_equal");
          check.completed = true;
          return result;
        }
        auto fresh = recompute(latest, found->producer, *found->incoming);
        RecordStatCounter("capsule.query.private_producer_recomputations");
        if (!fresh || fresh->epoch != epoch ||
            epoch != FilesystemObservationEpoch() ||
            FilesystemEffectsActive() ||
            (fresh->output_kind != "regular" &&
             fresh->output_kind != "missing" && fresh->output_kind != "other"))
          return {};
        auto result = ProducerQueryValue(fresh->output_kind, fresh->observable);
        if (result.empty())
          return {};
        if (!fresh->ordered ||
            fresh->ordered->bytes > ObservationBlock::kByteLimit ||
            fresh->ordered->records > ObservationBlock::kRecordLimit)
          return {};
        const size_t charge =
            fresh->ordered->bytes + fresh->ordered->records * 256;
        if (charge > kPendingLimit - state.current_trace_bytes - updated_bytes)
          return {};
        const auto& producer = latest.producers[found->producer];
        const auto* input = PrivateSelectedInput(latest, found->producer);
        std::string child_value;
        if (input) {
          const auto& prior = latest.producers[input->index];
          child_value = ProducerQueryValue(
              prior.output_kind,
              latest.checked_owner->Get(prior.result_identity));
          if (child_value.empty())
            return {};
        }
        auto trace = ProjectCurrentProducer(
            producer, *latest.checked_owner, std::move(fresh->ordered), reads,
            input, found->selected_input, child_value);
        if (!trace)
          return {};
        if (fresh->output_kind == producer.output_kind &&
            fresh->observable ==
                latest.checked_owner->Get(producer.result_identity)) {
          updated_bytes += charge;
          updated.insert_or_assign(found->producer, std::move(*trace));
        }
        return result;
      };
    }
    // A changed private answer stops the parent's old tail. An untracked
    // or changed root still goes through ordinary resolution.
    const uint64_t component = static_cast<uint64_t>(root->second) + 1;
    std::optional<QueryLedger::ComponentResult> verified;
    try {
      RecordFactLedgerDispatch(journal);
      verified = state.fact_ledger->VerifyComponent(
          component, state.fact_program, Impl::FactProgram::kGeneration,
          resolve, current, state.fact_monitor.get(), complete_provider);
    } catch (const std::bad_alloc&) {
      RecordFactLedgerOutcome(journal, false);
      state.refused_fact_roots[root->second] = true;
      state.ForgetCurrentTrace(&record);
      return false;
    }
    RecordFactLedgerOutcome(journal, verified.has_value());
    bool accepted = verified && verified->value == expected;
    if (accepted && (!updated.empty() || !probe_updates.empty())) {
      try {
        auto draft = std::make_shared<Record>(latest);
        Record checked;
        const auto encoded =
            ReplaceProducerFacts(draft.get(), updated, probe_updates,
                                 state.values.get())
                ? draft->Encode()
                : std::string();
        const size_t old_charge = previous == state.current_traces.end()
                                      ? 0
                                      : previous->second.charge;
        const size_t charge = encoded.size() * 4 + updated_bytes + old_charge;
        accepted = charge <= kPendingLimit - state.current_trace_bytes &&
                   Record::Decode(encoded, &checked) &&
                   epoch == FilesystemObservationEpoch() &&
                   !FilesystemEffectsActive();
        if (accepted) {
          draft->capture_epoch = epoch;
          draft->capture_epoch_valid = true;
          state.current_traces.insert_or_assign(
              &record, Impl::PendingTrace{std::move(draft), charge, epoch,
                                          probe_updates.size() - mapped_updates,
                                          mapped_updates});
          state.current_trace_bytes += charge - old_charge;
          RecordStatCounter("capsule.query.equal_private_traces_staged",
                            updated.size());
          RecordStatCounter("capsule.query.equal_availability_traces_staged",
                            probe_updates.size() - mapped_updates);
          if (mapped_updates)
            RecordStatCounter(
                "capsule.query.equal_mapped_provider_traces_staged",
                mapped_updates);
        }
      } catch (const std::bad_alloc&) {
        accepted = false;
      }
    }
    const auto pending = state.current_traces.find(&record);
    if (accepted && pending != state.current_traces.end()) {
      accepted = pending->second.epoch == FilesystemObservationEpoch() &&
                 !FilesystemEffectsActive();
      if (accepted && replacement)
        *replacement = pending->second.record;
    }
    if (!accepted && (!updated.empty() || !probe_updates.empty() ||
                      pending != state.current_traces.end())) {
      // Verification may have installed equal edges already. This packet
      // cannot use the ledger again after losing its corresponding proof.
      state.refused_fact_roots[root->second] = true;
      state.ForgetCurrentTrace(&record);
    }
    // Suppress the duplicate arena/legacy attempt only after the ledger has
    // committed a complete unequal feasibility proof. A refused callback
    // might have stopped at an unknown name, error or budget boundary.
    const auto* changed = state.fact_ledger->Cell(unequal_availability);
    if (!accepted && previous_availability && changed && !changed->dirty &&
        changed->result_id != previous_availability &&
        changed->verified_at == state.fact_ledger->revision() &&
        epoch == FilesystemObservationEpoch() && evaluator &&
        recipe == evaluator->recipe_snapshot_epoch() &&
        !FilesystemEffectsActive())
      state.pure_refusals[root->second] = {region, epoch, recipe};
    RecordStatCounter("capsule.batch_root_decisions");
    RecordStatCounter(accepted ? "capsule.query.store_accepted_components"
                               : "capsule.query.store_refused_components");
    return accepted;
  }
  if (state.fact_region != region) {
    ReuseAttribution preflight("capsule.cost.fact_batch_preflight");
    state.valid_roots = state.demanded_roots;
    for (uint32_t id : state.required_facts) {
      RecordStatCounter("capsule.unique_fact_validations");
      const auto& fact = *program.facts[id];
      const bool accepted = validate(fact);
      RecordScanFactCheck("packet", *fact.record, accepted);
      if (!accepted)
        for (uint32_t owner : program.roots_by_fact[id])
          state.valid_roots[owner] = false;
    }
    state.fact_region = region;
  }
  RecordStatCounter("capsule.batch_root_decisions");
  return state.valid_roots[root->second];
}
std::optional<Store::VpathFacts> Store::CheckVpathFacts(
    const Record& record,
    const Evaluator& evaluator,
    const std::function<bool(const FactSlot&)>& validate,
    const CurrentVpathBoundary& current_boundary,
    bool mapped_verified) const {
  if (!validate || !record.references_checked ||
      record.checked_owner != impl_->values || !record.event_order_complete ||
      record.producers.empty() || evaluator.vpaths().empty() ||
      ObservationLog::Active() || FilesystemEffectsActive() ||
      g_flags.capsule_validation == Flags::CapsuleValidation::kJournal)
    return {};
  const uint64_t epoch = FilesystemObservationEpoch();
  const uint64_t vpaths = evaluator.vpath_revision();
  ObservationLog primitives(false);
  bool saw_provider = false;
  using capsule_arena::ResolutionEventKind;
  std::vector<bool> seen(record.producers.size());
  const auto check = [&](const auto& self, size_t index) -> bool {
    if (index >= seen.size() || seen[index])
      return false;
    seen[index] = true;
    const auto& producer = record.producers[index];
    if (producer.checked_facts.size() != producer.facts.size())
      return false;
    std::vector<ObservationRecord> tail;
    const auto check_read = [&](const ObservationRecord& fact) {
      if (fact.kind == ObservationKind::Provider) {
        ObservationRecord current;
        std::shared_ptr<const ObservationBlock> ordered;
        if (fact.fields.size() != 4 ||
            !evaluator.CurrentProviderObservation(
                fact.fields[0], fact.fields[1], &current, false, &ordered) ||
            current.fields != fact.fields || !ordered ||
            ordered->records > tail.size())
          return false;
        size_t next = tail.size() - ordered->records;
        if (!ordered->Visit([&](const ObservationRecord& read) {
              const auto& expected = tail[next++];
              return read.kind == expected.kind &&
                     read.fields == expected.fields;
            }))
          return false;
        tail.clear();
        saw_provider = true;
        return true;
      }
      if (fact.kind == ObservationKind::Exists ||
          fact.kind == ObservationKind::FileKind ||
          fact.kind == ObservationKind::Readlink) {
        ObservationRecord current;
        if (!fact.Refresh(&current) || current.fields != fact.fields)
          return false;
        tail.push_back(fact);
        ObservationLog::Record(std::move(current));
        return primitives.valid();
      }
      tail.clear();
      if (fact.kind == ObservationKind::Intern)
        return true;
      if (fact.kind == ObservationKind::DirectoryMembership) {
        return VisitCurrentDirectoryMembership(
            fact.fields[0], fact.fields[1],
            [&](const ObservationRecord& current) {
              return current.fields == fact.fields;
            });
      }
      if (fact.kind != ObservationKind::SelectionMembership)
        return false;
      FactSlot slot{std::make_shared<ObservationRecord>(fact), 0};
      return validate(slot);
    };
    return capsule_arena::VisitResolutionEventOrder(
        producer.event_order, producer.checked_facts.size(),
        producer.operations.size(),
        [&](ResolutionEventKind event, size_t position) {
          if (event == ResolutionEventKind::kOperation) {
            tail.clear();
            const auto& operation = producer.operations[position];
            if (operation.kind == Operation::Kind::kChild)
              return self(self, operation.index);
            if (operation.kind != Operation::Kind::kBoundary)
              return true;
            if (!current_boundary ||
                operation.index >= record.boundaries.size())
              return false;
            const auto& boundary = record.boundaries[operation.index];
            auto current = current_boundary(boundary);
            if (!current || current->producer != boundary.producer ||
                current->interface != boundary.interface ||
                current->context != boundary.context ||
                current->epoch != epoch || !current->primitives)
              return false;
            ObservationLog::RecordBlock(std::move(current->primitives));
            RecordStatCounter("capsule.query.ordered_provider_boundaries");
            return primitives.valid();
          }
          const auto& slot = *producer.checked_facts[position];
          const auto& fact = *slot.record;
          if (fact.kind == ObservationKind::MappedProvider) {
            if (!mapped_verified || index != 0 ||
                !MappedProvider::Visit(fact, [&](const auto& read) {
                  ObservationLog::Record(read);
                  return primitives.valid();
                }))
              return false;
            tail.clear();
            saw_provider = true;
            return true;
          }
          if (fact.kind == ObservationKind::SelectionAvailability) {
            tail.clear();
            const bool valid = VisitSelectionAvailability(fact, check_read);
            tail.clear();
            return valid;
          }
          if (fact.kind == ObservationKind::Provider ||
              fact.kind == ObservationKind::Exists ||
              fact.kind == ObservationKind::FileKind ||
              fact.kind == ObservationKind::Readlink)
            return check_read(fact);
          tail.clear();
          return validate(slot);
        });
  };
  if (!check(check, 0) || !saw_provider || !primitives.valid() ||
      epoch != FilesystemObservationEpoch() ||
      vpaths != evaluator.vpath_revision() || FilesystemEffectsActive())
    return {};
  auto checked = primitives.block();
  if (!checked)
    return {};
  RecordStatCounter("capsule.query.ordered_provider_proofs");
  return VpathFacts{std::move(checked), epoch};
}
std::string_view Store::Find(std::string_view target) const {
  const auto found = impl_->previous.find(target);
  if (found != impl_->previous.end() && found->second.empty() &&
      impl_->native) {
    auto bytes = std::make_shared<std::string>();
    if (!impl_->native->Root(std::string(target), bytes.get()))
      return {};
    if (bytes->size() > kLimit - impl_->root_bytes)
      return {};
    auto owned = impl_->native_roots.emplace(std::string(target), bytes).first;
    found->second = *owned->second;
    impl_->root_bytes += owned->second->size();
    RecordStatCounter("capsule.offset.roots_expanded");
    RecordStatCounter("capsule.offset.owned_root_bytes", owned->second->size());
  }
  return found == impl_->previous.end() ? View() : found->second;
}
bool Store::Retain(std::string_view target,
                   std::shared_ptr<const Record> checked) {
  if (!impl_->previous.count(target) || (!impl_->reachable.count(target) &&
                                         impl_->reachable.size() == kRootLimit))
    return false;
  if (checked) {
    const auto pending = impl_->current_traces.find(checked.get());
    if (pending != impl_->current_traces.end()) {
      const auto epoch = pending->second.epoch;
      if (epoch != FilesystemObservationEpoch() || FilesystemEffectsActive())
        return false;
      const auto current = pending->second.record;
      const size_t availability = pending->second.availability;
      const size_t mapped_provider = pending->second.mapped_provider;
      if (!Replace(std::string(target), *current))
        return false;
      impl_->ForgetCurrentTrace(checked.get());
      RecordStatCounter("capsule.query.equal_private_traces_retained");
      if (availability)
        RecordStatCounter("capsule.query.equal_availability_traces_retained",
                          availability);
      if (mapped_provider)
        RecordStatCounter("capsule.query.equal_mapped_provider_traces_retained",
                          mapped_provider);
      return true;
    }
  }
  impl_->reachable.emplace(target);
  if (checked)
    impl_->checked.insert_or_assign(std::string(target), std::move(checked));
  return true;
}

namespace {
// References are typed by their actual schemas. Payload text, variable names,
// filesystem spellings and command bytes never participate in a generic scan.
enum class ReferenceKind {
  kRaw,
  kKey,
  kScopePrograms,
  kPreparation,
  kEmission,
  kCatalogue
};
class ReachableValues {
 public:
  explicit ReachableValues(const resolved_graph::ContextTable& values,
                           size_t limit = SIZE_MAX,
                           size_t id_limit = SIZE_MAX)
      : values_(values), limit_(limit), id_limit_(id_limit) {}
  void Add(const std::string& id, ReferenceKind kind = ReferenceKind::kRaw) {
    if (!valid_)
      return;
    // Worker capture enables this limit only for the production digest
    // namespace: its canonical numeric IDs are far shorter. Long catalogue
    // literals are not references and must not invalidate the closure.
    if (id.size() > id_limit_)
      return;
    if (!id.empty() && !ids.count(id) && ids.size() == limit_) {
      valid_ = false;
      return;
    }
    // A malformed advisory record can contain a missing reference; execution
    // admission rejects it. Do not invent bytes or retain an unrelated atom.
    if (!id.empty() && values_.Contains(id)) {
      ids.insert(id);
      if (kind != ReferenceKind::kRaw) {
        if (visited_.size() == limit_ && !visited_.count({id, kind})) {
          valid_ = false;
          return;
        }
        if (visited_.emplace(id, kind).second)
          pending_.emplace_back(id, kind);
      }
    }
  }
  void Key(std::string_view key) {
    while (!key.empty()) {
      std::string name, value;
      if (!ConsumeGraphString(&key, &name) || !ConsumeGraphString(&key, &value))
        return;
      if (name == "scope_programs")
        Add(value, ReferenceKind::kScopePrograms);
      else if (name == "used_rules")
        List(value);
      else if (name == "vpaths" || name == "incoming_scope" ||
               (name.compare(0, 5, "rule.") == 0 &&
                value.compare(0, 7, "inline:") != 0))
        Add(value);
    }
  }
  void List(std::string_view list) {
    while (!list.empty()) {
      std::string id;
      if (!ConsumeGraphString(&list, &id))
        return;
      Add(id);
    }
  }
  void Packet(const Record& packet) {
    Key(packet.key);
    Add(packet.catalogue, ReferenceKind::kCatalogue);
    Add(packet.incoming_scope);
    Add(packet.effective_scope);
    for (const auto& producer : packet.producers) {
      Key(producer.key);
      Add(producer.scope);
      Add(producer.selected_rule);
      Add(producer.result_identity);
      Add(producer.preparation, ReferenceKind::kPreparation);
      Add(producer.definitions);
      Add(producer.emission, ReferenceKind::kEmission);
      for (const auto& id : producer.facts)
        Add(id);
      for (const auto& operation : producer.operations) {
        if (operation.kind == Operation::Kind::kIntern ||
            operation.kind == Operation::Kind::kScope) {
          Add(operation.value);
        } else if (operation.kind == Operation::Kind::kChild) {
          std::string_view request(operation.request), ignored, bytes;
          resolved_graph::ChildQuery query;
          if (ConsumeGraphStringView(&request, &ignored) &&
              ConsumeGraphStringView(&request, &ignored) &&
              ConsumeGraphStringView(&request, &bytes) &&
              resolved_graph::ChildQuery::Decode(bytes, &query)) {
            Add(query.context);
            Add(query.interface);
            List(query.used);
          }
        }
      }
    }
    for (const auto& boundary : packet.boundaries) {
      Add(boundary.context);
      Add(boundary.interface);
      Add(boundary.final_interface);
      List(boundary.used);
    }
  }
  void Finish() {
    for (size_t i = 0; i < pending_.size(); ++i) {
      if (!valid_)
        return;
      const auto entry = pending_[i];
      std::string_view bytes = values_.Get(entry.first), field;
      if (entry.second == ReferenceKind::kPreparation) {
        // Nine inline header fields, then the typed operation-block list.
        for (size_t j = 0; j < 10; ++j) {
          if (!ConsumeGraphStringView(&bytes, &field))
            return;
          if (j == 7) {
            std::string_view proof = field, schema, prefix, ids;
            if (ConsumeGraphStringView(&proof, &schema) &&
                schema == "capsule-runtime-proof-v1" &&
                ConsumeGraphStringView(&proof, &prefix) &&
                ConsumeGraphStringView(&proof, &ids) && proof.empty())
              List(ids);
          }
        }
        if (ConsumeGraphStringView(&bytes, &field))
          List(field);
      } else if (entry.second == ReferenceKind::kEmission) {
        const auto environment =
            EmissionRecord::LaunchEnvironmentReference(bytes);
        if (environment && !environment->empty())
          Add(std::string(*environment));
      } else if (entry.second == ReferenceKind::kScopePrograms) {
        while (!bytes.empty()) {
          std::string_view name;
          if (!ConsumeGraphStringView(&bytes, &name) ||
              !ConsumeGraphStringView(&bytes, &field))
            break;
          // Layer scopes are handles, append bases are inline binding programs.
          Add(std::string(field));
        }
      } else if (entry.second == ReferenceKind::kCatalogue) {
        // This schema's flat fields include rule handles alongside closed
        // descriptors/ordinals. Only existing handles are retained, no
        // recursion.
        while (ConsumeGraphStringView(&bytes, &field))
          Add(std::string(field));
      }
    }
  }
  bool valid() const { return valid_; }
  std::unordered_set<std::string> ids;

 private:
  const resolved_graph::ContextTable& values_;
  size_t limit_, id_limit_;
  bool valid_ = true;
  std::set<std::pair<std::string, ReferenceKind>> visited_;
  std::vector<std::pair<std::string, ReferenceKind>> pending_;
};
}  // namespace

bool Store::Replace(std::string target, const Record& record) {
  std::string encoded = record.Encode();
  Record checked;
  if ((!impl_->reachable.count(target) &&
       impl_->reachable.size() == kRootLimit) ||
      encoded.size() > Record::kLimit || !Record::Decode(encoded, &checked) ||
      checked.Encode() != encoded || checked.producers[0].names[0] != target)
    return false;
  const auto old = impl_->previous.find(target);
  const auto draft = impl_->changed.find(target);
  const size_t replaced = draft != impl_->changed.end()  ? draft->second.size()
                          : old != impl_->previous.end() ? old->second.size()
                                                         : 0;
  const size_t limit = impl_->capture_limit;
  if (replaced > impl_->root_bytes || impl_->root_bytes - replaced > limit ||
      encoded.size() > limit - (impl_->root_bytes - replaced)) {
    RecordStatCounter("capsule.capture_snapshot_budget_refusals");
    return false;
  }
  const size_t projected = impl_->root_bytes - replaced + encoded.size();
  if (impl_->values->size_bytes() > limit - projected ||
      impl_->globals.size() > limit - projected - impl_->values->size_bytes()) {
    // Existing-root repairs may use the reserved transient space. Rejected
    // drafts and obsolete bindings remain owned until the session ends, but
    // are not part of the next reachable snapshot. Neither the hard ownership
    // bound nor the smaller reachable capture limit is raised.
    bool fits = old != impl_->previous.end() &&
                impl_->values->size_bytes() <= kLimit - projected &&
                impl_->globals.size() <=
                    kLimit - projected - impl_->values->size_bytes();
    size_t reachable_bytes = 0;
    auto charge = [&](size_t bytes) {
      if (bytes > limit - reachable_bytes)
        return false;
      reachable_bytes += bytes;
      return true;
    };
    ReachableValues closure(*impl_->values);
    if (fits) {
      fits = charge(impl_->globals.size()) && charge(encoded.size());
      closure.Packet(checked);
      for (const auto& name : impl_->reachable) {
        if (!fits || name == target)
          continue;
        auto found = impl_->checked.find(name);
        if (found == impl_->checked.end()) {
          fits = false;
          break;
        }
        const auto changed = impl_->changed.find(name);
        fits = charge(changed == impl_->changed.end()
                          ? impl_->previous.at(name).size()
                          : changed->second.size());
        closure.Packet(*found->second);
      }
      closure.Finish();
      for (const auto& id : closure.ids)
        fits = fits && charge(impl_->values->Get(id).size() + id.size() + 32);
    }
    if (!fits) {
      RecordStatCounter("capsule.capture_snapshot_budget_refusals");
      return false;
    }
    RecordStatCounter("capsule.replacement_reachable_admissions");
    RecordStatCounter("capsule.replacement_reachable_bytes", reachable_bytes);
  }
  impl_->root_bytes = projected;
  if (impl_->fact_program) {
    const auto root = impl_->fact_program->names.find(target);
    if (root != impl_->fact_program->names.end()) {
      // The old packet is no longer authoritative even when its observable
      // result is equal: a newly selected trace may have different reads.
      impl_->replaced_fact_roots.insert(root->second);
      const bool mixed = impl_->fact_program->mixed_roots[root->second];
      if (mixed && impl_->fact_ledger && record.capture_epoch_valid) {
        MixedFactCapture capture;
        if (capture.Build(checked, target, impl_->fact_program,
                          Impl::FactProgram::kGeneration,
                          impl_->fact_ledger.get(), impl_->values.get()) &&
            impl_->fact_ledger->ReplaceQueries(
                impl_->fact_program, Impl::FactProgram::kGeneration,
                capture.captures, record.capture_epoch)) {
          if (const auto domain = capture.ScopedDomain(checked))
            impl_->fact_ledger->TrackScopedDomain(
                static_cast<uint64_t>(root->second) + 1, *domain);
          RecordStatCounter("capsule.query.authoritative_recaptures");
          RecordStatCounter("capsule.query.mixed_recaptures");
        }
      }
      if (!mixed && impl_->fact_ledger && record.ordered_facts_complete &&
          record.capture_epoch_valid && !record.ordered_facts.empty()) {
        std::vector<capsule_arena::InputProjection> reads;
        size_t bytes = 0;
        bool valid = true;
        for (const auto& id : record.ordered_facts) {
          ObservationRecord observation;
          if (reads.size() == ObservationBlock::kRecordLimit ||
              !ObservationRecord::Decode(impl_->values->Get(id),
                                         &observation)) {
            valid = false;
            break;
          }
          auto input =
              capsule_arena::QueryLedger::ProjectObservation(observation);
          if (!input) {
            valid = false;
            break;
          }
          bytes += input->key.size() + input->value.size() +
                   (input->path ? input->path->size() : 0);
          if (bytes > ObservationBlock::kByteLimit) {
            valid = false;
            break;
          }
          reads.push_back(std::move(*input));
        }
        if (valid && impl_->fact_ledger->ReplaceComponent(
                         static_cast<uint64_t>(root->second) + 1,
                         impl_->fact_program, Impl::FactProgram::kGeneration,
                         record.producers[0].result_identity, reads,
                         record.capture_epoch))
          RecordStatCounter("capsule.query.authoritative_recaptures");
      }
    }
  }
  if (old == impl_->previous.end() || old->second != encoded) {
    impl_->changed.insert_or_assign(target, std::move(encoded));
    RecordStatCounter("capsule.store.logical_records_changed");
  }
  const auto prior = impl_->checked.find(target);
  if (prior != impl_->checked.end())
    impl_->ForgetCurrentTrace(prior->second.get());
  impl_->checked.insert_or_assign(
      target, std::make_shared<const Record>(std::move(checked)));
  impl_->reachable.insert(std::move(target));
  return true;
}

bool Store::CaptureResidentDelta(std::string_view base,
                                 std::string_view published,
                                 std::string_view manifest_identity,
                                 std::string* bytes) {
  auto& session = Current();
  if (!resident_store || !resident_acquisition ||
      !session.resident_delta_saved || !session.store || !session.values ||
      !bytes) {
    RecordStatCounter("capsule.worker.delta_capture_state_refused");
    return false;
  }
  const auto& original = *resident_store->impl_;
  auto& state = *session.store->impl_;
  if (state.values->lazy_loader_ || state.values->digest_ ||
      state.path != original.path || state.identity != original.identity ||
      state.globals != original.globals || !original.arena_generation ||
      !original.arena_generation->atoms) {
    RecordStatCounter("capsule.worker.delta_capture_namespace_refused");
    return false;
  }
  const auto& base_atoms = original.arena_generation->atoms;
  const auto current_atoms = state.values->FreezeArenaAtoms();
  if (!current_atoms || !current_atoms->Extends(*base_atoms)) {
    RecordStatCounter("capsule.worker.delta_capture_ancestry_refused");
    return false;
  }
  capsule_worker_delta::Delta delta;
  constexpr size_t kWireBudget = 2 * 1024 * 1024;
  constexpr size_t kDraftBudget = 32 * 1024 * 1024;
  size_t wire = 512, draft = 4096;
  auto charge = [&](size_t size, size_t overhead) {
    if (size > kWireBudget - wire || overhead > kDraftBudget - draft ||
        overhead > kWireBudget - wire - size ||
        size > (kDraftBudget - draft - overhead) / 2)
      return false;
    wire += size + overhead;
    draft += size * 2 + overhead;
    return true;
  };
  for (const auto& field :
       {base, published, manifest_identity, std::string_view(state.identity)})
    if (!charge(field.size(), 64))
      return false;
  delta.base.assign(base);
  delta.published.assign(published);
  delta.manifest_identity.assign(manifest_identity);
  delta.semantics = state.identity;
  ReachableValues closure(*state.values, 16384, 256);
  for (const auto& entry : state.changed) {
    if (!state.reachable.count(entry.first))
      continue;
    const auto record = state.checked.find(entry.first);
    if (record == state.checked.end() || !record->second) {
      RecordStatCounter("capsule.worker.delta_capture_record_refused");
      return false;
    }
    if (delta.roots.size() == 8192 || !charge(entry.first.size(), 256) ||
        !charge(entry.second.size(), 256)) {
      RecordStatCounter("capsule.worker.delta_capture_root_budget_refused");
      return false;
    }
    closure.Packet(*record->second);
    delta.roots.push_back(entry);
  }
  if (state.resident_removed_complete) {
    for (const auto& name : state.resident_removed) {
      if (!charge(name.size(), 256))
        return false;
      delta.removed.push_back(name);
    }
  }
  delta.ordinary_demand_complete =
      !delta.removed.empty() && session.ordinary_demand_complete &&
      !session.ordinary_demand_roots.empty() && session.evaluator &&
      session.ordinary_demand_inventory == session.inventory_revision &&
      session.ordinary_demand_recipe ==
          session.evaluator->recipe_snapshot_epoch() &&
      session.ordinary_demand_effect == FilesystemObservationEpoch() &&
      !FilesystemEffectsActive();
  if (delta.ordinary_demand_complete)
    for (const auto& name : delta.removed)
      if (session.ordinary_rule_outputs.count(name)) {
        delta.ordinary_demand_complete = false;
        break;
      }
  if (delta.roots.empty() && delta.removed.empty()) {
    RecordStatCounter("capsule.worker.delta_capture_no_changes");
    return false;
  }
  closure.Finish();
  if (!closure.valid() || closure.ids.size() > 16384 ||
      closure.ids.size() > (kDraftBudget - draft) / 1024) {
    RecordStatCounter("capsule.worker.delta_capture_closure_refused");
    return false;
  }
  draft += closure.ids.size() * 1024;
  std::vector<std::string> ids(closure.ids.begin(), closure.ids.end());
  std::sort(ids.begin(), ids.end());
  for (const auto& id : ids) {
    if (state.values->PreviouslyLoaded(id))
      continue;
    const auto value = state.values->Get(id);
    if (!state.values->Contains(id) || !charge(id.size(), 128) ||
        !charge(value.size(), 128)) {
      RecordStatCounter("capsule.worker.delta_capture_value_refused");
      return false;
    }
    delta.values.emplace_back(id, std::string(value));
  }
  if (current_atoms->size() - base_atoms->size() > 4096) {
    RecordStatCounter("capsule.worker.delta_capture_atom_limit_refused");
    return false;
  }
  for (uint64_t ordinal = static_cast<uint64_t>(base_atoms->size()) + 1;
       ordinal <= current_atoms->size(); ++ordinal) {
    const auto id = static_cast<uint32_t>(ordinal);
    capsule_arena::AtomKind kind;
    std::string_view value;
    if (!current_atoms->At(id, &kind, &value) || !charge(value.size(), 256)) {
      RecordStatCounter("capsule.worker.delta_capture_atom_refused");
      return false;
    }
    delta.atoms.push_back({id, kind, std::string(value)});
  }
  for (const auto& tuple : state.arena_staged) {
    if (state.changed.count(tuple.second) &&
        state.reachable.count(tuple.second)) {
      if (delta.tuples.size() == 8192 || !charge(tuple.second.size(), 512)) {
        RecordStatCounter("capsule.worker.delta_capture_tuple_refused");
        return false;
      }
      delta.tuples.push_back({tuple.first, tuple.second});
    }
  }
  const bool encoded = capsule_worker_delta::Encode(delta, bytes);
  RecordStatCounter(encoded ? "capsule.worker.delta_capture_encoded"
                            : "capsule.worker.delta_capture_encode_refused");
  return encoded;
}

bool Store::AdoptResidentDelta(
    std::string_view base,
    std::string_view bytes,
    std::shared_ptr<const GenerationAdviceOwner> publication_owner,
    std::string* reason) {
  if (reason)
    *reason = "envelope";
  capsule_worker_delta::Delta delta;
  if (!resident_store || !publication_owner ||
      !capsule_worker_delta::Decode(bytes, &delta) || delta.base != base ||
      delta.semantics != resident_store->impl_->identity)
    return false;
  auto& state = *resident_store->impl_;
  if (reason)
    *reason = "base-owner";
  if (!state.values || !state.arena_generation ||
      !state.arena_generation->atoms || state.arena_generation->depth >= 128 ||
      state.values->arena_atoms_ || state.values->lazy_loader_ ||
      (delta.roots.empty() && delta.removed.empty()) ||
      delta.roots.size() > 8192 || delta.tuples.size() != delta.roots.size() ||
      bytes.size() > 2 * 1024 * 1024)
    return false;
  const auto old_atoms = state.arena_generation->atoms;
  if (state.values->arena_base_ != old_atoms ||
      old_atoms->generation() == UINT64_MAX)
    return false;
  try {
    if (reason)
      *reason = "atom-append";
    capsule_arena::AtomTable::Builder atom_builder(old_atoms);
    uint64_t ordinal = static_cast<uint64_t>(old_atoms->size()) + 1;
    for (const auto& atom : delta.atoms) {
      if (atom.ordinal != ordinal++)
        return false;
      uint32_t actual = 0;
      switch (atom.kind) {
        case capsule_arena::AtomKind::kName:
          actual = atom_builder.Intern<capsule_arena::NameId>(atom.bytes).index;
          break;
        case capsule_arena::AtomKind::kBinding:
          actual =
              atom_builder.Intern<capsule_arena::BindingId>(atom.bytes).index;
          break;
        case capsule_arena::AtomKind::kScope:
          // Appended scope tries need a whole-span typed-reference validator.
          // Keep those requests on the ordinary checked path for now.
          if (reason)
            *reason = "atom-scope-unsupported";
          return false;
        case capsule_arena::AtomKind::kRule:
          actual = atom_builder.Intern<capsule_arena::RuleId>(atom.bytes).index;
          break;
        case capsule_arena::AtomKind::kInputList:
          actual =
              atom_builder.Intern<capsule_arena::InputListId>(atom.bytes).index;
          break;
        case capsule_arena::AtomKind::kCandidateSet:
          actual =
              atom_builder.Intern<capsule_arena::CandidateSetId>(atom.bytes)
                  .index;
          break;
        case capsule_arena::AtomKind::kExpr:
          actual = atom_builder.Intern<capsule_arena::ExprId>(atom.bytes).index;
          break;
        case capsule_arena::AtomKind::kPreparedTemplate:
          actual =
              atom_builder.Intern<capsule_arena::PreparedTemplateId>(atom.bytes)
                  .index;
          break;
      }
      if (actual != atom.ordinal)
        return false;
    }
    auto atoms = atom_builder.Freeze(old_atoms->generation() + 1);
    if (!atoms || !atoms->Extends(*old_atoms))
      return false;
    bool atom_compacted = false;
    size_t atom_survivor_charge = 0;
    bool atom_owner_probe = false, atom_known_owners_bounded = false;
    size_t atom_unknown_service = 128;
    const char* atom_owner_stage = "initial";
    auto graph_anchor = state.arena_generation->graph_atoms;
    if (!graph_anchor && !state.paged_graph) {
      // A legacy decoded arena has no paged graph owner. Its oldest immutable
      // generation owns the original tuple namespace, provided no predecessor
      // introduced a paged authority.
      bool legacy_only = true;
      for (auto generation = state.arena_generation; generation;
           generation = generation->parent) {
        if (generation->graph_atoms || !generation->paged_keys.empty()) {
          legacy_only = false;
          break;
        }
        graph_anchor = generation->atoms;
      }
      if (!legacy_only)
        graph_anchor.reset();
    }
    if (atoms->depth() >= 48 && graph_anchor) {
      atom_owner_probe = true;
      // Account all retained generation owners before building a replacement.
      // Repeated shared layers are deliberately overcharged here; the parent
      // chain remains intact so every existing reader retains its owner.
      size_t live = 32 * 1024 * 1024;
      auto charge = [&](size_t amount) {
        if (amount > kLimit - live)
          return false;
        live += amount;
        return true;
      };
      bool bounded = charge(state.total) && charge(state.root_bytes) &&
                     charge(state.resident_delta_bytes) &&
                     charge(bytes.size() * 8);
      if (bounded && publication_owner) {
        atom_owner_stage = "incoming-publication";
        const auto owner =
            publication_owner->ResidentCapacityBound(kLimit - live);
        bounded = owner && charge(*owner);
      }
      if (bounded) {
        atom_owner_stage = "context";
        const auto values = state.values->OwnedCapacityBound(kLimit - live);
        bounded = values && charge(*values);
      }
      if (bounded) {
        atom_owner_stage = "flags";
        const auto flags = WorkerFlagsCapacityBound(g_flags, kLimit - live);
        bounded = flags && charge(*flags);
      }
      if (bounded) {
        atom_owner_stage = "shared-scratch";
        bounded = !GenerationDraftBudget()->retained_bytes() &&
                  !LedgerBudget()->retained_bytes();
      }
      if (bounded) {
        atom_owner_stage = "generation-session";
        const auto generation = GenerationSessionCapacityBound(kLimit - live);
        bounded = generation && charge(*generation);
      }
      if (bounded) {
        atom_owner_stage = "executable-session";
        const auto executable =
            ExecutablePathSessionCapacityBound(kLimit - live);
        bounded = executable && charge(*executable);
      }
      if (bounded) {
        atom_owner_stage = "scopes";
        const auto scopes =
            resolved_graph::ContextTable::SessionScopeCapacityBound(
                kLimit - live,
                {BuildSession::OwnedServiceSlot<Flags>(),
                 BuildSession::OwnedServiceSlot<Session>(),
                 resolved_graph::ContextTable::SessionScopeServiceSlot(),
                 GenerationAdviceSessionSlot(), GenerationBuildSessionSlot(),
                 GenerationEmissionSessionSlot(),
                 GenerationEmissionSupportSessionSlot(),
                 ExecutablePathSessionSlot(), FilesystemSessionSlot(),
                 InvocationEnvironmentSessionSlot()},
                &atom_unknown_service);
        bounded = scopes && charge(*scopes);
      }
      if (bounded) {
        atom_owner_stage = "safety";
        const auto safety = state.safety.OwnedCapacityBound(kLimit - live);
        bounded = safety && charge(*safety);
      }
      if (bounded && state.bound_safety) {
        atom_owner_stage = "bound-safety";
        const auto safety =
            state.bound_safety->OwnedCapacityBound(kLimit - live);
        bounded = safety && charge(*safety);
      }
      if (bounded && state.bound_safety_wire) {
        atom_owner_stage = "bound-safety-wire";
        bounded = charge(state.bound_safety_wire->capacity()) && charge(512);
      }
      if (bounded) {
        atom_owner_stage = "preparations";
        const auto preparations = PreparationPoolsCapacityBound(
            state.values.get(), Current(), kLimit - live);
        bounded = preparations && charge(*preparations);
      }
      if (bounded) {
        atom_owner_stage = "session";
        const auto session = ResidentSessionCapacityBound(
            state.values.get(), Current(), kLimit - live);
        bounded = session && charge(*session);
      }
      if (bounded && state.fact_ledger)
        atom_owner_stage = "ledger";
      if (bounded && state.fact_ledger)
        bounded = charge(state.fact_ledger->owned_bytes());
      if (bounded) {
        atom_owner_stage = "compiled";
        const auto compiled =
            state.CompiledCapacityBound(kLimit - live, &atom_owner_stage);
        bounded = compiled && charge(*compiled);
      }
      std::vector<const capsule_arena::AtomTable*> surviving_tables;
      if (bounded) {
        bounded = charge(128 * sizeof(surviving_tables[0]) + 4096);
        if (bounded)
          surviving_tables.reserve(128);
      }
      for (auto generation = state.arena_generation; bounded && generation;
           generation = generation->parent) {
        atom_owner_stage = "generations";
        if (!generation->atoms || generation->graph_atoms ||
            generation->typed_atom_owner || generation->paged_root_charge ||
            !generation->paged_keys.empty() ||
            !generation->paged_roots.empty() ||
            surviving_tables.size() == 128) {
          bounded = false;
          break;
        }
        surviving_tables.push_back(generation->atoms.get());
        if (generation->paged_roots.capacity() >
            (kLimit - live) /
                sizeof(decltype(generation->paged_roots)::value_type)) {
          bounded = false;
          break;
        }
        bounded =
            charge(4096) &&
            charge(generation->launch_environment_id.capacity()) &&
            charge(generation->launch_environment_bytes.capacity()) &&
            charge(generation->paged_roots.capacity() *
                   sizeof(decltype(generation->paged_roots)::value_type)) &&
            charge(256);
        if (bounded && generation->publication_owner) {
          const auto owner =
              generation->publication_owner->ResidentCapacityBound(kLimit -
                                                                   live);
          bounded = owner && charge(*owner);
        }
        const auto charge_nodes = [&](size_t count, size_t unit) {
          return unit == 0 ||
                 (count <= (kLimit - live) / unit && charge(count * unit));
        };
        bounded =
            bounded &&
            charge_nodes(
                generation->targets.size(),
                sizeof(decltype(generation->targets)::value_type) + 128) &&
            charge_nodes(
                generation->paged_keys.size(),
                sizeof(decltype(generation->paged_keys)::value_type) + 128) &&
            charge_nodes(
                generation->replaced_targets.size(),
                sizeof(decltype(generation->replaced_targets)::value_type) +
                    128);
        for (const auto& target : generation->targets)
          if (bounded)
            bounded = charge(target.second.capacity()) && charge(128);
        for (const auto& target : generation->replaced_targets)
          if (bounded)
            bounded = charge(target.capacity()) && charge(128);
      }
      if (bounded) {
        atom_owner_stage = "atom-survivors";
        const auto survivors = capsule_arena::AtomTable::SurvivingCapacityBound(
            surviving_tables, kLimit - live);
        bounded = survivors && charge(*survivors);
      }
      if (bounded) {
        atom_known_owners_bounded = true;
        auto compact = atoms->CompactSuffix(graph_anchor, live, kLimit);
        if (compact) {
          atoms = std::move(compact);
          atom_compacted = true;
          atom_survivor_charge = live;
          RecordStatCounter("capsule.worker.atom_compaction");
        } else {
          RecordStatCounter("capsule.worker.atom_compaction_refused");
        }
      } else {
        RecordStatCounter("capsule.worker.atom_compaction_budget_refused");
      }
    }
    auto next = std::make_shared<ArenaGeneration>();
    next->parent = state.arena_generation;
    next->publication_owner = std::move(publication_owner);
    next->depth = next->parent->depth + 1;
    next->atoms = atoms;
    next->graph_atoms = next->parent->graph_atoms;
    next->launch_environment_id = next->parent->launch_environment_id;
    next->launch_environment_bytes = next->parent->launch_environment_bytes;
    if (reason)
      *reason = "packet-reference";

    // Validate all packet references against an isolated dictionary overlay.
    // This can read the checked base lazily, but never changes its semantics.
    auto scratch = std::make_shared<resolved_graph::ContextTable>();
    const auto base_values = state.values;
    scratch->lazy_loader_ = [base_values](const std::string& id,
                                          std::string* value, bool* present) {
      *present = base_values->PreviouslyLoaded(id);
      if (*present)
        value->assign(base_values->Get(id));
      return true;
    };
    std::string dictionary;
    for (const auto& value : delta.values) {
      AppendGraphString(value.first, &dictionary);
      AppendGraphString(value.second, &dictionary);
    }
    if (!scratch->Decode(dictionary) || !scratch->SetArenaBase(atoms))
      return false;
    Store probe;
    probe.impl_->values = scratch;
    std::map<std::string, std::shared_ptr<const std::string>, std::less<>>
        owned;
    std::map<std::string, View, std::less<>> roots;
    std::set<std::string> tombstones;
    for (const auto& root : delta.roots) {
      auto payload = std::make_shared<const std::string>(root.second);
      if (!owned.emplace(root.first, payload).second ||
          !roots.emplace(root.first, View(*payload)).second ||
          !probe.impl_->previous.emplace(root.first, View(*payload)).second)
        return false;
      next->replaced_targets.insert(root.first);
    }
    for (const auto& name : delta.removed) {
      if (!state.previous.count(name) ||
          !next->replaced_targets.insert(name).second ||
          !tombstones.insert(name).second)
        return false;
    }
    for (const auto& root : delta.roots) {
      const auto packet = probe.OpenRecord(root.first);
      if (!packet || packet->producers.empty() ||
          packet->producers[0].names[0] != root.first ||
          packet->Encode() != root.second)
        return false;
    }
    std::string encoded_index;
    if (reason)
      *reason = "tuple-index";
    AppendGraphString("arena-index-v2", &encoded_index);
    for (const auto& tuple : delta.tuples) {
      const auto& key = tuple.key;
      for (uint32_t value : {key.name.index, key.incoming.index, key.rule.index,
                             key.inputs.index, key.candidates.index,
                             key.used_rules, key.ownership, key.options})
        AppendGraphString(std::to_string(value), &encoded_index);
      AppendGraphString(tuple.target, &encoded_index);
    }
    size_t index_charge = 0;
    if (!probe.impl_->DecodeArenaIndex(atoms, encoded_index, true, true,
                                       8 * 1024 * 1024, &index_charge,
                                       &next->targets) ||
        next->targets.size() != delta.roots.size())
      return false;
    std::set<std::string, std::less<>> tuple_names;
    for (const auto& tuple : next->targets)
      if (!tuple_names.insert(tuple.second).second)
        return false;
    for (const auto& root : delta.roots)
      if (!tuple_names.count(root.first))
        return false;

    // The inherited fact program's Family owns its original Record pointers;
    // changed roots fall back to ordinary validation rather than reusing them.
    if (reason)
      *reason = "resident-budget";
    size_t extra = bytes.size() * 8 + index_charge + 4096;
    size_t projected_root_bytes = state.root_bytes;
    size_t projected_roots = state.previous.size();
    for (const auto& name : delta.removed) {
      const auto old = state.previous.find(name);
      if (old == state.previous.end() ||
          old->second.size() > projected_root_bytes)
        return false;
      projected_root_bytes -= old->second.size();
      --projected_roots;
    }
    for (const auto& root : delta.roots) {
      const auto old = state.previous.find(root.first);
      if (old == state.previous.end()) {
        if (projected_roots == kRootLimit)
          return false;
        ++projected_roots;
      } else {
        if (old->second.size() > projected_root_bytes)
          return false;
        projected_root_bytes -= old->second.size();
      }
      if (root.second.size() > kLimit - projected_root_bytes)
        return false;
      projected_root_bytes += root.second.size();
    }
    if (extra > kLimit || state.resident_delta_bytes > kLimit - extra ||
        state.resident_delta_bytes + extra > 64 * 1024 * 1024)
      return false;
    if (reason)
      *reason = "dictionary-append";
    std::string success_reason =
        atom_compacted ? "adopted:atom-compacted" : "adopted";
    if (atom_compacted)
      success_reason +=
          ":survivor-bytes=" + std::to_string(atom_survivor_charge);
    if (!delta.removed.empty())
      success_reason +=
          delta.ordinary_demand_complete ? ":removed" : ":evicted";
    if (atom_owner_probe) {
      success_reason += atom_known_owners_bounded ? ":known-owners-bounded"
                                                  : ":known-owners-refused-";
      if (!atom_known_owners_bounded)
        success_reason += atom_owner_stage;
      if (!atom_known_owners_bounded &&
          std::string_view(atom_owner_stage) == "scopes")
        success_reason +=
            ":service-slot=" + std::to_string(atom_unknown_service);
    }
    if (!state.values->ImportResidentValues(delta.values))
      return false;

    // All allocations and validation are complete. Node transfers replace
    // only touched roots without rebuilding the base index.
    for (const auto& name : delta.removed) {
      state.previous.erase(name);
      state.resident_delta_roots.erase(name);
      state.checked.erase(name);
      state.resident_tombstones.erase(name);
      state.resident_tombstones.insert(tombstones.extract(name));
    }
    for (const auto& root : delta.roots) {
      state.resident_tombstones.erase(root.first);
      state.previous.erase(root.first);
      state.previous.insert(roots.extract(root.first));
      state.resident_delta_roots.erase(root.first);
      state.resident_delta_roots.insert(owned.extract(root.first));
      state.checked.erase(root.first);
    }
    state.root_bytes = projected_root_bytes;
    state.resident_delta_bytes += extra;
    state.values->arena_base_ = atoms;
    state.arena_generation = std::move(next);
    if (reason)
      *reason = std::move(success_reason);
    return true;
  } catch (const std::exception&) {
    return false;
  }
}

bool Store::StageResidentDelta() {
  auto& session = Current();
  if (resident_delta_base.empty() || !session.store ||
      GenerationStagingDirectory().empty())
    return false;
  std::string payload;
  const auto& state = *session.store->impl_;
  if (resident_store && !resident_store->impl_->resident_direct.empty()) {
    if (state.identity != resident_store->impl_->identity ||
        state.typed_staged_target.empty() || !state.typed_staged_roots)
      return false;
    capsule_worker_delta::Delta delta;
    delta.base = resident_delta_base;
    delta.published = GenerationStagingDirectory();
    delta.manifest_identity = "pending";
    delta.semantics = state.identity;
    delta.typed_target = state.typed_staged_target;
    delta.typed_roots = state.typed_staged_roots;
    delta.typed_base =
        resident_store->impl_->resident_direct.begin()->second.graph_identity;
    return capsule_worker_delta::Encode(delta, &payload) &&
           WriteGenerationAdviceBounded(
               state.path + ".chunk-paged-worker-delta", payload,
               payload.capacity(), kTypedResidentBudget);
  }
  if (!CaptureResidentDelta(resident_delta_base, GenerationStagingDirectory(),
                            "pending", &payload) ||
      payload.size() > 2 * 1024 * 1024) {
    RecordStatCounter("capsule.worker.delta_stage_capture_refused");
    return false;
  }
  size_t owned = payload.capacity();
  auto charge = [&](size_t amount) {
    if (amount > kLimit - owned)
      return false;
    owned += amount;
    return true;
  };
  if (owned > kLimit || !charge(state.total) || !charge(state.root_bytes) ||
      !charge(state.values->size_bytes()))
    return false;
  const bool staged = WriteGenerationAdviceBounded(
      state.path + ".chunk-paged-worker-delta", payload, owned, kLimit);
  RecordStatCounter(staged ? "capsule.worker.delta_stage_written"
                           : "capsule.worker.delta_stage_write_refused");
  return staged;
}

std::optional<capsule_admission::CaptureSummary> Store::SummarizeAdmission()
    const {
  constexpr size_t kCount = 8192;
  using BoundaryEntry = std::pair<const Record*, const Boundary*>;
  struct Scratch {
    std::array<View, kCount> facts, preparations;
    std::array<BoundaryEntry, kCount> boundaries;
  };
  constexpr size_t kScratchCapacity = sizeof(Scratch) + 512;
  static_assert(kScratchCapacity < capsule_admission::kMiB);
  capsule_admission::CaptureSummary result;
  const auto graph_trace = [&](std::string_view action_wire, size_t sources) {
    const bool compact = action_wire.substr(0, 19) == "aggregate-action-v3";
    if (!compact && action_wire.substr(0, 19) != "aggregate-action-v2")
      return false;
    action_wire.remove_prefix(19);
    std::string_view proof, trace, definitions;
    if (!ConsumeGraphStringView(&action_wire, &proof) || proof.empty() ||
        !ConsumeGraphStringView(&action_wire, &trace) || trace.empty() ||
        !ConsumeGraphStringView(&action_wire, &definitions) ||
        trace.size() > capsule_admission::kAcceptedLimit)
      return false;
    result.graph_trace_bytes = trace.size();
    if (compact) {
      if (trace.substr(0, 4) != "ACT1")
        return false;
      trace.remove_prefix(4);
      std::string_view context;
      if (!ConsumeGraphStringView(&trace, &context) || context.empty() ||
          trace.size() != sources + 2 ||
          std::any_of(trace.begin(), trace.end(),
                      [](unsigned char state) { return state > 2; }))
        return false;
      result.graph_observations = 4 + sources * 6;
    } else {
      while (!trace.empty()) {
        std::string_view record;
        if (++result.graph_observations > 200000 ||
            !ConsumeGraphStringView(&trace, &record) || record.empty())
          return false;
      }
      if (result.graph_observations != 4 + sources * 6)
        return false;
    }
    return true;
  };
  if (impl_->reachable.empty()) {
    const bool reference = impl_->admission_reference_staged &&
                           impl_->retained_bounded_aggregate &&
                           impl_->paged_graph;
    const auto& graph =
        reference ? impl_->paged_graph : impl_->staged_paged_graph;
    const auto& roots = reference
                            ? impl_->retained_bounded_aggregate->paged_roots
                            : impl_->staged_paged_roots;
    if (!graph && impl_->retained_direct.empty())
      return result;
    if (!graph && !impl_->retained_direct.empty()) {
      using namespace capsule_arena;
      if (impl_->retained_direct.size() != 1 || impl_->typed_staged_roots != 1)
        return {};
      const auto& entry = *impl_->retained_direct.begin();
      const auto& lease = entry.second;
      const auto& page = lease.root.page;
      if (!lease.arena || impl_->typed_staged_target.empty() ||
          impl_->typed_staged_target != entry.first ||
          page->node_count() != 3 || page->edge_count() != 2 ||
          page->boundary_count())
        return {};
      SnapshotHandle root{page.get(), lease.root.ordinal}, action, source;
      const auto next = [&](SnapshotHandle from, SnapshotHandle* to) {
        size_t count = 0;
        return NodeView(from).VisitEdges([&](const NodeEdgeView& edge) {
          if (++count != 1 || edge.kind || edge.boundary || edge.contract ||
              edge.snapshot_target.owner != page.get() ||
              edge.spelling != NodeView(edge.snapshot_target).name(0))
            return false;
          *to = edge.snapshot_target;
          return true;
        }) && count == 1;
      };
      if (NodeView(root).name(0) != impl_->typed_staged_target ||
          !next(root, &action) || !next(action, &source) ||
          root.ordinal == action.ordinal || root.ordinal == source.ordinal ||
          action.ordinal == source.ordinal ||
          page->NodeField(root.ordinal, 11) ||
          page->NodeField(source.ordinal, 11) ||
          !page->NodeField(action.ordinal, 21) ||
          !page->NodeField(action.ordinal, 22) ||
          !graph_trace(
              page->atoms()->Get(RuleId{page->NodeField(action.ordinal, 11)}),
              1))
        return {};
      result.graph_nodes = 3;
      result.graph_edges = 2;
      result.graph_roots = result.graph_actions = 1;
      return result;
    }
    if (!graph || (!impl_->admission_graph_staged && !reference) ||
        !impl_->retained_direct.empty() || roots.size() != 1 ||
        graph->node_count() < 3 || graph->node_count() > 12000 ||
        graph->boundary_count() ||
        graph->edge_count() + 1 != graph->node_count())
      return {};
    if (GenerationAdviceStagedCapacity() >
        capsule_admission::kDraftLimit - graph->node_count() - 512)
      return {};
    try {
      auto charge =
          GenerationDraftBudget()->ReserveExact(graph->node_count() + 512);
      if (!charge)
        return {};
      std::vector<uint8_t> seen(graph->node_count());
      const auto root_ordinal = roots.front().second;
      const auto root_ref = graph->RefAt(root_ordinal);
      const auto* root = root_ref ? graph->Node(*root_ref) : nullptr;
      if (!root || root->names[0] != roots.front().first || root->rule ||
          root->edge_count != 1)
        return {};
      const auto* root_edge = graph->Edge(root->edge_begin);
      if (!root_edge || root_edge->kind || root_edge->boundary ||
          root_edge->contract || root_edge->target >= graph->node_count() ||
          root_edge->target == root_ordinal)
        return {};
      const auto action_ref = graph->RefAt(root_edge->target);
      const auto* action = action_ref ? graph->Node(*action_ref) : nullptr;
      if (!action || root_edge->spelling != action->names[0] || !action->rule ||
          !action->preparation || !action->emission ||
          action->edge_count != graph->node_count() - 2)
        return {};
      seen[root_ordinal] = seen[root_edge->target] = 1;
      for (size_t i = 0; i < action->edge_count; ++i) {
        const auto* edge = graph->Edge(action->edge_begin + i);
        if (!edge || edge->kind || edge->boundary || edge->contract ||
            edge->target >= seen.size() || seen[edge->target])
          return {};
        const auto ref = graph->RefAt(edge->target);
        const auto* source = ref ? graph->Node(*ref) : nullptr;
        if (!source || edge->spelling != source->names[0] || source->rule ||
            source->edge_count)
          return {};
        seen[edge->target] = 1;
      }
      if (!graph_trace(graph->atoms()->Get(action->rule), action->edge_count))
        return {};
      result.graph_nodes = graph->node_count();
      result.graph_edges = graph->edge_count();
      result.graph_roots = 1;
      result.graph_actions = 1;
      return result;
    } catch (const std::bad_alloc&) {
      return {};
    }
  }
  if (GenerationAdviceStagedCapacity() >
      capsule_admission::kDraftLimit - kScratchCapacity)
    return {};
  try {
    auto scratch_charge =
        GenerationDraftBudget()->ReserveExact(kScratchCapacity);
    if (!scratch_charge)
      return {};
    auto scratch = std::make_unique<Scratch>();
    size_t facts = 0, boundaries = 0, preparations = 0, operations = 0;
    for (const auto& name : impl_->reachable) {
      const auto record = impl_->checked.find(name);
      if (record == impl_->checked.end() || !record->second)
        return {};
      const auto& packet = *record->second;
      if (packet.producers.size() > kCount - result.packet_nodes ||
          packet.boundaries.size() > kCount - boundaries)
        return {};
      result.packet_nodes += packet.producers.size();
      for (const auto& boundary : packet.boundaries)
        scratch->boundaries[boundaries++] = {&packet, &boundary};
      for (const auto& producer : packet.producers) {
        if (producer.facts.size() > kCount - facts ||
            producer.operations.size() > kCount * 8 - operations ||
            (!producer.preparation.empty() && preparations == kCount))
          return {};
        operations += producer.operations.size();
        for (const auto& fact : producer.facts)
          scratch->facts[facts++] = fact;
        for (const auto& operation : producer.operations) {
          if (operation.kind != Operation::Kind::kChild &&
              operation.kind != Operation::Kind::kBoundary)
            continue;
          if (result.packet_edges == kCount)
            return {};
          ++result.packet_edges;
        }
        if (!producer.preparation.empty())
          scratch->preparations[preparations++] = producer.preparation;
      }
      const auto changed = impl_->changed.find(name);
      const auto previous = impl_->previous.find(name);
      if (changed == impl_->changed.end() && previous == impl_->previous.end())
        return {};
      const size_t bytes = changed != impl_->changed.end()
                               ? changed->second.size()
                               : previous->second.size();
      if (bytes > kLimit - result.record_wire_bytes)
        return {};
      result.record_wire_bytes += bytes;
    }
    std::sort(scratch->facts.begin(), scratch->facts.begin() + facts);
    result.facts =
        std::unique(scratch->facts.begin(), scratch->facts.begin() + facts) -
        scratch->facts.begin();
    std::sort(scratch->preparations.begin(),
              scratch->preparations.begin() + preparations);
    result.preparations =
        std::unique(scratch->preparations.begin(),
                    scratch->preparations.begin() + preparations) -
        scratch->preparations.begin();
    const auto key = [](const BoundaryEntry& entry) {
      return BoundaryKey(entry.first->effective_scope, *entry.second);
    };
    const auto begin = scratch->boundaries.begin();
    std::sort(begin, begin + boundaries,
              [&](const auto& a, const auto& b) { return key(a) < key(b); });
    result.boundaries = std::unique(begin, begin + boundaries,
                                    [&](const auto& a, const auto& b) {
                                      return key(a) == key(b);
                                    }) -
                        begin;
    return result;
  } catch (const std::bad_alloc&) {
    return {};
  }
}

bool Store::Save() {
  ReuseAttribution attribution("capsule.cost.save");
  auto& state = *impl_;
  state.admission_graph_staged = false;
  state.admission_reference_staged = false;
  state.typed_staged_target.clear();
  state.typed_staged_roots = 0;
  state.resident_removed.clear();
  state.resident_removed_complete = resident_acquisition;
  const auto note_eviction = [&](const std::string& name) {
    if (!state.resident_removed_complete)
      return;
    try {
      if (state.resident_removed.size() == 8192)
        state.resident_removed_complete = false;
      else
        state.resident_removed.push_back(name);
    } catch (const std::bad_alloc&) {
      state.resident_removed_complete = false;
    }
  };
  if (state.globals.size() > 16 * 1024 * 1024 ||
      state.identity.size() > Record::kLimit)
    return false;
  if (state.reachable.empty()) {
    for (const auto& entry : state.previous)
      note_eviction(entry.first);
    if (state.staged_paged_graph && !state.staged_paged_roots.empty()) {
      const bool bounded_fresh = g_flags.ArenaCapsules() &&
                                 BoundedAggregateEnabled() &&
                                 state.staged_paged_graph->node_count() > 3;
      bool staged = false;
      if (bounded_fresh) {
        staged = state.WriteBoundedPagedGraph();
      } else {
        std::string empty_index;
        AppendGraphString("arena-index-v2", &empty_index);
        staged = state.WritePagedGraph(state.staged_paged_graph->atoms(), {},
                                       empty_index);
      }
      if (!staged) {
        RecordStatCounter("capsule.paged.publish_refused");
      } else {
        state.admission_graph_staged = true;
        if (g_flags.capsule_arena_snapshot &&
            state.staged_paged_roots.size() <= kTypedRootLimit &&
            Current().aggregate_action_proofs.size() ==
                state.staged_paged_roots.size()) {
          state.typed_staged_target = state.staged_paged_graph->atoms()->Get(
              state.staged_paged_roots.front().first);
          state.typed_staged_roots =
              static_cast<uint32_t>(state.staged_paged_roots.size());
        }
      }
    }
    std::string root;
    for (const auto& value :
         {std::string("terminal-capsule-store-v2"), state.identity,
          std::string(), std::to_string(state.next), std::string("0"),
          std::string()})
      AppendGraphString(value, &root);
    if (state.retained_bounded_aggregate) {
      if (state.WriteBoundedPagedReference(root)) {
        state.admission_reference_staged = true;
        return true;
      }
      RecordStatCounter("capsule.paged.publish_refused");
    }
    Impl::PagedReferenceDraft draft;
    if (state.StageDirectReference(root, &draft)) {
      const bool saved = state.FinishSave(root, &draft);
      if (saved) {
        try {
          const auto& entry = *state.retained_direct.begin();
          state.typed_staged_target = entry.first;
          state.typed_staged_roots = entry.second.structural_roots;
          RecordStatCounter("capsule.component.reference_staged");
        } catch (const std::bad_alloc&) {
        }
      }
      return saved;
    }
    RecordStatCounter("capsule.store.empty_snapshot");
    return WriteGenerationAdvice(state.path, {root});
  }
  ReachableValues closure(*state.values);
  for (const auto& target : state.reachable) {
    auto found = state.checked.find(target);
    if (found == state.checked.end()) {
      auto packet = std::make_shared<Record>();
      if (!Record::Decode(state.previous.at(target), packet.get()))
        return false;
      found = state.checked.emplace(target, std::move(packet)).first;
    }
    closure.Packet(*found->second);
  }
  closure.Finish();
  RecordStatCounter("capsule.store.reachable_atoms", closure.ids.size());
  std::string arena;
  std::shared_ptr<const capsule_arena::AtomTable> arena_owner;
  if (g_flags.ArenaCapsules())
    arena_owner = state.values->FreezeArenaAtoms();
  std::string arena_index;
  if (arena_owner) {
    AppendGraphString("arena-index-v2", &arena_index);
    for (const auto& entry : state.arena_staged) {
      if (!state.reachable.count(entry.second))
        continue;
      const auto& k = entry.first;
      for (uint32_t value :
           {k.name.index, k.incoming.index, k.rule.index, k.inputs.index,
            k.candidates.index, k.used_rules, k.ownership, k.options})
        AppendGraphString(std::to_string(value), &arena_index);
      AppendGraphString(entry.second, &arena_index);
      if (arena_index.size() > 8 * 1024 * 1024) {
        arena_index.clear();
        break;
      }
    }
  }
  if (arena_owner && arena_owner->payload_bytes() <= 8 * 1024 * 1024)
    arena = arena_owner->Encode();
  const auto reachable_atoms = state.values->OrderedRecords(closure.ids);
  if (g_flags.capsule_offset_snapshot) {
    ReuseAttribution native_cost("capsule.cost.offset_compile");
    OffsetSnapshot::Builder builder;
    bool valid = true;
    for (const auto* atom : reachable_atoms)
      valid &= builder.Add(false, atom->first, atom->second);
    for (const auto& name : state.reachable) {
      const auto changed = state.changed.find(name);
      valid &=
          builder.Add(true, name,
                      changed == state.changed.end() ? state.previous.at(name)
                                                     : View(changed->second));
    }
    OffsetSnapshot::Bundle bundle;
    const std::string prefix = fs::path(state.path).filename().string() +
                               ".chunk-n-" + std::to_string(state.next++);
    if (!valid || !builder.Finish(prefix, &bundle))
      return false;
    // Checked exact round trips precede publication. This is an intentionally
    // full compile experiment; its cost is charged, never hidden as a hit.
    auto checked = OffsetSnapshot::Open(
        bundle.directory, [&](const std::string& name, std::string* bytes) {
          for (const auto& page : bundle.pages)
            if (page.first == name) {
              *bytes = page.second;
              return true;
            }
          return false;
        });
    const std::string safety =
        g_flags.ArenaCapsules() ? state.safety.Encode() : std::string();
    size_t remaining = kLimit;
    auto charge = [&](size_t size) {
      if (size > remaining)
        return false;
      remaining -= size;
      return true;
    };
    if (!checked || !charge(state.globals.size()) || !charge(safety.size()) ||
        !charge(arena.size()) || !charge(arena_index.size()) ||
        !charge(checked->size_bytes()))
      return false;
    for (const auto& name : state.reachable) {
      const auto changed = state.changed.find(name);
      const View expected = changed == state.changed.end()
                                ? state.previous.at(name)
                                : View(changed->second);
      std::string bytes;
      if (!checked->Root(name, &bytes) || bytes != expected)
        return false;
    }
    for (const auto* atom : reachable_atoms) {
      std::string bytes;
      bool present = false;
      valid &= checked->Atom(atom->first, &bytes, &present) && present &&
               bytes == atom->second;
    }
    if (!valid)
      return false;
    if (!charge(arena.size()))
      return false;
    state.global_name = prefix + "-globals";
    auto write = [&](const std::string& name, View bytes) {
      RecordStatCounter("capsule.offset.published_bytes", bytes.size());
      return WriteGenerationAdvice(
          (fs::path(state.path).parent_path() / name).string(), {bytes});
    };
    if (!write(state.global_name, state.globals))
      return false;
    for (const auto& page : bundle.pages)
      if (!write(page.first, page.second))
        return false;
    const std::string directory_name = prefix + "-index";
    if (!write(directory_name, bundle.directory))
      return false;
    const std::string safety_name = safety.empty() ? "" : prefix + "-safety";
    if (!safety.empty() && !write(safety_name, safety))
      return false;
    const std::string arena_name = arena.empty() ? "" : prefix + "-atoms";
    const std::string index_name =
        arena_index.empty() ? "" : prefix + "-tuples";
    if ((!arena.empty() && !write(arena_name, arena)) ||
        (!arena_index.empty() && !write(index_name, arena_index)))
      return false;
    if (!state.WritePagedGraph(arena_owner, arena, arena_index))
      RecordStatCounter("capsule.paged.publish_refused");
    std::string root;
    for (const auto& field :
         {std::string("terminal-capsule-offset-store-v2"), state.identity,
          state.global_name, directory_name, std::to_string(state.next),
          safety_name, arena_name, index_name})
      AppendGraphString(field, &root);
    return WriteGenerationAdvice(state.path, {root});
  }
  struct Item {
    std::string kind, name;
    View bytes;
  };
  std::vector<Item> delta;
  for (const auto* atom : reachable_atoms) {
    const auto& id = atom->first;
    if (!state.valid || !state.values->PreviouslyLoaded(id) ||
        state.values->ResidentDeltaValue(id))
      delta.push_back({"v", id, atom->second});
  }
  for (const auto& entry : state.changed)
    delta.push_back({"r", entry.first, entry.second});
  if (resident_acquisition && resident_store) {
    for (const auto& name : state.reachable) {
      if (!state.changed.count(name) &&
          resident_store->impl_->resident_delta_roots.count(name))
        delta.push_back({"r", name, state.previous.at(name)});
    }
    for (const auto& name : resident_store->impl_->resident_tombstones)
      if (!state.changed.count(name) && !state.previous.count(name))
        delta.push_back({"d", name, {}});
  }
  for (const auto& entry : state.previous)
    if (!state.reachable.count(entry.first)) {
      delta.push_back({"d", entry.first, {}});
      RecordStatCounter("capsule.store.deleted_roots");
      note_eviction(entry.first);
    }
  const std::string safety =
      g_flags.ArenaCapsules() ? state.safety.Encode() : std::string();
  if (!safety.empty())
    delta.push_back({"s", "safety-v1", safety});
  if (g_flags.ArenaCapsules())
    delta.push_back({"a", "atoms-v1", arena});
  if (g_flags.ArenaCapsules())
    delta.push_back({"i", "arena-index-v1", arena_index});
  size_t delta_bytes = 0;
  for (const auto& item : delta)
    delta_bytes += item.kind.size() + item.name.size() + item.bytes.size() + 24;
  // Compact logical objects, not buckets, at a predeclared bounded cadence.
  bool compact = state.segments.size() >= kSegmentLimit - 1 ||
                 delta_bytes > kLimit - state.total;
  if (compact) {
    delta.clear();
    for (const auto* atom : reachable_atoms)
      delta.push_back({"v", atom->first, atom->second});
    for (const auto& name : state.reachable) {
      const auto changed = state.changed.find(name);
      delta.push_back({"r", name,
                       changed == state.changed.end() ? state.previous.at(name)
                                                      : View(changed->second)});
    }
    if (!safety.empty())
      delta.push_back({"s", "safety-v1", safety});
    if (g_flags.ArenaCapsules()) {
      delta.push_back({"a", "atoms-v1", arena});
      delta.push_back({"i", "arena-index-v1", arena_index});
    }
    RecordStatCounter("capsule.store.compactions");
  }
  std::vector<std::string> chunks;
  std::string chunk;
  AppendGraphString("terminal-capsule-segment-v1", &chunk);
  size_t payload_bytes = 0;
  for (const auto& item : delta) {
    const size_t size =
        item.kind.size() + item.name.size() + item.bytes.size() + 24;
    if (size > 16 * 1024 * 1024 - 64)
      return false;
    if (size > 16 * 1024 * 1024 - chunk.size()) {
      payload_bytes += chunk.size();
      chunks.push_back(std::move(chunk));
      chunk.clear();
      AppendGraphString("terminal-capsule-segment-v1", &chunk);
    }
    AppendGraphString(item.kind, &chunk);
    AppendGraphString(item.name, &chunk);
    AppendGraphString(item.bytes, &chunk);
    RecordStatCounter("capsule.store.logical_delta_bytes", size);
  }
  if (!delta.empty()) {
    payload_bytes += chunk.size();
    chunks.push_back(std::move(chunk));
  }
  if ((compact ? 0 : state.segments.size()) + chunks.size() > kSegmentLimit ||
      payload_bytes > kLimit - (compact ? 0 : state.total))
    return false;
  std::vector<std::string> names;
  auto retain = [&](const Impl::Segment& segment) {
    const auto path =
        (fs::path(state.path).parent_path() / segment.name).string();
    if (!RetainCheckedGenerationAdvice(path, segment.source, segment.identity,
                                       segment.bytes) &&
        !WriteGenerationAdvice(path, {*segment.bytes}))
      return false;
    return true;
  };
  if (state.valid && state.global_segment) {
    if (!retain(*state.global_segment))
      return false;
  } else {
    state.global_name = fs::path(state.path).filename().string() + ".chunk-g-" +
                        GraphDigest(state.globals);
    if (!WriteGenerationAdvice(
            (fs::path(state.path).parent_path() / state.global_name).string(),
            {state.globals}))
      return false;
  }
  if (!compact)
    for (const auto& segment : state.segments) {
      if (!retain(segment))
        return false;
      names.push_back(segment.name);
    }
  for (const auto& bytes : chunks) {
    const auto name = fs::path(state.path).filename().string() + ".chunk-s-" +
                      std::to_string(state.next++);
    if (!WriteGenerationAdvice(
            (fs::path(state.path).parent_path() / name).string(), {bytes}))
      return false;
    names.push_back(name);
    RecordStatCounter("capsule.store.physical_encoded_bytes", bytes.size());
  }
  if (!Current().mixed_selection_demand &&
      !state.WritePagedGraph(arena_owner, arena, arena_index))
    RecordStatCounter("capsule.paged.publish_refused");
  std::string root;
  for (View value : {View("terminal-capsule-store-v2"), View(state.identity),
                     View(state.global_name)})
    AppendGraphString(value, &root);
  AppendGraphString(std::to_string(state.next), &root);
  AppendGraphString(std::to_string(state.reachable.size()), &root);
  List(names, &root);
  RecordStatCounter("capsule.store.physical_encoded_bytes", root.size());
  Impl::PagedReferenceDraft paged_reference;
  if (Current().mixed_selection_demand && !state.retained_direct.empty()) {
    RecordStatCounter(state.StageDirectReference(root, &paged_reference)
                          ? "capsule.mixed.reference_staged"
                          : "capsule.mixed.reference_refused");
  } else if (Current().mixed_selection_demand && state.staged_paged_graph) {
    std::string empty_index;
    AppendGraphString("arena-index-v2", &empty_index);
    RecordStatCounter(state.WritePagedGraph(state.staged_paged_graph->atoms(),
                                            {}, empty_index)
                          ? "capsule.mixed.typed_page_staged"
                          : "capsule.mixed.typed_page_refused");
  }
  return state.FinishSave(root, &paged_reference);
}
}  // namespace graph_capsule

namespace graph_capsule {
Session& Current() {
  return SessionService<Session>();
}
bool Enabled() {
  return g_flags.generate_ninja && !g_flags.import_root &&
         g_flags.GraphOptimizationEnabled("graph_capsules") &&
         Current().enabled;
}
bool AggregateCaptureConfigured() {
  return g_flags.ArenaCapsules() &&
         (g_flags.capsule_arena_snapshot || g_flags.capsule_full_context) &&
         g_flags.graph_capsules == Flags::IncrementalEmission::kReuse &&
         (g_flags.capsule_validation == Flags::CapsuleValidation::kScan ||
          (g_flags.capsule_arena_snapshot &&
           g_flags.capsule_validation == Flags::CapsuleValidation::kJournal));
}
bool AggregateCaptureActive() {
  return Enabled() && !Current().aggregate_actions.empty();
}
static bool AggregateBudgetAvailable(const Session& state) {
  if (state.all_nodes.size() <= 3 || !BoundedAggregateEnabled() ||
      (state.values && state.values->ArenaCapacityWritable()))
    return true;
  RecordStatCounter("capsule.paged.aggregate_early_budget_refusals");
  return false;
}

// The only scoped aggregate currently admitted is one exact simple action
// beneath an unscoped root, with one inert leaf and no other scoped rule.
static bool ScopedAggregateNodes(const std::vector<DepNode*>& nodes,
                                 const std::vector<DepNode*>& roots,
                                 Evaluator* evaluator) {
  if (!evaluator || !g_flags.capsule_arena_snapshot || nodes.size() != 3 ||
      roots.size() != 1 || !roots[0] || roots[0]->rule_vars ||
      roots[0]->deps.size() != 1 || evaluator->rule_vars().size() != 1)
    return false;
  const DepNode* action = roots[0]->deps[0].second;
  if (!action || action == roots[0] || action->cmds.empty() ||
      action->deps.size() != 1 || !action->rule_vars)
    return false;
  const DepNode* leaf = action->deps[0].second;
  if (!leaf || leaf == action || leaf == roots[0] || !leaf->cmds.empty() ||
      !leaf->deps.empty())
    return false;
  const auto exact = evaluator->rule_vars().find(action->output);
  if (exact == evaluator->rule_vars().end() ||
      action->output.str().find('%') != std::string::npos ||
      !resolved_graph::BoundedDirectScope(exact->second) ||
      !resolved_graph::BoundedDirectScope(action->rule_vars) ||
      (leaf->rule_vars && !resolved_graph::BoundedDirectScope(leaf->rule_vars)))
    return false;
  auto charge = GenerationDraftBudget()->ReserveExact(256 * 1024);
  if (!charge)
    return false;
  std::string expected, actual, leaf_scope;
  return resolved_graph::ScopeIdentity(exact->second, &expected) &&
         resolved_graph::ScopeIdentity(action->rule_vars, &actual) &&
         expected == actual &&
         (!leaf->rule_vars ||
          (resolved_graph::ScopeIdentity(leaf->rule_vars, &leaf_scope) &&
           expected == leaf_scope));
}
static bool AggregateNodeEligible(const DepNode* node, bool scoped) {
  return node && !node->capsule && (!node->rule_vars || scoped) &&
         !node->double_colon && !node->runtime_inputs &&
         node->wait_groups.empty() && node->implicit_outputs.empty() &&
         node->implicit_inputs.empty() && !node->vpath_provider.IsValid() &&
         !node->output_pattern.IsValid() &&
         node->output == node->lexical_output;
}

static bool PureAggregateProducer(const DepNode& node, Evaluator* evaluator) {
  bool pure = false;
  return CurrentProducerSafety(node.cmds, node.rule_vars, node.lexical_output,
                               !node.actual_inputs.empty() ||
                                   !node.actual_order_only_inputs.empty(),
                               node.export_all_variables, evaluator,
                               &pure) == ProducerSafety::kSafe &&
         pure;
}

void PrepareAggregateCapture() {
  auto& state = Current();
  state.aggregate_actions.clear();
  const bool island = !state.aggregate_island_roots.empty();
  const auto& nodes = island ? state.aggregate_island_nodes : state.all_nodes;
  const auto& roots =
      island ? state.aggregate_island_roots : state.demand_roots;
  if (!AggregateCaptureConfigured() || !Enabled() || !state.evaluator ||
      (!island && !state.resolutions.empty()) || roots.empty() ||
      nodes.empty() || nodes.size() > 12000 ||
      (!island && !state.evaluator->vpaths().empty()) ||
      state.evaluator->current_scope() ||
      state.evaluator->recipe_snapshot_epoch() != state.recipe_epoch ||
      FilesystemEffectsActive())
    return;
  const bool any_scope =
      std::any_of(nodes.begin(), nodes.end(),
                  [](const DepNode* node) { return node && node->rule_vars; });
  const bool scoped = any_scope && !island &&
                      ScopedAggregateNodes(nodes, roots, state.evaluator);
  if (any_scope && !scoped)
    return;
  if (!AggregateBudgetAvailable(state))
    return;
  const uint64_t epoch = FilesystemObservationEpoch();
  std::set<const DepNode*> actions;
  for (const DepNode* node : nodes) {
    if (!AggregateNodeEligible(node, scoped) ||
        !PureAggregateProducer(*node, state.evaluator))
      return;
    if (!node->cmds.empty()) {
      actions.insert(node);
      if (actions.size() >
          (g_flags.capsule_arena_snapshot ? kTypedRootLimit : 1))
        return;
    }
  }
  if (epoch == FilesystemObservationEpoch() && !FilesystemEffectsActive())
    state.aggregate_actions = std::move(actions);
}
bool Capturing(const DepNode* node) {
  return Enabled() && (Current().resolutions.count(node) ||
                       Current().aggregate_actions.count(node));
}
void SetInvocation(std::string bytes, std::string model_bytes) {
  if (g_flags.GraphOptimizationEnabled("graph_capsules")) {
    Current().invocation = std::move(bytes);
    Current().model_invocation = std::move(model_bytes);
  }
}
}  // namespace graph_capsule

namespace graph_capsule {
void Store::Forget(std::string_view target) {
  const auto checked = impl_->checked.find(target);
  if (checked != impl_->checked.end()) {
    if (impl_->fact_program) {
      const auto root = impl_->fact_program->roots.find(checked->second.get());
      if (root != impl_->fact_program->roots.end() &&
          root->second < impl_->refused_fact_roots.size())
        impl_->refused_fact_roots[root->second] = true;
    }
    impl_->ForgetCurrentTrace(checked->second.get());
  }
  const auto found = impl_->reachable.find(target);
  if (found != impl_->reachable.end())
    impl_->reachable.erase(found);
  const auto changed = impl_->changed.find(std::string(target));
  if (changed != impl_->changed.end())
    impl_->changed.erase(changed);
}

std::string Interface(const DepNode& node,
                      bool complete,
                      std::string_view edge) {
  auto& state = Current();
  std::string basic;
  if (!resolved_graph::ChildInterface(node, &basic, nullptr,
                                      complete ? nullptr : state.values.get()))
    return {};
  if (!complete)
    return basic;
  // The boundary remains an ordinary live producer. Its own scope, recipe,
  // descendants and effects are evaluated there; the cached parent consumes
  // only its producer/alias flags and file-vs-directory classification.
  // Including the child's mutable full scope here would require replaying
  // unrelated recipe inspection before an otherwise valid parent can run.
  auto kind = [](const std::string& path) {
    struct stat metadata;
    if (!ObserveFile(path.c_str(), &metadata))
      return errno == ENOENT || errno == ENOTDIR ? std::string("missing")
                                                 : std::string("unsupported");
    return S_ISREG(metadata.st_mode)   ? std::string("regular")
           : S_ISDIR(metadata.st_mode) ? std::string("directory")
                                       : std::string("unsupported");
  };
  const std::string output_kind = kind(node.output.str());
  const std::string provider_kind = node.vpath_provider.IsValid()
                                        ? kind(node.vpath_provider.str())
                                        : "absent";
  if (output_kind == "unsupported" || provider_kind == "unsupported")
    return {};
  std::string alias;
  std::string path(edge.empty() ? node.output.str() : std::string(edge));
  if (!path.empty() && path.back() == '/') {
    while (!path.empty() && path.back() == '/')
      path.pop_back();
    alias = !path.empty() && state.output_names.count(path) &&
                    output_kind == "directory"
                ? "alias"
                : "distinct";
  }
  std::string bytes;
  for (const auto& field : {std::string("terminal-boundary-consumption-v3"),
                            basic, output_kind, provider_kind, alias})
    AppendGraphString(field, &bytes);
  for (Symbol output : node.implicit_outputs)
    AppendGraphString(output.str(), &bytes);
  return bytes;
}

// Capture an advisory graph from a complete, simple live demand. This does not
// create recipe, fact or ownership authority and cannot authorize replay.
template <class T, size_t kItems>
class AggregateDraftPages {
 public:
  static_assert(kItems > 0 && kItems <= (2 * 1024 * 1024) / sizeof(T));
  explicit AggregateDraftPages(std::pmr::memory_resource* resource)
      : pages_(resource) {}
  void push_back(const T& value) {
    if (pages_.empty() || pages_.back().size() == kItems) {
      pages_.emplace_back();
      pages_.back().reserve(kItems);
    }
    pages_.back().push_back(value);
    ++size_;
  }
  size_t size() const { return size_; }
  size_t page_count() const { return pages_.size(); }
  size_t capacity() const {
    size_t total = 0;
    for (const auto& page : pages_)
      total += page.capacity();
    return total;
  }
  const T& operator[](size_t index) const {
    return pages_[index / kItems][index % kItems];
  }
  const auto& pages() const { return pages_; }

 private:
  std::pmr::vector<std::pmr::vector<T>> pages_;
  size_t size_ = 0;
};

static void SortAndDeduplicateRoots(capsule_arena::PagedRootIndex& roots) {
  std::sort(roots.begin(), roots.end(),
            [](const auto& left, const auto& right) {
              return left.first.index < right.first.index;
            });
  roots.erase(std::unique(roots.begin(), roots.end()), roots.end());
}

static void CaptureAggregateStructure(Session& state) try {
  using namespace capsule_arena;
  constexpr size_t kNodeLimit = 12000;
  constexpr size_t kProjectionLimit = 8 * 1024 * 1024;
  const bool island = !state.aggregate_island_roots.empty();
  const auto& nodes = island ? state.aggregate_island_nodes : state.all_nodes;
  const auto& demand =
      island ? state.aggregate_island_roots : state.demand_roots;
  if (!g_flags.ArenaCapsules() ||
      (island ? state.aggregate_action_proofs.size() != 1
              : !state.resolutions.empty()) ||
      demand.empty() || nodes.empty() || nodes.size() > kNodeLimit ||
      !state.evaluator || (!island && !state.evaluator->vpaths().empty()) ||
      state.evaluator->recipe_snapshot_epoch() != state.recipe_epoch ||
      FilesystemEffectsActive())
    return;
  if (!AggregateBudgetAvailable(state))
    return;
  const bool bounded = BoundedAggregateEnabled();
  auto scratch =
      bounded ? GenerationDraftBudget()->ReserveExact(4096) : nullptr;
  if (bounded && !scratch)
    return;
  auto scratch_resource =
      bounded ? MappedReservationMemoryResource::Create(scratch) : nullptr;
  auto* memory = scratch_resource ? scratch_resource.get()
                                  : std::pmr::get_default_resource();
  struct ScratchPeak {
    std::shared_ptr<MappedReservationMemoryResource> resource;
    ~ScratchPeak() {
      if (resource) {
        RecordStatMaximum("capsule.paged.capture_scratch_peak_requested_bytes",
                          resource->peak_requested_bytes());
        RecordStatMaximum("capsule.paged.capture_scratch_mapped_bytes",
                          resource->mapped_bytes());
      }
    }
  } scratch_peak{scratch_resource};
  RecordStatCounter("capsule.paged.aggregate_structure_attempts");
  const uint64_t epoch = FilesystemObservationEpoch();
  const bool any_scope =
      std::any_of(nodes.begin(), nodes.end(),
                  [](const DepNode* node) { return node && node->rule_vars; });
  const bool scoped = any_scope && !island &&
                      ScopedAggregateNodes(nodes, demand, state.evaluator);
  if (any_scope && !scoped)
    return;
  std::pmr::map<const DepNode*, uint32_t> ordinals(memory);
  size_t edge_count = 0;
  for (const DepNode* node : nodes) {
    if (!AggregateNodeEligible(node, scoped) ||
        node->actual_inputs.size() != node->deps.size() ||
        node->actual_order_only_inputs.size() != node->order_onlys.size() ||
        node->actual_validations.size() != node->validations.size() ||
        !ordinals.emplace(node, static_cast<uint32_t>(ordinals.size())).second)
      return;
    for (const auto* edges :
         {&node->deps, &node->order_onlys, &node->validations}) {
      if (edges->size() > kNodeLimit * 8 - edge_count)
        return;
      edge_count += edges->size();
    }
    if (!PureAggregateProducer(*node, state.evaluator))
      return;
  }
  std::pmr::vector<uint8_t> reachable(nodes.size(), memory);
  std::pmr::vector<std::pair<const DepNode*, bool>> pending(memory);
  for (const DepNode* root : demand)
    pending.emplace_back(root, false);
  while (!pending.empty()) {
    const auto [node, exit] = pending.back();
    pending.pop_back();
    const auto found = ordinals.find(node);
    if (found == ordinals.end())
      return;
    auto& color = reachable[found->second];
    if (exit) {
      color = 2;
      continue;
    }
    if (color == 1)
      return;
    if (color == 2)
      continue;
    color = 1;
    if (pending.size() >= kNodeLimit * 8)
      return;
    pending.emplace_back(node, true);
    for (const auto* edges :
         {&node->deps, &node->order_onlys, &node->validations})
      for (const auto& edge : *edges) {
        if (!edge.second || pending.size() >= kNodeLimit * 8)
          return;
        pending.emplace_back(edge.second, false);
      }
  }
  if (std::find(reachable.begin(), reachable.end(), 0) != reachable.end())
    return;
  RecordStatCounter("capsule.paged.aggregate_structure_reachable");
  std::string empty_scope;
  if (!resolved_graph::ScopeIdentity(nullptr, &empty_scope))
    return;
  const auto canonical = state.values->ArenaScope(nullptr, true);
  if (!canonical)
    return;
  auto& atoms = state.values->ArenaAtoms();
  const auto scope = atoms.Intern<ScopeId>(empty_scope);
  AggregateDraftPages<GraphNode, GraphPages::kPageNodes> headers(memory);
  AggregateDraftPages<GraphEdge, GraphPages::kPageEdges> edges(memory);
  std::pmr::string launch_environment_id(memory);
  size_t action_count = 0;
  size_t projection = 0;
  auto charge = [&](size_t bytes) {
    if (bytes > kProjectionLimit - projection) {
      RecordStatCounter("capsule.paged.aggregate_projection_refusals");
      RecordStatCounter("capsule.paged.aggregate_projection_bytes", projection);
      return false;
    }
    projection += bytes;
    return true;
  };
  for (const DepNode* live : nodes) {
    if (live->output.str().size() > kProjectionLimit / 4 || !charge(512) ||
        !charge(live->output.str().size() * 4))
      return;
    GraphNode node;
    node.names[0] = node.names[1] = atoms.Intern<NameId>(live->output.str());
    if (live->loc.filename)
      node.file = atoms.Intern<NameId>(live->loc.filename);
    if (live->rule_loc.filename)
      node.rule_file = atoms.Intern<NameId>(live->rule_loc.filename);
    node.line = static_cast<uint32_t>(live->loc.lineno);
    node.rule_line = static_cast<uint32_t>(live->rule_loc.lineno);
    node.flags = NodeView(live).flags();
    node.scope = scope;
    node.canonical_scope = *canonical;
    if (scoped && live->rule_vars) {
      if (!state.values->ArenaCapacityWritable()) {
        RecordStatCounter("capsule.aggregate.scoped_capture_owner_refused");
        return;
      }
      auto scope_charge = GenerationDraftBudget()->ReserveExact(128 * 1024);
      if (!scope_charge) {
        RecordStatCounter("capsule.aggregate.scoped_capture_scratch_refused");
        return;
      }
      std::string scope_bytes;
      if (!resolved_graph::ScopeIdentity(live->rule_vars, &scope_bytes) ||
          scope_bytes.size() > 32 * 1024 || !charge(scope_bytes.size())) {
        RecordStatCounter("capsule.aggregate.scoped_capture_identity_refused");
        return;
      }
      node.scope = atoms.Intern<ScopeId>(scope_bytes);
      const auto typed = state.values->ArenaScope(live->rule_vars, true);
      if (!node.scope || !typed) {
        RecordStatCounter("capsule.aggregate.scoped_capture_atom_refused");
        return;
      }
      node.canonical_scope = *typed;
    }
    if (!live->cmds.empty()) {
      RecordStatCounter("capsule.paged.aggregate_structure_action");
      const auto preparation = state.preparations.find(live);
      const auto emission = state.emissions.find(live);
      if (state.aggregate_actions.count(live))
        RecordStatCounter("capsule.paged.aggregate_action_eligible");
      if (preparation != state.preparations.end())
        RecordStatCounter("capsule.paged.aggregate_action_prepared");
      if (emission != state.emissions.end())
        RecordStatCounter("capsule.paged.aggregate_action_emitted");
      if (!state.aggregate_actions.count(live) ||
          preparation == state.preparations.end() ||
          emission == state.emissions.end() ||
          emission->second.target != live->output.str() ||
          emission->second.launch_environment_id.empty() ||
          !charge(preparation->second.encoded.size()) ||
          !charge(preparation->second.definitions.size()))
        return;
      if (launch_environment_id.empty())
        launch_environment_id.assign(emission->second.launch_environment_id);
      else if (std::string_view(launch_environment_id) !=
               std::string_view(emission->second.launch_environment_id))
        return;
      const auto size = emission->second.EncodedSize(
          kCapsuleEmissionKey, EmissionCache::kRecordLimit);
      if (!size) {
        RecordStatCounter("capsule.paged.aggregate_emission_oversize");
        return;
      }
      if (!charge(*size))
        return;
      const auto encoded_emission =
          emission->second.EncodePmr(kCapsuleEmissionKey, memory);
      node.preparation =
          atoms.Intern<PreparedTemplateId>(preparation->second.encoded);
      node.emission = atoms.Intern<ExprId>(encoded_emission);
      const auto proof = state.aggregate_action_proofs.find(live);
      std::pmr::string action(proof == state.aggregate_action_proofs.end()
                                  ? "aggregate-action-v1"
                                  : "aggregate-action-v2",
                              memory);
      if (proof != state.aggregate_action_proofs.end()) {
        const auto trace = state.aggregate_action_traces.find(live);
        if (trace == state.aggregate_action_traces.end() ||
            !charge(proof->second.size()) || !charge(trace->second.size()))
          return;
        if (trace->second.compare(0, 4, "ACT1") == 0)
          action = "aggregate-action-v3";
        AppendGraphString(proof->second, &action);
        AppendGraphString(trace->second, &action);
      }
      AppendGraphString(preparation->second.definitions, &action);
      for (const Value* command : live->cmds) {
        if (!command)
          return;
        const auto identity = command->IncrementalIdentity();
        if (identity.empty() || !charge(identity.size() + 64))
          return;
        AppendGraphString(
            command->Location().filename ? command->Location().filename : "",
            &action);
        AppendGraphString(std::to_string(command->Location().lineno), &action);
        AppendGraphString(identity, &action);
      }
      node.rule = atoms.Intern<RuleId>(action);
      if (!node.preparation || !node.emission || !node.rule)
        return;
      ++action_count;
      RecordStatCounter("capsule.paged.aggregate_structure_action_encoded");
    }
    const std::vector<Symbol>* lists[] = {
        &live->implicit_outputs, &live->implicit_inputs, &live->actual_inputs,
        &live->actual_order_only_inputs, &live->actual_validations};
    for (size_t i = 0; i < 5; ++i) {
      std::pmr::string list(memory);
      for (Symbol value : *lists[i]) {
        if (!value.IsValid() || !charge(value.str().size() + 16))
          return;
        AppendGraphString(value.str(), &list);
      }
      std::pmr::string wrapped(memory);
      AppendGraphString(list, &wrapped);
      node.lists[i] = atoms.Intern<InputListId>(wrapped);
      if (!node.lists[i])
        return;
    }
    std::pmr::string shape("aggregate-structural-v1", memory);
    node.edge_begin = static_cast<uint32_t>(edges.size());
    uint8_t kind = 0;
    for (const auto* group :
         {&live->deps, &live->order_onlys, &live->validations}) {
      for (const auto& edge : *group) {
        const auto found = ordinals.find(edge.second);
        if (found == ordinals.end() || !charge(edge.first.str().size() + 64))
          return;
        const auto name = atoms.Intern<NameId>(edge.first.str());
        edges.push_back({name, found->second, kind, false, {}});
        AppendGraphString(edge.first.str(), &shape);
        AppendGraphString(std::to_string(kind), &shape);
        AppendGraphString(std::to_string(found->second), &shape);
      }
      ++kind;
    }
    node.edge_count = static_cast<uint32_t>(edges.size()) - node.edge_begin;
    node.shape = atoms.Intern<InputListId>(shape);
    if (!node.names[0] || !node.scope || !node.shape)
      return;
    headers.push_back(node);
  }
  RecordStatCounter("capsule.paged.aggregate_structure_nodes_encoded",
                    headers.size());
  RecordStatMaximum("capsule.paged.capture_node_draft_pages",
                    headers.page_count());
  RecordStatMaximum("capsule.paged.capture_edge_draft_pages",
                    edges.page_count());
  if (scoped && CurrentCapsuleDemandSafety().valid &&
      CurrentCapsuleDemandSafety().recipe_epoch ==
          state.evaluator->recipe_snapshot_epoch() &&
      CurrentCapsuleDemandSafety().effect_epoch ==
          FilesystemObservationEpoch()) {
    for (const DepNode* node : nodes) {
      if (node->cmds.empty() || !node->rule_vars)
        continue;
      auto charge = GenerationDraftBudget()->ReserveExact(4 * 1024 * 1024);
      std::string scope_bytes;
      if (charge &&
          resolved_graph::ScopeIdentity(node->rule_vars, &scope_bytes) &&
          state.store->HoldScopedSafetyCharge(charge)) {
        bool may_retain = false;
        const bool staged = StageScopedSafety(
            node->cmds, node->rule_vars, scope_bytes, node->lexical_output,
            node->export_all_variables, state.evaluator, &may_retain);
        if (!staged && !may_retain) {
          state.store->ReleaseScopedSafetyCharge(charge);
          RecordStatCounter("capsule.safety.scoped_stage_charge_released");
        }
      }
    }
  }
  state.store->StageSafetyBindings(atoms);
  const auto owner = state.values->FreezeArenaAtoms();
  if (!owner || !GraphPages::AdmissionBytes(headers.size(), edges.size(),
                                            owner->payload_bytes()))
    return;
  // Check construction together with its known old graph and atoms.
  constexpr size_t kConstructionBudget = 16 * 1024 * 1024;
  size_t held = 0;
  auto charge_construction = [&](size_t count, size_t unit) {
    if (unit && count > (kConstructionBudget - held) / unit)
      return false;
    held += count * unit;
    return true;
  };
  RecordStatMaximum("capsule.paged.atom_peak_requested_bytes",
                    owner->TrackedAllocationPeak());
  const auto owned_atoms = owner->OwnedCapacityBound(kConstructionBudget);
  const auto previous = state.store->PagedGraph();
  if (!owned_atoms || !charge_construction(*owned_atoms, 1) ||
      !charge_construction(headers.capacity(), sizeof(GraphNode)) ||
      !charge_construction(edges.capacity(), sizeof(GraphEdge)) ||
      !charge_construction(128 * 1024, 1))
    return;
  if (previous) {
    const auto graph_bytes =
        previous->OwnedCapacityBound(kConstructionBudget - held);
    if (!graph_bytes || !charge_construction(*graph_bytes, 1) ||
        !previous->atoms())
      return;
    const auto old_atoms =
        previous->atoms()->OwnedCapacityBound(kConstructionBudget - held);
    if (!old_atoms || !charge_construction(*old_atoms, 1))
      return;
  }
  const auto construction = GraphPages::ConstructionCapacityBound(
      headers.size(), edges.size(), kConstructionBudget - held);
  if (!construction || !charge_construction(*construction, 1))
    return;
  RecordStatCounter("capsule.paged.construction_checked_bytes", held);
  std::shared_ptr<ComponentSnapshot::Reservation> graph_charge;
  if (bounded && headers.size() > 3) {
    auto accepted = AcceptedBudget();
    if (!owner->MappedCapacityInBudget(accepted.get()) ||
        (previous &&
         (!previous->CapacityOwnerInBudget(accepted.get()) ||
          !previous->atoms()->MappedCapacityInBudget(accepted.get()))))
      return;
    graph_charge = accepted->ReserveExact(*construction);
    if (!graph_charge || !graph_charge->SealAgainstTransfer())
      return;
  }
  RecordStatCounter("capsule.paged.aggregate_structure_atom_owner");
  GraphPages::Builder builder(owner, 0, graph_charge,
                              graph_charge ? GraphChargeInBudget : nullptr);
  for (const auto& page : headers.pages())
    for (const auto& node : page)
      if (!builder.AddNode(node))
        return;
  for (const auto& page : edges.pages())
    for (const auto& edge : page)
      if (!builder.AddEdge(edge))
        return;
  auto graph = builder.Freeze(memory);
  if (!graph || epoch != FilesystemObservationEpoch() ||
      FilesystemEffectsActive())
    return;
  if (graph_charge) {
    const auto owned = graph->OwnedCapacityBound(graph_charge->bytes());
    if (owned)
      RecordStatMaximum("capsule.paged.graph_capacity_bound_bytes", *owned);
    if (!owned || !graph_charge->Reduce(*owned))
      return;
  }
  std::shared_ptr<ComponentSnapshot::Reservation> root_charge;
  if (bounded && headers.size() > 3) {
    if (state.demand_roots.size() >
        (SIZE_MAX - 512) / (2 * sizeof(PagedRootIndex::value_type)))
      return;
    const size_t reserve =
        state.demand_roots.size() * 2 * sizeof(PagedRootIndex::value_type) +
        512;
    root_charge = GenerationDraftBudget()->ReserveExact(reserve);
    if (!root_charge || !root_charge->SealAgainstTransfer())
      return;
  }
  PagedRootIndex roots;
  if (root_charge) {
    roots.reserve(demand.size());
    if (roots.capacity() >
        (root_charge->bytes() - 512) / sizeof(PagedRootIndex::value_type))
      return;
  }
  for (const DepNode* root : demand) {
    const auto found = ordinals.find(root);
    if (found == ordinals.end())
      return;
    roots.emplace_back(headers[found->second].names[0], found->second);
  }
  SortAndDeduplicateRoots(roots);
  if (root_charge &&
      !root_charge->Reduce(
          roots.capacity() * sizeof(PagedRootIndex::value_type) + 512))
    return;
  std::shared_ptr<ComponentSnapshot::Reservation> launch_charge;
  std::string owned_launch;
  if (bounded && headers.size() > 3 && !launch_environment_id.empty()) {
    if (launch_environment_id.size() > 512)
      return;
    const size_t reserve = launch_environment_id.size() * 2 + 512;
    launch_charge = GenerationDraftBudget()->ReserveExact(reserve);
    if (!launch_charge || !launch_charge->SealAgainstTransfer())
      return;
    owned_launch.reserve(launch_environment_id.size());
    owned_launch.assign(launch_environment_id);
    if (owned_launch.capacity() > reserve - 512 ||
        !launch_charge->Reduce(owned_launch.capacity() + 512))
      return;
  }
  state.store->StagePagedGraph(std::move(graph), launch_environment_id,
                               std::move(roots), std::move(root_charge),
                               std::move(owned_launch), launch_charge);
  RecordStatCounter("capsule.paged.aggregate_capture_nodes", headers.size());
  RecordStatCounter("capsule.paged.aggregate_capture_actions", action_count);
} catch (const std::bad_alloc&) {
  RecordStatCounter("capsule.paged.aggregate_budget_refused");
}

// Capture a bounded structural snapshot directly from the resolved live graph.
// This is advice only: facts, ownership and prepared effects still require
// request validation before this representation can become a consumer.
static void CapturePagedStructure(Session& state) {
  using namespace capsule_arena;
  if (!g_flags.ArenaCapsules() || state.resolutions.empty())
    return;
  // Do not publish a partial picture when any retained island is represented
  // by a facade. Combining old and new pages requires an ownership overlay.
  for (const DepNode* node : state.all_nodes)
    if (node->capsule && !node->capsule->invalidated)
      return;
  std::vector<const DepNode*> nodes;
  std::map<const DepNode*, uint32_t> ordinals;
  for (const DepNode* node : state.all_nodes) {
    if (node->capsule || !state.resolutions.count(node) ||
        !state.output_names.count(node->output.str()))
      continue;
    if (nodes.size() == Session::kCaptureNodes)
      return;
    ordinals.emplace(node, static_cast<uint32_t>(nodes.size()));
    nodes.push_back(node);
  }
  if (nodes.empty())
    return;
  RecordStatCounter("capsule.paged.capture_candidates", nodes.size());
  // Snapshot the existing namespace before adding optional structural atoms.
  // The paged writer handles namespaces beyond the legacy wire limit.
  auto base = state.values->FreezeArenaAtoms();
  if (!base || base->payload_bytes() > GraphPages::kLogicalBytesLimit)
    return;
  size_t projection = 0;
  std::string_view launch_environment_id;
  auto charge = [&](size_t bytes) {
    constexpr size_t kProjectionLimit = 1024 * 1024;
    if (bytes > kProjectionLimit - projection)
      return false;
    projection += bytes;
    return true;
  };
  for (const DepNode* live : nodes) {
    const auto& semantic = *state.resolutions.at(live).node;
    if (!charge(1024) || !charge(state.values->Get(semantic.scope).size()) ||
        (!semantic.selected_rule.empty() &&
         !charge(state.values->Get(semantic.selected_rule).size())))
      return;
    for (const auto& name : semantic.names)
      if (!charge(name.size()))
        return;
    if (!charge(semantic.file.size()) || !charge(semantic.rule_file.size()))
      return;
    for (const auto& item : semantic.metadata)
      if (!charge(item.size()))
        return;
    const auto preparation = state.preparations.find(live);
    if (preparation != state.preparations.end() &&
        !charge(preparation->second.encoded.size()))
      return;
    const auto emission = state.emissions.find(live);
    if (emission != state.emissions.end()) {
      const auto size = emission->second.EncodedSize(
          kCapsuleEmissionKey, EmissionCache::kRecordLimit);
      if (!size || !charge(*size))
        return;
      const auto& id = emission->second.launch_environment_id;
      if (!id.empty() && id != launch_environment_id) {
        if (!launch_environment_id.empty() || id.size() > 512 ||
            !charge(state.values->Get(id).size()))
          return;
        launch_environment_id = id;
      }
    }
    for (const auto& list : semantic.lists)
      for (const auto& item : list)
        if (item.size() > 1024 * 1024 - 32 || !charge(item.size() + 32))
          return;
    for (const auto* group :
         {&live->deps, &live->order_onlys, &live->validations})
      for (const auto& edge : *group)
        if (edge.first.str().size() > (1024 * 1024 - 128) / 4 ||
            !charge(edge.first.str().size() * 4 + 128))
          return;
  }
  auto& atoms = state.values->ArenaAtoms();
  std::vector<GraphNode> headers;
  std::vector<GraphEdge> edges;
  headers.reserve(nodes.size());
  uint32_t boundaries = 0;
  for (const DepNode* live : nodes) {
    const auto& semantic = *state.resolutions.at(live).node;
    if (semantic.flags.size() != 14)
      return;
    GraphNode node;
    for (size_t i = 0; i < semantic.names.size(); ++i)
      if (!semantic.names[i].empty())
        node.names[i] = atoms.Intern<NameId>(semantic.names[i]);
    if (!semantic.file.empty())
      node.file = atoms.Intern<NameId>(semantic.file);
    if (!semantic.rule_file.empty())
      node.rule_file = atoms.Intern<NameId>(semantic.rule_file);
    size_t line, rule_line;
    if (!resolved_graph::Line(semantic.line, &line) ||
        !resolved_graph::Line(semantic.rule_line, &rule_line)) {
      RecordStatCounter("capsule.paged.refused_location");
      return;
    }
    node.line = static_cast<uint32_t>(line);
    node.rule_line = static_cast<uint32_t>(rule_line);
    for (size_t i = 0; i < semantic.flags.size(); ++i) {
      if (semantic.flags[i] != '0' && semantic.flags[i] != '1')
        return;
      if (semantic.flags[i] == '1')
        node.flags |= uint32_t{1} << i;
    }
    const auto scope = state.values->Get(semantic.scope);
    if (scope.empty()) {
      RecordStatCounter("capsule.paged.refused_scope");
      return;
    }
    node.scope = atoms.Intern<ScopeId>(scope);
    const auto canonical = state.values->ArenaScope(live->rule_vars, true);
    if (!canonical || !*canonical) {
      RecordStatCounter("capsule.paged.refused_canonical_scope");
      return;
    }
    node.canonical_scope = *canonical;
    if (!semantic.selected_rule.empty()) {
      const auto rule = state.values->Get(semantic.selected_rule);
      if (rule.empty()) {
        RecordStatCounter("capsule.paged.refused_rule");
        return;
      }
      node.rule = atoms.Intern<RuleId>(rule);
    }
    for (size_t i = 0; i < semantic.lists.size(); ++i) {
      std::string values;
      resolved_graph::Strings(semantic.lists[i], &values);
      node.lists[i] = atoms.Intern<InputListId>(values);
    }
    for (size_t i = 0; i < semantic.metadata.size(); ++i)
      if (!semantic.metadata[i].empty())
        node.metadata[i] = atoms.Intern<ExprId>(semantic.metadata[i]);
    // These are owned captures, not replay authority. In particular, the
    // preparation is the original self-contained record, not a dictionary
    // reference whose owner might differ from this graph's atom namespace.
    const auto preparation = state.preparations.find(live);
    if (preparation != state.preparations.end()) {
      node.preparation =
          atoms.Intern<PreparedTemplateId>(preparation->second.encoded);
      if (!node.preparation)
        return;
    }
    const auto emission = state.emissions.find(live);
    if (emission != state.emissions.end()) {
      node.emission =
          atoms.Intern<ExprId>(emission->second.Encode(kCapsuleEmissionKey));
      if (!node.emission)
        return;
    }
    node.edge_begin = edges.size();
    std::string shape("paged-shape-v1");
    size_t kind = 0;
    for (const auto* group :
         {&live->deps, &live->order_onlys, &live->validations}) {
      size_t occurrence = 0;
      for (const auto& edge : *group) {
        if (edges.size() == Session::kCaptureNodes * 8)
          return;
        const auto found = ordinals.find(edge.second);
        const bool boundary = found == ordinals.end();
        if (boundary && boundaries == UINT32_MAX)
          return;
        const uint32_t target = boundary ? boundaries++ : found->second;
        const auto name = atoms.Intern<NameId>(edge.first.str());
        if (occurrence >= semantic.queries[kind].size())
          return;
        const auto& query = semantic.queries[kind][occurrence++];
        if (query.parent != live->output.str() ||
            query.edge != edge.first.str() ||
            query.producer != edge.second->output.str())
          return;
        std::string contract("paged-edge-contract-v1");
        query.AppendTo(&contract);
        const auto context = state.values->Get(query.context);
        const auto previous_interface = state.values->Get(query.interface);
        const auto current_interface =
            Interface(*edge.second, true, query.edge);
        if (context.empty() || previous_interface.empty() ||
            current_interface.empty())
          return;
        AppendGraphString(context, &contract);
        AppendGraphString(previous_interface, &contract);
        AppendGraphString(current_interface, &contract);
        std::string_view used(query.used);
        std::vector<std::string> used_ids;
        if (!resolved_graph::Strings(&used, &used_ids) || !used.empty())
          return;
        for (const auto& id : used_ids) {
          const auto value = state.values->Get(id);
          if (value.empty())
            return;
          AppendGraphString(value, &contract);
        }
        if (!charge(contract.size()))
          return;
        const auto contract_id = atoms.Intern<ExprId>(contract);
        if (!contract_id)
          return;
        edges.push_back(
            {name, target, static_cast<uint8_t>(kind), boundary, contract_id});
        AppendGraphString(edge.first.str(), &shape);
        AppendGraphString(std::to_string(kind), &shape);
        AppendGraphString(std::to_string(target), &shape);
        AppendGraphString(boundary ? "boundary" : "node", &shape);
      }
      if (occurrence != semantic.queries[kind].size())
        return;
      ++kind;
    }
    node.edge_count = edges.size() - node.edge_begin;
    node.shape = atoms.Intern<InputListId>(shape);
    headers.push_back(node);
  }
  state.store->StageSafetyBindings(atoms);
  auto owner = state.values->FreezeArenaAtoms();
  if (!owner) {
    RecordStatCounter("capsule.paged.refused_owner");
    return;
  }
  GraphPages::Builder builder(owner, boundaries);
  for (const auto& node : headers)
    if (!builder.AddNode(node)) {
      RecordStatCounter("capsule.paged.refused_node");
      return;
    }
  for (const auto& edge : edges)
    if (!builder.AddEdge(edge)) {
      RecordStatCounter("capsule.paged.refused_edge");
      return;
    }
  auto graph = builder.Freeze();
  if (!graph) {
    RecordStatCounter("capsule.paged.refused_graph");
    return;
  }
  PagedRootIndex roots;
  roots.reserve(state.roots.size());
  for (const DepNode* root : state.roots) {
    const auto found = ordinals.find(root);
    if (found != ordinals.end())
      roots.emplace_back(headers[found->second].names[0], found->second);
  }
  SortAndDeduplicateRoots(roots);
  // WritePagedGraph performs the staging budget checks before page encoding.
  state.store->StagePagedGraph(std::move(graph), launch_environment_id,
                               std::move(roots));
}

void FinishGeneration() {
  auto& state = Current();
  struct ClearSafetyDraft {
    Session& state;
    ~ClearSafetyDraft() { state.retained_safety_draft.reset(); }
  } clear_safety_draft{state};
  if (!Enabled())
    return;
  if (Store::ResidentReadOnly()) {
    RecordStatCounter("capsule.store.resident_read_only_requests");
    return;
  }
  if (state.evaluator->recipe_snapshot_epoch() != state.recipe_epoch) {
    RecordStatCounter("capsule.capture_refused_epoch");
    return;
  }
  if (state.admission.active())
    state.admission.BeginCapture();
  // Only captured children are eligible for private ownership. Count every
  // live and retained parent, but keep one slot per candidate and count
  // duplicate edges from the same producer just once.
  size_t parent = 0;
  auto count = [&](const DepNode* child) {
    auto it = state.resolutions.find(child);
    if (it != state.resolutions.end()) {
      auto& owner = it->second.parent;
      if (owner != parent)
        owner = owner ? SIZE_MAX : parent;
    }
  };
  if (!state.roots.empty())
    for (const auto* node : state.all_nodes) {
      if (node->capsule && !node->capsule->invalidated) {
        // Lazy facades expose the owned graph, not an empty dependency graph.
        // Count retained private parents too, so a newly captured island cannot
        // steal an already shared boundary from a retained producer.
        for (const auto& producer : node->capsule->record->producers) {
          ++parent;
          for (const auto& operation : producer.operations)
            if (operation.kind == Operation::Kind::kBoundary) {
              const DepNode* boundary =
                  node->capsule->boundaries[operation.index];
              count(boundary);
            }
        }
        continue;
      }
      ++parent;
      for (const auto* edges :
           {&node->deps, &node->order_onlys, &node->validations})
        for (const auto& edge : *edges)
          count(edge.second);
    }
  for (const auto& adopted : state.accepted)
    if (adopted->invalidated)
      state.store->Forget(adopted->record->producers[0].names[0]);
    else {
      const bool retained = state.store->Retain(
          adopted->record->producers[0].names[0], adopted->retained_source
                                                      ? adopted->retained_source
                                                      : adopted->record);
      if (retained && adopted->arena_key)
        state.store->StageArenaKey(*adopted->arena_key,
                                   adopted->record->producers[0].names[0]);
    }
  for (const DepNode* root : state.roots) {
    const auto captured = state.resolutions.find(root);
    if (captured == state.resolutions.end() || root->capsule)
      continue;
    const auto& scope = captured->second.node->scope;
    Record packet;
    packet.ordered_facts_complete = true;
    packet.mixed_facts_complete =
        g_flags.ArenaCapsules() || !state.evaluator->vpaths().empty();
    packet.event_order_complete = packet.mixed_facts_complete;
    size_t event_room = ObservationBlock::kRecordLimit;
    bool root_fact_seen = false, child_after_root = false;
    bool root_after_child = false;
    packet.capture_epoch = FilesystemObservationEpoch();
    packet.capture_epoch_valid = !FilesystemEffectsActive();
    packet.key = captured->second.key;
    packet.incoming_scope = captured->second.incoming_scope;
    packet.effective_scope = scope;
    bool valid = true, searched = false;
    std::vector<const DepNode*> ordered;
    auto eligible = [&](const DepNode* node, bool boundary_root) {
      const auto found = state.resolutions.find(node);
      if (found == state.resolutions.end()) {
        RecordStatCounter("capsule.capture_child_no_resolution");
        return false;
      }
      if (node->capsule || (found->second.own_scope && !boundary_root) ||
          (node->has_rule && found->second.node->scope != scope) ||
          (!node->has_rule && found->second.incoming_scope != scope) ||
          node->intermediate || node->is_phony || node->precious ||
          node->is_notparallel || !node->actual_validations.empty() ||
          node->depfile_var || node->ninja_pool_var || node->tags_var ||
          (!boundary_root && node->is_default_target) ||
          !node->implicit_outputs.empty() ||
          state.values->BindScope(node->rule_vars) != scope)
        return false;
      if (node->cmds.empty() && (!boundary_root || !node->has_rule)) {
        struct stat metadata;
        const char* source = node->vpath_provider.IsValid()
                                 ? node->vpath_provider.c_str()
                                 : node->output.c_str();
        return (!node->has_rule || state.emissions.count(node)) &&
               node->deps.empty() && node->order_onlys.empty() &&
               node->validations.empty() && ObserveFile(source, &metadata) &&
               S_ISREG(metadata.st_mode);
      }
      return !node->vpath_provider.IsValid() &&
             (!node->actual_inputs.empty() ||
              !node->actual_order_only_inputs.empty()) &&
             state.preparations.count(node) && state.emissions.count(node);
    };
    if (!eligible(root, true)) {
      RecordStatCounter("capsule.capture_refused_root");
      continue;
    }
    std::function<size_t(const DepNode*)> add = [&](const DepNode* node) {
      const size_t index = packet.producers.size();
      auto& captured_node = state.resolutions.at(node);
      // A previous root may have used this slot for a different packet.
      const size_t previous = captured_node.packet_index;
      if (previous < ordered.size() && ordered[previous] == node)
        return previous;
      if (index == Record::kProducerLimit) {
        valid = false;
        return size_t{0};
      }
      captured_node.packet_index = index;
      ordered.push_back(node);
      if (!packet.capture_epoch_valid || !captured_node.effect_epoch_valid ||
          captured_node.effect_epoch != packet.capture_epoch)
        packet.ordered_facts_complete = false;
      const auto& semantic = *captured_node.node;
      Producer producer;
      producer.names = semantic.names;
      producer.flags = semantic.flags;
      producer.flags[13] = node->rule_vars ? '1' : '0';
      producer.scope = state.values->BindScope(node->rule_vars);
      producer.selected_rule = semantic.selected_rule;
      producer.key = captured_node.key;
      producer.file = semantic.file;
      producer.line = semantic.line;
      producer.rule_file = semantic.rule_file;
      producer.rule_line = semantic.rule_line;
      producer.implicit_inputs = semantic.lists[1];
      for (size_t group = 0; group < 3; ++group)
        producer.inputs[group] = semantic.lists[group + 2];
      producer.leaf = node->cmds.empty() && node->deps.empty() &&
                      node->order_onlys.empty() && node->validations.empty();
      producer.implicit = semantic.implicit;
      if (packet.event_order_complete) {
        if (semantic.observations.size() > event_room) {
          packet.event_order_complete = false;
          RecordStatCounter("capsule.query.event_order_budget_refusals");
        } else {
          event_room -= semantic.observations.size();
          producer.event_order.reserve(semantic.observations.size());
        }
      }
      auto kind = captured_node.source_kind;
      if (!kind) {
        struct stat metadata;
        kind = ObserveFile(node->output.c_str(), &metadata)
                   ? static_cast<unsigned>(metadata.st_mode & S_IFMT)
                   : 0;
      }
      producer.output_kind = !*kind             ? "missing"
                             : *kind == S_IFREG ? "regular"
                                                : "other";
      packet.producers.push_back(std::move(producer));
      searched |= semantic.searched;
      for (const auto& event : semantic.observations) {
        if (packet.event_order_complete) {
          const bool operation =
              event.kind == ObservationKind::Intern ||
              event.kind == ObservationKind::ResolutionChild ||
              event.kind == ObservationKind::ResolutionScope;
          packet.producers[index].event_order += operation ? 'o' : 'f';
        }
        if (event.kind == ObservationKind::Intern) {
          if (event.fields.size() != 1) {
            valid = false;
            continue;
          }
          const auto id = state.values->Bind(event.fields[0]);
          valid &= !id.empty();
          packet.producers[index].operations.push_back(
              {Operation::Kind::kIntern, id, {}});
        } else if (event.kind == ObservationKind::ResolutionChild) {
          size_t group, position;
          if (event.fields.size() < 2 || !Number(event.fields[0], 2, &group) ||
              !Number(event.fields[1], Record::kProducerLimit * 8, &position) ||
              position >= semantic.queries[group].size()) {
            valid = false;
            continue;
          }
          const auto& query = semantic.queries[group][position];
          const DepNode* child = nullptr;
          const auto* edges = group == 0   ? &node->deps
                              : group == 1 ? &node->order_onlys
                                           : &node->validations;
          // Queries follow live edge order. Keep the spelling lookup if
          // materialization reordered the producer's dependencies.
          auto matches = [&](const auto& edge) {
            return edge.first.str() == query.edge &&
                   edge.second->output.str() == query.producer;
          };
          if (position < edges->size() && matches((*edges)[position]))
            child = (*edges)[position].second;
          else {
            const auto found =
                std::find_if(edges->begin(), edges->end(), matches);
            if (found != edges->end())
              child = found->second;
          }
          if (!child) {
            RecordStatCounter("capsule.capture_missing_live_edge");
            valid = false;
            continue;
          }
          const auto owners = state.resolutions.find(child);
          if (owners != state.resolutions.end() && owners->second.parent &&
              owners->second.parent != SIZE_MAX && eligible(child, false)) {
            const size_t child_index = add(child);
            if (packet.mixed_facts_complete)
              packet.producers[index].fact_reads.push_back({child_index, true});
            std::string request;
            AppendGraphString(std::to_string(group), &request);
            AppendGraphString(std::to_string(position), &request);
            query.AppendTo(&request);
            packet.producers[index].operations.push_back(
                {Operation::Kind::kChild, std::to_string(child_index),
                 request});
          } else {
            const auto contract = Interface(*child, true, query.edge);
            const auto interface =
                contract.empty() ? std::string() : state.values->Bind(contract);
            if (interface.empty() || !FrontendSafe(*child, state.evaluator)) {
              RecordStatCounter(
                  contract.empty()    ? "capsule.boundary_unsupported_type"
                  : interface.empty() ? "capsule.dictionary_capacity_refusals"
                                      : "capsule.boundary_effect_refusals");
              RecordStatCounter("capsule.capture_unsafe_boundary");
              valid = false;
            }
            const size_t boundary = packet.boundaries.size();
            packet.boundaries.push_back({std::to_string(group),
                                         std::to_string(position),
                                         query.raw,
                                         query.query,
                                         query.parent,
                                         query.context,
                                         query.used,
                                         query.edge,
                                         query.producer,
                                         query.interface,
                                         interface,
                                         {},
                                         {}});
            packet.producers[index].operations.push_back(
                {Operation::Kind::kBoundary, std::to_string(boundary), {}});
          }
        } else if (event.kind == ObservationKind::ResolutionScope) {
          const auto scope_event = state.values->Bind(event.Encode());
          valid &= !scope_event.empty();
          packet.producers[index].operations.push_back(
              {Operation::Kind::kScope, scope_event, {}});
        } else {
          if (event.kind != ObservationKind::Metadata &&
              event.kind != ObservationKind::Exists &&
              event.kind != ObservationKind::FileKind &&
              event.kind != ObservationKind::Provider &&
              event.kind != ObservationKind::Readlink &&
              event.kind != ObservationKind::SelectionMembership &&
              event.kind != ObservationKind::MappedProvider &&
              event.kind != ObservationKind::SelectionAvailability) {
            RecordStatCounter("capsule.capture_unsupported_fact");
            valid = false;
            continue;
          }
          const auto fact = state.values->Bind(event.Encode());
          valid &= !fact.empty();
          if (packet.mixed_facts_complete)
            packet.producers[index].fact_reads.push_back(
                {packet.producers[index].facts.size(), false});
          packet.producers[index].facts.push_back(fact);
          packet.ordered_facts.push_back(fact);
          if (index == 0) {
            RecordStatCounter("capsule.query.capture_root_facts");
            root_after_child |= child_after_root;
            root_fact_seen = true;
          } else if (root_fact_seen) {
            RecordStatCounter("capsule.query.capture_child_facts");
            child_after_root = true;
          }
        }
      }
      if (!packet.producers[index].leaf)
        packet.preparation_order.push_back(index);
      return index;
    };
    add(root);
    if (!packet.capture_epoch_valid || FilesystemEffectsActive() ||
        packet.capture_epoch != FilesystemObservationEpoch())
      packet.ordered_facts_complete = false;
    if (root_after_child && packet.ordered_facts_complete)
      RecordStatCounter("capsule.query.capture_interleaved_facts");
    if (searched)
      packet.catalogue = state.values->Bind(state.catalogue);
    if (valid && packet.producers.size() >= 2) {
      for (size_t index = 0; index < ordered.size(); ++index) {
        const DepNode* node = ordered[index];
        auto& producer = packet.producers[index];
        const auto& semantic = *state.resolutions.at(node).node;
        producer.result_identity =
            state.values->Bind(EncodeProducerObservable(producer, semantic));
        valid &= !producer.result_identity.empty();
        if (!producer.leaf) {
          producer.definitions =
              state.values->Bind(state.preparations.at(node).definitions);
          valid &= !producer.definitions.empty();
          const auto prepared = SealPreparation(
              state.preparations.at(node).encoded, state.values.get());
          valid &= !prepared.empty();
          if (!prepared.empty())
            producer.preparation = state.values->Bind(prepared);
        }
        if (node->has_rule) {
          const auto& fragment = state.emissions.at(node);
          if (!fragment.pinned.empty() || !fragment.replacements.empty())
            valid = false;
          producer.emission =
              state.values->Bind(fragment.Encode(kCapsuleEmissionKey));
          valid &= (producer.leaf || !producer.preparation.empty()) &&
                   !producer.emission.empty();
        }
      }
    }
    if (g_flags.stats_json) {
      Record prior;
      const auto previous = state.store->Find(root->output.str());
      if (!previous.empty() && Record::Decode(previous, &prior) &&
          !prior.producers.empty() && !packet.producers.empty() &&
          prior.producers[0].result_identity ==
              packet.producers[0].result_identity)
        RecordStatCounter("capsule.equal_recomputed_results");
    }
    RecordStatCounter("capsule.capture_packet_producers",
                      packet.producers.size());
    if (!valid)
      RecordStatCounter("capsule.capture_invalid_record_or_capacity");
    if (packet.producers.size() < 2)
      RecordStatCounter("capsule.capture_no_private_producer");
    if (!valid || packet.producers.size() < 2 ||
        (searched && packet.catalogue.empty()) ||
        !state.store->Replace(root->output.str(), packet)) {
      RecordStatCounter("capsule.capture_refused_packet");
      continue;
    }
    // Capture the first bounded all-explicit safety class from the actual
    // authoritative nodes. The sidecar is optional; any unsupported node
    // leaves the ordinary per-producer guard in force on later requests.
    const auto& demand = CurrentCapsuleDemandSafety();
    if (!demand.valid)
      RecordStatCounter("capsule.safety.component_capture_no_demand");
    if (searched)
      RecordStatCounter("capsule.safety.component_capture_searched");
    if (!packet.boundaries.empty())
      RecordStatCounter("capsule.safety.component_capture_boundaries");
    if (demand.valid && state.empty_implicit_catalogue &&
        packet.boundaries.empty() && packet.producers.size() <= 1024 &&
        packet.capture_epoch_valid && !FilesystemEffectsActive() &&
        demand.recipe_epoch == state.evaluator->recipe_snapshot_epoch() &&
        demand.effect_epoch == FilesystemObservationEpoch()) {
      std::vector<RetainedSafetyInput> inputs;
      bool eligible = true;
      for (size_t index = 0; index < ordered.size(); ++index) {
        const auto* node = ordered[index];
        const auto& producer = packet.producers[index];
        if (!node ||
            (state.resolutions.at(node).node->searched && !producer.leaf) ||
            producer.implicit || !producer.names[2].empty() ||
            !producer.names[3].empty() || !producer.inputs[2].empty() ||
            producer.flags[12] == '1' || node->double_colon ||
            node->runtime_inputs ||
            (node->rule_vars &&
             (!node->rule_vars->empty() || node->rule_vars->exported().size() ||
              node->rule_vars->unexported().size()))) {
          eligible = false;
          break;
        }
        inputs.push_back(
            {&node->cmds, node->lexical_output,
             !producer.inputs[0].empty() || !producer.inputs[1].empty(),
             node->export_all_variables});
      }
      if (eligible && state.retained_safety_draft)
        StoreRetainedComponentSafety(packet.Encode(), inputs, state.evaluator,
                                     state.retained_safety_draft);
      else
        RecordStatCounter("capsule.safety.component_capture_unsupported_node");
    }
    if (captured->second.arena_key)
      state.store->StageArenaKey(*captured->second.arena_key,
                                 root->output.str());
    RecordStatCounter("capsule.captured_packets");
    if (packet.ordered_facts_complete && packet.event_order_complete)
      RecordStatCounter("capsule.query.ordered_event_packets");
    RecordStatCounter("capsule.captured_private_producers",
                      packet.producers.size() - 1);
  }
  // The request-local draft must not outlive the ownership accounting at Save.
  if (state.retained_safety_draft)
    RecordStatCounter("capsule.safety.draft_released_before_save");
  state.retained_safety_draft.reset();
  if (!state.mixed_selection_demand)
    CapturePagedStructure(state);
  if (AggregateCaptureConfigured())
    CaptureAggregateStructure(state);
  state.resident_delta_saved = state.store->Save();
  std::optional<capsule_admission::CaptureSummary> admission_summary;
  if (state.admission.active() && state.resident_delta_saved) {
    admission_summary = state.store->SummarizeAdmission();
    if (admission_summary && g_flags.stats_json) {
      // Marker and request-sidecar pools are measured alongside other owners.
      // Model staging and unregistered sidecars remain outside this subtotal.
      RecordStatCounter("capsule.admission.partial_pool_snapshot");
      RecordStatCounter("capsule.admission.partial_pool_sidecars_unmeasured");
      RecordStatCounter(
          "capsule.admission.partial_pool_unregistered_unmeasured");
      RecordStatCounter("capsule.admission.partial_pool_model_unmeasured");
      RecordStatCounter(
          "capsule.admission.partial_pool_model_staging_unmeasured");
      RecordStatMaximum(
          "capsule.admission.partial_pool_accepted_reserved_bytes",
          AcceptedBudget()->retained_bytes());
      RecordStatMaximum("capsule.admission.partial_pool_ledger_reserved_bytes",
                        LedgerBudget()->retained_bytes());
      RecordStatMaximum("capsule.admission.partial_pool_draft_reserved_bytes",
                        GenerationDraftBudget()->retained_bytes());
      RecordStatMaximum(
          "capsule.admission.partial_pool_old_owner_reserved_bytes",
          OldOwnerBudget()->retained_bytes());
      RecordStatMaximum(
          "capsule.admission.partial_pool_request_sidecar_reserved_bytes",
          BuildSession::Current().RequestSidecarBytes());
      RecordStatCounter(
          "capsule.admission.partial_pool_request_sidecar_is_included");
      const size_t sidecars = BuildSession::ProcessRequestSidecarBytes();
      const size_t process_markers =
          capsule_admission::Policy::ProcessModelMarkerBytes();
      RecordStatMaximum("capsule.admission.partial_pool_model_reserved_bytes",
                        process_markers);
      RecordStatMaximum(
          "capsule.admission.partial_pool_process_sidecar_reserved_bytes",
          sidecars);
      RecordStatMaximum(
          "capsule.admission.partial_pool_registered_sidecars_reserved_bytes",
          sidecars + process_markers);
    }
  }
  if (!state.resident_delta_saved)
    RecordStatCounter("capsule.store.save_failed");
  if (state.resident_delta_saved && !resident_delta_base.empty()) {
    try {
      state.resident_delta_staged = Store::StageResidentDelta();
    } catch (const std::exception&) {
      state.resident_delta_staged = false;
    }
  }
  if (state.admission.active())
    state.admission.EndCapture(admission_summary ? &*admission_summary
                                                 : nullptr);
}
}  // namespace graph_capsule

namespace graph_capsule {
namespace {
bool RawObject(const std::string& path,
               size_t expected,
               std::string* bytes,
               bool* sealed) {
  const int fd =
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return false;
  struct stat metadata;
  bool valid = fstat(fd, &metadata) == 0 && S_ISREG(metadata.st_mode) &&
               metadata.st_size >= 0 &&
               static_cast<uint64_t>(metadata.st_size) == expected &&
               expected <= Record::kLimit;
  if (valid) {
    bytes->resize(expected);
    size_t offset = 0;
    while (offset < expected) {
      const ssize_t size = read(fd, bytes->data() + offset, expected - offset);
      if (size < 0 && errno == EINTR)
        continue;
      if (size <= 0) {
        valid = false;
        break;
      }
      offset += size;
    }
    struct stat after;
    valid &= fstat(fd, &after) == 0 && GetFileIdentityFromStat(metadata) ==
                                           GetFileIdentityFromStat(after);
  }
  if (valid)
    *sealed = (metadata.st_mode & 07777) == 0400;
  close(fd);
  return valid;
}
}  // namespace
bool ObjectsCurrent(
    const Record& packet,
    const resolved_graph::ContextTable& values,
    std::pmr::vector<std::shared_ptr<const EmissionRecord>>* fragments,
    std::vector<PreparationHandle>* preparations,
    const Adopted* checked,
    bool check_files) {
  if (packet.checked_owner.get() != &values || !packet.references_checked)
    return false;
  ReuseAttribution attribution(check_files ? "capsule.cost.object_validation"
                                           : "capsule.cost.program_binding");
  EmissionRuleNames names;
  std::map<std::string_view, std::string_view> rule_bodies;
  if (check_files && checked)
    checked->preparation_authority.clear();
  std::vector<PreparationAuthority> authority;
  std::vector<std::pair<std::string, bool>> durability;
  std::set<std::string> descriptor_directories;
  size_t producer_index = 0, fragment_index = 0;
  for (const auto& producer : packet.producers) {
    PreparationHandle preparation;
    if (!producer.preparation.empty()) {
      preparation =
          checked ? checked->preparations[producer_index]
                  : OpenPreparation(producer.preparation, Current().values);
      if (!preparation ||
          (check_files && !ValidatePreparation(preparation, &durability))) {
        RecordStatCounter("capsule.invalidated_preparation_objects");
        return false;
      }
    }
    if (check_files)
      authority.push_back({preparation.get(), 0});
    if (preparations)
      preparations->push_back(preparation);
    ++producer_index;
    if (producer.emission.empty()) {
      if (!producer.leaf || producer.flags[0] != '0')
        return false;
      continue;
    }
    std::shared_ptr<const EmissionRecord> current;
    if (checked) {
      if (fragment_index >= checked->fragments.size())
        return false;
      current = checked->fragments[fragment_index++];
    } else {
      current = producer.emission_consumer;
    }
    if (!current)
      return false;
    const auto& fragment = *current;
    if (fragment.target != producer.names[0] || !fragment.pinned.empty() ||
        !fragment.replacements.empty() ||
        (!fragment.rule_key.empty() &&
         !names.Reserve(fragment.rule_name, fragment.rule_key)))
      return false;
    if (!fragment.rule_name.empty()) {
      const auto [body, inserted] =
          rule_bodies.emplace(fragment.rule_name, fragment.rule);
      if (!inserted && body->second != fragment.rule)
        return false;
    }
    if (check_files)
      for (const auto& object : fragment.publications) {
        std::string bytes;
        bool sealed = false;
        std::string path = object.path;
        const bool packed = object.recipe && IsPackedRecipeState(path);
        struct stat metadata;
        if (!packed &&
            (lstat(path.c_str(), &metadata) != 0 ||
             !S_ISREG(metadata.st_mode) || metadata.st_size < 0 ||
             static_cast<uint64_t>(metadata.st_size) > Record::kLimit + 128))
          return false;
        const bool read =
            object.recipe
                ? (packed
                       ? ReadPackedRecipeState(object.path, &bytes, &path,
                                               &sealed)
                       : RawObject(path, object.bytes.size(), &bytes, &sealed))
                : ReadGraphCache(path, &bytes, &sealed);
        if (!read || bytes != std::string_view(object.bytes)) {
          RecordStatCounter("capsule.invalidated_emission_publication");
          return false;
        }
        durability.emplace_back(std::move(path), sealed);
        if (packed)
          descriptor_directories.emplace(
              fs::path(object.path).parent_path().string());
      }
    if (fragments)
      fragments->push_back(std::move(current));
  }
  // Every object has passed exact-byte preflight. Join the existing barrier
  // without selecting a new collision slot or reconstructing its payload.
  for (const auto& object : durability)
    SyncPublishedGraphObject(object.first, object.second);
  for (const auto& directory : descriptor_directories)
    SyncGraphObjectDirectory(directory);
  if (check_files && checked && !FilesystemEffectsActive()) {
    const uint64_t epoch = FilesystemObservationEpoch();
    for (auto& token : authority)
      token.effect_epoch = epoch;
    checked->preparation_authority = std::move(authority);
  }
  return true;
}
}  // namespace graph_capsule
