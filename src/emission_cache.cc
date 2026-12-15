// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "emission_cache.h"

#include <charconv>
#include <new>
#include <ostream>
#include <utility>

#include "generation.h"
#include "graph_optimization.h"
#include "stats.h"

namespace {
bool Number(std::string_view value, size_t limit, size_t* result) {
  const auto parsed =
      std::from_chars(value.data(), value.data() + value.size(), *result);
  return !value.empty() && parsed.ec == std::errc() &&
         parsed.ptr == value.data() + value.size() && *result <= limit &&
         (value.size() == 1 || value.front() != '0');
}

bool Strings(std::string_view* input, std::vector<std::string>* values) {
  std::string_view list;
  if (!ConsumeGraphStringView(input, &list))
    return false;
  while (!list.empty()) {
    std::string value;
    if (values->size() == EmissionCache::kCountLimit ||
        !ConsumeGraphString(&list, &value))
      return false;
    values->push_back(std::move(value));
  }
  return true;
}

std::optional<std::string_view> LaunchReference(std::string_view bytes) {
  if (bytes.empty())
    return bytes;
  std::string_view marker, id;
  if (!ConsumeGraphStringView(&bytes, &marker) ||
      marker != "emission-env-ref-v2" || !ConsumeGraphStringView(&bytes, &id) ||
      id.empty() || id.size() > 128 || !bytes.empty())
    return std::nullopt;
  return id;
}

// Pass no destination to check the budget before allocating the record.
// Nested lengths are filled in place so even PMR writes need no second buffer.
template <class String>
std::optional<size_t> EncodeEmission(const EmissionRecord& record,
                                     std::string_view key,
                                     String* bytes,
                                     size_t limit = SIZE_MAX) {
  size_t used = 0;
  auto append = [&](std::string_view value) {
    if (bytes)
      AppendGraphString(value, bytes);
    else if (limit - used < 8 || value.size() > limit - used - 8)
      return false;
    used += 8 + value.size();
    return true;
  };
  auto group = [&](const auto& entries, auto write) {
    const size_t start = used;
    if ((!bytes && entries.size() > EmissionCache::kCountLimit) || !append(""))
      return false;
    for (const auto& entry : entries)
      if (!write(entry))
        return false;
    if (bytes)
      StoreGraphUint64(used - start - 8, bytes->data() + start);
    return true;
  };
  if (!append(record.target) || !append(key) || !append(record.rule_key) ||
      !append(record.rule_name) || !append(record.rule) ||
      !append(record.edge) || !append(record.recipe_owner) ||
      !append(record.pinned) || !append(record.pinned_command))
    return std::nullopt;
  if (!group(record.publications, [&](const EmissionPublication& object) {
        return append(object.recipe ? "recipe" : "object") &&
               append(object.base) && append(object.bytes) &&
               append(object.path);
      }))
    return std::nullopt;
  for (const auto* list :
       {&record.dependencies, &record.depfiles, &record.interns})
    if (!group(*list, append))
      return std::nullopt;
  auto number = [&](size_t value) {
    char digits[32];
    auto end = std::to_chars(digits, digits + sizeof(digits), value);
    return append({digits, static_cast<size_t>(end.ptr - digits)});
  };
  if (!group(record.replacements, [&](const EmissionReplacement& range) {
        return number(range.offset) && number(range.length) &&
               append(range.text);
      }))
    return std::nullopt;
  if (!record.launch_environment_id.empty() &&
      (!append("emission-env-ref-v2") || !append(record.launch_environment_id)))
    return std::nullopt;
  return used;
}
}  // namespace

std::optional<size_t> EmissionRecord::EncodedSize(
    std::string_view replacement_key,
    size_t limit) const {
  return EncodeEmission<std::string>(*this, replacement_key, nullptr, limit);
}

std::string EmissionRecord::Encode(
    std::optional<std::string_view> replacement_key) const {
  std::string bytes;
  EncodeEmission(*this, replacement_key.value_or(key), &bytes);
  return bytes;
}

std::pmr::string EmissionRecord::EncodePmr(
    std::string_view replacement_key,
    std::pmr::memory_resource* resource) const {
  std::pmr::string bytes(resource);
  EncodeEmission(*this, replacement_key, &bytes);
  return bytes;
}

bool EmissionRecord::Decode(std::string_view bytes, EmissionRecord* result) {
  if (bytes.size() > EmissionCache::kRecordLimit)
    return false;
  auto* storage = result->edge.get_allocator().resource();
  EmissionRecord record(storage);
  auto field = [&](auto* output) {
    std::string_view value;
    if (!ConsumeGraphStringView(&bytes, &value))
      return false;
    output->assign(value);
    return true;
  };
  if (!field(&record.target) || !field(&record.key) ||
      !field(&record.rule_key) || !field(&record.rule_name) ||
      !field(&record.rule) || !field(&record.edge) ||
      !field(&record.recipe_owner) || !field(&record.pinned) ||
      !field(&record.pinned_command))
    return false;
  if (record.target.empty() || record.key.empty() ||
      (record.rule_name.empty() != record.rule_key.empty()) ||
      (record.rule.empty() != record.rule_key.empty()) ||
      record.edge.compare(0, 5, "rule ") == 0 ||
      (!record.rule_name.empty() &&
       record.rule.compare(0, record.rule_name.size() + 6,
                           "rule " + record.rule_name + "\n") != 0))
    return false;
  std::string_view objects;
  if (!ConsumeGraphStringView(&bytes, &objects))
    return false;
  while (!objects.empty()) {
    EmissionPublication object(storage);
    std::string_view kind, payload;
    if (record.publications.size() == EmissionCache::kCountLimit ||
        !ConsumeGraphStringView(&objects, &kind) ||
        (kind != "recipe" && kind != "object") ||
        !ConsumeGraphString(&objects, &object.base) || object.base.empty() ||
        !ConsumeGraphStringView(&objects, &payload) ||
        !ConsumeGraphString(&objects, &object.path) || object.path.empty())
      return false;
    object.recipe = kind == "recipe";
    object.bytes.assign(payload);
    record.publications.push_back(std::move(object));
  }
  if (!Strings(&bytes, &record.dependencies) ||
      !Strings(&bytes, &record.depfiles) || !Strings(&bytes, &record.interns))
    return false;
  std::string_view ranges;
  if (!ConsumeGraphStringView(&bytes, &ranges))
    return false;
  size_t previous_end = 0;
  while (!ranges.empty()) {
    EmissionReplacement range;
    std::string_view offset, length;
    if (record.replacements.size() == EmissionCache::kCountLimit ||
        !ConsumeGraphStringView(&ranges, &offset) ||
        !Number(offset, record.edge.size(), &range.offset) ||
        range.offset < previous_end ||
        !ConsumeGraphStringView(&ranges, &length) ||
        !Number(length, record.edge.size() - range.offset, &range.length) ||
        !ConsumeGraphString(&ranges, &range.text))
      return false;
    previous_end = range.offset + range.length;
    record.replacements.push_back(std::move(range));
  }
  const auto reference = LaunchReference(bytes);
  if (!reference)
    return false;
  record.launch_environment_id.assign(*reference);
  *result = std::move(record);
  return true;
}

std::optional<std::string_view> EmissionRecord::LaunchEnvironmentReference(
    std::string_view bytes) {
  if (bytes.size() > EmissionCache::kRecordLimit)
    return std::nullopt;
  std::string_view field;
  // Nine scalar fields followed by objects, three string lists and ranges.
  for (int i = 0; i < 14; ++i)
    if (!ConsumeGraphStringView(&bytes, &field))
      return std::nullopt;
  return LaunchReference(bytes);
}

void EmissionCache::Load(const std::string& path, const std::string& context) {
  previous_.clear();
  previous_bytes_.clear();
  if (!ReadGraphCache(ReadGenerationAdvicePath(path), &previous_bytes_, nullptr,
                      nullptr, kLimit))
    return;
  std::string_view input(previous_bytes_);
  std::string_view schema, saved_context;
  if (!ConsumeGraphStringView(&input, &schema) ||
      schema != "emission-cache-v1" ||
      !ConsumeGraphStringView(&input, &saved_context) ||
      saved_context != context)
    return;
  std::map<std::string, Loaded> records;
  while (!input.empty()) {
    std::string_view encoded;
    EmissionRecord record;
    if (records.size() == kCountLimit ||
        !ConsumeGraphStringView(&input, &encoded) ||
        !EmissionRecord::Decode(encoded, &record))
      return;
    std::string target = record.target;
    if (!records.emplace(std::move(target), Loaded{std::move(record), encoded})
             .second)
      return;
  }
  previous_ = std::move(records);
}

const EmissionRecord* EmissionCache::Find(const std::string& target,
                                          const std::string& key) const {
  const auto found = previous_.find(target);
  return found != previous_.end() && found->second.record.key == key
             ? &found->second.record
             : nullptr;
}

bool EmissionCache::Retain(const EmissionRecord& record,
                           bool* matches_previous) {
  const bool full = next_.size() == kCountLimit ||
                    bytes_ > kLimit - kRecordLimit ||
                    next_.count(record.target);
  if (full && !matches_previous)
    return false;
  const auto previous = previous_.find(record.target);
  if (previous != previous_.end() && &previous->second.record == &record) {
    const auto encoded = previous->second.encoded;
    if (matches_previous)
      *matches_previous = true;
    if (full)
      return false;
    next_.emplace(record.target, encoded);
    bytes_ += encoded.size() + 32;
    retained_encoded_bytes_ += encoded.size();
    return true;
  }
  // Shadow comparison also needs the new bytes if retention is full.
  const auto size = record.EncodedSize(record.key, kRecordLimit);
  if (matches_previous)
    *matches_previous = false;
  if (!size)
    return false;
  std::string bytes;
  bytes.reserve(*size);
  EncodeEmission(record, record.key, &bytes);
  if (matches_previous && previous != previous_.end())
    *matches_previous = previous->second.encoded == bytes;
  EmissionRecord decoded;
  if (full || !EmissionRecord::Decode(bytes, &decoded))
    return false;
  bytes_ += bytes.size() + 32;
  serialized_bytes_ += bytes.size();
  next_.emplace(record.target, std::move(bytes));
  return true;
}

bool EmissionCache::Save(const std::string& path,
                         const std::string& context) const {
  std::string bytes;
  AppendGraphString("emission-cache-v1", &bytes);
  AppendGraphString(context, &bytes);
  if (bytes.size() > kLimit)
    return false;
  RecordStatCounter("emission.cache.bytes_serialized", serialized_bytes_);
  RecordStatCounter("emission.cache.bytes_retained_encoded",
                    retained_encoded_bytes_);
  for (const auto& [target, encoded] : next_) {
    (void)target;
    if (encoded.size() + 32 > kLimit - bytes.size())
      return false;
    AppendGraphString(encoded, &bytes);
  }
  return WriteGenerationAdvice(path, {bytes});
}

bool EmissionRuleNames::Reserve(const std::string& name,
                                const std::string& key) {
  const std::string base =
      "omktr_rule_" + (digest_ ? digest_(key) : GraphDigest(key));
  if (name != base) {
    size_t suffix = 0;
    if (name.size() <= base.size() + 1 ||
        name.compare(0, base.size() + 1, base + "_") != 0 ||
        !Number(std::string_view(name).substr(base.size() + 1), SIZE_MAX,
                &suffix) ||
        suffix == 0)
      return false;
  }
  const auto allocated = names_.find(std::string_view(key));
  if (allocated != names_.end())
    return *allocated->second == name;
  const auto present = keys_.find(name);
  if (present != keys_.end() && present->second != key)
    return false;
  const auto entry = keys_.emplace(name, key).first;
  names_.emplace(entry->second, &entry->first);
  return true;
}

std::string EmissionRuleNames::Name(const std::string& key) {
  const auto allocated = names_.find(std::string_view(key));
  if (allocated != names_.end())
    return *allocated->second;
  const std::string base =
      "omktr_rule_" + (digest_ ? digest_(key) : GraphDigest(key));
  for (size_t collision = 0;; ++collision) {
    const std::string name =
        base + (collision ? "_" + std::to_string(collision) : "");
    const auto [entry, inserted] = keys_.emplace(name, key);
    if (inserted || entry->second == key) {
      names_.emplace(entry->second, &entry->first);
      return name;
    }
  }
}

namespace {
constexpr size_t kShardBytes = 1024 * 1024;
constexpr size_t kShardProducers = 256;
constexpr size_t kIncludeFanout = 8;

constexpr std::string_view kShardInclude = "include ${omktr_emission_dir}/";
}  // namespace

EmissionShards::EmissionShards(
    std::ostream& output,
    std::string directory,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge)
    : output_(output),
      directory_(std::move(directory)),
      memory_(std::move(charge)),
      leaves_(&memory_),
      claimed_(&memory_),
      draft_(&memory_) {}

std::string EmissionShards::Name(std::string base) const {
  std::string name = base;
  for (size_t suffix = 1; claimed_.count(name); ++suffix)
    name = base + "-" + std::to_string(suffix);
  return name;
}

void EmissionShards::Include(const Names& names) {
  if (names.empty())
    return;
  if (!header_) {
    output_ << "omktr_emission_dir = " << directory_ << '\n';
    header_ = true;
  }
  for (const auto& name : names)
    output_ << kShardInclude << name << '\n';
}

void EmissionShards::FallBack() {
  Include(leaves_);
  leaves_.clear();
  enabled_ = false;
}

void EmissionShards::FlushLeaf() {
  if (!producers_)
    return;
  const std::string_view content = previous_
                                       ? previous_->bytes().substr(0, bytes_)
                                       : std::string_view(draft_);
  const bool retain = previous_ && previous_->bytes().size() == bytes_;
  bool indexed = false;
  try {
    leaves_.emplace_back(leaf_);
    indexed = true;
  } catch (const std::bad_alloc&) {
    RecordStatCounter("emission.shards.draft_capacity_refused");
  }
  if (indexed && StageGenerationEmissionFile(
                     leaf_, content, retain ? previous_.get() : nullptr)) {
    RecordStatCounter(retain ? "emission.shards.leaves_reused"
                             : "emission.shards.leaves_written");
    if (!retain)
      RecordStatCounter("emission.shards.bytes_materialized", content.size());
  } else {
    // Already evaluated producers must keep their original effects. The
    // completed prefix still has valid staged includes and the tail is inline.
    if (indexed)
      leaves_.pop_back();
    FallBack();
    output_ << content;
    RecordStatCounter("emission.shards.inline_fallback");
  }
  previous_.reset();
  draft_.clear();
  producers_ = bytes_ = 0;
}

void EmissionShards::Add(std::string_view producer,
                         std::string_view declaration,
                         std::string_view edge) {
  if (declaration.empty() && edge.empty())
    return;
  if (enabled_ && (declaration.size() > kShardBytes ||
                   edge.size() > kShardBytes - declaration.size())) {
    FlushLeaf();
    FallBack();
    RecordStatCounter("emission.shards.oversize_producers");
  }
  if (enabled_) {
    try {
      const auto name = Name(".omktr-emission-leaf-" + GraphDigest(producer));
      const size_t size = declaration.size() + edge.size();
      if (producers_ &&
          (producers_ == kShardProducers || size > kShardBytes - bytes_ ||
           GenerationEmissionFileKnown(name)))
        FlushLeaf();
      if (enabled_) {
        if (!producers_) {
          leaf_ = name;
          claimed_.emplace(name);
          previous_ = ReadGenerationEmissionFile(name);
        }
        const std::string_view old =
            previous_ ? previous_->bytes() : std::string_view();
        const bool matches =
            previous_ && bytes_ <= old.size() && size <= old.size() - bytes_ &&
            old.substr(bytes_, declaration.size()) == declaration &&
            old.substr(bytes_ + declaration.size(), edge.size()) == edge;
        if (!matches) {
          // Fund both producer fragments before extending the accepted prefix.
          // A refusal can publish that prefix inline without replaying effects.
          draft_.reserve(bytes_ + size);
          if (previous_)
            draft_.assign(old.substr(0, bytes_));
          draft_.append(declaration);
          draft_.append(edge);
          previous_.reset();
        }
        bytes_ += size;
        ++producers_;
        return;
      }
    } catch (const std::bad_alloc&) {
      FlushLeaf();
      FallBack();
      RecordStatCounter("emission.shards.draft_capacity_refused");
      RecordStatCounter("emission.shards.inline_fallback");
    }
  }
  output_ << declaration << edge;
}

void EmissionShards::Finish() {
  FlushLeaf();
  Names staged_indexes(&memory_);
  const auto use_leaves = [&] {
    for (const auto& name : staged_indexes)
      DiscardStagedGenerationEmissionFile(name);
    Include(leaves_);
  };
  try {
    Names level(leaves_, &memory_);
    for (size_t depth = 0; level.size() > 1; ++depth) {
      Names parent(&memory_);
      const auto index_name = [&](size_t i) {
        return Name(".omktr-emission-index-" + std::to_string(depth) + "-" +
                    GraphDigest(level[i]));
      };
      for (size_t begin = 0; begin < level.size();) {
        const auto name = index_name(begin);
        std::pmr::string contents(&memory_);
        const auto include = [&](size_t index) {
          contents.append(kShardInclude);
          contents.append(level[index]);
          contents.push_back('\n');
        };
        include(begin);
        size_t end = begin + 1;
        // Preserve the existing local child-page boundaries.
        while (end < level.size() && end - begin < kIncludeFanout &&
               !GenerationEmissionFileKnown(index_name(end)))
          include(end++);
        const auto old = ReadGenerationEmissionFile(name);
        const bool retain = old && old->bytes() == std::string_view(contents);
        staged_indexes.emplace_back(name);
        claimed_.emplace(name);
        parent.emplace_back(name);
        if (!StageGenerationEmissionFile(name, contents,
                                         retain ? old.get() : nullptr)) {
          use_leaves();
          return;
        }
        RecordStatCounter(retain ? "emission.shards.index_reused"
                                 : "emission.shards.index_written");
        if (!retain)
          RecordStatCounter("emission.shards.index_bytes_materialized",
                            contents.size());
        begin = end;
      }
      level = std::move(parent);
    }
    Include(level);
  } catch (const std::bad_alloc&) {
    use_leaves();
    RecordStatCounter("emission.shards.draft_capacity_refused");
  }
  RecordStatMaximum("emission.shards.mutable_staging_capacity",
                    memory_.peak_requested_bytes());
}
