// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_WORKER_DELTA_H_
#define CAPSULE_WORKER_DELTA_H_

#include <charconv>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capsule_arena.h"
#include "graph_optimization.h"

namespace capsule_worker_delta {

// This is transport, not proof: the receiving Store must validate the exact
// committed publication, base owner, semantic namespace and every reference.
// External observations and execution receipts are deliberately never sent.
constexpr size_t kByteLimit = 16 * 1024 * 1024;
constexpr size_t kEntryLimit = 65536;
constexpr uint32_t kTypedRootLimit = 8;

struct Atom {
  uint32_t ordinal;
  capsule_arena::AtomKind kind;
  std::string bytes;
};
struct Tuple {
  capsule_arena::ResolutionKey key;
  std::string target;
};
struct Delta {
  std::string base, published, manifest_identity, semantics;
  std::string typed_target, typed_base;
  uint32_t typed_roots = 1;

  std::vector<std::pair<std::string, std::string>> values;
  std::vector<std::pair<std::string, std::string>> roots;
  std::vector<std::string> removed;
  bool ordinary_demand_complete = false;
  std::vector<Atom> atoms;
  std::vector<Tuple> tuples;
};

inline bool Number(std::string_view text, uint32_t* result) {
  uint32_t number = 0;
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), number);
  if (text.empty() || parsed.ec != std::errc() ||
      parsed.ptr != text.data() + text.size() || std::to_string(number) != text)
    return false;
  *result = number;
  return true;
}

inline bool Encode(const Delta& delta, std::string* out) {
  if (!out || delta.base.empty() || delta.published.empty() ||
      delta.manifest_identity.empty() || delta.semantics.empty() ||
      delta.values.size() > kEntryLimit || delta.roots.size() > kEntryLimit ||
      delta.removed.size() > kEntryLimit || delta.atoms.size() > kEntryLimit ||
      delta.tuples.size() > kEntryLimit)
    return false;
  std::string bytes;
  auto add = [&](std::string_view value) {
    if (bytes.size() > kByteLimit || value.size() > kByteLimit - bytes.size() ||
        kByteLimit - bytes.size() - value.size() < 8)
      return false;
    AppendGraphString(value, &bytes);
    return bytes.size() <= kByteLimit;
  };
  if (!delta.typed_target.empty()) {
    if (delta.typed_base.empty() || delta.typed_base.size() > 512 ||
        delta.typed_target.size() > 4096 || delta.ordinary_demand_complete ||
        !delta.values.empty() || !delta.roots.empty() ||
        !delta.removed.empty() || !delta.atoms.empty() ||
        !delta.tuples.empty() || delta.typed_roots == 0 ||
        delta.typed_roots > kTypedRootLimit ||
        !add(delta.typed_roots == 1 ? "capsule-worker-typed-delta-v1"
                                    : "capsule-worker-typed-delta-v2") ||
        !add(delta.base) || !add(delta.published) ||
        !add(delta.manifest_identity) || !add(delta.semantics) ||
        !add("external-facts-unchecked") || !add(delta.typed_target) ||
        !add(delta.typed_base) ||
        (delta.typed_roots != 1 && !add(std::to_string(delta.typed_roots))) ||
        bytes.size() > 64 * 1024)
      return false;
    *out = std::move(bytes);
    return true;
  }
  if (!delta.typed_base.empty() || !add("capsule-worker-delta-v2") ||
      !add(delta.base) || !add(delta.published) ||
      !add(delta.manifest_identity) || !add(delta.semantics) ||
      !add("external-facts-unchecked") ||
      !add(delta.ordinary_demand_complete ? "ordinary-complete" : "advisory") ||
      !add(std::to_string(delta.values.size())))
    return false;
  for (const auto& value : delta.values)
    if (value.first.empty() || !add(value.first) || !add(value.second))
      return false;
  if (!add(std::to_string(delta.roots.size())))
    return false;
  for (const auto& root : delta.roots)
    if (root.first.empty() || root.second.empty() || !add(root.first) ||
        !add(root.second))
      return false;
  if (!add(std::to_string(delta.removed.size())))
    return false;
  for (const auto& root : delta.removed)
    if (root.empty() || !add(root))
      return false;
  if (!add(std::to_string(delta.atoms.size())))
    return false;
  for (const auto& atom : delta.atoms)
    if (!atom.ordinal ||
        static_cast<unsigned>(atom.kind) >
            static_cast<unsigned>(capsule_arena::AtomKind::kPreparedTemplate) ||
        !add(std::to_string(atom.ordinal)) ||
        !add(std::to_string(static_cast<unsigned>(atom.kind))) ||
        !add(atom.bytes))
      return false;
  if (!add(std::to_string(delta.tuples.size())))
    return false;
  for (const auto& tuple : delta.tuples) {
    const auto& key = tuple.key;
    for (uint32_t value :
         {key.name.index, key.incoming.index, key.rule.index, key.inputs.index,
          key.candidates.index, key.used_rules, key.ownership, key.options})
      if (!add(std::to_string(value)))
        return false;
    if (tuple.target.empty() || !add(tuple.target))
      return false;
  }
  *out = std::move(bytes);
  return true;
}

inline bool Decode(std::string_view bytes, Delta* out) {
  if (!out || bytes.empty() || bytes.size() > kByteLimit)
    return false;
  Delta result;
  std::string_view field;
  auto read = [&](std::string* value) {
    return ConsumeGraphString(&bytes, value);
  };
  auto count = [&](uint32_t* value) {
    return ConsumeGraphStringView(&bytes, &field) && Number(field, value) &&
           *value <= kEntryLimit;
  };
  uint32_t n = 0;
  if (!ConsumeGraphStringView(&bytes, &field) ||
      (field != "capsule-worker-delta-v1" &&
       field != "capsule-worker-delta-v2" &&
       field != "capsule-worker-typed-delta-v1" &&
       field != "capsule-worker-typed-delta-v2"))
    return false;
  const bool typed_v2 = field == "capsule-worker-typed-delta-v2";
  const bool typed = typed_v2 || field == "capsule-worker-typed-delta-v1";
  const bool v2 = field == "capsule-worker-delta-v2";
  if (typed && bytes.size() > 64 * 1024)
    return false;
  if (!read(&result.base) || !read(&result.published) ||
      !read(&result.manifest_identity) || !read(&result.semantics) ||
      result.base.empty() || result.published.empty() ||
      result.manifest_identity.empty() || result.semantics.empty() ||
      !ConsumeGraphStringView(&bytes, &field) ||
      field != "external-facts-unchecked")
    return false;
  if (typed) {
    if (!read(&result.typed_target) || result.typed_target.empty() ||
        result.typed_target.size() > 4096 || !read(&result.typed_base) ||
        result.typed_base.empty() || result.typed_base.size() > 512 ||
        (typed_v2 && (!count(&result.typed_roots) || result.typed_roots <= 1 ||
                      result.typed_roots > kTypedRootLimit)) ||
        !bytes.empty())
      return false;
    *out = std::move(result);
    return true;
  }
  if (v2) {
    if (!ConsumeGraphStringView(&bytes, &field) ||
        (field != "ordinary-complete" && field != "advisory"))
      return false;
    result.ordinary_demand_complete = field == "ordinary-complete";
  }
  if (!count(&n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    std::string id, value;
    if (!read(&id) || id.empty() || !read(&value))
      return false;
    result.values.emplace_back(std::move(id), std::move(value));
  }
  if (!count(&n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    std::string name, value;
    if (!read(&name) || name.empty() || !read(&value) || value.empty())
      return false;
    result.roots.emplace_back(std::move(name), std::move(value));
  }
  if (!count(&n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    std::string name;
    if (!read(&name) || name.empty())
      return false;
    result.removed.push_back(std::move(name));
  }
  if (!count(&n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t ordinal, kind;
    std::string value;
    if (!ConsumeGraphStringView(&bytes, &field) || !Number(field, &ordinal) ||
        !ordinal || !ConsumeGraphStringView(&bytes, &field) ||
        !Number(field, &kind) ||
        kind >
            static_cast<unsigned>(capsule_arena::AtomKind::kPreparedTemplate) ||
        !read(&value))
      return false;
    result.atoms.push_back({ordinal, static_cast<capsule_arena::AtomKind>(kind),
                            std::move(value)});
  }
  if (!count(&n))
    return false;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t values[8];
    for (uint32_t& value : values)
      if (!ConsumeGraphStringView(&bytes, &field) || !Number(field, &value))
        return false;
    std::string target;
    if (!read(&target) || target.empty())
      return false;
    capsule_arena::ResolutionKey key{{values[0]}, {values[1]}, {values[2]},
                                     {values[3]}, {values[4]}, values[5],
                                     values[6],   values[7]};
    result.tuples.push_back({key, std::move(target)});
  }
  if (!bytes.empty())
    return false;
  *out = std::move(result);
  return true;
}
}  // namespace capsule_worker_delta
#endif  // CAPSULE_WORKER_DELTA_H_
