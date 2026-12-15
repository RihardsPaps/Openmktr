// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef EMISSION_CACHE_H_
#define EMISSION_CACHE_H_

#include <iosfwd>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capsule_component_snapshot.h"

// A record contains values only. Neither Symbol ordinals nor evaluator/node
// pointers cross the generation boundary. The caller supplies the complete
// resolved query and replays publication/bookkeeping in ordinary node order.
struct EmissionPublication {
  explicit EmissionPublication(
      std::pmr::memory_resource* storage = std::pmr::get_default_resource())
      : bytes(storage) {}
  EmissionPublication(bool recipe,
                      std::string base,
                      std::string_view bytes,
                      std::string path)
      : recipe(recipe),
        base(std::move(base)),
        bytes(bytes),
        path(std::move(path)) {}
  bool recipe = false;
  std::string base;
  std::pmr::string bytes;
  std::string path;
};
struct EmissionReplacement {
  size_t offset = 0, length = 0;
  std::string text;
};
struct EmissionRecord {
  explicit EmissionRecord(
      std::pmr::memory_resource* storage = std::pmr::get_default_resource())
      : rule(storage), edge(storage), publications(storage) {}
  std::string target, key, rule_key, rule_name, recipe_owner;
  std::pmr::string rule, edge;
  std::string pinned, pinned_command;
  // Optional reference to one exact generation-owned launch environment.
  std::string launch_environment_id;
  std::pmr::vector<EmissionPublication> publications;
  std::vector<std::string> dependencies, depfiles, interns;
  std::vector<EmissionReplacement> replacements;
  std::string Encode(
      std::optional<std::string_view> replacement_key = std::nullopt) const;
  std::pmr::string EncodePmr(std::string_view replacement_key,
                             std::pmr::memory_resource* resource) const;
  std::optional<size_t> EncodedSize(std::string_view replacement_key,
                                    size_t limit) const;
  static bool Decode(std::string_view bytes, EmissionRecord* result);
  // Bounded zero-copy framing scan; full record decoding remains separate.
  static std::optional<std::string_view> LaunchEnvironmentReference(
      std::string_view bytes);
};

// The index is optional, bounded and atomically replaced. A failed read/write
// cannot replace the authoritative evaluator, resolver or ordinary emitter.
class EmissionCache {
 public:
  static constexpr size_t kLimit = 64 * 1024 * 1024;
  static constexpr size_t kRecordLimit = 2 * 1024 * 1024;
  static constexpr size_t kCountLimit = 100000;
  EmissionCache() = default;
  EmissionCache(const EmissionCache&) = delete;
  EmissionCache& operator=(const EmissionCache&) = delete;
  void Load(const std::string& path, const std::string& context);
  const EmissionRecord* Find(const std::string& target,
                             const std::string& key) const;
  bool Retain(const EmissionRecord& record, bool* matches_previous = nullptr);
  bool Save(const std::string& path, const std::string& context) const;
  size_t retained_bytes() const { return bytes_; }

 private:
  struct Loaded {
    EmissionRecord record;
    std::string_view encoded;
  };
  std::string previous_bytes_;
  std::map<std::string, Loaded> previous_;
  std::map<std::string, std::string> next_;
  size_t bytes_ = 0, serialized_bytes_ = 0, retained_encoded_bytes_ = 0;
};

// Digests select short Ninja identifiers only. Exact keys detect collisions;
// suffix allocation is checked again when a persistent record is admitted.
class EmissionRuleNames {
 public:
  using Digest = std::string (*)(std::string_view);
  explicit EmissionRuleNames(Digest digest = nullptr) : digest_(digest) {}
  EmissionRuleNames(const EmissionRuleNames&) = delete;
  EmissionRuleNames& operator=(const EmissionRuleNames&) = delete;
  std::string Name(const std::string& key);
  bool Reserve(const std::string& name, const std::string& key);

 private:
  Digest digest_;
  std::map<std::string, std::string> keys_;
  std::map<std::string_view, const std::string*> names_;
};
class GenerationEmissionFile;

// A producer's completed ordinary emission enters in first-traversal order.
// Compare retained fragments as views over the checked leaf before copying.
class EmissionShards {
 public:
  EmissionShards(
      std::ostream& output,
      std::string directory,
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge);
  void Add(std::string_view producer,
           std::string_view declaration,
           std::string_view edge);
  void Finish();

 private:
  using Names = std::pmr::vector<std::pmr::string>;
  struct NameLess {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const {
      return a < b;
    }
  };
  void FlushLeaf();
  std::string Name(std::string base) const;
  void Include(const Names& names);
  void FallBack();

  std::ostream& output_;
  const std::string directory_;
  capsule_arena::ReservationMemoryResource memory_;
  Names leaves_;
  std::pmr::set<std::pmr::string, NameLess> claimed_;
  std::string leaf_;
  std::pmr::string draft_;
  std::shared_ptr<const GenerationEmissionFile> previous_;
  size_t producers_ = 0, bytes_ = 0;
  bool enabled_ = true, header_ = false;
};
#endif
