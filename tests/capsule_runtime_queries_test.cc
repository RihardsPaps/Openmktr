// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <limits.h>
#include <cassert>
#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <vector>

#include "../src/capsule_admission.h"
#include "../src/capsule_queries.h"
#include "../src/eval.h"
#include "../src/fact_stats.h"
#include "../src/fileutil.h"
#include "../src/flags.h"
#include "../src/generation.h"
#include "../src/graph_capsule.h"
#include "../src/graph_optimization.h"
#include "../src/resolved_graph.h"
#include "../src/session.h"
#include "../src/stats.h"

namespace {
std::optional<std::string> Refresh(const capsule_arena::InputCell& input) {
  return capsule_arena::QueryLedger::RefreshRuntimeObservation(input, nullptr);
}

void SharedRequestSidecarCapacity() {
  using Budget = capsule_arena::ComponentSnapshot::Budget;
  {
    auto parent = std::make_shared<Budget>(100);
    auto left = std::make_shared<Budget>(80, parent);
    auto right = std::make_shared<Budget>(80, parent);
    auto first = left->Reserve(60);
    auto second = right->Reserve(40);
    assert(first && second && parent->retained_bytes() == 100);
    assert(!second->Grow(1) && right->retained_bytes() == 40 &&
           parent->retained_bytes() == 100);
    first.reset();
    assert(second->Grow(30) && parent->retained_bytes() == 70);
    auto split = second->Split(20);
    assert(split && parent->retained_bytes() == 70);
    auto plain = std::make_shared<Budget>(100);
    assert(!capsule_arena::ComponentSnapshot::Reservation::TransferAll(
        &second, 1, right, plain));
    assert(right->retained_bytes() == 70 && plain->retained_bytes() == 0 &&
           parent->retained_bytes() == 70);
    split.reset();
    assert(parent->retained_bytes() == 50);
    second.reset();
    assert(parent->retained_bytes() == 0);
  }
  constexpr size_t kMiB = 1024 * 1024;
  const size_t baseline = BuildSession::ProcessRequestSidecarBytes();
  {
    BuildSession first_session;
    auto first = first_session.NewRequestSidecar();
    (void)first->allocate(6 * kMiB, alignof(std::max_align_t));
    auto retained_reader = first;
    BuildSession second_session;
    auto second = second_session.NewRequestSidecar();
    (void)second->allocate(6 * kMiB, alignof(std::max_align_t));
    const size_t first_bytes = first_session.RequestSidecarBytes();
    const size_t second_bytes = second_session.RequestSidecarBytes();
    const size_t both = BuildSession::ProcessRequestSidecarBytes();
    assert(first_bytes && second_bytes &&
           both == baseline + first_bytes + second_bytes);
    bool refused = false;
    try {
      (void)second->allocate(4 * kMiB, alignof(std::max_align_t));
    } catch (const std::bad_alloc&) {
      refused = true;
    }
    assert(refused && second_session.RequestSidecarBytes() == second_bytes &&
           BuildSession::ProcessRequestSidecarBytes() == both);
    first.reset();
    assert(BuildSession::ProcessRequestSidecarBytes() == both);
    retained_reader.reset();
    assert(first_session.RequestSidecarBytes() == 0 &&
           BuildSession::ProcessRequestSidecarBytes() ==
               baseline + second_bytes);
    (void)second->allocate(4 * kMiB, alignof(std::max_align_t));
    assert(BuildSession::ProcessRequestSidecarBytes() ==
           baseline + second_session.RequestSidecarBytes());
  }
  assert(BuildSession::ProcessRequestSidecarBytes() == baseline);
  std::shared_ptr<std::pmr::memory_resource> after_session;
  size_t held = 0;
  {
    BuildSession session;
    after_session = session.NewRequestSidecar();
    (void)after_session->allocate(65536, alignof(std::max_align_t));
    held = session.RequestSidecarBytes();
  }
  assert(held && BuildSession::ProcessRequestSidecarBytes() == baseline + held);
  after_session.reset();
  assert(BuildSession::ProcessRequestSidecarBytes() == baseline);
}

void ModelCapacityOwnership() {
  // This process has not initialized the model budget. Keep it small enough
  // to force real mapped-ticket exhaustion without relying on system pressure.
  assert(setenv("OMKTR_TEST_MODEL_LIMIT", "163840", 1) == 0);
  std::vector<std::unique_ptr<capsule_admission::Policy>> owners;
  bool refused = false;
  for (size_t i = 0; i < 64; ++i) {
    auto policy = std::make_unique<capsule_admission::Policy>();
    assert(!policy->Begin("/nonexistent/omktr-model-test", "model-key", true,
                          false));
    if (!policy->active()) {
      refused = true;
      break;
    }
    owners.push_back(std::move(policy));
  }
  assert(refused && !owners.empty());
  const size_t saturated = capsule_admission::Policy::ProcessModelMarkerBytes();
  assert(saturated && saturated <= 163840);
  owners.erase(owners.begin());
  assert(capsule_admission::Policy::ProcessModelMarkerBytes() < saturated);
  auto recovered = std::make_unique<capsule_admission::Policy>();
  assert(!recovered->Begin("/nonexistent/omktr-model-test", "model-key", true,
                           false));
  assert(recovered->active());
  assert(capsule_admission::Policy::ProcessModelMarkerBytes() == saturated);
  owners.clear();
  recovered.reset();
  assert(capsule_admission::Policy::ProcessModelMarkerBytes() == 0);
  auto after_release = std::make_unique<capsule_admission::Policy>();
  assert(!after_release->Begin("/nonexistent/omktr-model-test", "model-key",
                               true, false));
  assert(after_release->active());
  assert(capsule_admission::Policy::ProcessModelMarkerBytes() <= saturated);
}

void OverlappingSidecarAccounting(const char* stats) {
  using capsule_admission::Policy;
  const size_t initial_sidecars = BuildSession::ProcessRequestSidecarBytes();
  const size_t initial_markers = Policy::ProcessModelMarkerBytes();
  {
    BuildSession older;
    auto retained = older.NewRequestSidecar();
    (void)retained->allocate(64 * 1024, alignof(std::max_align_t));
    auto& older_policy = graph_capsule::Current().admission;
    assert(!older_policy.Begin("/nonexistent/omktr-model-test", "older", true,
                               false));
    assert(older_policy.active());
    const size_t older_bytes = older.RequestSidecarBytes();
    const size_t older_markers = Policy::ProcessModelMarkerBytes();
    assert(older_bytes && older_markers > initial_markers);
    {
      BuildSession newer;
      auto request = newer.NewRequestSidecar();
      (void)request->allocate(128 * 1024, alignof(std::max_align_t));
      auto& newer_policy = graph_capsule::Current().admission;
      assert(!newer_policy.Begin("/nonexistent/omktr-model-test", "newer", true,
                                 false));
      assert(newer_policy.active());
      const size_t local = newer.RequestSidecarBytes();
      const size_t sidecars = BuildSession::ProcessRequestSidecarBytes();
      const size_t markers = Policy::ProcessModelMarkerBytes();
      assert(local && sidecars == initial_sidecars + older_bytes + local);
      assert(markers > older_markers &&
             markers - older_markers == older_markers - initial_markers);

      g_flags.stats_json = stats;
      newer_policy.FinalizeEmission(0, 0, 0, false, local);
      ReportAllStats();
      std::ifstream stream(stats);
      std::string row;
      assert(std::getline(stream, row));
      const auto expect = [&](const char* name, size_t value) {
        const std::string field = std::string("\"capsule.admission.") + name +
                                  "\":" + std::to_string(value);
        const size_t pos = row.find(field);
        assert(pos != std::string::npos);
        const char next = row[pos + field.size()];
        assert(next == ',' || next == '}');
      };
      expect("request_sidecar_owned_bytes", local);
      expect("sidecar_and_model_reserved_bytes", sidecars + markers);
      std::cout << "registered request sidecars " << sidecars << ", including "
                << local << " from the current request"
                << ", plus " << markers << " model marker bytes\n";
    }
    assert(BuildSession::ProcessRequestSidecarBytes() ==
           initial_sidecars + older_bytes);
    assert(Policy::ProcessModelMarkerBytes() == older_markers);
  }
  assert(BuildSession::ProcessRequestSidecarBytes() == initial_sidecars);
  assert(Policy::ProcessModelMarkerBytes() == initial_markers);
}
void Write(const std::string& path, const std::string& value) {
  std::ofstream(path) << value;
}
ObservationRecord ExistsRecord(const std::string& path) {
  ObservationLog log(false);
  Exists(path);
  assert(log.valid() && log.records().size() == 1);
  assert(log.records()[0].kind == ObservationKind::Exists);
  return log.records()[0];
}
void FactCheckCounts(const char* stats) {
  using capsule_arena::QueryLedger;
  g_flags.stats_json = stats;
  Write("input", "stable contents");
  const auto exists_record = ExistsRecord("input");
  ObservationRecord kind_record;
  {
    ObservationLog log(false);
    assert(ObserveKind("input") == S_IFREG);
    assert(log.valid() && log.records().size() == 1);
    kind_record = log.records().front();
  }
  QueryLedger ledger;
  const auto exists = ledger.Observe(exists_record);
  const auto kind = ledger.Observe(kind_record);
  assert(exists.index && kind.index && !(exists == kind));
  const auto root = ledger.Query("repeated read of the same path");
  const auto recompute =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (!reads.Read(exists) || !reads.Read(kind) || !reads.Read(exists) ||
        !reads.Read(kind))
      return {};
    return "verified";
  };
  assert(ledger.Verify(root, recompute) == "verified");
  assert(ledger.BeginRevision());
  bool refuse_first = true;
  const auto current = [&](const auto& cell) -> std::optional<std::string> {
    auto result = Refresh(cell);
    assert(result);
    if (cell.kind == capsule_arena::InputKind::kExists && refuse_first) {
      refuse_first = false;
      return {};
    }
    return result;
  };
  assert(!ledger.Verify(root, recompute, current));
  assert(ledger.Verify(root, recompute, current) == "verified");
  assert(ledger.Verify(root, recompute, current) == "verified");
  ReportAllStats();
}

void FactCensusContexts(const char* stats) {
  g_flags.stats_json = stats;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  BuildSession::Current().EnableFactCensus();
  char original[PATH_MAX];
  assert(getcwd(original, sizeof(original)));
  std::string first_context;
  for (const char* context : {"first", "second"}) {
    assert(mkdir(context, 0755) == 0 && chdir(context) == 0);
    assert(mkdir("deps", 0755) == 0);
    Write("deps/shared.txt", "same bytes");
    std::string current_context;
    const auto visit = [&](const ObservationRecord& record) {
      assert(record.fields.size() == 4 && record.fields[0] == "deps/*.txt" &&
             record.fields[3] == "deps/shared.txt");
      current_context = record.fields[1];
      return true;
    };
    ScopedFactCensusRoute scan(FactCensusRoute::kScan);
    assert(VisitCurrentDirectoryMembership("deps/*.txt", {}, visit));
    if (first_context.empty()) {
      first_context = current_context;
      assert(
          VisitCurrentDirectoryMembership("deps/*.txt", first_context, visit));
    } else {
      assert(first_context != current_context);
    }
    assert(chdir(original) == 0);
  }
  const auto first = NewFactCensusCatalogue();
  const auto second = NewFactCensusCatalogue();
  const ObservationRecord implicit{ObservationKind::SelectionMembership,
                                   {"same", "1"}};
  const ObservationRecord declared{ObservationKind::SelectionMembership,
                                   {"declared", "same", "1"}};
  const ObservationRecord prerequisite{ObservationKind::SelectionMembership,
                                       {"prerequisite", "same", "1"}};
  RecordScanFactCheck("legacy", implicit, true, first);
  RecordScanFactCheck("legacy", declared, true, first);
  RecordScanFactCheck("legacy", prerequisite, true, first);
  RecordScanFactCheck("legacy", declared, true, second);
  RecordScanFactCheck("legacy", declared, true);
  RecordScanFactCheck("legacy", declared, false, second);
  // Render the census with the production serializer. This native fixture
  // exercises directory and catalogue identity apart from a full conversion.
  RecordStatCounter("converter.completed_ninja_generations");
  const ConverterRouteStats route;
  ReportAllStats(&route);
}

void CheckedDirectoryProjection() {
  using namespace capsule_arena;
  assert(mkdir("directory-facts", 0700) == 0);
  const std::string pattern = "directory-facts/item.*";
  const std::string a = "directory-facts/item.a";
  const std::string z = "directory-facts/item.z";
  Write(z, "z");
  Write(a, "a");
  const auto ordinary = Glob(pattern);
  assert((ordinary == std::vector<std::string>{a, z}));
  const ObservationRecord legacy{ObservationKind::Glob, {pattern, a, z}};
  ObservationRecord decoded;
  assert(ObservationRecord::Decode(legacy.Encode(), &decoded) &&
         decoded.kind == ObservationKind::Glob && decoded.Validate() &&
         !QueryLedger::ProjectObservation(decoded));
  std::optional<InputProjection> projection;
  assert(VisitCurrentDirectoryMembership(
      pattern, {}, [&](const ObservationRecord& observed) {
        assert(observed.kind == ObservationKind::DirectoryMembership &&
               observed.fields[2] == "matches" && observed.fields[3] == a &&
               observed.fields[4] == z);
        projection = QueryLedger::ProjectObservation(observed);
        auto invalid = observed;
        std::swap(invalid.fields[3], invalid.fields[4]);
        assert(!QueryLedger::ProjectObservation(invalid));
        return projection.has_value();
      }));
  assert(projection && projection->kind == InputKind::kDirectory &&
         projection->domain == Domain::kNamespace && !projection->path);
  InputCell input{projection->kind, projection->domain, projection->key};
  assert(Refresh(input) == projection->value);
  assert(unlink(z.c_str()) == 0 && Glob(pattern) == ordinary);
  auto changed = Refresh(input);
  assert(changed && *changed != projection->value &&
         ObservationRecord::Decode(*changed, &decoded) &&
         decoded.fields.size() == 4 && decoded.fields[3] == a);
  assert(unlink(a.c_str()) == 0);
  changed = Refresh(input);
  assert(changed && ObservationRecord::Decode(*changed, &decoded) &&
         decoded.fields.size() == 3 && decoded.fields[2] == "no-match");
  for (int i = 0; i < 17; ++i)
    Write("directory-facts/bulk." + std::to_string(i), "x");
  assert(!VisitCurrentDirectoryMembership(
      "directory-facts/bulk.*", {},
      [](const ObservationRecord&) { return true; }));
  {
    ScopedFilesystemEffect effect;
    assert(!Refresh(input));
  }
  assert(!VisitCurrentDirectoryMembership(pattern, {},
                                          [](const ObservationRecord&) {
                                            ScopedFilesystemEffect late_effect;
                                            return true;
                                          }));
  ObservationReadMonitor monitor;
  assert(!QueryLedger::RefreshRuntimeObservation(input, nullptr, {}, &monitor));
  assert(chmod("directory-facts", 0000) == 0);
  assert(!Refresh(input));
  assert(chmod("directory-facts", 0700) == 0);
  assert(chdir("directory-facts") == 0);
  assert(!Refresh(input));
  assert(chdir("..") == 0);
  assert(rename("directory-facts", "moved-directory") == 0 &&
         symlink("moved-directory", "directory-facts") == 0);
  assert(!Refresh(input));
}

ObservationRecord ReadDirectory(std::string_view pattern) {
  ObservationRecord record;
  assert(VisitCurrentDirectoryMembership(pattern, {},
                                         [&](const ObservationRecord& current) {
                                           record = current;
                                           return true;
                                         }));
  return record;
}

void DirectoryPathDiscovery() {
  using namespace capsule_arena;
  assert(mkdir("directory-scope", 0700) == 0 && chdir("directory-scope") == 0);
  assert(mkdir("indexed", 0700) == 0 && mkdir("indexed-sibling", 0700) == 0);
  char cwd[PATH_MAX];
  assert(getcwd(cwd, sizeof(cwd)));
  const std::string root(cwd);
  const std::string parent = root + "/indexed";
  QueryLedger ledger;
  const auto in = ledger.Observe(ReadDirectory("indexed/*.in"));
  const auto txt = ledger.Observe(ReadDirectory("indexed/*.txt"));
  const auto sibling = ledger.Observe(ReadDirectory("indexed-sibling/*.in"));
  const auto in_query = ledger.Query("in");
  const auto txt_query = ledger.Query("txt");
  const auto sibling_query = ledger.Query("sibling");
  const auto recompute =
      [&](uint32_t index,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    const auto input = index == in_query.index    ? in
                       : index == txt_query.index ? txt
                                                  : sibling;
    const auto result = reads.Read(input);
    if (result)
      return std::string(*result);
    return {};
  };
  const auto first = ledger.Verify(in_query, recompute);
  assert(first && ledger.Verify(txt_query, recompute) &&
         ledger.Verify(sibling_query, recompute));
  const auto base_revision = ledger.revision();
  const auto all_checked = [&] {
    return ledger.Verify(in, {}) && ledger.Verify(txt, {}) &&
           ledger.Verify(sibling, {});
  };
  ledger.DiscoverPath(root + "/indexed-long/new.in");
  ledger.DiscoverPath(parent + "/not-a-member.log");
  ledger.DiscoverPath(parent + "/sub/descendant.in");
  ledger.DiscoverPath(parent + "/../indexed/new.in");
  ledger.DiscoverPath("alias");
  assert(all_checked() && ledger.revision() == base_revision);

  Write("indexed/new.in", "new member");
  ledger.DiscoverPath(parent + "/new.in");
  assert(!ledger.Verify(in, {}) && ledger.Verify(txt, {}) &&
         ledger.Verify(sibling, {}));
  assert(!ledger.Cell(in_query)->dirty && !ledger.Cell(txt_query)->dirty &&
         !ledger.Cell(sibling_query)->dirty);
  assert(ledger.Verify(in, {}, Refresh));
  assert(all_checked());
  assert(ledger.Cell(in_query)->dirty && !ledger.Cell(txt_query)->dirty &&
         !ledger.Cell(sibling_query)->dirty);
  const auto added = ledger.Verify(in_query, recompute);
  assert(added && added != first);

  ledger.DiscoverPath(root);
  assert(!ledger.Verify(in, {}) && !ledger.Verify(txt, {}) &&
         !ledger.Verify(sibling, {}));
  assert(ledger.Verify(in, {}, Refresh));
  assert(ledger.Verify(txt, {}, Refresh));
  assert(ledger.Verify(sibling, {}, Refresh));
  assert(all_checked());
  assert(ledger.Verify(in_query, recompute) == added &&
         !ledger.Cell(in_query)->dirty);
  assert(rename("indexed", "saved-indexed") == 0);
  ledger.DiscoverPath(parent);
  assert(!ledger.Verify(in, {}) && !ledger.Verify(txt, {}) &&
         ledger.Verify(sibling, {}));
  assert(!ledger.Verify(in, {}, Refresh));
  assert(symlink("saved-indexed", "indexed") == 0);
  assert(!ledger.Verify(in, {}, Refresh));
  assert(unlink("indexed") == 0 && rename("saved-indexed", "indexed") == 0);
  assert(unlink("indexed/new.in") == 0);
  assert(ledger.Verify(in, {}, Refresh));
  assert(ledger.Verify(txt, {}, Refresh));
  assert(all_checked());
  assert(ledger.Verify(in_query, recompute) == first);

  assert(ledger.BeginRevision() && ledger.Verify(sibling, {}, Refresh));
  ledger.DiscoverPath(parent);
  assert(!ledger.Verify(in, {}) && !ledger.Verify(txt, {}) &&
         ledger.Verify(sibling, {}));
  assert(ledger.Verify(in, {}, Refresh));
  assert(ledger.Verify(txt, {}, Refresh));
  assert(all_checked());
  assert(chdir("..") == 0 && rename("directory-scope", "saved-scope") == 0);
  assert(mkdir("directory-scope", 0700) == 0 && chdir("directory-scope") == 0);
  assert(mkdir("indexed", 0700) == 0);
  Write("indexed/new.in", "current namespace");
  const auto prior = ledger.counters().physical_changes;
  assert(ledger.ReconcileObservations({{parent + "/new.in"}, true}) &&
         ledger.counters().physical_changes == prior);
  assert(!ledger.Verify(in_query, recompute, Refresh));
  assert(chdir("..") == 0);
}

void ScopedDirectoryDomains() {
  using namespace capsule_arena;
  for (const char* directory : {"scoped-left", "scoped-right"}) {
    assert(mkdir(directory, 0700) == 0);
    Write(std::string(directory) + "/one.in", "one");
    Write(std::string(directory) + "/tail", "tail");
  }
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(1);
  assert(ledger.BindGeneration(owner, 1));
  const auto seed = [&](uint64_t component, const std::string& directory) {
    const auto members =
        QueryLedger::ProjectObservation(ReadDirectory(directory + "/*.in"));
    const auto tail =
        QueryLedger::ProjectObservation(ExistsRecord(directory + "/tail"));
    assert(members && tail);
    const auto child =
        ledger.SeedQuery(owner, 1, directory + "-child", "1",
                         {std::cref(*members), std::cref(*tail)}, true);
    const auto root =
        ledger.SeedQuery(owner, 1, directory + "-root", "1 member",
                         {QueryLedger::ChildRead{child, "1"}}, true);
    assert(root.index && ledger.AttachComponent(component, root));
    ledger.TrackScopedDomain(component,
                             QueryLedger::ScopedDomainKind::kDirectory);
    return child;
  };
  const auto left = seed(1, "scoped-left");
  seed(2, "scoped-right");
  std::vector<InputKind> checked;
  const auto refresh = [&](const InputCell& input) {
    checked.push_back(input.kind);
    return Refresh(input);
  };
  char cwd[PATH_MAX];
  assert(getcwd(cwd, sizeof(cwd)));
  const std::string root(cwd);
  const auto before = ledger.counters().visited_edges;
  auto unchanged = ledger.VerifyComponent(1, owner, 1, {}, refresh);
  const std::vector<InputKind> ordered{InputKind::kDirectory,
                                       InputKind::kExists};
  assert(unchanged && !unchanged->changed && unchanged->value == "1 member" &&
         checked == ordered && ledger.counters().visited_edges == before);
  checked.clear();
  Write("scoped-left/one.in", "new bytes, same membership");
  assert(ledger.ReconcileObservations({{root + "/scoped-left/one.in"}, false}));
  assert(ledger.counters().physical_changes == 1);
  unchanged = ledger.VerifyComponent(1, owner, 1, {}, refresh);
  assert(unchanged && !unchanged->changed && checked == ordered &&
         ledger.counters().visited_edges == before);

  Write("scoped-left/two.in", "new member");
  assert(ledger.ReconcileObservations({{root + "/scoped-left/two.in"}, false}));
  checked.clear();
  const auto left_root = ledger.Dependants(left);
  assert(left_root.size() == 1);
  size_t recomputations = 0;
  const auto recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    ++recomputations;
    if (id == left.index) {
      auto members = ReadDirectory("scoped-left/*.in");
      if (!reads.Observe(members))
        return {};
      return std::to_string(members.fields.size() - 3);
    }
    assert(id == *left_root.begin());
    const auto value = reads.Read(left);
    return value ? std::optional<std::string>(std::string(*value) + " member")
                 : std::nullopt;
  };
  const auto changed = ledger.VerifyComponent(1, owner, 1, recompute, refresh);
  assert(changed && changed->changed && changed->value == "2 member" &&
         recomputations == 2 && checked.size() == 1 &&
         checked.front() == InputKind::kDirectory &&
         ledger.Cell(left)->ordered_dependency_edges.size() == 1);
  checked.clear();
  const auto changed_visits = ledger.counters().visited_edges;
  const auto peer = ledger.VerifyComponent(2, owner, 1, {}, refresh);
  assert(peer && !peer->changed && peer->value == "1 member" &&
         checked == ordered &&
         ledger.counters().visited_edges == changed_visits);

  assert(rename("scoped-right", "scoped-right-old") == 0 &&
         symlink("scoped-right-old", "scoped-right") == 0);
  assert(ledger.ReconcileObservations({{root + "/scoped-right"}, true}));
  checked.clear();
  assert(!ledger.VerifyComponent(2, owner, 1, {}, refresh) &&
         checked.size() == 1 &&
         ledger.counters().visited_edges == changed_visits);
  assert(!ledger.VerifyComponent(2, std::make_shared<const int>(1), 1, {},
                                 refresh));
}

void CurrentDirectoryDomainMembership() {
  using namespace capsule_arena;
  assert(mkdir("retired-domain", 0700) == 0 &&
         mkdir("current-domain", 0700) == 0);
  Write("retired-domain/first.in", "old");
  Write("current-domain/first.in", "current");
  const auto budget = std::make_shared<ComponentSnapshot::Budget>(1024 * 1024);
  QueryLedger ledger(1024 * 1024, budget->Reserve(4096));
  const auto owner = std::make_shared<const int>(1);
  assert(ledger.BindGeneration(owner, 1));
  const auto old =
      QueryLedger::ProjectObservation(ReadDirectory("retired-domain/*.in"));
  const auto current =
      QueryLedger::ProjectObservation(ReadDirectory("current-domain/*.in"));
  assert(old && current);
  const auto old_child =
      ledger.SeedQuery(owner, 1, "old child", "one", {std::cref(*old)}, true);
  const auto new_child = ledger.SeedQuery(owner, 1, "new child", "one",
                                          {std::cref(*current)}, true);
  const auto root =
      ledger.SeedQuery(owner, 1, "root", "selected",
                       {QueryLedger::ChildRead{old_child, "one"}}, true);
  assert(root.index && new_child.index && ledger.AttachComponent(1, root));
  const auto before_plan = ledger.owned_bytes();
  ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
  const auto plan_bytes = ledger.owned_bytes() - before_plan;
  assert(plan_bytes && budget->retained_bytes() == ledger.owned_bytes());
  const auto shallow = [&] {
    const auto before = ledger.counters().visited_edges;
    const auto result = ledger.VerifyComponent(1, owner, 1, {}, Refresh);
    assert(result && result->value == "selected" &&
           ledger.counters().visited_edges == before);
  };
  shallow();

  const auto install = [&](std::string_view child_result,
                           const InputProjection& input) {
    return ledger.ReplaceQueries(
        owner, 1,
        {{new_child, child_result, {std::cref(input)}},
         {root, "selected", {QueryLedger::ChildRead{new_child, child_result}}}},
        FilesystemObservationEpoch());
  };
  assert(install("one", *current));
  assert(ledger.Dependants(old_child).empty() &&
         ledger.Dependants(new_child).count(root.index));
  assert(ledger.owned_bytes() == before_plan + 512 &&
         budget->retained_bytes() == ledger.owned_bytes());
  ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
  assert(ledger.owned_bytes() == before_plan + 512 + plan_bytes);

  assert(unlink("retired-domain/first.in") == 0);
  const auto old_recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    assert(id == old_child.index);
    if (!reads.Observe(ReadDirectory("retired-domain/*.in")))
      return {};
    return "none";
  };
  assert(ledger.Verify(old_child, old_recompute, Refresh) == "none");
  shallow();  // Touching the dropped query must leave this new plan installed.

  Write("current-domain/second.in", "changed current facts");
  assert(ledger.BeginRevision());
  size_t calls = 0;
  const auto recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    ++calls;
    if (id == new_child.index) {
      if (!reads.Observe(ReadDirectory("current-domain/*.in")))
        return {};
      return "two";
    }
    assert(id == root.index);
    return reads.Read(new_child) == "two"
               ? std::optional<std::string>("selected")
               : std::nullopt;
  };
  const auto equal = ledger.VerifyComponent(1, owner, 1, recompute, Refresh);
  assert(equal && !equal->changed && calls == 2);
  const auto changed_input =
      QueryLedger::ProjectObservation(ReadDirectory("current-domain/*.in"));
  assert(changed_input);
  ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
  for (int iteration = 0; iteration < 16; ++iteration) {
    const auto before = ledger.owned_bytes();
    assert(install("two", *changed_input));
    const auto retired = ledger.owned_bytes();
    assert(retired == before + 512 - plan_bytes);
    auto pressure = budget->Reserve(1024 * 1024);
    assert(pressure && budget->retained_bytes() == 1024 * 1024);
    ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
    assert(ledger.owned_bytes() == retired);
    pressure.reset();
    ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
    assert(ledger.owned_bytes() == retired + plan_bytes &&
           budget->retained_bytes() == ledger.owned_bytes());
    shallow();
  }

  const auto before_rebind = ledger.owned_bytes();
  const auto other_owner = std::make_shared<const int>(2);
  assert(ledger.BindGeneration(other_owner, 2));
  assert(ledger.owned_bytes() == before_rebind - plan_bytes);
  ledger.TrackScopedDomain(1, QueryLedger::ScopedDomainKind::kDirectory);
  assert(ledger.owned_bytes() == before_rebind - plan_bytes &&
         budget->retained_bytes() == ledger.owned_bytes());
}

void ResolutionEventOrder() {
  using namespace capsule_arena;
  using Kind = ResolutionEventKind;
  std::vector<std::pair<Kind, size_t>> seen;
  const auto record = [&](Kind kind, size_t index) {
    seen.emplace_back(kind, index);
    return true;
  };
  assert(VisitResolutionEventOrder("ofoof", 2, 3, record));
  assert((seen == std::vector<std::pair<Kind, size_t>>{{Kind::kOperation, 0},
                                                       {Kind::kFact, 0},
                                                       {Kind::kOperation, 1},
                                                       {Kind::kOperation, 2},
                                                       {Kind::kFact, 1}}));
  seen.clear();
  for (std::string_view invalid : {"ofoo", "ofooff", "ofoox", "oofoo"})
    assert(!VisitResolutionEventOrder(invalid, 2, 3, record) && seen.empty());
  assert(!VisitResolutionEventOrder("", ObservationBlock::kRecordLimit, 1,
                                    record) &&
         seen.empty());
}
void ExactSelectedProjectionCollision() {
  using namespace capsule_arena;
  resolved_graph::ContextTable values(
      [](std::string_view) { return std::string("same-digest"); });
  const auto old_rule = values.Bind("selected recipe and prerequisites");
  const auto new_rule = values.Bind("changed recipe and prerequisites");
  const auto scope = values.Bind("current owned scope");
  assert(old_rule != new_rule && old_rule != scope && new_rule != scope);
  assert(values.Bind(std::string(values.Get(old_rule))) == old_rule);
  QueryLedger ledger;
  const auto selected = ledger.SetInput(InputKind::kRule, Domain::kCatalogue,
                                        "producer", values.Get(old_rule));
  const auto bindings = ledger.SetInput(InputKind::kBinding, Domain::kScope,
                                        "producer", values.Get(scope));
  const auto query = ledger.Query("current producer");
  const auto recompute = [&](uint32_t, QueryLedger::Reads& reads) {
    const auto rule = reads.Read(selected);
    const auto bound = reads.Read(bindings);
    assert(rule && bound && *bound == values.Get(scope));
    return std::string(*rule);
  };
  assert(ledger.Verify(query, recompute) == values.Get(old_rule));
  assert(ledger.SetInput(InputKind::kRule, Domain::kCatalogue, "producer",
                         values.Get(new_rule)) == selected);
  assert(ledger.Verify(query, recompute) == values.Get(new_rule));
}
void TypedFacts() {
  Write("input", "one");
  {
    assert(!ObservationLog::Active());
    ScopedFileObservations snapshot;
    assert(Exists("input"));
    assert(snapshot.Identities().count("input") == 1);
    assert(Exists(std::string("input")));
    assert(snapshot.Identities().size() == 1);
    assert(Exists(std::string_view("input")));
    assert(snapshot.Identities().size() == 1);
  }
  auto exists = ExistsRecord("input");
  struct stat metadata;
  ObservationRecord old;
  {
    ObservationLog log(false);
    assert(ObserveFile("input", &metadata));
    old = log.records()[0];
    assert(old.kind == ObservationKind::Metadata);
  }
  ObservationRecord decoded;
  assert(ObservationRecord::Decode(old.Encode(), &decoded));
  assert(decoded.kind == ObservationKind::Metadata && decoded.Validate());
  Write("replacement", "completely different content and inode");
  assert(rename("replacement", "input") == 0);
  assert(exists.Validate() && !old.Validate());
  assert(utimensat(AT_FDCWD, "input", nullptr, 0) == 0);
  assert(exists.Validate());
  auto missing = ExistsRecord("missing");
  auto notdir = ExistsRecord("input/child");
  assert(missing.fields[3] == std::to_string(ENOENT));
  assert(notdir.fields[3] == std::to_string(ENOTDIR));
  assert(missing.Validate() && notdir.Validate());
  Write("missing", "created candidate");
  assert(!missing.Validate());
  assert(mkdir("directory", 0700) == 0);
  assert(symlink("input", "link") == 0);
  auto link = ExistsRecord("link");
  ObservationRecord kind;
  {
    ObservationLog log(false);
    assert(ObserveKind("link") == S_IFREG);
    kind = log.records()[0];
  }
  assert(unlink("link") == 0 && symlink("directory", "link") == 0);
  assert(link.Validate() && !kind.Validate());
  assert(chdir("directory") == 0);
  assert(
      !link.Validate());  // Relative lexical spelling has a different context.
  assert(chdir("..") == 0);
  assert(symlink("loop", "loop") == 0);
  {
    ObservationLog log(false);
    assert(!Exists("loop") && errno == ELOOP && !log.valid());
  }
  {
    ObservationLog log(false);
    CaptureProviderObservation("link", "input", "ordered a,b");
    assert(log.records()[0].kind == ObservationKind::Provider);
    assert(!log.records()[0].Validate());  // Requires the evaluator catalogue.
    const auto first = log.records()[0].Encode();
    CaptureProviderObservation("link", "directory", "ordered a,b");
    assert(first != log.records()[1].Encode());
  }
  // Permission failures cannot certify false existence, even if repeated.
  assert(mkdir("denied", 0000) == 0);
  const pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    if (geteuid() == 0)
      assert(seteuid(65534) == 0);
    ObservationLog log(false);
    assert(!Exists("denied/child"));
    assert(errno == EACCES && !log.valid());
    _exit(0);
  }
  int status;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0);
}

void PersistentQueries() {
  using namespace capsule_arena;
  QueryLedger ledger;
  auto owner = std::make_shared<const int>(1);
  assert(ledger.BindGeneration(owner, 17));
  auto choice =
      ledger.SetInput(InputKind::kBinding, Domain::kScope, "choice", "a");
  auto a = ledger.SetInput(InputKind::kRule, Domain::kCatalogue, "a", "1");
  auto b = ledger.SetInput(InputKind::kRule, Domain::kCatalogue, "b", "1");
  auto selected = ledger.Query("selected rule");
  auto plus = ledger.Query("selected + 1");
  int selected_calls = 0, plus_calls = 0, obsolete_reads = 0;
  bool obsolete_fails = false;
  std::string current_choice = "a", current_a = "1", current_b = "1";
  QueryLedger::CurrentInput current =
      [&](const InputCell& input) -> std::optional<std::string> {
    if (input.canonical_key == "choice")
      return current_choice;
    if (input.canonical_key == "a") {
      if (obsolete_fails) {
        ++obsolete_reads;
        ScopedFilesystemEffect obsolete_effect;
        return {};
      }
      return current_a;
    }
    return current_b;
  };
  QueryLedger::Recompute compute =
      [&](uint32_t query,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (query == selected.index) {
      ++selected_calls;
      auto branch = reads.Read(choice);
      if (!branch)
        return {};
      auto result = reads.Read(*branch == "a" ? a : b);
      return result ? std::optional<std::string>(*result) : std::nullopt;
    }
    ++plus_calls;
    auto input = reads.Read(selected);
    if (!input)
      return {};
    return std::to_string(std::stoi(std::string(*input)) + 1);
  };
  assert(ledger.AttachComponent(71, plus));
  assert(ledger.VerifyComponent(71, owner, 17, compute, current)->value == "2");
  const auto changed = ledger.Cell(selected)->changed_at;
  assert(ledger.BeginRevision());
  current_choice = "b";
  obsolete_fails = true;
  auto equal = ledger.VerifyComponent(71, owner, 17, compute, current);
  assert(equal && equal->value == "2" && !equal->changed);
  assert(obsolete_reads == 0 && selected_calls == 2 && plus_calls == 1);
  assert(ledger.Cell(selected)->changed_at == changed);
  assert(ledger.Dependants(a).empty() &&
         ledger.Dependants(b).count(selected.index));
  assert(ledger.BeginRevision());
  current_b = "7";
  auto unequal = ledger.VerifyComponent(71, owner, 17, compute, current);
  assert(unequal && unequal->value == "8" && unequal->changed);
  assert(plus_calls == 2 && ledger.counters().recomputed_equal == 1);
  assert(!ledger.VerifyComponent(71, std::make_shared<const int>(1), 17,
                                 compute, current));
  assert(!ledger.VerifyComponent(71, owner, 18, compute, current));
  assert(ledger.owned_bytes() <= QueryLedger::kByteLimit);
  // Rebinding a resident ledger invalidates its external reads. A stale
  // generation must not replace the new owner or make the memo current.
  assert(ledger.BindGeneration(owner, 18));
  assert(!ledger.Verify(plus, compute));
  assert(ledger.VerifyComponent(71, owner, 18, compute, current)->value == "8");
  assert(!ledger.BindGeneration(owner, 17));
  assert(ledger.VerifyComponent(71, owner, 18, compute, current)->value == "8");
  // Mutation during the authoritative callback must refuse a green memo.
  auto mutation = ledger.Query("effect barrier");
  QueryLedger::Recompute effect =
      [&](uint32_t, QueryLedger::Reads&) -> std::optional<std::string> {
    assert(!ledger.BeginRevision());
    return {};
  };
  assert(!ledger.Verify(mutation, effect));
  QueryLedger::Recompute mid_effect =
      [&](uint32_t, QueryLedger::Reads&) -> std::optional<std::string> {
    ScopedFilesystemEffect effect;
    return "must not publish after effect";
  };
  assert(!ledger.Verify(mutation, mid_effect));
  assert(!ledger.Cell(mutation)->result_id);

  auto discovered = ledger.Query("new authoritative dependencies");
  QueryLedger::Recompute discover =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    auto fresh = reads.Project({InputKind::kBinding,
                                Domain::kScope,
                                "previously undefined",
                                "defined/exported",
                                {}});
    return fresh ? std::optional<std::string>(*fresh) : std::nullopt;
  };
  assert(ledger.Verify(discovered, discover) == "defined/exported");

  QueryLedger bounded;
  bool refused = false;
  for (int i = 0; i < 40; ++i) {
    std::string key(512 * 1024, 'x');
    key[0] = static_cast<char>('A' + i);
    if (!bounded.Query(key).index) {
      refused = true;
      break;
    }
  }
  assert(refused && bounded.owned_bytes() <= QueryLedger::kByteLimit);

  // A later fresh projection must not validate an answer computed from an
  // earlier value in the same callback, nor an earlier child read.
  QueryLedger conflicting;
  const auto x =
      conflicting.SetInput(InputKind::kBinding, Domain::kScope, "x", "1");
  const auto q = conflicting.Query("read then change x");
  QueryLedger::Recompute conflict =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    auto before = reads.Read(x);
    assert(before);
    auto after =
        reads.Project({InputKind::kBinding, Domain::kScope, "x", "2", {}});
    assert(after == "2");
    return std::string(*before);
  };
  assert(!conflicting.Verify(q, conflict));
  assert(!conflicting.Cell(q)->result_id);
  assert(conflicting.Verify(q, conflict) == "2");

  QueryLedger siblings;
  auto operand =
      siblings.SetInput(InputKind::kBinding, Domain::kScope, "x", "1");
  auto child = siblings.Query("earlier child");
  auto parent = siblings.Query("later sibling changes earlier child input");
  QueryLedger::Recompute sibling_conflict =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id == child.index) {
      auto value = reads.Read(operand);
      return value ? std::optional<std::string>(*value) : std::nullopt;
    }
    auto value = reads.Read(child);
    assert(value);
    assert(reads.Project({InputKind::kBinding, Domain::kScope, "x", "2", {}}) ==
           "2");
    return std::string(*value);
  };
  assert(!siblings.Verify(parent, sibling_conflict));
  assert(!siblings.Cell(parent)->result_id);
  assert(siblings.Verify(parent, sibling_conflict) == "2");

  QueryLedger replay;
  auto replay_x =
      replay.SetInput(InputKind::kBinding, Domain::kScope, "x", "1");
  auto trigger =
      replay.SetInput(InputKind::kBinding, Domain::kScope, "trigger", "0");
  auto left = replay.Query("earlier replay child");
  auto right = replay.Query("later replay child");
  auto replay_parent = replay.Query("old-edge replay conflict");
  int right_calls = 0;
  QueryLedger::Recompute replay_compute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id == left.index) {
      auto value = reads.Read(replay_x);
      return value ? std::optional<std::string>(*value) : std::nullopt;
    }
    if (id == right.index) {
      // Force cell relocation while the parent is replaying this edge.
      if (++right_calls == 2)
        for (int i = 0; i < 32; ++i)
          assert(replay.Query("extra " + std::to_string(i)).index);
      auto value = reads.Read(trigger);
      if (!value)
        return {};
      if (*value == "1")
        assert(reads.Project(
                   {InputKind::kBinding, Domain::kScope, "x", "2", {}}) == "2");
      return "equal sibling result";
    }
    auto value = reads.Read(left);
    if (!value || !reads.Read(right))
      return {};
    return std::string(*value);
  };
  assert(replay.Verify(replay_parent, replay_compute) == "1");
  const auto previous = *replay.Cell(replay_parent);
  assert(replay.BeginRevision());
  replay.SetInput(InputKind::kBinding, Domain::kScope, "x", "1");
  replay.SetInput(InputKind::kBinding, Domain::kScope, "trigger", "1");
  assert(!replay.Verify(replay_parent, replay_compute));
  const auto* refused_trace = replay.Cell(replay_parent);
  assert(refused_trace->result_id == previous.result_id &&
         refused_trace->verified_at == previous.verified_at &&
         refused_trace->changed_at == previous.changed_at);
  assert(refused_trace->ordered_dependency_edges.size() == 2 &&
         replay.Dependants(left).count(replay_parent.index) &&
         replay.Dependants(right).count(replay_parent.index));
  assert(replay.Verify(replay_parent, replay_compute) == "2");
  assert(right_calls == 2);
}

void SharedLedgerBudget() {
  using namespace capsule_arena;
  auto budget = std::make_shared<ComponentSnapshot::Budget>(16 * 1024);
  auto initial = budget->Reserve(4096);
  assert(initial && initial->bytes() == 4096);
  auto ledger = std::make_shared<QueryLedger>(QueryLedger::kByteLimit, initial);
  initial.reset();
  const auto first = ledger->Query("first");
  assert(first.index && budget->retained_bytes() == ledger->owned_bytes());
  auto other = budget->Reserve(16 * 1024);
  assert(other && budget->retained_bytes() == 16 * 1024);
  assert(!ledger->Query("cannot fit").index);
  assert(ledger->Query("first").index == first.index);
  other.reset();
  assert(ledger->Query("cannot fit").index);
  assert(ledger->Query("first").index == first.index);
  assert(budget->retained_bytes() == ledger->owned_bytes());
  auto draft_budget = GenerationDraftBudget();
  auto blocked = draft_budget->Reserve(capsule_admission::kDraftLimit);
  assert(blocked && blocked->bytes() == capsule_admission::kDraftLimit);
  int calls = 0;
  const auto recompute = [&](uint32_t, QueryLedger::Reads&) {
    ++calls;
    return std::optional<std::string>("fresh");
  };
  assert(!ledger->Verify(first, recompute) && calls == 0);
  blocked.reset();
  assert(ledger->Verify(first, recompute) == "fresh" && calls == 1);
  assert(draft_budget->retained_bytes() == 0);
  auto alias = ledger;
  ledger.reset();
  assert(budget->retained_bytes() > 0);
  alias.reset();
  assert(budget->retained_bytes() == 0);
}

void RuntimeInputs() {
  using namespace capsule_arena;
  QueryLedger ledger;
  auto owner = std::make_shared<const int>(7);
  assert(ledger.BindGeneration(owner, 3));
  auto observation = ExistsRecord("input");
  const auto input = ledger.Observe(observation);
  assert(input.index);
  auto query = ledger.Query("real input existence");
  int calls = 0;
  QueryLedger::Recompute compute =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    ++calls;
    auto bytes = reads.Read(input);
    ObservationRecord current;
    if (!bytes || !ObservationRecord::Decode(*bytes, &current))
      return {};
    return current.fields[2];
  };
  assert(ledger.AttachComponent(7, query));
  assert(ledger.VerifyComponent(7, owner, 3, compute, Refresh)->value == "1");
  assert(ledger.AttachComponent(8, query));
  assert(ledger.Verify(query, compute, Refresh) == "1");
  Write("input", "metadata changed again");
  const size_t bytes = ledger.owned_bytes();
  for (int i = 0; i < 2; ++i) {
    ledger.DiscoverPath("input");
    assert(!ledger.Cell(query)->dirty && !ledger.Verify(input, {}));
    assert(!ledger.VerifyComponent(7, owner, 3, compute));
    assert(!ledger.VerifyComponent(7, owner, 3, compute, Refresh)->changed);
    assert(!ledger.VerifyComponent(8, owner, 3, compute)->changed);
    assert(ledger.Verify(input, {}) && ledger.owned_bytes() == bytes);
  }
  {
    ScopedFilesystemEffect effect;
    assert(!ledger.VerifyComponent(7, owner, 3, compute, Refresh));
  }
  assert(!ledger.VerifyComponent(7, owner, 3, compute));
  assert(ledger.VerifyComponent(7, owner, 3, compute, Refresh)->value == "1");
  assert(ledger.Verify(query, compute, Refresh) == "1");
  assert(calls == 1 && ledger.counters().physical_changes == 2);
  assert(unlink("input") == 0);
  ledger.DiscoverPath("input");
  assert(ledger.Verify(query, compute, Refresh) == "0");
  for (int component : {8, 7}) {
    const auto result = ledger.VerifyComponent(component, owner, 3, {});
    assert(result && result->changed && result->value == "0");
    assert(!ledger.VerifyComponent(component, owner, 3, {})->changed);
  }
  assert(calls == 2);
  ObservationRecord provider;
  {
    ObservationLog log(false);
    CaptureProviderObservation("input", "selected", "ordered a,b");
    provider = log.records()[0];
  }
  auto provider_id = ledger.Observe(provider);
  assert(provider_id.index);
  assert(ledger.BeginRevision());
  // A VPATH catalogue can only be refreshed by the fresh evaluator callback.
  assert(!ledger.Verify(provider_id, compute, Refresh));
  QueryLedger::CurrentInput authoritative_provider =
      [&](const InputCell& cell) -> std::optional<std::string> {
    assert(cell.kind == InputKind::kProvider);
    return provider.Encode();
  };
  assert(ledger.Verify(provider_id, compute, authoritative_provider) ==
         provider.Encode());
  assert(ledger.BeginRevision());
  {
    ScopedFilesystemEffect effect;
    assert(!ledger.Verify(query, compute, Refresh));
  }
}

void HistoricalComponents() {
  using namespace capsule_arena;
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(3);
  const auto foreign = std::make_shared<const int>(3);
  assert(ledger.BindGeneration(owner, 1));
  const auto missing = QueryLedger::ProjectObservation(ExistsRecord("new"));
  const auto obsolete = QueryLedger::ProjectObservation(
      {ObservationKind::SelectionMembership, {"declared", "other", "1"}});
  assert(missing && obsolete);
  assert(!ledger.SeedComponent(4, owner, 1, "old", "missing",
                               {*missing, *obsolete}, false));
  assert(!ledger.SeedComponent(4, foreign, 1, "old", "missing",
                               {*missing, *obsolete}, true));
  assert(ledger.SeedComponent(4, owner, 1, "old", "missing",
                              {*missing, *obsolete}, true));
  Write("new", "new candidate");
  const auto present = QueryLedger::ProjectObservation(ExistsRecord("new"));
  assert(present &&
         ledger.SeedComponent(5, owner, 1, "new", "present", {*present}, true));
  assert(!ledger.VerifyComponent(5, owner, 1, {}));
  int refreshes = 0;
  const auto current =
      [&](const InputCell& input) -> std::optional<std::string> {
    ++refreshes;
    assert(input.kind == InputKind::kExists);
    return Refresh(input);
  };
  auto kept = ledger.VerifyComponent(5, owner, 1, {}, current);
  assert(kept && !kept->changed && kept->value == "present");
  const auto recompute =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    auto bytes = reads.Observe(ExistsRecord("new"));
    return bytes == present->value ? std::optional<std::string>("present")
                                   : std::nullopt;
  };
  auto replaced = ledger.VerifyComponent(4, owner, 1, recompute, current);
  assert(replaced && replaced->changed && replaced->value == "present");
  // Both components shared one ordinary read. The changed first answer
  // stopped replay before the obsolete membership.
  assert(refreshes == 1);

  const auto previous =
      ledger.Cell(ledger.Query("old"))->ordered_dependency_edges[0];
  Write("next", "authoritative replacement");
  const auto next = QueryLedger::ProjectObservation(ExistsRecord("next"));
  const uint64_t epoch = FilesystemObservationEpoch();
  assert(next &&
         ledger.ReplaceComponent(4, owner, 1, "present", {*next}, epoch));
  assert(
      !ledger.Dependants(previous.dependency).count(ledger.Query("old").index));
  assert(!ledger.VerifyComponent(4, owner, 1, {}));
  assert(!ledger.VerifyComponent(4, owner, 1, {}, current)->changed);
  assert(unlink("next") == 0 && ledger.BeginRevision());
  assert(!ledger.VerifyComponent(4, owner, 1, {}, current));
  {
    ScopedFilesystemEffect effect;
  }
  assert(!ledger.ReplaceComponent(4, owner, 1, "present", {*next}, epoch));
}

void LazyPropagation() {
  using namespace capsule_arena;
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(5);
  assert(ledger.BindGeneration(owner, 1));
  const auto input =
      ledger.SetInput(InputKind::kBinding, Domain::kScope, "input", "1");
  const auto parity = ledger.Query("parity");
  const auto label = ledger.Query("parity label");
  int parity_calls = 0, label_calls = 0;
  const auto recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id == parity.index) {
      ++parity_calls;
      const auto number = reads.Read(input);
      return number ? std::optional<std::string>(
                          (number->front() - '0') % 2 ? "odd" : "even")
                    : std::nullopt;
    }
    ++label_calls;
    const auto word = reads.Read(parity);
    return word ? std::optional<std::string>("label " + std::string(*word))
                : std::nullopt;
  };
  assert(ledger.AttachComponent(1, label) && ledger.AttachComponent(2, parity));
  assert(ledger.VerifyComponent(1, owner, 1, recompute)->value == "label odd");
  assert(ledger.VerifyComponent(2, owner, 1, recompute)->value == "odd");
  assert(ledger.SetInput(InputKind::kBinding, Domain::kScope, "input", "3") ==
         input);
  assert(ledger.Cell(parity)->dirty && !ledger.Cell(label)->dirty);
  assert(!ledger.VerifyComponent(1, owner, 1, recompute)->changed);
  assert(!ledger.VerifyComponent(2, owner, 1, recompute)->changed);
  assert(parity_calls == 2 && label_calls == 1);
  assert(ledger.SetInput(InputKind::kBinding, Domain::kScope, "input", "4") ==
         input);
  assert(ledger.VerifyComponent(1, owner, 1, recompute)->value == "label even");
  const auto changed = ledger.VerifyComponent(2, owner, 1, recompute);
  assert(changed && changed->changed && changed->value == "even");

  // An earlier multi-level read still conflicts with a later write to its
  // terminal input, even though only direct reverse users get marked dirty.
  const auto nested = ledger.Query("label before later projection");
  const auto conflict =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id != nested.index)
      return recompute(id, reads);
    auto before = reads.Read(label);
    assert(before);
    assert(reads.Project(
               {InputKind::kBinding, Domain::kScope, "input", "5", {}}) == "5");
    return std::string(*before);
  };
  assert(!ledger.Verify(nested, conflict));
  assert(!ledger.Cell(nested)->result_id);
  assert(ledger.Verify(nested, conflict) == "label odd");
}

void MixedPacket() {
  using graph_capsule::Operation;
  using graph_capsule::Producer;
  using graph_capsule::Record;
  Record packet;
  packet.key = "checked packet";
  Producer root;
  root.names[0] = root.names[1] = "root";
  root.flags = std::string(14, '0');
  root.scope = "scope";
  root.key = "root";
  root.line = root.rule_line = "-1";
  root.output_kind = "regular";
  root.result_identity = "root result";
  Producer child = root;
  child.names[0] = child.names[1] = "child";
  child.key = "child";
  child.result_identity = "child result";
  child.leaf = true;
  child.facts = {"C"};
  child.fact_reads = {{0, false}};
  child.event_order = "f";
  root.inputs[0] = {"child"};
  const resolved_graph::ChildQuery query{"child", "child", "root",  "",
                                         "scope", "child", "child", "result"};
  std::string request;
  AppendGraphString("0", &request);
  AppendGraphString("0", &request);
  query.AppendTo(&request);
  root.operations.push_back({Operation::Kind::kIntern, "root symbol", {}});
  root.operations.push_back({Operation::Kind::kChild, "1", request});
  root.facts = {"A", "B"};
  root.fact_reads = {{0, false}, {1, true}, {1, false}};
  root.event_order = "foof";
  packet.producers = {root, child};
  packet.ordered_facts = {"A", "C", "B"};
  packet.ordered_facts_complete = true;
  packet.mixed_facts_complete = true;
  Record decoded;
  assert(Record::Decode(packet.Encode(), &decoded) &&
         decoded.mixed_facts_complete && !decoded.event_order_complete &&
         decoded.Encode() == packet.Encode());
  packet.event_order_complete = true;
  assert(Record::Decode(packet.Encode(), &decoded) &&
         decoded.event_order_complete && decoded.Encode() == packet.Encode());
  for (std::string_view invalid : {"foo", "fooff", "foox", "fofo"}) {
    packet.producers[0].event_order = invalid;
    assert(!Record::Decode(packet.Encode(), &decoded));
  }
  packet.producers[0].event_order = "foof";
  packet.producers[1].event_order.assign(ObservationBlock::kRecordLimit, 'f');
  assert(packet.Encode().empty());
  packet.producers[1].event_order = "f";
  std::swap(packet.producers[0].fact_reads[1],
            packet.producers[0].fact_reads[2]);
  assert(!Record::Decode(packet.Encode(), &decoded));
  packet.event_order_complete = false;
  assert(!Record::Decode(packet.Encode(), &decoded));
  packet.mixed_facts_complete = false;
  assert(Record::Decode(packet.Encode(), &decoded) &&
         decoded.ordered_facts_complete && !decoded.mixed_facts_complete);
}

void MixedOrderedCapture() {
  using namespace capsule_arena;
  Write("parent-first", "A");
  Write("child-previous", "C");
  Write("parent-last", "B");
  const auto first =
      QueryLedger::ProjectObservation(ExistsRecord("parent-first"));
  const auto previous =
      QueryLedger::ProjectObservation(ExistsRecord("child-previous"));
  const auto last =
      QueryLedger::ProjectObservation(ExistsRecord("parent-last"));
  assert(first && previous && last);
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(9);
  assert(ledger.BindGeneration(owner, 1));
  const auto child = ledger.SeedQuery(owner, 1, "child", "chosen",
                                      {std::cref(*previous)}, true);
  const QueryLedger::ChildRead chosen{child, "chosen"};
  assert(!ledger
              .SeedQuery(owner, 1, "wrong parent", "old graph",
                         {QueryLedger::ChildRead{child, "older"}}, true)
              .index);
  const auto parent =
      ledger.SeedQuery(owner, 1, "parent", "same graph",
                       {std::cref(*first), chosen, std::cref(*last)}, true);
  assert(child.index && parent.index && ledger.AttachComponent(1, parent));
  std::vector<std::string> visited;
  const auto current = [&](const InputCell& input) {
    visited.emplace_back(input.canonical_key);
    return Refresh(input);
  };
  assert(ledger.VerifyComponent(1, owner, 1, {}, current)->value ==
         "same graph");
  assert((visited ==
          std::vector<std::string>{first->key, previous->key, last->key}));

  Write("child-current", "selected by the authoritative resolver");
  const auto next =
      QueryLedger::ProjectObservation(ExistsRecord("child-current"));
  assert(next);
  const auto changed_at = ledger.Cell(child)->changed_at;
  const auto previous_dependency =
      ledger.Cell(child)->ordered_dependency_edges.front().dependency;
  const uint64_t epoch = FilesystemObservationEpoch();
  const QueryLedger::QueryCapture child_capture{
      child, "chosen", {std::cref(*next)}};
  const QueryLedger::QueryCapture parent_capture{
      parent, "same graph", {std::cref(*first), chosen, std::cref(*last)}};
  assert(
      !ledger.ReplaceQueries(owner, 1, {parent_capture, child_capture}, epoch));
  auto invalid_domain = *first;
  invalid_domain.domain = Domain::kContent;
  const QueryLedger::QueryCapture failed_child{
      child, "changed child", {std::cref(*next)}};
  const QueryLedger::QueryCapture failed_parent{
      parent,
      "changed parent",
      {QueryLedger::ChildRead{child, "changed child"},
       std::cref(invalid_domain)}};
  assert(
      !ledger.ReplaceQueries(owner, 1, {failed_child, failed_parent}, epoch));
  assert(ledger.Cell(child)->changed_at == changed_at &&
         ledger.Dependants(previous_dependency).count(child.index));
  assert(
      ledger.ReplaceQueries(owner, 1, {child_capture, parent_capture}, epoch));
  assert(ledger.Cell(child)->changed_at == changed_at &&
         ledger.Dependants(previous_dependency).empty());
  visited.clear();
  assert(!ledger.VerifyComponent(1, owner, 1, {}, current)->changed);
  assert(
      (visited == std::vector<std::string>{first->key, next->key, last->key}));

  const auto active_dependency =
      ledger.Cell(child)->ordered_dependency_edges.front().dependency;
  const auto recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id == child.index) {
      const auto bytes = reads.Read(active_dependency);
      ObservationRecord answer;
      return bytes && ObservationRecord::Decode(*bytes, &answer) &&
                     answer.fields[2] == "0"
                 ? std::optional<std::string>("missing")
                 : std::nullopt;
    }
    assert(id == parent.index);
    return reads.Read(child) == "missing"
               ? std::optional<std::string>("changed graph")
               : std::nullopt;
  };
  visited.clear();
  assert(unlink("child-current") == 0 && ledger.BeginRevision());
  const auto changed = ledger.VerifyComponent(1, owner, 1, recompute, current);
  assert(changed && changed->changed && changed->value == "changed graph");
  // The changed child invalidates the parent before its obsolete tail read.
  assert((visited == std::vector<std::string>{first->key, next->key}));
}

void LiveProviderProjection() {
  using namespace capsule_arena;
  assert(mkdir("first", 0700) == 0 && mkdir("second", 0700) == 0);
  Write("second/provider-input", "later candidate");
  Evaluator evaluator;
  evaluator.SetVpath("%", "first:second");
  const std::string lexical = "provider-input";
  ObservationRecord provider;
  std::shared_ptr<const ObservationBlock> ordered;
  assert(evaluator.CurrentProviderObservation(
      lexical, ObservationResolutionContext(lexical), &provider, false,
      &ordered));
  assert(provider.fields[2] == "second/provider-input");
  std::vector<std::pair<ObservationKind, std::string>> probes;
  assert(ordered && ordered->Visit([&](const ObservationRecord& probe) {
    probes.emplace_back(probe.kind, probe.fields[0]);
    return true;
  }));
  assert((probes == std::vector<std::pair<ObservationKind, std::string>>{
                        {ObservationKind::Exists, lexical},
                        {ObservationKind::Readlink, lexical},
                        {ObservationKind::Exists, "first/provider-input"},
                        {ObservationKind::Exists, "second/provider-input"}}));
  {
    ObservationLog tape(false);
    ObservationLog::RecordBlock(ordered);
    ObservationLog::Record(provider);
    const auto block = tape.block();
    assert(block);
    const auto availability = graph_capsule::CaptureSelectionAvailability(
        "candidate", "rule", true, *block);
    assert(availability);
    size_t reads = 0;
    assert(graph_capsule::VisitSelectionAvailability(
        *availability, [&](const ObservationRecord&) {
          ++reads;
          return true;
        }));
    assert(reads == ordered->records + 1);
    auto invalid = *availability;
    invalid.fields.back() = "invalid provider record";
    assert(!graph_capsule::VisitSelectionAvailability(
        invalid, [](const ObservationRecord&) { return true; }));
  }
  const auto projection = QueryLedger::ProjectObservation(provider);
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(8);
  assert(projection && ledger.BindGeneration(owner, 1) &&
         ledger.SeedComponent(1, owner, 1, lexical, provider.fields[2],
                              {*projection}, true));
  const auto current = [&](const InputCell& input) {
    return QueryLedger::RefreshRuntimeObservation(input, &evaluator);
  };
  assert(ledger.VerifyComponent(1, owner, 1, {}, current)->value ==
         "second/provider-input");
  const auto dependency = ledger.Cell(ledger.Query(lexical))
                              ->ordered_dependency_edges.front()
                              .dependency;
  const auto recompute =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    const auto bytes = reads.Read(dependency);
    ObservationRecord answer;
    return bytes && ObservationRecord::Decode(*bytes, &answer)
               ? std::optional<std::string>(answer.fields[2])
               : std::nullopt;
  };
  ScopedFileObservations enclosing;
  assert(!Exists("first/provider-input"));
  Write("first/provider-input", "new earlier candidate");
  assert(unlink("second/provider-input") == 0 &&
         symlink("provider-input", "second/provider-input") == 0);
  assert(ledger.BeginRevision());
  const auto changed = ledger.VerifyComponent(1, owner, 1, recompute, current);
  assert(changed && changed->changed &&
         changed->value == "first/provider-input");
  assert(evaluator.CurrentProviderObservation(
      lexical, ObservationResolutionContext(lexical), &provider, false,
      &ordered));
  assert(ordered && ordered->records == 3 &&
         ordered->items.back().record.fields[0] == "first/provider-input");
  evaluator.SetVpath("%", "second:first");
  assert(!evaluator.CurrentProviderObservation(
             lexical, ObservationResolutionContext(lexical), &provider, false,
             &ordered) &&
         !ordered);
  assert(unlink("second/provider-input") == 0);
  Write("second/provider-input", "later candidate");
  assert(ledger.BeginRevision());
  assert(ledger.VerifyComponent(1, owner, 1, recompute, current)->value ==
         "second/provider-input");
}

void EqualTraceExpandsDomain() {
  using namespace capsule_arena;
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(10);
  assert(ledger.BindGeneration(owner, 1));
  const auto scope =
      ledger.SetInput(InputKind::kBinding, Domain::kScope, "scope", "one");
  auto selected = scope;
  const auto child = ledger.Query("selected");
  const auto parent = ledger.Query("parent scope");
  const auto recompute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    auto value = reads.Read(id == child.index ? selected : child);
    return value ? std::optional<std::string>(
                       std::string(*value) +
                       (id == parent.index ? " suffix" : ""))
                 : std::nullopt;
  };
  assert(ledger.AttachComponent(1, parent));
  assert(ledger.VerifyComponent(1, owner, 1, recompute)->value == "one suffix");
  const auto previous = ledger.Cell(child)->changed_at;
  const InputProjection content{
      InputKind::kContent, Domain::kContent, "content", "one", {}};
  assert(ledger.ReplaceQueries(owner, 1, {{child, "one", {std::cref(content)}}},
                               FilesystemObservationEpoch()));
  assert(ledger.Cell(child)->changed_at == previous);
  assert(ledger.SetInput(InputKind::kBinding, Domain::kScope, "scope", "one") ==
         scope);
  selected =
      ledger.SetInput(InputKind::kContent, Domain::kContent, "content", "two");
  assert(selected.index);
  const auto changed = ledger.VerifyComponent(1, owner, 1, recompute);
  assert(changed && changed->changed && changed->value == "two suffix");
}

void MonitorIntervals() {
  char cwd[PATH_MAX];
  assert(getcwd(cwd, sizeof(cwd)));
  const auto prelease = ExistsRecord("prelease");
  CoverageLease lease;
  ChangeBatch initial;
  assert(SubscribeForCapsules({cwd}, &lease, &initial));
  assert(!initial.fallback_reason.empty());
  Write("prior", "before the first barrier");
  size_t reconciliations = 0;
  const auto reconcile = [&](const std::vector<ChangedPath>& changes) {
    assert(!changes.empty());
    ++reconciliations;
    return true;
  };
  MonitoredObservations interval(lease, initial.cursor, reconcile);
  assert(reconciliations == 1);
  assert(!Exists("during"));
  Write("during", "between the read and the after barrier");
  auto captured = interval.Finish({{0, "during"}}, true, reconcile);
  assert(captured && captured->facts && captured->prior_reconciled &&
         captured->ordinary_validation_required &&
         captured->interval.affected && captured->next_cursor &&
         reconciliations == 2);
  assert(captured->facts->records == 1 &&
         captured->facts->items[0].record.fields[0] == "during" &&
         captured->facts->items[0].record.fields[0] != prelease.fields[0]);
  assert(ReleaseSubscription(lease));

  // A real monitor event supplies discovery only. Selection still needs the
  // scan-mode directory observation before it can replace the old result.
  {
    using namespace capsule_arena;
    assert(mkdir("event-directory", 0700) == 0 &&
           mkdir("event-directory-sibling", 0700) == 0);
    const auto projection =
        QueryLedger::ProjectObservation(ReadDirectory("event-directory/*.in"));
    QueryLedger directory_ledger;
    const auto owner = std::make_shared<const int>(1);
    assert(projection && directory_ledger.BindGeneration(owner, 1));
    const auto directory = directory_ledger.SeedQuery(
        owner, 1, "event directory", projection->value,
        {std::cref(*projection)}, true);
    const auto demand = directory_ledger.SeedQuery(
        owner, 1, "event demand", projection->value,
        {QueryLedger::ChildRead{directory, projection->value}}, true);
    assert(demand.index && directory_ledger.AttachComponent(1, demand));
    directory_ledger.TrackScopedDomain(
        1, QueryLedger::ScopedDomainKind::kDirectory);
    ObservationReadMonitor directory_monitor;
    assert(!directory_monitor.Reconcile().incomplete);
    Write("event-directory-sibling/new.in", "unrelated");
    const auto unrelated = directory_monitor.Reconcile();
    assert(unrelated.paths.count(std::string(cwd) +
                                 "/event-directory-sibling/new.in") &&
           directory_ledger.ReconcileObservations(unrelated) &&
           directory_ledger.counters().physical_changes == 0);
    const auto clean =
        directory_ledger.VerifyComponent(1, owner, 1, {}, Refresh);
    assert(clean && !clean->changed &&
           directory_ledger.counters().visited_edges == 0);
    Write("event-directory/new.in", "new member");
    const auto changed = directory_monitor.Reconcile();
    assert(changed.paths.count(std::string(cwd) + "/event-directory/new.in") &&
           directory_ledger.ReconcileObservations(changed) &&
           directory_ledger.counters().physical_changes == 1);
    const auto monitored = [&](const InputCell& input) {
      return QueryLedger::RefreshRuntimeObservation(input, nullptr, {},
                                                    &directory_monitor);
    };
    assert(!directory_ledger.VerifyComponent(1, owner, 1, {}, monitored,
                                             &directory_monitor));
    const auto current =
        [&](uint32_t id,
            QueryLedger::Reads& reads) -> std::optional<std::string> {
      const auto value =
          id == directory.index
              ? reads.Observe(ReadDirectory("event-directory/*.in"))
              : reads.Read(directory);
      return value ? std::optional<std::string>(*value) : std::nullopt;
    };
    const auto fresh =
        directory_ledger.VerifyComponent(1, owner, 1, current, Refresh);
    assert(fresh && fresh->changed && fresh->value != projection->value &&
           directory_ledger.Verify(directory, {}) == fresh->value);
  }

  Write("retake", "present on the first read");
  const auto query = ExistsRecord("retake");
  ObservationReadMonitor monitor;
  ObservationRecord current;
  int reads = 0;
  assert(monitor.Read(query, &current, [&](ObservationRecord* result, auto*) {
    const bool success = query.Refresh(result);
    if (++reads == 1)
      assert(unlink("retake") == 0);
    return success;
  }));
  assert(reads == 2 && current.fields[2] == "0");
  assert(monitor.Reconcile().incomplete);

  assert(mkdir("first-provider", 0700) == 0);
  assert(mkdir("second-provider", 0700) == 0);
  Write("second-provider/source", "initial provider");
  Evaluator evaluator;
  evaluator.SetVpath("%", "first-provider:second-provider");
  const auto context = ObservationResolutionContext("source");
  const ObservationRecord provider{ObservationKind::Provider,
                                   {"source", context, "", ""}};
  int provider_reads = 0;
  assert(monitor.Read(provider, &current,
                      [&](ObservationRecord* result, auto* ordered) {
                        const bool found = evaluator.CurrentProviderObservation(
                            "source", context, result, false, ordered);
                        if (++provider_reads == 1)
                          Write("first-provider/source", "earlier provider");
                        return found;
                      }));
  // The changed path was an earlier negative candidate, disjoint from the
  // provider query's lexical path. Only the actual probe trace intersects it.
  assert(provider_reads == 2 && current.fields[2] == "first-provider/source");
  assert(monitor.Reconcile().incomplete);

  using namespace capsule_arena;
  const auto old_prelease = QueryLedger::ProjectObservation(prelease);
  assert(old_prelease);
  QueryLedger prelease_ledger;
  const auto prelease_owner = std::make_shared<const int>(1);
  assert(prelease_ledger.BindGeneration(prelease_owner, 1) &&
         prelease_ledger.SeedComponent(1, prelease_owner, 1, "prelease",
                                       "absent", {*old_prelease}, true));
  Write("prelease", "created after the original unmonitored read");
  const auto prelease_refresh =
      [&](const InputCell& input) -> std::optional<std::string> {
    return QueryLedger::RefreshRuntimeObservation(input, nullptr, {}, &monitor);
  };
  assert(!prelease_ledger.VerifyComponent(1, prelease_owner, 1, {},
                                          prelease_refresh, &monitor));
  Write("earlier", "present when the component reads it");
  Write("later", "disjoint dependency");
  const auto earlier = QueryLedger::ProjectObservation(ExistsRecord("earlier"));
  const auto later = QueryLedger::ProjectObservation(ExistsRecord("later"));
  assert(earlier && later);
  QueryLedger ledger;
  const auto owner = std::make_shared<const int>(2);
  assert(ledger.BindGeneration(owner, 1) &&
         ledger.SeedComponent(1, owner, 1, "ordered", "both present",
                              {*earlier, *later}, true));
  int earlier_reads = 0, later_reads = 0;
  const auto refresh =
      [&](const InputCell& input) -> std::optional<std::string> {
    if (input.canonical_key == earlier->key) {
      ++earlier_reads;
    } else {
      assert(input.canonical_key == later->key);
      if (++later_reads == 1)
        assert(unlink("earlier") == 0);
    }
    return QueryLedger::RefreshRuntimeObservation(input, nullptr, {}, &monitor);
  };
  assert(!ledger.VerifyComponent(1, owner, 1, {}, refresh, &monitor));
  assert(earlier_reads == 2 && later_reads == 1 &&
         ledger.counters().physical_changes > 0);
  Write("mapped-input", "before");
  const ObservationRecord mapped{
      ObservationKind::Metadata,
      {"mapped-input", GetFileIdentity("mapped-input")}};
  const int mapped_fd = open("mapped-input", O_RDWR | O_CLOEXEC);
  assert(mapped_fd >= 0);
  void* mapped_view =
      mmap(nullptr, 6, PROT_READ | PROT_WRITE, MAP_SHARED, mapped_fd, 0);
  assert(mapped_view != MAP_FAILED);
  monitor.Reconcile();  // Clear creation events before the bracketed read.
  int mapped_reads = 0;
  assert(monitor.Read(mapped, &current, [&](ObservationRecord* result, auto*) {
    const bool accepted = mapped.Refresh(result);
    if (++mapped_reads == 1) {
      memcpy(mapped_view, "after!", 6);
      assert(msync(mapped_view, 6, MS_SYNC) == 0);
    }
    return accepted;
  }));
  assert(mapped_reads >= 3 && current.fields[1] != mapped.fields[1]);
  const auto mapped_changes = monitor.Reconcile();
  assert(mapped_changes.incomplete && mapped_changes.paths.empty());
  assert(munmap(mapped_view, 6) == 0 && close(mapped_fd) == 0);
  Write("alias-target", "value");
  assert(link("alias-target", "hard-alias") == 0);
  assert(symlink("alias-target", "symbolic-alias") == 0);
  for (const char* name : {"hard-alias", "symbolic-alias"}) {
    const auto alias = ExistsRecord(name);
    monitor.Reconcile();
    assert(monitor.Read(alias, &current, [&](ObservationRecord* result, auto*) {
      return alias.Refresh(result);
    }));
    assert(monitor.Reconcile().incomplete);
  }
  char external[] = "/dev/shm/omktr-monitor-provider-XXXXXX";
  assert(mkdtemp(external));
  {
    Evaluator external_evaluator;
    external_evaluator.SetVpath("%", external);
    ObservationReadMonitor external_monitor(&external_evaluator);
    const auto external_context = ObservationResolutionContext("out-of-tree");
    const ObservationRecord external_provider{
        ObservationKind::Provider, {"out-of-tree", external_context, "", ""}};
    int external_reads = 0;
    assert(external_monitor.Read(
        external_provider, &current,
        [&](ObservationRecord* result, auto* ordered) {
          const bool accepted = external_evaluator.CurrentProviderObservation(
              "out-of-tree", external_context, result, false, ordered);
          if (++external_reads == 1)
            Write(std::string(external) + "/out-of-tree", "source");
          return accepted;
        }));
    assert(external_reads == 2 &&
           current.fields[2] == std::string(external) + "/out-of-tree");
    external_evaluator.SetVpath("%", "different-provider");
    assert(!external_monitor.CheckEvaluator(&external_evaluator));
    assert(external_monitor.Reconcile().incomplete);
  }
  std::filesystem::remove_all(external);
  assert(MonitorCommand("stop") == 0 && monitor.Reconcile().incomplete);
  assert(monitor.Read(query, &current, [&](ObservationRecord* result, auto*) {
    return query.Refresh(result);
  }));
  assert(current.fields[2] == "0");
}
}  // namespace
int main(int argc, char** argv) {
  BuildSession session;
  if (argc == 2 && strcmp(argv[1], "--model-capacity") == 0) {
    ModelCapacityOwnership();
    return 0;
  }
  if (argc == 2 && strcmp(argv[1], "--shared-sidecar-capacity") == 0) {
    SharedRequestSidecarCapacity();
    return 0;
  }
  if (argc == 3 && strcmp(argv[1], "--overlapping-sidecar-accounting") == 0) {
    OverlappingSidecarAccounting(argv[2]);
    return 0;
  }
  if (argc == 3 && strcmp(argv[1], "--fact-stats") == 0) {
    FactCheckCounts(argv[2]);
    return 0;
  }
  if (argc == 3 && strcmp(argv[1], "--census-contexts") == 0) {
    FactCensusContexts(argv[2]);
    return 0;
  }
  if (argc == 2) {
    MonitorIntervals();
    std::cout << "strict read intervals passed\n";
    return 0;
  }
  char original[PATH_MAX];
  char temporary[] = "/tmp/omktr-runtime-query-XXXXXX";
  assert(getcwd(original, sizeof(original)) && mkdtemp(temporary));
  assert(chmod(temporary, 0755) == 0 && chdir(temporary) == 0);
  ResolutionEventOrder();
  ExactSelectedProjectionCollision();
  TypedFacts();
  PersistentQueries();
  SharedLedgerBudget();
  RuntimeInputs();
  HistoricalComponents();
  LazyPropagation();
  MixedPacket();
  MixedOrderedCapture();
  LiveProviderProjection();
  CheckedDirectoryProjection();
  DirectoryPathDiscovery();
  ScopedDirectoryDomains();
  CurrentDirectoryDomainMembership();
  EqualTraceExpandsDomain();
  assert(chmod("denied", 0700) == 0 && chdir(original) == 0);
  std::filesystem::remove_all(temporary);
  std::cout << "typed facts and persistent runtime queries passed\n";
}
