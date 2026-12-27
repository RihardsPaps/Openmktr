// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef SELECTION_QUERY_H_
#define SELECTION_QUERY_H_

#include <algorithm>
#include <array>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "capsule_queries.h"
#include "eval.h"
#include "fileutil.h"
#include "flags.h"
#include "graph_optimization.h"
#include "observation.h"
#include "regen.h"
#include "stats.h"
#include "symtab.h"
#include "timeutil.h"

// Only pure selection answers are retained. The caller owns membership
// validation and current-rule rebinding; graph nodes are never serialized.
// Header-only so the experiment does not require a second build-graph edit.
class SelectionQueryCache {
 public:
  using Check = std::function<bool(const ObservationRecord&)>;
  using Admit = std::function<bool(std::string_view)>;
  SelectionQueryCache(std::string identity,
                      Check membership,
                      const Evaluator* evaluator)
      : identity_(std::move(identity)),
        membership_(std::move(membership)),
        evaluator_(evaluator) {
    AppendGraphString("selection-query-v1", &identity_);
    AppendGraphString(GetFileIdentity(GetExecutablePath()), &identity_);
    AppendGraphString(g_flags.GraphOptimizationIdentity(), &identity_);
    enabled_ = identity_.size() <= kStorageLimit / 4;
    path_ = std::string(g_flags.ninja_dir ? g_flags.ninja_dir : ".") +
            "/.kati_selection" +
            (g_flags.ninja_suffix ? g_flags.ninja_suffix : "");
    if (!enabled_)
      return;
    struct stat metadata;
    std::string payload;
    if (stat(path_.c_str(), &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
        metadata.st_size < 0 ||
        metadata.st_size > static_cast<off_t>(kStorageLimit) ||
        !ReadGraphCache(path_, &payload, nullptr, nullptr, kStorageLimit))
      return;
    std::string_view data(payload);
    std::string identity_record;
    if (!ConsumeGraphString(&data, &identity_record) ||
        identity_record != identity_)
      return;
    std::map<std::string, Entry> decoded;
    while (!data.empty()) {
      std::string key, result;
      std::string_view records;
      if (decoded.size() >= kEntryLimit || !ConsumeGraphString(&data, &key) ||
          key.size() > kFieldLimit || !ConsumeGraphString(&data, &result) ||
          result.size() > kFieldLimit ||
          !ConsumeGraphStringView(&data, &records) ||
          records.size() > ObservationBlock::kByteLimit)
        return;
      auto block = std::make_shared<ObservationBlock>();
      while (!records.empty()) {
        std::string_view bytes;
        ObservationRecord record;
        if (block->records >= ObservationBlock::kRecordLimit ||
            !ConsumeGraphStringView(&records, &bytes) ||
            !ObservationRecord::Decode(bytes, &record) || !Supported(record))
          return;
        if (!block->Append(std::move(record)))
          return;
      }
      const size_t cost = key.size() + result.size() + block->bytes + 96;
      if (!decoded
               .emplace(std::move(key),
                        Entry{std::move(result), std::move(block), cost})
               .second)
        return;
    }
    for (const auto& item : decoded) {
      if (item.second.bytes > kStorageLimit - bytes_)
        return;
      bytes_ += item.second.bytes;
    }
    entries_ = std::move(decoded);
    RecordStatCounter("selection_loaded", entries_.size());
  }

  ~SelectionQueryCache() {
    if (!enabled_ || !dirty_)
      return;
    ScopedTimeReporter timer("selection query save");
    std::string payload;
    AppendGraphString(identity_, &payload);
    for (const auto& item : entries_) {
      std::string transcript;
      bool complete = item.second.proof->Visit([&](const auto& record) {
        const std::string encoded = record.Encode();
        if (encoded.size() + 8 >
            ObservationBlock::kByteLimit - transcript.size())
          return false;
        AppendGraphString(encoded, &transcript);
        return true;
      });
      if (!complete)
        continue;
      if (item.first.size() + item.second.result.size() + transcript.size() +
              24 >
          kStorageLimit - payload.size())
        break;
      AppendGraphString(item.first, &payload);
      AppendGraphString(item.second.result, &payload);
      AppendGraphString(transcript, &payload);
    }
    RecordStatCounter("selection_saved_bytes", payload.size());
    WriteGraphCache(path_, payload);
  }

  std::string Resolve(const std::string& key,
                      const std::function<std::string()>& evaluate,
                      const Admit& admit) {
    if (!enabled_ || key.size() > kFieldLimit || work_ > kWorkLimit ||
        FilesystemEffectsActive()) {
      RecordStatCounter("selection_refused");
      return evaluate();
    }
    if (g_flags.ArenaCapsules() && arena_depth_ < kArenaDepthLimit &&
        g_flags.selection_queries == Flags::SelectionQueries::kReuse)
      return ResolveArena(key, evaluate, admit);
    const uint64_t epoch = FilesystemObservationEpoch();
    const auto found = entries_.find(key);
    std::shared_ptr<const ObservationBlock> accepted;
    std::string expected;
    if (found != entries_.end() && admit(found->second.result)) {
      ScopedTimeReporter timer("selection query validate");
      ObservationLog validation(false);
      const bool valid = found->second.proof->Visit([&](const auto& record) {
        RecordStatCounter("selection_validated_records");
        const size_t bytes = record.AccountedBytes();
        if (bytes > kWorkLimit - std::min(work_, kWorkLimit))
          return false;
        work_ += bytes;
        if (record.kind == ObservationKind::SelectionMembership)
          return membership_(record);
        if (record.kind == ObservationKind::Provider)
          return evaluator_ && evaluator_->ProviderObservationCurrent(record);
        return record.Validate(nullptr, true);
      });
      if (valid && validation.valid() &&
          epoch == FilesystemObservationEpoch() && !FilesystemEffectsActive()) {
        accepted = found->second.proof;
        expected = found->second.result;
      }
    }
    if (accepted &&
        g_flags.selection_queries == Flags::SelectionQueries::kReuse) {
      if (PublishReusedProviders(*accepted, epoch)) {
        Replay(accepted);
        return expected;
      }
      accepted.reset();
    }
    RecordStatCounter("selection_misses");
    ObservationLog observations;
    const std::string result = evaluate();
    if (accepted) {
      RecordStatCounter(result == expected ? "selection_shadow_matches"
                                           : "selection_shadow_mismatches");
    }
    Remember(key, result, admit, observations.block());
    return result;
  }

 private:
  using QueryLedger = capsule_arena::QueryLedger;
  using InputProjection = capsule_arena::InputProjection;
  static constexpr size_t kArenaDepthLimit = 8;
  static constexpr size_t kArenaLayerBytes = 2 * 1024 * 1024;
  struct ArenaLayer {
    std::shared_ptr<const void> owner;
    std::unique_ptr<QueryLedger> ledger;
  };

  bool PublishReusedProviders(const ObservationBlock& proof,
                              uint64_t epoch) const {
    if (epoch != FilesystemObservationEpoch() || FilesystemEffectsActive())
      return false;
    if (!g_flags.generate_ninja)
      return true;
    ObservationLog primitive_reads(false);
    bool saw_probe = false;
    if (!proof.Visit([&](const auto& record) {
          // A negative implicit link search without VPATH has no Provider
          // record. Republish its file probes when skipping rule selection.
          if (record.kind == ObservationKind::Exists) {
            saw_probe = true;
            ObservationLog::Record(record);
            return primitive_reads.valid();
          }
          if (record.kind != ObservationKind::Provider)
            return true;
          saw_probe = true;
          RecordStatCounter("selection.provider_regen_rechecks");
          ObservationRecord current;
          std::shared_ptr<const ObservationBlock> reads;
          if (!evaluator_ || record.fields.size() != 4 ||
              !evaluator_->CurrentProviderObservation(
                  record.fields[0], record.fields[1], &current, false,
                  &reads) ||
              current.fields != record.fields)
            return false;
          ObservationLog::RecordBlock(std::move(reads));
          return primitive_reads.valid();
        }))
      return false;
    if (!saw_probe)
      return primitive_reads.valid();
    const auto ordered = primitive_reads.block();
    return ordered && RecordVpathObservationProof(*ordered, epoch);
  }

  static bool ProjectProof(const ObservationBlock& proof,
                           std::vector<InputProjection>* projections) {
    projections->reserve(proof.records);
    return proof.Visit([&](const auto& record) {
      if (record.kind == ObservationKind::Intern)
        return true;
      auto projection = QueryLedger::ProjectObservation(record);
      if (!projection)
        return false;
      projections->push_back(std::move(*projection));
      return true;
    });
  }

  static std::vector<QueryLedger::OrderedRead> OrderedReads(
      const std::vector<InputProjection>& projections) {
    std::vector<QueryLedger::OrderedRead> reads;
    reads.reserve(projections.size());
    for (const auto& projection : projections)
      reads.emplace_back(std::cref(projection));
    return reads;
  }

  std::string ResolveArena(const std::string& key,
                           const std::function<std::string()>& evaluate,
                           const Admit& admit) {
    const size_t depth = arena_depth_;
    auto& layer = arena_layers_[depth];
    if (!layer.ledger) {
      layer.owner = std::make_shared<const int>(0);
      layer.ledger = std::make_unique<QueryLedger>(kArenaLayerBytes);
      if (!layer.ledger->BindGeneration(layer.owner, 1))
        return evaluate();
    }
    auto& ledger = *layer.ledger;
    const auto id = ledger.Query(key);
    const auto old = entries_.find(key);
    const bool retained = old != entries_.end() && admit(old->second.result);
    const std::string expected = retained ? old->second.result : std::string();
    if (id.index && retained && !ledger.Cell(id)->result_id) {
      std::vector<InputProjection> projections;
      if (ProjectProof(*old->second.proof, &projections) &&
          ledger
              .SeedQuery(layer.owner, 1, key, expected,
                         OrderedReads(projections), true)
              .index)
        old->second.arena_layer = depth;
    }
    const bool paired = retained && old->second.arena_layer == depth;
    std::optional<std::string> actual;
    std::shared_ptr<const ObservationBlock> proof;
    uint64_t capture_epoch = 0;
    const auto compute = [&] {
      struct Region {
        size_t& depth;
        explicit Region(size_t& depth) : depth(depth) { ++depth; }
        ~Region() { --depth; }
      } region(arena_depth_);
      RecordStatCounter("selection_misses");
      capture_epoch = FilesystemObservationEpoch();
      ObservationLog observations(false);
      actual = evaluate();
      proof = observations.block();
    };
    const auto recompute =
        [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
      RecordStatCounter("capsule.query.selection_authoritative_calls");
      compute();
      if (!proof || !admit(*actual) || !proof->Visit([&](const auto& record) {
            return record.kind == ObservationKind::Intern ||
                   reads.Observe(record).has_value();
          }))
        return {};
      return actual;
    };
    const auto membership =
        [&](const ObservationRecord& query) -> std::optional<bool> {
      auto current = query;
      current.fields.back() = "1";
      if (membership_(current))
        return true;
      current.fields.back() = "0";
      if (membership_(current))
        return false;
      return {};
    };
    const auto current = [&](const capsule_arena::InputCell& input)
        -> std::optional<std::string> {
      RecordStatCounter("selection_validated_records");
      auto value =
          QueryLedger::RefreshRuntimeObservation(input, evaluator_, membership);
      if (!value)
        RecordStatCounter("capsule.query.selection_refresh_refusals");
      const size_t bytes =
          input.canonical_key.size() + (value ? value->size() : 0);
      if (bytes > kWorkLimit - std::min(work_, kWorkLimit))
        return {};
      work_ += bytes;
      return value;
    };
    const uint64_t verification_epoch = FilesystemObservationEpoch();
    const auto verified = id.index && (paired || !ledger.Cell(id)->result_id) &&
                                  ledger.BeginRevision()
                              ? ledger.Verify(id, recompute, current)
                              : std::nullopt;
    if (!actual && verified && paired && *verified == expected &&
        PublishReusedProviders(*old->second.proof, verification_epoch)) {
      Replay(old->second.proof);
      RecordStatCounter("capsule.query.selection_hits");
      return expected;
    }
    const bool recomputed = actual.has_value() && verified.has_value();
    // An unsupported trace or failed validation still needs the actual
    // resolver once. A callback that already ran supplies the ordinary result.
    if (!actual)
      compute();
    if (paired && recomputed)
      RecordStatCounter(expected == *actual
                            ? "capsule.query.selection_recomputed_equal"
                            : "capsule.query.selection_recomputed_changed");
    ObservationLog::RecordBlock(proof);
    bool captured = recomputed;
    if (!captured && id.index && proof && admit(*actual)) {
      std::vector<InputProjection> projections;
      if (ProjectProof(*proof, &projections))
        captured = ledger.ReplaceQueries(
            layer.owner, 1, {{id, *actual, OrderedReads(projections)}},
            capture_epoch);
    }
    const auto prior = entries_.find(key);
    if (prior != entries_.end())
      prior->second.arena_layer = kArenaDepthLimit;
    Remember(key, *actual, admit, std::move(proof),
             captured ? depth : kArenaDepthLimit);
    return std::move(*actual);
  }

  static void Replay(const std::shared_ptr<const ObservationBlock>& proof) {
    // Restore Intern occurrences after the complete proof validates.
    {
      ObservationLog replay(false);
      proof->Visit([](const auto& record) {
        if (record.kind == ObservationKind::Intern)
          Intern(record.fields[0]);
        return true;
      });
    }
    ObservationLog::RecordBlock(proof);
    RecordStatCounter("selection_hits");
  }

  void Remember(const std::string& key,
                const std::string& result,
                const Admit& admit,
                std::shared_ptr<const ObservationBlock> proof,
                size_t arena_layer = kArenaDepthLimit) {
    if (!proof || !admit(result) || result.size() > kFieldLimit ||
        !proof->Visit([&](const auto& record) { return Supported(record); }))
      return;
    const size_t cost = key.size() + result.size() + proof->bytes + 96;
    const auto old = entries_.find(key);
    const size_t prior = old == entries_.end() ? 0 : old->second.bytes;
    if (cost <= kStorageLimit - (bytes_ - prior) &&
        cost <= kWorkLimit - std::min(work_, kWorkLimit) &&
        (old != entries_.end() || entries_.size() < kEntryLimit)) {
      bytes_ = bytes_ - prior + cost;
      work_ += cost;
      entries_[key] = {result, std::move(proof), cost, arena_layer};
      dirty_ = true;
      RecordStatCounter("selection_admitted");
      RecordStatMaximum("selection_entries_peak", entries_.size());
    }
  }

  static constexpr size_t kStorageLimit = 16 * 1024 * 1024;
  static constexpr size_t kWorkLimit = 64 * 1024 * 1024;
  static constexpr size_t kFieldLimit = 1024 * 1024;
  static constexpr size_t kEntryLimit = 32768;
  bool Supported(const ObservationRecord& record) const {
    switch (record.kind) {
      case ObservationKind::Intern:
        return record.fields.size() == 1;
      case ObservationKind::Metadata:
        return record.fields.size() == 2 && record.fields[1] != "unreadable";
      case ObservationKind::Exists:
      case ObservationKind::FileKind:
        return record.fields.size() == 4;
      case ObservationKind::Provider:
        return evaluator_ && record.fields.size() == 4;
      case ObservationKind::Readlink:
        return record.fields.size() == 5;
      case ObservationKind::Glob:
        return !record.fields.empty();
      case ObservationKind::SelectionMembership:
        return record.fields.size() == 2 &&
               (record.fields[1] == "0" || record.fields[1] == "1");
      default:
        return false;
    }
  }
  struct Entry {
    std::string result;
    std::shared_ptr<const ObservationBlock> proof;
    size_t bytes;
    size_t arena_layer = kArenaDepthLimit;
  };
  std::string identity_, path_;
  Check membership_;
  const Evaluator* evaluator_;
  std::map<std::string, Entry> entries_;
  std::array<ArenaLayer, kArenaDepthLimit> arena_layers_;
  size_t arena_depth_ = 0;
  size_t bytes_ = 0, work_ = 0;
  bool enabled_ = false, dirty_ = false;
};
#endif
