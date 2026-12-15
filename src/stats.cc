// FORK MODIFICATION NOTICE (2026)
// Count fact outcomes before formatting their public names and reuse counter
// keys. Skip disabled statistics and keep active counters in the session map.
// Count checked rule membership within its exact current catalogue.
// Keep distinct fact identities within comparable observation scopes.
// Count distinct typed observations and omit incomplete diagnostic receipts.
// Emit a versioned receipt for work counted by a completed Ninja converter.
// Retain structured statistics when text reporting is explicitly disabled.
// Own invocation state and publish coherent generations with typed freshness.
// Use monotonic durations and retain the registry across repeated reports.
// Report build fact outcomes by input type and validation route.
// Fork changes are covered by MPL-2.0; see docs/LICENSING.md.
// Copyright 2015 Google Inc. All rights reserved
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// +build ignore

#include "stats.h"
#include "session.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <map>
#include <mutex>
#include <new>
#include <unordered_map>
#include <vector>

#include "capsule_queries.h"
#include "fact_stats.h"
#include "find.h"
#include "flags.h"
#include "log.h"
#include "observation.h"
#include "stringprintf.h"
#include "timeutil.h"

namespace {

constexpr size_t kCensusRoutes =
    static_cast<size_t>(FactCensusRoute::kJournalFallback) + 1;
constexpr size_t kCensusKinds =
    static_cast<size_t>(ObservationKind::DirectoryMembership) + 1;
enum class CensusScope { kWorkspaceLexical, kTypedContext };
constexpr size_t kCensusScopes = 2;
thread_local FactCensusRoute census_route = FactCensusRoute::kOrdinary;

constexpr const char* kKinds[] = {"legacy_file",
                                  "glob",
                                  "native_find",
                                  "legacy_metadata",
                                  "intern",
                                  "readlink",
                                  "rule_membership",
                                  "resolution_child",
                                  "resolution_scope",
                                  "exists",
                                  "file_kind",
                                  "provider",
                                  "selection_availability",
                                  "mapped_provider",
                                  "content",
                                  "output_receipt",
                                  "directory"};
static_assert(std::size(kKinds) == kCensusKinds);

struct CensusCounts {
  size_t operations = 0, unique = 0, unknown = 0, overflow = 0;
  size_t refused = 0;
};

struct FactCensus {
  std::array<CensusCounts, kCensusKinds> by_kind{};
  std::array<std::array<CensusCounts, kCensusKinds>, kCensusRoutes> by_route{};
  std::array<std::array<CensusCounts, kCensusKinds>, kCensusScopes> by_scope{};
  std::unordered_map<std::string, unsigned> routes_by_key;
  size_t charged = 0;
};

template <class T>
using StatMap = std::map<std::string, T, std::less<>>;

// Avoid allocating a key for each observation of an existing counter.
template <class T, class... Args>
T& Lookup(StatMap<T>& map, const char* name, Args... args) {
  auto it = map.lower_bound(name);
  if (it == map.end() || it->first != name)
    it = map.try_emplace(it, name, args...);
  return it->second;
}

struct StatisticsState {
  std::unique_ptr<FactCensus> census;
  std::mutex mutex;
  StatMap<double> phases;
  StatMap<size_t> counts;
  StatMap<Stats> statistics;
  std::map<std::pair<std::string, std::string>, std::array<size_t, 2>> checks;
};

void MarkDiagnosticsIncomplete() noexcept {
  if (auto* session = BuildSession::Active())
    session->MarkDiagnosticsIncomplete();
}

std::string JsonString(const std::string& value) {
  std::string result = "\"";
  for (unsigned char c : value) {
    if (c == '"' || c == '\\') {
      result += '\\';
      result += c;
    } else if (c < 32) {
      result += StringPrintf("\\u%04x", c);
    } else {
      result += c;
    }
  }
  return result + '"';
}
}  // namespace

Stats* SessionStats(const char* name) {
  if (!g_flags.enable_stat_logs && !g_flags.stats_json)
    return nullptr;
  auto& state = SessionService<StatisticsState>();
  std::lock_guard<std::mutex> lock(state.mutex);
  return &Lookup(state.statistics, name, name);
}
Stats::Stats(const char* name) : name_(name), elapsed_(0), cnt_(0) {}

void Stats::DumpTop() const {
  std::unique_lock<std::mutex> lock(mu_);
  if (detailed_.size() > 0) {
    std::vector<std::pair<std::string, StatsDetails>> details(
        std::min<size_t>(10, detailed_.size()));
    std::partial_sort_copy(detailed_.begin(), detailed_.end(), details.begin(),
                           details.end(), [](const auto& a, const auto& b) {
                             return a.second.elapsed_ > b.second.elapsed_;
                           });

    if (!interesting_.empty()) {
      // No need to print anything out twice
      auto interesting = interesting_;
      for (auto& [n, detail] : details) {
        interesting.erase(n);
      }

      for (auto& name : interesting) {
        auto detail = detailed_.find(name);
        if (detail == detailed_.end()) {
          details.emplace_back(name, StatsDetails());
          continue;
        }
        details.emplace_back(*detail);
      }
    }

    int max_cnt_len = 1;
    for (auto& [name, detail] : details) {
      max_cnt_len = std::max(
          max_cnt_len, static_cast<int>(std::to_string(detail.cnt_).length()));
    }

    for (auto& [name, detail] : details) {
      LOG_STAT(" %6.3f / %*d %s", detail.elapsed_, max_cnt_len, detail.cnt_,
               name.c_str());
    }
  }
}

std::string Stats::String() const {
  std::unique_lock<std::mutex> lock(mu_);
  if (!detailed_.empty())
    return StringPrintf("%s: %f / %d (%zu unique)", name_, elapsed_, cnt_,
                        detailed_.size());
  return StringPrintf("%s: %f / %d", name_, elapsed_, cnt_);
}

std::string Stats::Json() const {
  std::lock_guard<std::mutex> lock(mu_);
  return "{\"name\":" + JsonString(name_) +
         StringPrintf(",\"count\":%d,\"seconds\":%.9f,\"unique\":%zu}", cnt_,
                      elapsed_, detailed_.size());
}

void RecordPhaseTime(const char* name, double seconds) try {
  if (!g_flags.stats_json)
    return;
  auto& state = SessionService<StatisticsState>();
  std::lock_guard<std::mutex> lock(state.mutex);
  Lookup(state.phases, name) += seconds;
} catch (const std::bad_alloc&) {
  MarkDiagnosticsIncomplete();
}

void RecordStatCounter(const char* name, size_t count) try {
  if (!g_flags.stats_json)
    return;
  auto& state = SessionService<StatisticsState>();
  std::lock_guard<std::mutex> lock(state.mutex);
  Lookup(state.counts, name) += count;
} catch (const std::bad_alloc&) {
  MarkDiagnosticsIncomplete();
}

void RecordStatMaximum(const char* name, size_t value) try {
  if (!g_flags.stats_json)
    return;
  auto& state = SessionService<StatisticsState>();
  std::lock_guard<std::mutex> lock(state.mutex);
  auto& maximum = Lookup(state.counts, name);
  maximum = std::max(maximum, value);
} catch (const std::bad_alloc&) {
  MarkDiagnosticsIncomplete();
}

namespace {

const char* FactKind(capsule_arena::InputKind kind) {
  using capsule_arena::InputKind;
  static constexpr const char* names[] = {
      "exists",    "file_kind", "provider",   "readlink",
      "directory", "content",   "freshness",  "output_receipt",
      "rule",      "binding",   "environment"};
  static_assert(std::size(names) ==
                static_cast<size_t>(InputKind::kEnvironment) + 1);
  const auto index = static_cast<size_t>(kind);
  return index < std::size(names) ? names[index] : "unsupported";
}

const char* FactKind(ObservationKind kind) {
  switch (kind) {
    case ObservationKind::File:
      return "legacy_metadata";
    case ObservationKind::Intern:
    case ObservationKind::ResolutionChild:
    case ObservationKind::ResolutionScope:
      return "unsupported";
    default:
      const auto index = static_cast<size_t>(kind);
      return index < std::size(kKinds) ? kKinds[index] : "unsupported";
  }
}

void RecordFactCheckNames(const char* route,
                          const char* kind,
                          bool completed) try {
  auto& state = SessionService<StatisticsState>();
  std::lock_guard<std::mutex> lock(state.mutex);
  ++state.checks[{route, kind}][completed];
} catch (const std::bad_alloc&) {
  MarkDiagnosticsIncomplete();
}

}  // namespace

void RecordFactCheck(const char* route,
                     capsule_arena::InputKind kind,
                     bool completed) {
  if (g_flags.stats_json)
    RecordFactCheckNames(route, FactKind(kind), completed);
}

void RecordFactCheck(const char* route, ObservationKind kind, bool completed) {
  if (g_flags.stats_json)
    RecordFactCheckNames(route, FactKind(kind), completed);
}

static bool DropFactMetricForTest(std::string_view phase) {
  const char* skip = getenv("OMKTR_TEST_FACT_METRICS_DROP");
  if (!skip || (skip != phase && std::string_view(skip) != "both"))
    return false;
  MarkDiagnosticsIncomplete();
  return true;
}

void RecordFactLedgerDispatch(bool journal) {
  if (!g_flags.stats_json || DropFactMetricForTest("dispatch"))
    return;
  RecordStatCounter(journal ? "capsule.fact_checks.ledger.journal_requests"
                            : "capsule.fact_checks.ledger.scan_requests");
}

void RecordFactLedgerOutcome(bool journal, bool checked) {
  if (!g_flags.stats_json || DropFactMetricForTest("outcome"))
    return;
  static constexpr const char* kOutcomes[2][2] = {
      {"capsule.converter.ledger.scan_refused",
       "capsule.converter.ledger.scan_checked"},
      {"capsule.converter.ledger.journal_refused",
       "capsule.converter.ledger.journal_checked"},
  };
  RecordStatCounter(kOutcomes[journal][checked]);
}

ScopedFactCensusRoute::ScopedFactCensusRoute(FactCensusRoute route)
    : previous_(census_route) {
  census_route = route;
}

ScopedFactCensusRoute::~ScopedFactCensusRoute() {
  census_route = previous_;
}

bool FactCensusEnabled() noexcept {
  const auto* session = BuildSession::Active();
  return session && session->fact_census_enabled();
}

uint64_t NewFactCensusCatalogue() noexcept {
  static std::atomic<uint64_t> next{1};
  return FactCensusEnabled() ? next.fetch_add(1, std::memory_order_relaxed) : 0;
}

static void CountFactObservation(ObservationKind kind,
                                 CensusScope scope,
                                 std::string_view spelling,
                                 std::string_view context,
                                 bool checked) noexcept {
  if (!FactCensusEnabled())
    return;
  const int saved_errno = errno;
  try {
    auto& state = SessionService<StatisticsState>();
    std::lock_guard<std::mutex> lock(state.mutex);
    if (!state.census)
      state.census = std::make_unique<FactCensus>();
    auto& census = *state.census;
    const size_t kind_index = static_cast<size_t>(kind);
    const size_t route_index = static_cast<size_t>(census_route);
    const size_t scope_index = static_cast<size_t>(scope);
    auto& total = census.by_kind[kind_index];
    auto& route = census.by_route[route_index][kind_index];
    auto& space = census.by_scope[scope_index][kind_index];
    auto count = [&](size_t CensusCounts::* field) {
      ++(total.*field);
      ++(route.*field);
      ++(space.*field);
    };
    count(&CensusCounts::operations);
    if (!checked) {
      count(&CensusCounts::refused);
    }
    if (!checked || spelling.empty() || spelling.find('\0') != spelling.npos ||
        (scope == CensusScope::kTypedContext && context.empty())) {
      count(&CensusCounts::unknown);
    } else if (spelling.size() > 4096 ||
               context.size() > 4096 - spelling.size()) {
      count(&CensusCounts::overflow);
    } else {
      constexpr size_t kBytes = 1024 * 1024;
      constexpr size_t kKeys = 4096;
      std::string key(1, static_cast<char>(kind_index));
      key += static_cast<char>(scope_index);
      key.append(spelling);
      key += '\0';
      key.append(context);
      const unsigned route_bit = 1U << route_index;
      auto found = census.routes_by_key.find(key);
      const size_t charge = key.capacity() + 128;
      if (found != census.routes_by_key.end()) {
        if (!(found->second & route_bit))
          ++route.unique;
        found->second |= route_bit;
      } else if (census.routes_by_key.size() >= kKeys ||
                 charge > kBytes - census.charged) {
        count(&CensusCounts::overflow);
      } else {
        census.routes_by_key.emplace(std::move(key), route_bit);
        census.charged += charge;
        count(&CensusCounts::unique);
      }
    }
  } catch (const std::bad_alloc&) {
    MarkDiagnosticsIncomplete();
  }
  errno = saved_errno;
}

void RecordFactObservation(ObservationKind kind,
                           std::string_view spelling,
                           bool checked,
                           std::string_view qualifier) noexcept {
  CountFactObservation(kind, CensusScope::kWorkspaceLexical, spelling,
                       qualifier, checked);
}

void RecordFactObservationInContext(ObservationKind kind,
                                    std::string_view spelling,
                                    std::string_view context,
                                    bool checked) noexcept {
  CountFactObservation(kind, CensusScope::kTypedContext, spelling, context,
                       checked);
}

void RecordFactObservation(const ObservationRecord& record,
                           bool checked) noexcept {
  if (!FactCensusEnabled())
    return;
  const auto& fields = record.fields;
  const auto spelling = fields.empty() ? std::string_view{} : fields.front();
  const auto context = fields.size() < 2 ? std::string_view{} : fields[1];
  switch (record.kind) {
    case ObservationKind::Exists:
    case ObservationKind::FileKind:
    case ObservationKind::Content:
    case ObservationKind::OutputReceipt:
    case ObservationKind::DirectoryMembership:
      RecordFactObservationInContext(record.kind, spelling, context, checked);
      break;
    case ObservationKind::Readlink:
      // The checked readlink record carries PATH_MAX, without a namespace
      // context. The ordinary endpoint counts this same capacity.
      RecordFactObservation(record.kind, spelling, checked);
      break;
    default:
      RecordFactObservationInContext(record.kind, {}, {}, checked);
      break;
  }
}

static void RecordCatalogueFact(const ObservationRecord& record,
                                bool checked,
                                uint64_t catalogue) noexcept {
  const auto& fields = record.fields;
  const bool qualified = fields.size() == 3 && (fields[0] == "declared" ||
                                                fields[0] == "prerequisite");
  if (!catalogue || (fields.size() != 2 && !qualified) ||
      (fields.back() != "0" && fields.back() != "1")) {
    RecordFactObservationInContext(record.kind, {}, {}, checked);
    return;
  }
  // The legacy two-field form and "declared" execute the same predicate.
  const bool prerequisite = qualified && fields[0] == "prerequisite";
  std::array<char, 1 + sizeof(catalogue)> context;
  context[0] = prerequisite ? 'p' : 'd';
  for (size_t i = 0; i < sizeof(catalogue); ++i)
    context[i + 1] = static_cast<char>(catalogue >> (8 * i));
  RecordFactObservationInContext(
      record.kind, fields[fields.size() - 2],
      std::string_view(context.data(), context.size()), checked);
}

void RecordScanFactCheck(const char* site,
                         const ObservationRecord& record,
                         bool checked,
                         uint64_t catalogue) {
  RecordFactCheck(site, record.kind, checked);
  if (FactCensusEnabled() &&
      record.kind != ObservationKind::DirectoryMembership) {
    ScopedFactCensusRoute route(FactCensusRoute::kScan);
    if (record.kind == ObservationKind::SelectionMembership)
      RecordCatalogueFact(record, checked, catalogue);
    else
      RecordFactObservation(record, checked);
  }
}

ScopedStatsRecorder::ScopedStatsRecorder(const char* name, const char* msg)
    : st_(SessionStats(name)),
      msg_(msg),
      start_time_(st_ ? GetMonotonicTime() : 0) {}

void ScopedStatsRecorder::MarkInteresting(const std::string& msg) {
  if (!st_ || !g_flags.enable_stat_logs)
    return;
  std::lock_guard<std::mutex> lock(st_->mu_);
  st_->interesting_.emplace(msg);
}

ScopedStatsRecorder::~ScopedStatsRecorder() {
  if (!st_)
    return;
  double elapsed = GetMonotonicTime() - start_time_;
  {
    std::lock_guard<std::mutex> lock(st_->mu_);
    ++st_->cnt_;
    st_->elapsed_ += elapsed;
    if (msg_) {
      auto& details = st_->detailed_[msg_];
      details.elapsed_ += elapsed;
      ++details.cnt_;
    }
  }
  if (msg_ && elapsed > 3.0)
    LOG_STAT("slow %s (%f): %s", st_->name_, elapsed, msg_);
}

namespace {

std::string CensusJson(const FactCensus* census) {
  static constexpr const char* kRoutes[kCensusRoutes] = {
      "ordinary", "scan", "journal", "journal_fallback"};
  static constexpr const char* kScopes[kCensusScopes] = {"workspace-lexical",
                                                         "typed-context"};
  const auto partition = [&](const auto& row) {
    std::string json;
    for (size_t i = 0; i < row.size(); ++i) {
      const auto& c = row[i];
      if (!c.operations)
        continue;
      if (!json.empty())
        json += ',';
      json += JsonString(kKinds[i]) +
              StringPrintf(
                  ":{\"operations\":%zu,\"unique\":%zu,"
                  "\"repeated\":%zu,\"unknown\":%zu,"
                  "\"overflow\":%zu,\"refused\":%zu}",
                  c.operations, c.unique,
                  c.operations - c.unique - c.unknown - c.overflow, c.unknown,
                  c.overflow, c.refused);
    }
    return "{" + json + "}";
  };
  std::string json =
      "{\"schema\":\"typed-observation-census-v3\","
      "\"identity\":\"scoped-logical-operation\","
      "\"by_kind\":";
  json += census ? partition(census->by_kind) : "{}";
  json += ",\"by_route\":{";
  for (size_t i = 0; i < kCensusRoutes; ++i) {
    if (i)
      json += ',';
    json += JsonString(kRoutes[i]) + ":" +
            (census ? partition(census->by_route[i]) : "{}");
  }
  json += "},\"by_scope\":{";
  for (size_t i = 0; i < kCensusScopes; ++i) {
    if (i)
      json += ',';
    json += JsonString(kScopes[i]) + ":" +
            (census ? partition(census->by_scope[i]) : "{}");
  }
  return json + "}}";
}

std::string ConverterRouteJson(const ConverterRouteStats& route,
                               const StatMap<size_t>& measured,
                               const FactCensus* census) {
  // Only these exhaustive event sites have a supported zero. Preserve the
  // sparse stats ABI for tools that still interpret absence independently.
  static constexpr const char* kEvents[] = {
      "capsule.arena.root_key_serializations",
      "capsule.arena.root_key_bytes",
      "reuse.descriptor.scope_builds",
      "reuse.descriptor.scope_enumerations",
      "capsule.arena.scope_freeze_enumerations",
      "dependency.resolver_entries",
      "dependency.ordinary_resolver_entries",
      "recipe.command_evaluation_calls",
      "recipe.runtime_construction_calls",
      "capsule.root_facades",
      "capsule.demanded_boundary_facades",
      "resolved.materialized_facades",
      "capsule.ordinary_reconstructions",
      "capsule.paged.aggregate_consumed_roots",
      "capsule.paged.aggregate_consumed_nodes",
      "capsule.paged.tagged_roots_consumed",
      "capsule.paged.tagged_nodes_consumed",
      "capsule.aggregate.typed_demand_fallbacks",
      "capsule.mixed.selection_partition_refused",
      "capsule.consumer_entries",
      "capsule.consumer_producers",
      "capsule.component.loaded_pages",
      "capsule.paged.loaded_roots",
      "capsule.paged.loaded_nodes",
      "capsule.paged.load_refused",
      "capsule.offset.loaded_pages",
      "capsule.component.resident_roots",
      "capsule.snapshot.legacy_record_decodes",
      "capsule.store.loaded_records",
      "capsule.store.resident_records",
      "capsule.query.visited_edges",
      "capsule.query.recomputations",
      "capsule.query.domain_cutoffs",
      "capsule.query.ordered_value_cutoffs",
      "capsule.query.obsolete_edges_skipped",
      "capsule.query.scoped_domain_queries_skipped",
      "capsule.query.scoped_domain_edges_skipped",
      "capsule.fact_checks.ledger.scan_requests",
      "capsule.converter.ledger.scan_checked",
      "capsule.converter.ledger.scan_refused",
      "capsule.fact_checks.ledger.journal_requests",
      "capsule.converter.ledger.journal_checked",
      "capsule.converter.ledger.journal_refused",
      "capsule.converter.monitor_reads",
      "capsule.journal.intervals",
      "capsule.journal.covered_intervals",
      "capsule.journal.ordinary_reads",
      "capsule.journal.ordinary_retries",
      "capsule.journal.fallback_ordinary",
      "capsule.journal.monitor_unavailable",
      "capsule.journal.typed_ordinary",
      "emission.shards.leaves_written",
      "emission.shards.leaves_reused",
      "emission.shards.index_written",
      "emission.shards.index_reused",
  };
  const bool capsules = g_flags.GraphOptimizationEnabled("graph_capsules");
  const bool journal =
      g_flags.capsule_validation == Flags::CapsuleValidation::kJournal;
  const char* validation = !capsules ? "off" : (journal ? "journal" : "scan");
  const auto invoked = measured.find("capsule.converter.monitor_reads");
  const char* monitor = !capsules || !journal ? "not-selected"
                        : invoked != measured.end() && invoked->second
                            ? "invoked"
                            : "selected-uninvoked";
  std::string json = StringPrintf(
      "{\"schema\":\"capsule-converter-route-v4\",\"role\":\"%s\","
      "\"parent_pid\":%ld,\"request\":%llu,\"ordinary_controller\":%s,"
      "\"validation\":\"%s\",\"emission_shards\":%s,\"monitor\":\"%s\","
      "\"events\":{",
      route.role, route.parent, static_cast<unsigned long long>(route.request),
      route.ordinary_controller ? "true" : "false", validation,
      g_flags.emission_shards ? "true" : "false", monitor);
  bool first = true;
  for (const char* name : kEvents) {
    if (!first)
      json += ',';
    first = false;
    const auto found = measured.find(name);
    json += JsonString(name) +
            StringPrintf(":%zu", found == measured.end() ? 0 : found->second);
  }
  return json + "},\"fact_census\":" + CensusJson(census) + "}";
}

}  // namespace

void ReportAllStats(const ConverterRouteStats* route) {
  if (!g_flags.enable_stat_logs && !g_flags.stats_json)
    return;
  auto& state = SessionService<StatisticsState>();
  std::vector<Stats*> snapshot;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    for (auto& item : state.statistics)
      snapshot.push_back(&item.second);
  }
  for (Stats* st : snapshot) {
    LOG_STAT("%s", st->String().c_str());
    if (g_flags.enable_stat_logs)
      st->DumpTop();
  }
  LOG_STAT("%u find nodes", FindEmulator::GetNodeCount());
  if (!g_flags.stats_json)
    return;
  struct rusage usage = {};
  getrusage(RUSAGE_SELF, &usage);
  std::string json = StringPrintf(
      "{\"schema\":1,\"pid\":%ld,\"clock\":\"CLOCK_MONOTONIC\","
      "\"peak_rss_kib\":%ld,\"phases\":{",
      static_cast<long>(getpid()), usage.ru_maxrss);
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    bool first = true;
    for (const auto& phase : state.phases) {
      if (!first)
        json += ',';
      first = false;
      json += JsonString(phase.first) + StringPrintf(":%.9f", phase.second);
    }
    json += "},\"counters\":{";
    first = true;
    auto& counters = state.counts;
    // Each check has exactly one outcome. Keep absent outcomes sparse.
    try {
      for (const auto& [key, outcomes] : state.checks) {
        const std::string prefix =
            "capsule.fact_checks." + key.first + "." + key.second;
        counters[prefix + ".attempted"] = outcomes[0] + outcomes[1];
        if (outcomes[0])
          counters[prefix + ".refused"] = outcomes[0];
        if (outcomes[1])
          counters[prefix + ".completed"] = outcomes[1];
        counters.try_emplace("capsule.fact_checks.schema", 1);
      }
    } catch (const std::bad_alloc&) {
      MarkDiagnosticsIncomplete();
    }
    for (const auto& counter : counters) {
      if (!first)
        json += ',';
      first = false;
      json += JsonString(counter.first) + StringPrintf(":%zu", counter.second);
    }
    const auto completed =
        counters.find("converter.completed_ninja_generations");
    json += '}';
    const auto& session = BuildSession::Current();
    if (route && !g_flags.import_root && !session.diagnostics_complete()) {
      json += ",\"converter_route_status\":\"incomplete\"";
    } else if (route && !g_flags.import_root && completed != counters.end() &&
               completed->second == 1) {
      if (session.fact_census_enabled())
        json += ",\"converter_route\":" +
                ConverterRouteJson(*route, counters, state.census.get());
      else
        json +=
            ",\"converter_route_status\":\"unsupported-role\","
            "\"converter_diagnostic_role\":" +
            JsonString(route->role);
    }
    json += ",\"statistics\":[";
  }
  std::vector<std::string> records;
  for (Stats* stat : snapshot)
    records.push_back(stat->Json());
  std::sort(records.begin(), records.end());
  for (size_t i = 0; i < records.size(); ++i) {
    if (i)
      json += ',';
    json += records[i];
  }
  json += "]}\n";
  const int fd =
      open(g_flags.stats_json, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) {
    WARN("cannot open statistics file %s: %s", g_flags.stats_json,
         strerror(errno));
    return;
  }
  ssize_t written;
  do {
    written = write(fd, json.data(), json.size());
  } while (written < 0 && errno == EINTR);
  if (written < 0 || static_cast<size_t>(written) != json.size())
    WARN("cannot append complete statistics record to %s", g_flags.stats_json);
  close(fd);
}
