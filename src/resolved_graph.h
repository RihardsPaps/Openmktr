// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef RESOLVED_GRAPH_H_
#define RESOLVED_GRAPH_H_

#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <climits>
#include <cstdlib>
#include <functional>
#include <map>
#include <new>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "capsule_arena.h"
#include "command.h"
#include "dep.h"
#include "expr.h"
#include "fileutil.h"
#include "generation.h"
#include "graph_optimization.h"
#include "observation.h"
#include "reuse_attribution.h"
#include "session.h"
#include "stats.h"
#include "var.h"

// Values only: explicit rules may retain checked pure exact target scopes and
// VPATH observations. Peers, derived aliases and mutable barriers refuse.
// Refusal is before lookup. Runtime-only execution state is always fresh.
namespace graph_capsule {
class Store;
}
namespace resolved_graph {
constexpr size_t kFieldLimit = 2 * 1024 * 1024;
constexpr size_t kStorageLimit = 256 * 1024 * 1024;
constexpr size_t kCountLimit = 200000;
inline bool Number(std::string_view text, size_t limit, size_t* value) {
  const auto parsed =
      std::from_chars(text.data(), text.data() + text.size(), *value);
  return !text.empty() && parsed.ec == std::errc() &&
         parsed.ptr == text.data() + text.size() && *value <= limit &&
         std::to_string(*value) == text;
}
inline bool Line(std::string_view text, size_t* value) {
  if (text == "-1") {
    *value = static_cast<size_t>(-1);
    return true;
  }
  return Number(text, INT_MAX, value);
}
// Backfill the length after writing nested records into their final buffer.
template <class Write>
void AppendNested(std::string* out, Write write) {
  const size_t offset = out->size();
  AppendGraphString({}, out);
  write();
  StoreGraphUint64(out->size() - offset - 8, out->data() + offset);
}
inline void Strings(const std::vector<std::string>& list, std::string* out) {
  AppendNested(out, [&] {
    for (const auto& value : list)
      AppendGraphString(value, out);
  });
}
inline bool Strings(std::string_view* in, std::vector<std::string>* list) {
  std::string_view bytes;
  if (!ConsumeGraphStringView(in, &bytes))
    return false;
  while (!bytes.empty()) {
    std::string value;
    if (list->size() == kCountLimit || !ConsumeGraphString(&bytes, &value) ||
        value.size() > kFieldLimit)
      return false;
    list->push_back(std::move(value));
  }
  return true;
}
inline std::vector<std::string> Symbols(const std::vector<Symbol>& symbols) {
  std::vector<std::string> result;
  result.reserve(symbols.size());
  for (Symbol symbol : symbols)
    result.emplace_back(symbol.str());
  return result;
}
inline void Restore(const std::vector<std::string>& values,
                    std::vector<Symbol>* out) {
  for (const auto& value : values)
    out->push_back(Intern(value));
}
// Binding descriptors contain exact owned values and source/frame locations.
// Current Var pointers are only invocation-local materialization bindings.
// This narrow direct view can size its ordinary cold descriptor before
// constructing it; unsupported variable forms keep ordinary resolution.
inline bool BoundedDirectScope(const Vars* scope) {
  if (!scope || scope->empty() || scope->size() > 4 ||
      scope->exported().size() > 4 || scope->unexported().size() > 4)
    return false;
  size_t total = 0;
  const auto charge = [&](size_t bytes) {
    if (bytes > 16 * 1024 - total)
      return false;
    total += bytes;
    return true;
  };
  for (const auto& item : *scope) {
    const Var* var = item.second;
    if (!var || !dynamic_cast<const SimpleVar*>(var) ||
        item.first.str().empty() || item.first.str().size() > 255 ||
        var->String().size() > 4096 || !var->FingerprintRevision() ||
        var->ReadOnly() || var->Deprecated() || var->Obsolete() ||
        var->SelfReferential() || var->TargetAppend() ||
        !var->VisibilityPrefix().empty() ||
        (var->Location().filename &&
         std::string_view(var->Location().filename).size() > 1024) ||
        !charge(512 + 4 * item.first.str().size() + var->String().size()) ||
        (var->Location().filename &&
         !charge(std::string_view(var->Location().filename).size())))
      return false;
    size_t depth = 0;
    for (Frame* frame = var->Definition(); frame; frame = frame->Parent()) {
      if (++depth > 8 || frame->Name().size() > 1024 ||
          (frame->Location().filename &&
           std::string_view(frame->Location().filename).size() > 1024) ||
          !charge(64 + frame->Name().size()) ||
          (frame->Location().filename &&
           !charge(std::string_view(frame->Location().filename).size())))
        return false;
    }
  }
  for (Symbol name : scope->exported())
    if (!scope->count(name))
      return false;
  for (Symbol name : scope->unexported())
    if (!scope->count(name))
      return false;
  return true;
}
inline bool BoundedExactScopeBytes(std::string_view bytes) {
  if (bytes.empty() || bytes.size() > 32 * 1024)
    return false;
  std::array<std::string_view, 6> fields;
  size_t count = 0;
  while (!bytes.empty()) {
    if (count == fields.size() ||
        !ConsumeGraphStringView(&bytes, &fields[count]))
      return false;
    ++count;
  }
  if (count < 3)
    return false;
  std::array<std::string_view, 4> bindings;
  for (size_t i = 0; i + 2 < count; ++i) {
    auto field = fields[i];
    if (!ConsumeGraphStringView(&field, &bindings[i]) || bindings[i].empty() ||
        bindings[i].size() > 255 || (i && bindings[i] <= bindings[i - 1]))
      return false;
  }
  for (size_t kind = count - 2; kind < count; ++kind) {
    auto names = fields[kind];
    std::string_view name, previous;
    size_t seen = 0;
    while (!names.empty()) {
      if (++seen > 4 || !ConsumeGraphStringView(&names, &name) ||
          name.empty() || (!previous.empty() && name <= previous) ||
          std::find(bindings.begin(), bindings.begin() + count - 2, name) ==
              bindings.begin() + count - 2)
        return false;
      previous = name;
    }
  }
  return true;
}
inline bool ScopeIdentity(const Vars* scope,
                          std::string* out,
                          std::string* failure = nullptr,
                          bool recipe_identity = false) {
  auto refuse = [&](std::string_view name, const char* reason) {
    if (failure)
      *failure = std::string(name) + ":" + reason;
    return false;
  };
  std::map<std::string, Var*> ordered;
  if (scope)
    for (const auto& item : *scope)
      ordered.emplace(item.first.str(), item.second);
  for (const auto& item : ordered) {
    const Var* var = item.second;
    auto* simple = dynamic_cast<const SimpleVar*>(var);
    auto* recursive = dynamic_cast<const RecursiveVar*>(var);
    if (!simple && !recursive && var != Var::Undefined())
      return refuse(item.first, "variable_type");
    // Pure recipe identity does not observe a definition's diagnostic source
    // location. Keep it for bindings with diagnostic/access restrictions and
    // for every ordinary graph/context identity.
    const bool location = !recipe_identity || var->ReadOnly() ||
                          var->Deprecated() || var->Obsolete() ||
                          var->SelfReferential() ||
                          !var->VisibilityPrefix().empty();
    std::string value;
    for (const auto& text :
         {item.first, std::to_string(static_cast<int>(var->Origin())),
          std::to_string(static_cast<int>(var->BindingOperation())),
          std::string(location && var->Location().filename
                          ? var->Location().filename
                          : ""),
          location ? std::to_string(var->Location().lineno) : "",
          std::string(var->String()),
          recursive
              ? std::string(recursive->Expression()->IncrementalIdentity())
              : std::string()})
      AppendGraphString(text, &value);
    if (recursive && recursive->Expression()->IncrementalIdentity().empty())
      return refuse(item.first, "expression");
    std::string flags;
    for (bool flag : {var->ReadOnly(), var->Deprecated(), var->Obsolete(),
                      var->SelfReferential()})
      flags += flag ? '1' : '0';
    AppendGraphString(flags, &value);
    AppendGraphString(var->Flavor(), &value);
    const auto append_expression =
        var->TargetAppend() ? var->TargetAppend()->IncrementalIdentity()
                            : std::string_view();
    if (var->TargetAppend() && append_expression.empty())
      return refuse(item.first, "target_append_expression");
    AppendGraphString(append_expression, &value);
    if (var->Deprecated() || var->Obsolete())
      AppendGraphString(var->DeprecatedMessage(), &value);
    Strings(var->VisibilityPrefix(), &value);
    size_t depth = 0;
    for (Frame* frame = var->Definition(); frame; frame = frame->Parent()) {
      if (++depth > 64)
        return refuse(item.first, "definition_depth");
      for (const auto& text :
           {std::to_string(static_cast<int>(frame->Type())), frame->Name(),
            std::string(frame->Location().filename ? frame->Location().filename
                                                   : ""),
            std::to_string(frame->Location().lineno)})
        AppendGraphString(text, &value);
    }
    AppendGraphString(value, out);
    if (out->size() > kFieldLimit)
      return refuse(item.first, "scope_bytes");
  }
  for (const SymbolSet* names : {scope ? &scope->exported() : nullptr,
                                 scope ? &scope->unexported() : nullptr}) {
    std::vector<std::string> sorted;
    if (names)
      for (Symbol name : *names)
        sorted.emplace_back(name.str());
    std::sort(sorted.begin(), sorted.end());
    Strings(sorted, out);
  }
  return out->size() <= kFieldLimit;
}

// One request-owned lexical checkpoint is built while target assignments are
// merged. Scope and binding revisions guard every later use.
class EvaluatedScopeCheckpoint {
 public:
  struct Fence {
    std::array<std::pair<const Var*, uint64_t>, 4> bindings{};
    size_t size = 0;
    uint64_t token = 0, revision = 0;

    bool Current(const Vars* scope) const {
      if (!scope || !token || !Var::FingerprintEpoch() ||
          scope->ScopeToken() != token || scope->ScopeRevision() != revision)
        return false;
      for (size_t i = 0; i < size; ++i)
        if (!bindings[i].first || !bindings[i].second ||
            bindings[i].first->FingerprintRevision() != bindings[i].second)
          return false;
      return true;
    }
  };

  EvaluatedScopeCheckpoint()
      : storage_(BuildSession::Current().NewRequestSidecar()),
        bytes_(storage_.get()) {}

  bool Capture(const Vars* scope) try {
    token_ = 0;
    fence_ = {};
    no_unsafe_append_ = false;
    if (!BoundedDirectScope(scope) || !scope->ScopeToken())
      return false;
    const uint64_t epoch = Var::FingerprintEpoch();
    const uint64_t token = scope->ScopeToken();
    const uint64_t revision = scope->ScopeRevision();
    if (!epoch || !token)
      return false;
    std::array<std::pair<std::string_view, const Var*>, 4> ordered;
    size_t count = 0;
    for (const auto& entry : *scope)
      ordered[count++] = {entry.first.str(), entry.second};
    std::sort(ordered.begin(), ordered.begin() + count,
              [](const auto& a, const auto& b) { return a.first < b.first; });
    std::pmr::string output(storage_.get());
    auto number = [](std::pmr::string* out, int value) {
      char buffer[32];
      const auto result = std::to_chars(buffer, buffer + sizeof(buffer), value);
      AppendGraphString({buffer, static_cast<size_t>(result.ptr - buffer)},
                        out);
    };
    for (size_t i = 0; i < count; ++i) {
      const Var* var = ordered[i].second;
      std::pmr::string value(storage_.get());
      AppendGraphString(ordered[i].first, &value);
      number(&value, static_cast<int>(var->Origin()));
      number(&value, static_cast<int>(var->BindingOperation()));
      AppendGraphString(
          var->Location().filename ? var->Location().filename : "", &value);
      number(&value, var->Location().lineno);
      AppendGraphString(var->String(), &value);
      AppendGraphString("", &value);  // A bounded direct binding is simple.
      AppendGraphString("0000", &value);
      AppendGraphString(var->Flavor(), &value);
      AppendGraphString("", &value);  // No target append.
      AppendGraphString("", &value);  // Empty visibility sequence.
      for (Frame* frame = var->Definition(); frame; frame = frame->Parent()) {
        number(&value, static_cast<int>(frame->Type()));
        AppendGraphString(frame->Name(), &value);
        AppendGraphString(
            frame->Location().filename ? frame->Location().filename : "",
            &value);
        number(&value, frame->Location().lineno);
      }
      AppendGraphString(value, &output);
    }
    for (const SymbolSet* names : {&scope->exported(), &scope->unexported()}) {
      std::array<std::string_view, 4> sorted;
      size_t size = 0;
      for (Symbol name : *names)
        sorted[size++] = name.str();
      std::sort(sorted.begin(), sorted.begin() + size);
      std::pmr::string values(storage_.get());
      for (size_t i = 0; i < size; ++i)
        AppendGraphString(sorted[i], &values);
      AppendGraphString(values, &output);
    }
    if (output.size() > 32 * 1024 || Var::FingerprintEpoch() != epoch ||
        scope->ScopeToken() != token || scope->ScopeRevision() != revision)
      return false;
    bool no_unsafe_append = true;
    for (size_t i = 0; i < count; ++i)
      if (ordered[i].second->op() == AssignOp::PLUS_EQ &&
          !ordered[i].second->TargetAppend())
        no_unsafe_append = false;
    Fence fence;
    fence.token = token;
    fence.revision = revision;
    fence.size = count;
    for (size_t i = 0; i < count; ++i) {
      fence.bindings[i] = {ordered[i].second,
                           ordered[i].second->FingerprintRevision()};
      if (!fence.bindings[i].second)
        return false;
    }
    bytes_ = std::move(output);
    fence_ = fence;
    no_unsafe_append_ = no_unsafe_append;
    token_ = token;
    RecordStatCounter("capsule.scope_checkpoint.evaluation_builds");
    RecordStatCounter("capsule.scope_checkpoint.evaluation_scope_enumerations");
    return true;
  } catch (const std::bad_alloc&) {
    token_ = 0;
    return false;
  }

  bool Matches(const Vars* scope, std::string_view stored) const {
    return token_ && fence_.Current(scope) &&
           std::string_view(bytes_) == stored;
  }

  bool Covers(const Vars* scope) const {
    return token_ && fence_.Current(scope);
  }
  bool HasNoUnsafeAppend(const Vars* scope) const {
    return Covers(scope) && no_unsafe_append_;
  }
  Fence revision_fence() const { return fence_; }

 private:
  std::shared_ptr<std::pmr::memory_resource> storage_;
  std::pmr::string bytes_;
  Fence fence_;
  uint64_t token_ = 0;
  bool no_unsafe_append_ = false;
};
// Test-only, request-local injection after the borrowed pointer is installed.
inline thread_local const char* binding_identity_failure_env = nullptr;
inline thread_local const char* binding_identity_failure_marker_env = nullptr;

inline bool BindingIdentity(Symbol name,
                            Var* var,
                            std::string* out,
                            bool recipe_identity = false) {
  if (!var) {
    AppendGraphString("absent", out);
    return true;
  }
  Vars view;
  struct ClearBorrowed {
    Vars* view;
    ~ClearBorrowed() { view->ClearBorrowed(); }
  } clear{&view};
  view.emplace(name, var);
  if (binding_identity_failure_env) {
    const char* selected = getenv(binding_identity_failure_env);
    if (selected && name.str() == selected) {
      if (binding_identity_failure_marker_env) {
        const char* marker = getenv(binding_identity_failure_marker_env);
        if (!marker || unlink(marker) != 0)
          return ScopeIdentity(&view, out, nullptr, recipe_identity);
      } else {
        unsetenv(binding_identity_failure_env);
      }
      RecordStatCounter(
          "capsule.safety.binding_projection_allocation_injected");
      throw std::bad_alloc();
    }
  }
  return ScopeIdentity(&view, out, nullptr, recipe_identity);
}
// Exact immutable context interning. Digests select buckets only: every binding
// compares the owned bytes, including deliberately colliding digest buckets.
class ContextTable {
 public:
  using Digest = std::string (*)(std::string_view);
  explicit ContextTable(Digest digest = nullptr) : digest_(digest) {}
  ContextTable(const ContextTable&) = delete;
  ContextTable& operator=(const ContextTable&) = delete;
  // This only retains a prechecked owner; it does not establish a budget.
  bool SetArenaCapacityOwner(
      std::shared_ptr<void> owner,
      std::shared_ptr<std::pmr::memory_resource> resource = {}) {
    if (!owner || arena_atoms_ || arena_capacity_owner_)
      return false;
    arena_capacity_owner_ = std::move(owner);
    arena_capacity_resource_ = std::move(resource);
    return true;
  }
  capsule_arena::AtomTable::Builder& ArenaAtoms() {
    if (!arena_atoms_)
      arena_atoms_ = std::make_unique<capsule_arena::AtomTable::Builder>(
          arena_base_, 128 * 1024 * 1024, nullptr,
          std::move(arena_capacity_owner_),
          std::move(arena_capacity_resource_));
    return *arena_atoms_;
  }
  // A checked base permits reads, but growth needs a live or pending resource.
  bool ArenaCapacityWritable() const {
    if (arena_base_ && !arena_base_->CapacityOwnersPresent())
      return false;
    if (arena_atoms_)
      return arena_atoms_->HasCapacityResource();
    return arena_capacity_owner_ && arena_capacity_resource_;
  }
  bool ArenaCapacityAccounted() const {
    if (arena_base_ && !arena_base_->CapacityOwnersPresent())
      return false;
    if (arena_atoms_)
      return arena_atoms_->HasCapacityResource();
    return (arena_capacity_owner_ && arena_capacity_resource_) || arena_base_;
  }
  bool SetArenaBase(std::shared_ptr<const capsule_arena::AtomTable> base) {
    if (arena_atoms_ || arena_base_)
      return false;
    arena_base_ = std::move(base);
    return static_cast<bool>(arena_base_);
  }
  // Replace only before a mutable delta exists and only after exact typed
  // insertion-order equality; legacy decoding may use a different generation.
  bool RebindEquivalentArenaBase(
      std::shared_ptr<const capsule_arena::AtomTable> candidate) {
    if (!candidate || !arena_base_ || arena_atoms_ ||
        candidate->size() != arena_base_->size())
      return false;
    for (uint32_t id = 1; id <= candidate->size(); ++id) {
      capsule_arena::AtomKind a, b;
      std::string_view left, right;
      if (!candidate->At(id, &a, &left) || !arena_base_->At(id, &b, &right) ||
          a != b || left != right)
        return false;
      if (id == UINT32_MAX)
        break;
    }
    arena_base_ = std::move(candidate);
    return true;
  }
  std::shared_ptr<const capsule_arena::AtomTable> FreezeArenaAtoms() {
    if (!arena_atoms_)
      return arena_base_;
    auto frozen =
        arena_atoms_->Freeze(arena_base_ ? arena_base_->generation() + 1 : 1);
    if (frozen) {
      arena_base_ = frozen;
      arena_atoms_.reset();
    }
    return frozen;
  }
  std::optional<capsule_arena::ScopeId> ArenaScope(const Vars* scope,
                                                   bool freeze = false) {
    using namespace capsule_arena;
    const uint64_t epoch = Var::FingerprintEpoch();
    if (!epoch)
      return {};
    const FrozenScope* old = scope ? scope->ArenaScope() : nullptr;
    const bool compatible = old && old->owner.lock() == freeze_owner_ &&
                            old->variable_epoch == epoch;
    if (compatible && scope->ArenaChanges()->empty()) {
      RecordStatCounter("capsule.arena.scope_view_hits");
      return old->id;
    }
    if (scope && !freeze)
      return {};  // An escaped Var/map mutation cannot silently reuse a view.
    auto& atoms = ArenaAtoms();
    ScopeId root = compatible ? old->root : ScopeId{};
    std::vector<Symbol> changes;
    if (scope) {
      if (compatible) {
        changes.assign(scope->ArenaChanges()->begin(),
                       scope->ArenaChanges()->end());
      } else {
        RecordStatCounter("capsule.arena.scope_freeze_enumerations");
        std::unordered_set<Symbol> names;
        for (const auto& entry : *scope)
          names.insert(entry.first);
        for (Symbol name : scope->exported())
          names.insert(name);
        for (Symbol name : scope->unexported())
          names.insert(name);
        changes.assign(names.begin(), names.end());
      }
      // Canonical trie structure is independent of update order, but ordering
      // atom creation also makes acquisition traces reproducible.
      std::sort(changes.begin(), changes.end(),
                [](Symbol a, Symbol b) { return a.str() < b.str(); });
      for (Symbol name : changes) {
        NameId name_id = atoms.Intern<NameId>(name.str());
        BindingId binding;
        auto found = scope->find(name);
        if (found != scope->end()) {
          if (!found->second->FingerprintRevision())
            return {};
          std::string bytes;
          if (!BindingIdentity(name, found->second, &bytes))
            return {};
          binding = atoms.Intern<BindingId>(bytes);
          if (!binding)
            return {};
        }
        const unsigned exports = (scope->exported().exists(name) ? 1 : 0) |
                                 (scope->unexported().exists(name) ? 2 : 0);
        auto updated = atoms.BindScope(
            root, name_id, {binding, static_cast<ExportState>(exports)});
        if (!updated)
          return {};
        root = *updated;
        RecordStatCounter("capsule.arena.scope_delta_bindings");
      }
    }
    std::string bytes("scope-view-v1");
    for (unsigned i = 0; i < 4; ++i)
      bytes.push_back(static_cast<char>(root.index >> (8 * i)));
    ScopeId id = atoms.Intern<ScopeId>(bytes);
    if (!id)
      return {};
    if (scope)
      scope->FreezeArenaScope({freeze_owner_, root, id, epoch});
    return id;
  }
  // Decode immutable scope bytes into this exact atom owner without creating
  // a descriptor. The caller retains the owner of the input bytes.
  std::optional<capsule_arena::ScopeId> ArenaScopeFromBytes(
      std::string_view bytes) {
    using namespace capsule_arena;
    if (bytes.empty() || bytes.size() > kFieldLimit)
      return {};
    std::string_view input(bytes), field;
    std::vector<std::string_view> fields;
    while (!input.empty()) {
      if (fields.size() >= kCountLimit ||
          !ConsumeGraphStringView(&input, &field))
        return {};
      fields.push_back(field);
    }
    if (fields.size() < 2)
      return {};
    struct Entry {
      std::string binding;
      unsigned exports = 0;
    };
    std::map<std::string, Entry> entries;
    std::string previous_binding;
    for (size_t i = 0; i + 2 < fields.size(); ++i) {
      std::string_view value = fields[i], name;
      if (!ConsumeGraphStringView(&value, &name) || name.empty() ||
          (!previous_binding.empty() &&
           name <= std::string_view(previous_binding)))
        return {};
      previous_binding = name;
      auto [entry, inserted] = entries.emplace(std::string(name), Entry{});
      if (!inserted)
        return {};
      AppendGraphString(fields[i], &entry->second.binding);
      AppendGraphString("", &entry->second.binding);
      AppendGraphString("", &entry->second.binding);
    }
    for (size_t bit = 0; bit < 2; ++bit) {
      std::string_view names = fields[fields.size() - 2 + bit];
      std::string previous;
      while (!names.empty()) {
        std::string_view name;
        if (!ConsumeGraphStringView(&names, &name) || name.empty() ||
            (!previous.empty() && name <= std::string_view(previous)))
          return {};
        entries[std::string(name)].exports |= 1U << bit;
        previous = name;
      }
    }
    auto& atoms = ArenaAtoms();
    ScopeId root;
    for (const auto& entry : entries) {
      const auto name = atoms.Intern<NameId>(entry.first);
      BindingId binding;
      if (!entry.second.binding.empty())
        binding = atoms.Intern<BindingId>(entry.second.binding);
      if (!name || (!entry.second.binding.empty() && !binding))
        return {};
      auto next = atoms.BindScope(
          root, name,
          {binding, static_cast<ExportState>(entry.second.exports)});
      if (!next)
        return {};
      root = *next;
    }
    std::string encoded("scope-view-v1");
    for (unsigned i = 0; i < 4; ++i)
      encoded.push_back(static_cast<char>(root.index >> (8 * i)));
    const auto id = atoms.Intern<ScopeId>(encoded);
    if (!id)
      return {};
    const auto known = arena_scope_descriptors_.find(id.index);
    if (known != arena_scope_descriptors_.end() && !known->second.empty() &&
        Get(known->second) != bytes)
      known->second.clear();
    return id;
  }
  // Reconstruct an owned stored scope once; current scope views stay
  // incremental.
  std::optional<capsule_arena::ScopeId> ArenaStoredScope(
      const std::string& descriptor) {
    const auto cached = arena_stored_scopes_.find(descriptor);
    if (cached != arena_stored_scopes_.end()) {
      Use(descriptor);
      return cached->second;
    }
    const auto id = ArenaScopeFromBytes(Get(descriptor));
    if (!id)
      return {};
    Use(descriptor);
    const auto known = arena_scope_descriptors_.find(id->index);
    if (known != arena_scope_descriptors_.end() && known->second != descriptor)
      known->second.clear();
    constexpr size_t overhead =
        sizeof(decltype(arena_stored_scopes_)::value_type) +
        sizeof(decltype(arena_scope_descriptors_)::value_type) + 256;
    const size_t room = 1024 * 1024 - arena_stored_scope_bytes_;
    if (room >= overhead && descriptor.size() <= (room - overhead) / 2) {
      const size_t charge = descriptor.size() * 2 + overhead;
      arena_stored_scopes_.emplace(descriptor, *id);
      arena_scope_descriptors_.emplace(id->index, descriptor);
      arena_stored_scope_bytes_ += charge;
    }
    RecordStatCounter("capsule.arena.stored_scope_decodes");
    return id;
  }
  size_t ArenaStoredScopeCacheCharge() const {
    return arena_stored_scope_bytes_;
  }
  // Invocation-local typed keys include lifetime-safe semantic mutation tokens.
  // Only the resulting exact owned descriptor reference is ever persisted.
  std::string BindScope(const Vars* scope, std::string* failure = nullptr) {
    // Request-local freeze views are guarded by BOTH structural mutation and
    // all Var mutations, never by a Vars address. Dynamic bindings remain on
    // the ordinary descriptor path. The weak owner prevents address reuse of
    // a ContextTable in this same BuildSession from reusing another namespace.
    auto& frozen = SessionService<ScopeFreezes>().entries;
    const uint64_t token = scope ? scope->ScopeToken() : 0;
    const uint64_t revision = scope ? scope->ScopeRevision() : 0;
    const uint64_t epoch = Var::FingerprintEpoch();
    const auto frozen_key = std::make_pair(this, token);
    if (scope && epoch && !arena_scope_descriptors_.empty()) {
      const auto typed = ArenaScope(scope);
      if (typed) {
        const auto found = arena_scope_descriptors_.find(typed->index);
        if (found != arena_scope_descriptors_.end() && !found->second.empty()) {
          Use(found->second);
          RecordStatCounter("reuse.descriptor.typed_scope_hits");
          return found->second;
        }
      }
    }
    if (token && epoch) {
      auto found = frozen.find(frozen_key);
      if (found != frozen.end() &&
          found->second.owner.lock() == freeze_owner_ &&
          found->second.revision == revision && found->second.epoch == epoch) {
        Use(found->second.descriptor);
        RecordStatCounter("reuse.descriptor.scope_freeze_hits");
        return found->second.descriptor;
      }
    }
    RecordStatCounter("reuse.descriptor.scope_enumerations");
    ScopeKey key;
    auto& bindings = std::get<0>(key);
    bool memoizable = true;
    if (scope) {
      for (const auto& item : *scope) {
        const uint64_t revision = item.second->FingerprintRevision();
        memoizable &= revision != 0;
        bindings.emplace_back(item.first.val(), revision);
      }
      std::sort(bindings.begin(), bindings.end());
      for (Symbol name : scope->exported())
        std::get<1>(key).push_back(name.val());
      for (Symbol name : scope->unexported())
        std::get<2>(key).push_back(name.val());
    }
    if (memoizable) {
      auto found = scopes_.find(key);
      if (found != scopes_.end()) {
        Use(found->second);
        if (token && epoch && frozen.size() < kCountLimit)
          frozen.insert_or_assign(
              frozen_key,
              ScopeFreeze{freeze_owner_, revision, epoch, found->second});
        RecordStatCounter("reuse.descriptor.scope_hits");
        return found->second;
      }
    }
    std::string bytes;
    if (!ScopeIdentity(scope, &bytes, failure))
      return "";
    std::string id = Bind(bytes);
    if (memoizable && token && epoch && !id.empty() &&
        frozen.size() < kCountLimit)
      frozen.insert_or_assign(frozen_key,
                              ScopeFreeze{freeze_owner_, revision, epoch, id});
    const size_t cost =
        bindings.size() * sizeof(bindings[0]) +
        (std::get<1>(key).size() + std::get<2>(key).size()) * sizeof(int) + 128;
    if (memoizable && !id.empty() &&
        cost <= kStorageLimit / 16 - scope_bytes_) {
      scope_bytes_ += cost;
      scopes_.emplace(std::move(key), id);
    }
    RecordStatCounter("reuse.descriptor.scope_builds");
    return id;
  }
  bool ScopeMatches(const Vars* scope, const std::string& expected) const {
    ScopeKey key;
    if (scope) {
      for (const auto& item : *scope) {
        const uint64_t revision = item.second->FingerprintRevision();
        if (!revision)
          return false;
        std::get<0>(key).emplace_back(item.first.val(), revision);
      }
      std::sort(std::get<0>(key).begin(), std::get<0>(key).end());
      for (Symbol name : scope->exported())
        std::get<1>(key).push_back(name.val());
      for (Symbol name : scope->unexported())
        std::get<2>(key).push_back(name.val());
    }
    const auto found = scopes_.find(key);
    return found != scopes_.end() && found->second == expected;
  }
  const std::shared_ptr<const GenerationAdviceOwner>& PreviousOwner() const {
    return previous_owner_;
  }
  bool Contains(const std::string& id) const {
    return Ensure(id) && records_.count(id);
  }
  size_t size_bytes() const { return size_; }
  // A compaction preflight charges storage and indexes, not only logical
  // dictionary bytes. Unknown loader/digest/builder ownership refuses.
  std::optional<size_t> OwnedCapacityBound(size_t limit) const {
    if (lazy_loader_ || digest_ || arena_atoms_ || arena_capacity_owner_ ||
        arena_capacity_resource_)
      return {};
    size_t total = 0;
    auto add = [&](size_t count, size_t unit) {
      if (unit && count > (limit - total) / unit)
        return false;
      total += count * unit;
      return true;
    };
    auto hash = [&](const auto& container) {
      using Container = std::decay_t<decltype(container)>;
      return add(container.bucket_count(), 2 * sizeof(void*)) &&
             add(container.size(),
                 sizeof(typename Container::value_type) + 128);
    };
    if (!add(1, 4096) || !hash(records_) || !hash(previous_values_) ||
        !hash(resident_delta_values_) || !hash(exact_values_) || !hash(used_) ||
        !hash(arena_stored_scopes_) || !hash(arena_scope_descriptors_) ||
        !add(scopes_.size(), sizeof(decltype(scopes_)::value_type) + 128))
      return {};
    for (const auto& entry : arena_stored_scopes_)
      if (!add(entry.first.capacity(), 1))
        return {};
    for (const auto& entry : arena_scope_descriptors_)
      if (!add(entry.second.capacity(), 1))
        return {};
    for (const auto& entry : records_)
      if (!add(entry.first.capacity(), 1) || !add(entry.second.capacity(), 1) ||
          !add(2, 128))
        return {};
    for (const auto& entry : used_)
      if (!add(entry.capacity(), 1) || !add(1, 128))
        return {};
    for (const auto& entry : scopes_) {
      const auto& key = entry.first;
      if (!add(std::get<0>(key).capacity(), sizeof(std::get<0>(key)[0])) ||
          !add(std::get<1>(key).capacity(), sizeof(int)) ||
          !add(std::get<2>(key).capacity(), sizeof(int)) ||
          !add(entry.second.capacity(), 1) || !add(4, 128))
        return {};
    }
    return total;
  }
  static size_t SessionScopeServiceSlot() {
    return BuildSession::OwnedServiceSlot<ScopeFreezes>();
  }
  static std::optional<size_t> SessionScopeCapacityBound(
      size_t limit,
      std::initializer_list<size_t> allowed = {},
      size_t* unknown = nullptr) {
    const auto* session = BuildSession::Active();
    if (!session)
      return {};
    const auto session_capacity =
        allowed.size()
            ? session->OwnedCapacityWithServices(limit, allowed, unknown)
            : session->OwnedCapacityWithOnlyService<ScopeFreezes>(limit);
    if (!session_capacity)
      return {};
    const auto* scopes = session->FindService<ScopeFreezes>();
    if (!scopes)
      return session_capacity;
    size_t total = *session_capacity;
    auto add = [&](size_t count, size_t unit) {
      if (unit && count > (limit - total) / unit)
        return false;
      total += count * unit;
      return true;
    };
    if (!add(1, sizeof(ScopeFreezes) + 4096) ||
        !add(scopes->entries.size(),
             sizeof(decltype(scopes->entries)::value_type) + 128))
      return {};
    for (const auto& entry : scopes->entries)
      if (!add(entry.second.descriptor.capacity(), 1) || !add(1, 512))
        return {};
    return total;
  }
  bool CaptureRoom() const {
    // Leave space for finished proofs; acquisition may not consume the whole
    // namespace with rule/interface drafts before producing its first packet.
    return records_.size() + 8192 < kCountLimit &&
           size_ + 4 * 1024 * 1024 < kStorageLimit / 4;
  }
  // Typed terminal stores walk references explicitly. Their use set is not an
  // execution/read proof and is never needed for advice encoding or replay.
  void DisableUseTrackingForTypedStore() {
    track_uses_ = false;
    used_.clear();
  }
  std::string Bind(const std::string& bytes) {
    auto exact = exact_values_.find(bytes);
    if (exact != exact_values_.end()) {
      if (!loading_ && track_uses_)
        used_.insert(*exact->second);
      return *exact->second;
    }
    const std::string base = digest_ ? digest_(bytes) : GraphDigest(bytes);
    for (size_t collision = 0; collision < kCountLimit; ++collision) {
      const std::string id = base + ":" + std::to_string(collision);
      if (!Ensure(id))
        return "";
      auto existing = records_.find(id);
      if (existing != records_.end()) {
        if (existing->second == bytes) {
          if (!loading_ && track_uses_)
            used_.insert(id);
          return id;
        }
        continue;
      }
      if (!Insert(id, bytes))
        return "";
      if (!loading_ && track_uses_)
        used_.insert(id);
      return id;
    }
    return "";
  }
  bool Decode(std::string_view bytes) {
    // A published ownership certificate seals previous membership. New values
    // may be bound, but another store cannot extend this snapshot's namespace.
    if (previous_owner_)
      return false;
    return DecodeChecked(bytes);
  }
  // Import a validated resident-worker append without replacing this owner.
  // Validation and allocations precede publication; any failed insertion is
  // rolled back, so readers retain the old exact dictionary on refusal.
  bool ImportResidentValues(
      const std::vector<std::pair<std::string, std::string>>& entries) {
    if (entries.size() > 65536 ||
        records_.size() > kCountLimit - entries.size())
      return false;
    std::unordered_map<std::string, std::string> pending;
    size_t possible_bytes = 0, probes = 0;
    try {
      pending.reserve(entries.size());
      for (const auto& entry : entries) {
        const auto base =
            digest_ ? digest_(entry.second) : GraphDigest(entry.second);
        size_t collision;
        if (entry.first.size() <= base.size() ||
            entry.first.compare(0, base.size(), base) ||
            entry.first[base.size()] != ':' ||
            !Number(std::string_view(entry.first).substr(base.size() + 1),
                    kCountLimit - 1, &collision) ||
            entry.second.size() > kFieldLimit ||
            !pending.emplace(entry.first, entry.second).second)
          return false;
        const size_t cost = entry.first.size() + entry.second.size() + 32;
        if (cost > kStorageLimit / 4 - size_ ||
            possible_bytes > kStorageLimit / 4 - size_ - cost)
          return false;
        possible_bytes += cost;
      }
      for (const auto& entry : entries) {
        const auto base =
            digest_ ? digest_(entry.second) : GraphDigest(entry.second);
        size_t collision;
        if (!Number(std::string_view(entry.first).substr(base.size() + 1),
                    kCountLimit - 1, &collision))
          return false;
        for (size_t i = 0; i <= collision; ++i) {
          if (++probes > 65536)
            return false;
          const std::string id = base + ":" + std::to_string(i);
          if (!Ensure(id))
            return false;
          const auto existing = records_.find(id);
          const auto staged = pending.find(id);
          if (i < collision) {
            if ((existing == records_.end() && staged == pending.end()) ||
                (existing != records_.end() &&
                 existing->second == entry.second) ||
                (staged != pending.end() && staged->second == entry.second))
              return false;
          } else if (existing != records_.end() &&
                     (existing->second != entry.second ||
                      !previous_values_.count(existing->first))) {
            return false;
          }
        }
        const auto exact = exact_values_.find(entry.second);
        if (exact != exact_values_.end() && *exact->second != entry.first)
          return false;
      }
      if (possible_bytes > kStorageLimit / 4 - size_ ||
          records_.size() > kCountLimit - entries.size())
        return false;
      records_.reserve(records_.size() + entries.size());
      exact_values_.reserve(exact_values_.size() + entries.size());
      previous_values_.reserve(previous_values_.size() + entries.size());
      resident_delta_values_.reserve(resident_delta_values_.size() +
                                     entries.size());
      struct Inserted {
        const std::string* id;
        bool exact = false;
      };
      std::vector<Inserted> inserted;
      inserted.reserve(entries.size());
      size_t added_bytes = 0;
      try {
        for (const auto& entry : entries) {
          auto value = records_.emplace(entry.first, entry.second);
          if (!value.second)
            continue;
          inserted.push_back({&value.first->first, false});
          if (!exact_values_.emplace(value.first->second, &value.first->first)
                   .second)
            throw std::bad_alloc();
          inserted.back().exact = true;
          if (!previous_values_.insert(value.first->first).second)
            throw std::bad_alloc();
          if (!resident_delta_values_.insert(value.first->first).second)
            throw std::bad_alloc();
          added_bytes += entry.first.size() + entry.second.size() + 32;
        }
      } catch (...) {
        for (const auto& item : inserted) {
          const auto value = records_.find(*item.id);
          if (value == records_.end())
            continue;
          previous_values_.erase(value->first);
          resident_delta_values_.erase(value->first);
          if (item.exact)
            exact_values_.erase(value->second);
          records_.erase(value);
        }
        return false;
      }
      size_ += added_bytes;
      return true;
    } catch (const std::bad_alloc&) {
      return false;
    }
  }

 private:
  struct ScopeFreeze {
    std::weak_ptr<const int> owner;
    uint64_t revision;
    uint64_t epoch;
    std::string descriptor;
  };
  struct ScopeFreezes {
    std::map<std::pair<const ContextTable*, uint64_t>, ScopeFreeze> entries;
  };
  const std::shared_ptr<const int> freeze_owner_ =
      std::make_shared<const int>(0);
  std::unique_ptr<capsule_arena::AtomTable::Builder> arena_atoms_;
  std::shared_ptr<void> arena_capacity_owner_;
  std::shared_ptr<std::pmr::memory_resource> arena_capacity_resource_;
  std::shared_ptr<const capsule_arena::AtomTable> arena_base_;
  std::unordered_map<std::string, capsule_arena::ScopeId> arena_stored_scopes_;
  std::unordered_map<uint32_t, std::string> arena_scope_descriptors_;
  size_t arena_stored_scope_bytes_ = 0;
  bool DecodeChecked(std::string_view bytes) {
    struct Loading {
      bool& flag;
      explicit Loading(bool& value) : flag(value) { flag = true; }
      ~Loading() { flag = false; }
    } loading(loading_);
    while (!bytes.empty()) {
      std::string id, value;
      if (!ConsumeGraphString(&bytes, &id) ||
          !ConsumeGraphString(&bytes, &value))
        return false;
      const auto base = digest_ ? digest_(value) : GraphDigest(value);
      size_t collision;
      if (id.size() <= base.size() || id.compare(0, base.size(), base) != 0 ||
          id[base.size()] != ':' ||
          !Number(std::string_view(id).substr(base.size() + 1), kCountLimit - 1,
                  &collision))
        return false;
      auto exact = exact_values_.find(value);
      if (exact != exact_values_.end() && *exact->second != id)
        return false;
      auto found = records_.find(id);
      if (found == records_.end()) {
        if (!Insert(id, value))
          return false;
      } else if (found->second != value) {
        return false;
      }
      previous_values_.insert(records_.find(id)->first);
    }
    return true;
  }

 public:
  bool PreviouslyLoaded(std::string_view id) const {
    if (previous_values_.count(id))
      return true;
    return Ensure(std::string(id)) && previous_values_.count(id);
  }
  bool ResidentDeltaValue(std::string_view id) const {
    return resident_delta_values_.count(id);
  }
  // Read an already-bound value without loading or allocating a fallback.
  std::string_view GetPresent(const std::string& id) const {
    const auto found = records_.find(id);
    return found == records_.end() ? std::string_view() : found->second;
  }
  std::string_view Get(const std::string& id) const {
    auto found = records_.find(id);
    if (found == records_.end() && Ensure(id))
      found = records_.find(id);
    return found == records_.end() ? std::string_view() : found->second;
  }
  bool Matches(const std::string& id, const std::string& bytes) const {
    if (!Ensure(id))
      return false;
    auto found = records_.find(id);
    return found != records_.end() && found->second == bytes;
  }
  void Use(const std::string& id) {
    if (track_uses_ && records_.count(id))
      used_.insert(id);
  }
  size_t RecordCount() const { return records_.size(); }
  auto OrderedRecords(const std::unordered_set<std::string>& ids) const {
    std::vector<const std::pair<const std::string, std::string>*> ordered;
    ordered.reserve(ids.size());
    for (const auto& id : ids) {
      const auto record = records_.find(id);
      if (record != records_.end())
        ordered.push_back(&*record);
    }
    std::sort(ordered.begin(), ordered.end(),
              [](const auto* a, const auto* b) { return a->first < b->first; });
    return ordered;
  }
  std::string Encode() const {
    std::string out;
    for (const auto* record : OrderedRecords(used_)) {
      AppendGraphString(record->first, &out);
      AppendGraphString(record->second, &out);
    }
    return out;
  }

 private:
  // The loader's closed, checked index is installed only by the typed store.
  // Lazy acquisition extends neither that index nor the leased namespace.
  bool Ensure(const std::string& id) const {
    if (lazy_failed_)
      return false;
    if (!lazy_loader_ || records_.count(id))
      return true;
    std::string value;
    bool present = false;
    if (!lazy_loader_(id, &value, &present)) {
      lazy_failed_ = true;
      return false;
    }
    if (!present)
      return true;
    std::string encoded;
    AppendGraphString(id, &encoded);
    AppendGraphString(value, &encoded);
    if (!const_cast<ContextTable*>(this)->DecodeChecked(encoded)) {
      lazy_failed_ = true;
      return false;
    }
    return true;
  }
  std::function<bool(const std::string&, std::string*, bool*)> lazy_loader_;
  mutable bool lazy_failed_ = false;
  bool Insert(const std::string& id, const std::string& bytes) {
    if (records_.size() == kCountLimit || bytes.size() > kFieldLimit ||
        bytes.size() + id.size() + 32 > kStorageLimit / 4 - size_)
      return false;
    auto stored = records_.emplace(id, bytes);
    exact_values_.emplace(stored.first->second, &stored.first->first);
    size_ += bytes.size() + id.size() + 32;
    return true;
  }
  friend class Cache;
  friend class graph_capsule::Store;
  std::shared_ptr<const GenerationAdviceOwner> previous_owner_;
  Digest digest_;
  using ScopeKey = std::tuple<std::vector<std::pair<int, uint64_t>>,
                              std::vector<int>,
                              std::vector<int>>;
  std::map<ScopeKey, std::string> scopes_;
  size_t scope_bytes_ = 0;
  std::unordered_map<std::string, std::string> records_;
  std::unordered_set<std::string_view> previous_values_;
  std::unordered_set<std::string_view> resident_delta_values_;
  // Views/pointers remain valid across unordered_map rehashes. Values are
  // immutable and never erased. Full bytes establish equality in this index.
  // Destroy this index before the owning map.
  std::unordered_map<std::string_view, const std::string*> exact_values_;
  bool track_uses_ = true;
  std::unordered_set<std::string> used_;
  bool loading_ = false;
  size_t size_ = 0;
};
struct Expression {
  std::string file, line, bytes;
};
struct ChildQuery {
  std::string raw, query, parent, used, context, edge, producer, interface;
  bool operator==(const ChildQuery& other) const {
    return raw == other.raw && query == other.query && parent == other.parent &&
           used == other.used && context == other.context &&
           edge == other.edge && producer == other.producer &&
           interface == other.interface;
  }
  void AppendTo(std::string* out) const {
    AppendNested(out, [&] {
      for (const auto* field : {&raw, &query, &parent, &used, &context, &edge,
                                &producer, &interface})
        AppendGraphString(*field, out);
    });
  }
  static bool Decode(std::string_view in, ChildQuery* result) {
    ChildQuery child;
    for (auto* field :
         {&child.raw, &child.query, &child.parent, &child.used, &child.context,
          &child.edge, &child.producer, &child.interface})
      if (!ConsumeGraphString(&in, field))
        return false;
    if (!in.empty() || child.raw.empty() || child.query.empty() ||
        child.parent.empty())
      return false;
    *result = std::move(child);
    return true;
  }
  ObservationRecord Event(size_t kind, size_t index) const {
    return {ObservationKind::ResolutionChild,
            {std::to_string(kind), std::to_string(index), raw, query, parent,
             used, context}};
  }
};
struct Capture {
  std::array<std::vector<ChildQuery>, 3> children;
  bool valid = true;
  std::string failure;
  ContextTable* contexts = nullptr;
};
// Transient typed mutation key. Every field in the serialized child contract
// is represented here. Changes invalidate memoized contracts without encoding
// the old value again; Symbol ordinals never cross the persistence boundary.
struct ChildContractKey {
  std::array<int, 4> names;
  uint32_t flags = 0;
  bool operator==(const ChildContractKey& other) const {
    return names == other.names && flags == other.flags;
  }
  explicit ChildContractKey(const DepNode& node) {
    size_t i = 0;
    for (Symbol name : {node.output, node.lexical_output, node.vpath_provider,
                        node.output_pattern})
      names[i++] = name.val();
    i = 0;
    for (bool flag :
         {node.has_rule, node.is_phony, node.is_restat, node.low_resolution,
          node.is_notparallel, node.delete_on_error, node.precious,
          node.intermediate, node.oneshell, node.ignore_errors, node.silent,
          node.export_all_variables,
          node.vpath_provider.IsValid() && RecipeIsVpathSourceAlias(node)})
      flags |= static_cast<uint32_t>(flag) << i++;
  }
};
inline bool ChildInterface(const DepNode& node,
                           std::string* out,
                           std::string* failure = nullptr,
                           ContextTable* contexts = nullptr) {
  for (Symbol name : {node.output, node.lexical_output, node.vpath_provider,
                      node.output_pattern})
    AppendGraphString(name.IsValid() ? name.str() : "", out);
  std::string flags;
  for (bool flag :
       {node.has_rule, node.is_phony, node.is_restat, node.low_resolution,
        node.is_notparallel, node.delete_on_error, node.precious,
        node.intermediate, node.oneshell, node.ignore_errors, node.silent,
        node.export_all_variables,
        node.vpath_provider.IsValid() && RecipeIsVpathSourceAlias(node)})
    flags += flag ? '1' : '0';
  AppendGraphString(flags, out);
  // Parents consume producer/alias/edge flags, not the child's variable
  // bindings. The child's own key/body still prove its scope and every child
  // occurrence records the incoming query context. Keeping that unconsumed
  // scope here propagated harmless late inheritance into unrelated parents.
  (void)failure;
  if (contexts) {
    *out = contexts->Bind(*out);
    if (out->empty())
      return false;
  }
  return true;
}
// New records own their ordered observations. Loaded nodes reference immutable
// decoded facts shared across all occurrences, while retaining each
// occurrence's position. Copying a Node keeps shared facts alive without
// copying their fields.
class Proof {
 public:
  struct Iterator {
    const Proof* proof;
    size_t index;
    const ObservationRecord& operator*() const { return (*proof)[index]; }
    Iterator& operator++() {
      ++index;
      return *this;
    }
    bool operator!=(const Iterator& other) const {
      return index != other.index;
    }
  };
  Iterator begin() const { return {this, 0}; }
  Iterator end() const { return {this, size()}; }
  size_t size() const { return borrowed_ ? shared_.size() : owned_.size(); }
  bool empty() const { return size() == 0; }
  const ObservationRecord& operator[](size_t index) const {
    return borrowed_ ? *shared_[index] : owned_[index];
  }
  void push_back(ObservationRecord record) {
    if (borrowed_)
      shared_.push_back(
          std::make_shared<const ObservationRecord>(std::move(record)));
    else
      owned_.push_back(std::move(record));
  }
  void Share(std::shared_ptr<const ObservationRecord> record) {
    if (!borrowed_) {
      for (auto& owned : owned_)
        shared_.push_back(
            std::make_shared<const ObservationRecord>(std::move(owned)));
      owned_.clear();
      borrowed_ = true;
    }
    shared_.push_back(std::move(record));
  }
  void clear() {
    owned_.clear();
    shared_.clear();
    borrowed_ = false;
  }

 private:
  bool borrowed_ = false;
  std::vector<ObservationRecord> owned_;
  std::vector<std::shared_ptr<const ObservationRecord>> shared_;
};
struct Node {
  std::array<std::string, 4> names;  // output, lexical, VPATH, pattern
  std::string flags, file, line, rule_file, rule_line, scope;
  bool searched = false, implicit = false;
  std::string selected_rule;
  std::array<std::string, 3> metadata;
  std::array<std::vector<std::string>, 5> lists;
  std::vector<Expression> commands;
  Proof observations;
  std::array<std::vector<ChildQuery>, 3> queries;

  bool PreviousReferences(const ContextTable& contexts) const {
    const auto& owner = contexts.PreviousOwner();
    if (owner && references_owner_.lock() == owner)
      return references_valid_;
    auto check = [&]() {
      if (!contexts.PreviouslyLoaded(scope) ||
          (!selected_rule.empty() && !contexts.PreviouslyLoaded(selected_rule)))
        return false;
      for (const auto& group : queries)
        for (const auto& child : group) {
          if (!contexts.PreviouslyLoaded(child.context) ||
              !contexts.PreviouslyLoaded(child.interface))
            return false;
          std::string_view outer(child.used), ids, id;
          if (!ConsumeGraphStringView(&outer, &ids) || !outer.empty())
            return false;
          while (!ids.empty())
            if (!ConsumeGraphStringView(&ids, &id) ||
                !contexts.PreviouslyLoaded(id))
              return false;
        }
      return true;
    };
    const bool valid = check();
    if (owner) {
      references_owner_ = owner;
      references_valid_ = valid;
    }
    return valid;
  }
  mutable std::weak_ptr<const GenerationAdviceOwner> references_owner_;
  mutable bool references_valid_ = false;

  std::shared_ptr<const std::string> StaticInputs(
      const ContextTable* contexts) const {
    // Keep the complete owned consumed projection alive after the builder and
    // its dictionary die. Variable values are checked separately by the static
    // batch's complete transitive read proof; local export membership is live.
    RecordStatCounter("resolved.static_input_projection_builds");
    auto out = std::make_shared<std::string>();
    AppendGraphString("owned-static-inputs-v1", out.get());
    for (const auto& name : names)
      AppendGraphString(name, out.get());
    AppendGraphString(flags.substr(0, 13), out.get());
    for (const auto& value : metadata)
      AppendGraphString(value, out.get());
    for (const auto& value : {file, line, rule_file, rule_line})
      AppendGraphString(value, out.get());
    AppendExpressions(out.get());
    for (size_t i = 2; i < lists.size(); ++i)
      Strings(lists[i], out.get());
    for (size_t kind = 0; kind < queries.size(); ++kind) {
      std::string group;
      for (const auto& child : queries[kind]) {
        AppendGraphString(child.edge, &group);
        AppendGraphString(child.producer, &group);
        const std::string_view interface =
            contexts ? contexts->Get(child.interface)
                     : std::string_view(child.interface);
        if (interface.empty())
          return nullptr;
        AppendGraphString(interface, &group);
      }
      AppendGraphString(group, out.get());
    }
    RecordStatCounter("resolved.static_input_projection_bytes", out->size());
    return out;
  }
  static bool Capture(const DepNode& n,
                      Node* result,
                      resolved_graph::Capture* capture = nullptr) {
    if (n.double_colon || n.runtime_inputs || !n.wait_groups.empty() ||
        !n.implicit_outputs.empty() || !(n.output == n.lexical_output)) {
      RecordStatCounter(n.double_colon     ? "resolved.capture.double_colon"
                        : n.runtime_inputs ? "resolved.capture.runtime_inputs"
                        : !n.wait_groups.empty() ? "resolved.capture.wait"
                        : !n.implicit_outputs.empty()
                            ? "resolved.capture.peers"
                            : "resolved.capture.lexical_alias");
      return false;
    }
    Node r;
    if (capture && capture->contexts) {
      r.scope = capture->contexts->BindScope(n.rule_vars);
      if (r.scope.empty()) {
        RecordStatCounter("resolved.capture.scope");
        return false;
      }
    } else if (!ScopeIdentity(n.rule_vars, &r.scope)) {
      return false;
    }
    size_t metadata_index = 0;
    for (const auto& binding :
         {std::make_pair(FindSymbol(".KATI_DEPFILE"), n.depfile_var),
          std::make_pair(FindSymbol(".KATI_NINJA_POOL"), n.ninja_pool_var),
          std::make_pair(FindSymbol(".KATI_TAGS"), n.tags_var)})
      if (!BindingIdentity(binding.first, binding.second,
                           &r.metadata[metadata_index++]))
        return false;
    size_t i = 0;
    for (Symbol name :
         {n.output, n.lexical_output, n.vpath_provider, n.output_pattern})
      r.names[i++] = name.IsValid() ? name.str() : "";
    for (bool flag : {n.has_rule, n.is_default_target, n.is_notparallel,
                      n.is_phony, n.is_restat, n.low_resolution,
                      n.delete_on_error, n.precious, n.intermediate, n.oneshell,
                      n.ignore_errors, n.silent, n.export_all_variables})
      r.flags += flag ? '1' : '0';
    r.flags += n.rule_vars ? '1' : '0';
    r.file = n.loc.filename ? n.loc.filename : "";
    r.line = std::to_string(n.loc.lineno);
    r.rule_file = n.rule_loc.filename ? n.rule_loc.filename : "";
    r.rule_line = std::to_string(n.rule_loc.lineno);
    i = 0;
    for (const auto* list :
         {&n.implicit_outputs, &n.implicit_inputs, &n.actual_inputs,
          &n.actual_order_only_inputs, &n.actual_validations})
      r.lists[i++] = Symbols(*list);
    for (Value* command : n.cmds) {
      const auto bytes = command->IncrementalIdentity();
      if (bytes.empty() || !Value::ValidateRecipeExpression(bytes))
        return false;
      r.commands.push_back(
          {command->Location().filename ? command->Location().filename : "",
           std::to_string(command->Location().lineno), std::string(bytes)});
    }
    i = 0;
    const std::array<const std::vector<Symbol>*, 3> inputs = {
        &n.actual_inputs, &n.actual_order_only_inputs, &n.actual_validations};
    for (const auto* edges : {&n.deps, &n.order_onlys, &n.validations}) {
      if (inputs[i]->size() != edges->size() ||
          (capture &&
           (!capture->valid || capture->children[i].size() != edges->size()))) {
        RecordStatCounter(inputs[i]->size() != edges->size()
                              ? "resolved.capture.input_edge_shape"
                              : "resolved.capture.child_program");
        return false;
      }
      if (capture) {
        // BuildResolvedChild records the edge and producer together with each
        // query.
        r.queries[i] = std::move(capture->children[i]);
      } else {
        for (const auto& edge : *edges) {
          const size_t index = r.queries[i].size();
          ChildQuery child;
          child.raw = child.query = (*inputs[i])[index].str();
          child.parent = n.output.str();
          Strings({}, &child.used);
          if (!ScopeIdentity(n.rule_vars, &child.context))
            return false;
          child.edge = edge.first.str();
          child.producer = edge.second->output.str();
          if (!ChildInterface(*edge.second, &child.interface))
            return false;
          r.observations.push_back(child.Event(i, index));
          r.queries[i].push_back(std::move(child));
        }
      }
      ++i;
    }
    *result = std::move(r);
    return true;
  }
  void AppendExpressions(std::string* out) const {
    AppendNested(out, [&] {
      for (const auto& command : commands)
        for (const auto* value : {&command.file, &command.line, &command.bytes})
          AppendGraphString(*value, out);
    });
  }
  std::string Encode(bool with_proof = true) const {
    std::string out;
    for (const auto& name : names)
      AppendGraphString(name, &out);
    for (const auto* value :
         {&flags, &file, &line, &rule_file, &rule_line, &scope})
      AppendGraphString(*value, &out);
    AppendGraphString(searched ? "searched" : "explicit", &out);
    AppendGraphString(implicit ? "implicit" : "other", &out);
    AppendGraphString(selected_rule, &out);
    for (const auto& value : metadata)
      AppendGraphString(value, &out);
    for (const auto& list : lists)
      Strings(list, &out);
    for (size_t i = 0; i < 3; ++i) {
      // The wire format repeats both name columns ahead of the full queries.
      for (auto field : {&ChildQuery::edge, &ChildQuery::producer})
        AppendNested(&out, [&] {
          for (const auto& child : queries[i])
            AppendGraphString(child.*field, &out);
        });
      AppendNested(&out, [&] {
        for (const auto& child : queries[i])
          child.AppendTo(&out);
      });
    }
    AppendExpressions(&out);
    AppendNested(&out, [&] {
      if (with_proof)
        for (const auto& record : observations)
          AppendGraphString(record.Encode(), &out);
    });
    return out;
  }
  static bool Decode(std::string_view in, Node* result, bool trace = true) {
    if (in.size() > kFieldLimit)
      return false;
    Node r;
    for (auto& name : r.names)
      if (!ConsumeGraphString(&in, &name))
        return false;
    for (auto* value :
         {&r.flags, &r.file, &r.line, &r.rule_file, &r.rule_line, &r.scope})
      if (!ConsumeGraphString(&in, value))
        return false;
    size_t line;
    if (r.names[0].empty() || r.names[0] != r.names[1] ||
        r.flags.size() != 14 ||
        r.flags.find_first_not_of("01") != std::string::npos ||
        !Line(r.line, &line) || !Line(r.rule_line, &line))
      return false;
    std::string search, implicit;
    if (!ConsumeGraphString(&in, &search) ||
        (search != "searched" && search != "explicit") ||
        !ConsumeGraphString(&in, &implicit) ||
        (implicit != "implicit" && implicit != "other") ||
        !ConsumeGraphString(&in, &r.selected_rule))
      return false;
    r.searched = search == "searched";
    r.implicit = implicit == "implicit";
    for (auto& value : r.metadata)
      if (!ConsumeGraphString(&in, &value))
        return false;
    for (auto& list : r.lists)
      if (!Strings(&in, &list))
        return false;
    if (!r.lists[0].empty())
      return false;
    for (size_t i = 0; i < 3; ++i) {
      std::string_view edges, producers, queries;
      if (!ConsumeGraphStringView(&in, &edges) ||
          !ConsumeGraphStringView(&in, &producers) ||
          !ConsumeGraphStringView(&in, &queries))
        return false;
      for (size_t j = 0; j < r.lists[i + 2].size(); ++j) {
        std::string_view edge, producer, bytes;
        ChildQuery child;
        if (!ConsumeGraphStringView(&edges, &edge) ||
            !ConsumeGraphStringView(&producers, &producer) ||
            !ConsumeGraphStringView(&queries, &bytes) ||
            !ChildQuery::Decode(bytes, &child) || child.parent != r.names[0] ||
            child.edge != edge || child.producer != producer)
          return false;
        r.queries[i].push_back(std::move(child));
      }
      if (!edges.empty() || !producers.empty() || !queries.empty())
        return false;
    }
    std::string_view expressions;
    if (!ConsumeGraphStringView(&in, &expressions))
      return false;
    while (!expressions.empty()) {
      Expression command;
      if (r.commands.size() == kCountLimit ||
          !ConsumeGraphString(&expressions, &command.file) ||
          !ConsumeGraphString(&expressions, &command.line) ||
          !Line(command.line, &line) ||
          !ConsumeGraphString(&expressions, &command.bytes) ||
          !Value::ValidateRecipeExpression(command.bytes))
        return false;
      r.commands.push_back(std::move(command));
    }
    std::string_view proof;
    if (!ConsumeGraphStringView(&in, &proof) || !in.empty() ||
        proof.size() > ObservationBlock::kByteLimit)
      return false;
    while (!proof.empty()) {
      std::string bytes;
      ObservationRecord observation;
      if (r.observations.size() == ObservationBlock::kRecordLimit ||
          !ConsumeGraphString(&proof, &bytes) ||
          !ObservationRecord::Decode(bytes, &observation) ||
          !Supported(observation))
        return false;
      r.observations.push_back(std::move(observation));
    }
    if (trace ? !r.CheckTrace() : !r.observations.empty())
      return false;
    *result = std::move(r);
    return true;
  }
  bool CheckTrace() const {
    std::array<size_t, 3> indices{};
    size_t last_kind = 0;
    std::string region;
    bool seen_child = false;
    for (const auto& event : observations) {
      if (event.kind == ObservationKind::ResolutionScope) {
        if (seen_child || event.fields.size() != 3)
          return false;
        const auto& operation = event.fields[0];
        if (event.fields[1] == "begin") {
          if (!region.empty() || (operation != "select" &&
                                  operation != "suffix" && operation != "bind"))
            return false;
          region = operation;
        } else if (event.fields[1] == "end") {
          if (region != operation)
            return false;
          region.clear();
        } else
          return false;
        continue;
      }
      if (event.kind != ObservationKind::ResolutionChild)
        continue;
      size_t kind, index;
      if (event.fields.size() != 7 || !Number(event.fields[0], 2, &kind) ||
          !Number(event.fields[1], kCountLimit, &index) || kind < last_kind ||
          index != indices[kind] || index >= queries[kind].size() ||
          event.fields[2] != queries[kind][index].raw ||
          event.fields[3] != queries[kind][index].query ||
          event.fields[4] != queries[kind][index].parent ||
          event.fields[5] != queries[kind][index].used ||
          event.fields[6] != queries[kind][index].context)
        return false;
      if (!region.empty())
        return false;
      seen_child = true;
      ++indices[kind];
      last_kind = kind;
    }
    if (!region.empty())
      return false;
    for (size_t i = 0; i < 3; ++i)
      if (indices[i] != queries[i].size())
        return false;
    return true;
  }
  size_t PrefixEnd() const {
    size_t i = 0;
    while (i < observations.size() &&
           observations[i].kind != ObservationKind::ResolutionChild)
      ++i;
    return i;
  }
  bool PrefixAvailable() const {
    std::unordered_set<std::string> additions;
    for (size_t i = 0, end = PrefixEnd(); i < end; ++i) {
      const auto& event = observations[i];
      if (event.kind == ObservationKind::Intern && event.fields.size() == 1)
        additions.insert(event.fields[0]);
      if (event.kind == ObservationKind::ResolutionScope &&
          event.fields[1] == "begin" &&
          !FindSymbol(event.fields[2]).IsValid() &&
          !additions.count(event.fields[2]))
        return false;
    }
    auto available = [&](const std::string& value) {
      return value.empty() || FindSymbol(value).IsValid() ||
             additions.count(value);
    };
    for (const auto& name : names)
      if (!available(name))
        return false;
    for (const auto& value : lists[1])
      if (!available(value))
        return false;
    for (const auto& children : queries)
      for (const auto& child : children)
        if (!available(child.query) || !available(child.raw))
          return false;
    return true;
  }
  static bool Supported(const ObservationRecord& record) {
    return record.kind == ObservationKind::ResolutionScope ||
           record.kind == ObservationKind::ResolutionChild ||
           record.kind == ObservationKind::SelectionMembership ||
           record.kind == ObservationKind::Provider ||
           record.kind == ObservationKind::File ||
           record.kind == ObservationKind::Glob ||
           record.kind == ObservationKind::Metadata ||
           record.kind == ObservationKind::Exists ||
           record.kind == ObservationKind::FileKind ||
           record.kind == ObservationKind::Readlink ||
           record.kind == ObservationKind::Intern;
  }
  bool Validate(const std::function<bool(const ObservationRecord&)>& query,
                std::string* failure = nullptr,
                ObservationFactValidator* facts = nullptr) const {
    ReuseAttribution attribution("reuse.cost.proof");
    if (facts)
      facts->BeginRegion();
    // Structural trace validation is performed once by checked decoding.
    if (!PrefixAvailable()) {
      if (failure)
        *failure = "materialization_prefix";
      return false;
    }
    for (const auto& record : observations)
      if (record.kind != ObservationKind::ResolutionChild &&
          record.kind != ObservationKind::ResolutionScope &&
          (!Supported(record) ||
           !((record.kind == ObservationKind::SelectionMembership ||
              record.kind == ObservationKind::Provider)
                 ? query(record)
             : facts ? facts->Validate(record)
                     : record.Validate()))) {
        if (failure)
          *failure = "proof_kind_" +
                     std::to_string(static_cast<int>(record.kind)) +
                     (record.fields.empty() ? "" : ":" + record.fields[0]);
        return false;
      }
    return true;
  }
  bool MatchesMaterialized(const DepNode& n, ContextTable* contexts) const {
    size_t i = 0;
    for (Symbol name :
         {n.output, n.lexical_output, n.vpath_provider, n.output_pattern})
      if (names[i++] != (name.IsValid() ? name.str() : ""))
        return false;
    i = 0;
    for (bool flag :
         {n.has_rule, n.is_default_target, n.is_notparallel, n.is_phony,
          n.is_restat, n.low_resolution, n.delete_on_error, n.precious,
          n.intermediate, n.oneshell, n.ignore_errors, n.silent,
          n.export_all_variables, n.rule_vars != nullptr})
      if (flags[i++] != (flag ? '1' : '0'))
        return false;
    if (contexts->BindScope(n.rule_vars) != scope ||
        file != (n.loc.filename ? n.loc.filename : "") ||
        line != std::to_string(n.loc.lineno) ||
        rule_file != (n.rule_loc.filename ? n.rule_loc.filename : "") ||
        rule_line != std::to_string(n.rule_loc.lineno))
      return false;
    i = 0;
    for (const auto& binding :
         {std::make_pair(FindSymbol(".KATI_DEPFILE"), n.depfile_var),
          std::make_pair(FindSymbol(".KATI_NINJA_POOL"), n.ninja_pool_var),
          std::make_pair(FindSymbol(".KATI_TAGS"), n.tags_var)}) {
      std::string descriptor;
      if (!BindingIdentity(binding.first, binding.second, &descriptor) ||
          metadata[i++] != descriptor)
        return false;
    }
    i = 0;
    for (const auto* values :
         {&n.implicit_outputs, &n.implicit_inputs, &n.actual_inputs,
          &n.actual_order_only_inputs, &n.actual_validations}) {
      const auto& old = lists[i++];
      if (old.size() != values->size())
        return false;
      for (size_t j = 0; j < old.size(); ++j)
        if (old[j] != (*values)[j].str())
          return false;
    }
    i = 0;
    for (const auto* values : {&n.deps, &n.order_onlys, &n.validations}) {
      const auto kind = i++;
      if (values->size() != queries[kind].size())
        return false;
      for (size_t j = 0; j < values->size(); ++j)
        if ((*values)[j].first.str() != queries[kind][j].edge ||
            (*values)[j].second->output.str() != queries[kind][j].producer)
          return false;
    }
    return MatchesCommands(n.cmds);
  }
  // Called only after checked decoding, query validation, and before child
  // traversal. done_ remains the sole authority for one producer per target.
  bool MatchesCommands(const std::vector<Value*>& current) const {
    if (current.size() != commands.size())
      return false;
    for (size_t i = 0; i < current.size(); ++i) {
      const auto& location = current[i]->Location();
      if (current[i]->IncrementalIdentity() != commands[i].bytes ||
          commands[i].file != (location.filename ? location.filename : "") ||
          commands[i].line != std::to_string(location.lineno))
        return false;
    }
    return true;
  }
  void Materialize(DepNode* n,
                   bool constructing = false,
                   bool inputs = true) const {
    n->output = FindSymbol(names[0]);
    n->lexical_output = FindSymbol(names[1]);
    if (!names[2].empty())
      n->vpath_provider = FindSymbol(names[2]);
    if (!names[3].empty())
      n->output_pattern = FindSymbol(names[3]);
    size_t i = 0;
    for (bool* flag :
         {&n->has_rule, &n->is_default_target, &n->is_notparallel, &n->is_phony,
          &n->is_restat, &n->low_resolution, &n->delete_on_error, &n->precious,
          &n->intermediate, &n->oneshell, &n->ignore_errors, &n->silent,
          &n->export_all_variables})
      *flag = flags[i++] == '1';
    if (constructing) {
      n->has_rule = false;
      n->is_default_target = false;
    }
    for (const auto& value : lists[1])
      n->implicit_inputs.push_back(FindSymbol(value));
    if (inputs)
      RestoreInputs(n);
  }
  void RestoreInputs(DepNode* n) const {
    const std::array<std::vector<Symbol>*, 3> values = {
        &n->actual_inputs, &n->actual_order_only_inputs,
        &n->actual_validations};
    for (size_t kind = 0; kind < 3; ++kind) {
      values[kind]->clear();
      for (const auto& child : queries[kind])
        values[kind]->push_back(FindSymbol(child.query));
    }
  }
};

struct Entry {
  std::string key, proof, result_identity;
  std::shared_ptr<Node> node;
  bool checked = false;
};
// Optional advice only. Bodies and repeated facts have one exact owned value.
// The index is framed eagerly, while each demanded body is checked completely
// before any scope, Intern or producer adoption. A malformed entry is a local
// miss; a malformed dictionary or outer checksum refuses the whole store.
class Cache {
 public:
  ContextTable& contexts() { return *contexts_; }
  Cache(std::string path,
        std::string identity,
        std::string selection_context = "",
        ContextTable* contexts = nullptr)
      : contexts_(contexts ? contexts : &owned_contexts_),
        path_(std::move(path)),
        identity_(std::move(identity)),
        selection_context_(std::move(selection_context)) {
    ReuseAttribution attribution("reuse.cost.load_check");
    struct stat st;
    std::string payload;
    GraphCacheIo io;
    const std::string source = ReadGenerationAdvicePath(path_);
    if (stat(source.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < 0 ||
        st.st_size > static_cast<off_t>(kStorageLimit + 128) ||
        !ReadGraphCache(source, &payload, nullptr, &io) ||
        payload.size() > kStorageLimit)
      return;
    RecordStatCounter("reuse.bytes.loaded", io.read_bytes);
    RecordStatCounter("reuse.bytes.checksummed", io.checksum_bytes);
    std::string_view in(payload);
    std::string schema, identity_record;
    if (!ConsumeGraphString(&in, &schema) ||
        (schema != "resolved-store-v2" && schema != "resolved-store-v3") ||
        !ConsumeGraphString(&in, &identity_record) ||
        identity_record != identity_ ||
        !ConsumeGraphString(&in, &previous_selection_context_))
      return;
    std::map<std::string, Entry> decoded;
    if (schema == "resolved-store-v2") {
      std::string_view dictionary;
      if (!ConsumeGraphStringView(&in, &dictionary) ||
          !contexts_->Decode(dictionary) || !DecodeIndex(in, &decoded))
        return;
    } else {
      std::string_view dictionary_buckets, index_buckets;
      if (!ConsumeGraphStringView(&in, &dictionary_buckets) ||
          !ConsumeGraphStringView(&in, &index_buckets) || !in.empty())
        return;
      size_t total = payload.size();
      auto load = [&](std::string_view buckets, bool dictionary) {
        size_t last = 0;
        bool first = true;
        while (!buckets.empty()) {
          std::string_view number;
          size_t bucket;
          if (!ConsumeGraphStringView(&buckets, &number) ||
              !Number(number, dictionary ? 63 : 15, &bucket) ||
              (!first && bucket <= last))
            return false;
          first = false;
          last = bucket;
          const std::string name = ChunkName(dictionary, bucket);
          const auto slash = source.find_last_of('/');
          const std::string file = source.substr(0, slash + 1) + name;
          auto bytes = std::make_shared<std::string>();
          GraphCacheIo chunk_io;
          if (!ReadGraphCache(file, bytes.get(), nullptr, &chunk_io) ||
              bytes->size() > kChunkLimit ||
              bytes->size() > kStorageLimit - total)
            return false;
          total += bytes->size();
          RecordStatCounter("reuse.bytes.loaded", chunk_io.read_bytes);
          RecordStatCounter("reuse.bytes.checksummed", chunk_io.checksum_bytes);
          PriorChunk chunk{file, chunk_io.file_identity, bytes, {}};
          if (dictionary) {
            if (!contexts_->Decode(*bytes))
              return false;
            std::string_view rest(*bytes), id, value;
            while (!rest.empty()) {
              if (!ConsumeGraphStringView(&rest, &id) ||
                  !ConsumeGraphStringView(&rest, &value) ||
                  (!chunk.keys.empty() && chunk.keys.back() >= id) ||
                  Bucket(id, true) != bucket)
                return false;
              chunk.keys.emplace_back(id);
            }
            previous_dictionary_chunks_.emplace(bucket, std::move(chunk));
          } else {
            if (!DecodeIndex(*bytes, &decoded, &chunk.keys, bucket))
              return false;
            previous_index_chunks_.emplace(bucket, std::move(chunk));
          }
        }
        return true;
      };
      if (!load(dictionary_buckets, true) || !load(index_buckets, false))
        return;
    }
    previous_ = std::move(decoded);
    contexts_->previous_owner_ =
        PinGenerationAdviceOwner(source, io.file_identity);
    RecordStatCounter("resolved.loaded", previous_.size());
  }
  size_t loaded_records() const { return previous_.size(); }
  size_t retained_records() const { return next_.size(); }
  const Entry* Previous(const std::string& target) const {
    auto found = previous_.find(target);
    return found == previous_.end() ? nullptr : &found->second;
  }
  const Node* Find(const std::string& target, const std::string& key) {
    auto found = previous_.find(target);
    if (found == previous_.end() || found->second.key != key)
      return nullptr;
    Entry& entry = found->second;
    if (GenerationAdviceEnabled() && !PreviousKeyReferences(entry.key)) {
      RecordStatCounter("resolved.corrupt_reference");
      return nullptr;
    }
    if (!entry.checked) {
      ReuseAttribution attribution("reuse.cost.demanded_decode");
      entry.checked = true;
      auto node = std::make_shared<Node>();
      const auto body = contexts_->Get(entry.result_identity);
      RecordStatCounter("reuse.bytes.demanded_body_decoded", body.size());
      RecordStatCounter("resolved.actual_body_decodes");
      if (!Node::Decode(body, node.get(), false) || node->names[0] != target ||
          (GenerationAdviceEnabled() &&
           !node->PreviousReferences(*contexts_)) ||
          !DecodeProof(entry.proof, &node->observations) ||
          !node->CheckTrace()) {
        RecordStatCounter("resolved.corrupt_entry");
        return nullptr;
      }
      entry.node = std::move(node);
      RecordStatCounter("resolved.demanded_decoded");
    }
    return entry.node && (!entry.node->searched ||
                          previous_selection_context_ == selection_context_)
               ? entry.node.get()
               : nullptr;
  }
  std::string ResultIdentity(const Node& node) {
    auto found = previous_.find(node.names[0]);
    if (found == previous_.end() || found->second.node.get() != &node)
      return "";
    contexts_->Use(found->second.result_identity);
    contexts_->Use(node.scope);
    return found->second.result_identity;
  }
  void Reuse(const std::string& key, const Node& node) {
    auto found = previous_.find(node.names[0]);
    if (found == previous_.end() || found->second.node.get() != &node ||
        found->second.key != key || next_.size() == kCountLimit)
      return;
    const size_t cost = key.size() + found->second.proof.size() +
                        node.names[0].size() +
                        found->second.result_identity.size() + 32;
    if (cost > kStorageLimit / 2 - retained_)
      return;
    retained_ += cost;
    next_.emplace(found->first, &found->second);
    RecordStatCounter("resolved.immutable_retained");
  }
  std::shared_ptr<const Node> Own(const Node& node) const {
    const auto* entry = Previous(node.names[0]);
    return entry && entry->node.get() == &node ? entry->node : nullptr;
  }
  std::shared_ptr<const Node> Retain(const std::string& key, const Node& node) {
    std::string bytes = node.Encode();
    auto checked = std::make_shared<Node>();
    if (key.size() > kFieldLimit || bytes.size() > kFieldLimit ||
        next_.size() == kCountLimit || !Node::Decode(bytes, checked.get()) ||
        checked->Encode() != bytes)
      return nullptr;
    std::string result = contexts_->Bind(node.Encode(false));
    std::string proof;
    for (const auto& record : node.observations) {
      const bool shared = record.kind != ObservationKind::ResolutionChild &&
                          record.kind != ObservationKind::ResolutionScope;
      std::string value = record.Encode();
      if (shared) {
        value = contexts_->Bind(value);
        if (value.empty())
          return nullptr;
      }
      AppendGraphString(shared ? "ref" : "event", &proof);
      AppendGraphString(value, &proof);
    }
    const size_t cost =
        key.size() + proof.size() + node.names[0].size() + result.size() + 32;
    if (result.empty() || proof.size() > kFieldLimit ||
        cost > kStorageLimit / 2 - retained_)
      return nullptr;
    auto entry = current_.emplace(
        node.names[0], Entry{key, std::move(proof), std::move(result),
                             std::move(checked), true});
    if (entry.second) {
      next_.emplace(entry.first->first, &entry.first->second);
      retained_ += cost;
    }
    RecordStatCounter("resolved.roundtrip");
    return entry.first->second.node;
  }
  void Save() const {
    ReuseAttribution attribution("reuse.cost.encode_stage");
    if (GenerationAdviceEnabled()) {
      SaveChunks();
    } else {
      std::string out;
      AppendGraphString("resolved-store-v2", &out);
      AppendGraphString(identity_, &out);
      AppendGraphString(selection_context_, &out);
      AppendGraphString(contexts_->Encode(), &out);
      for (const auto& item : next_)
        EncodeEntry(item.first, *item.second, &out);
      if (out.size() > kStorageLimit)
        RecordStatCounter("resolved.save_limit");
      else if (!WriteGenerationAdvice(path_, {out}))
        RecordStatCounter("resolved.save_failure");
      RecordStatCounter("resolved.storage_bytes", out.size());
    }
    RecordStatCounter("resolved.retained", next_.size());
  }

 private:
  static constexpr size_t kChunkLimit = 16 * 1024 * 1024;
  struct PriorChunk {
    std::string path, identity;
    std::shared_ptr<const std::string> payload;
    std::vector<std::string> keys;
  };
  static size_t Bucket(std::string_view key, bool dictionary) {
    // Stable bucket placement; hashes only choose a bucket. Membership and
    // retained-entry equality below use exact keys / checked Entry addresses.
    return GraphHash(key) % (dictionary ? 64 : 16);
  }
  std::string ChunkName(bool dictionary, size_t bucket) const {
    const auto slash = path_.find_last_of('/');
    return path_.substr(slash == std::string::npos ? 0 : slash + 1) +
           (dictionary ? ".chunk-c-" : ".chunk-q-") + std::to_string(bucket);
  }
  std::string ChunkPath(bool dictionary, size_t bucket) const {
    const auto slash = path_.find_last_of('/');
    return path_.substr(0, slash == std::string::npos ? 0 : slash + 1) +
           ChunkName(dictionary, bucket);
  }
  bool DecodeIndex(std::string_view in,
                   std::map<std::string, Entry>* decoded,
                   std::vector<std::string>* keys = nullptr,
                   size_t bucket = 0) {
    while (!in.empty()) {
      std::string target, key, proof, result;
      if (decoded->size() == kCountLimit || !ConsumeGraphString(&in, &target) ||
          target.empty() || !ConsumeGraphString(&in, &key) ||
          key.size() > kFieldLimit || !ConsumeGraphString(&in, &proof) ||
          proof.size() > kFieldLimit || !ConsumeGraphString(&in, &result) ||
          !contexts_->PreviouslyLoaded(result) ||
          contexts_->Get(result).empty() ||
          (keys && ((!keys->empty() && keys->back() >= target) ||
                    Bucket(target, false) != bucket)))
        return false;
      if (keys)
        keys->push_back(target);
      if (!decoded
               ->emplace(target, Entry{std::move(key), std::move(proof),
                                       std::move(result), nullptr, false})
               .second)
        return false;
    }
    return true;
  }
  static void EncodeEntry(const std::string& target,
                          const Entry& entry,
                          std::string* out) {
    AppendGraphString(target, out);
    AppendGraphString(entry.key, out);
    AppendGraphString(entry.proof, out);
    AppendGraphString(entry.result_identity, out);
  }
  void SaveChunks() const {
    std::array<std::vector<std::string>, 64> dictionaries;
    for (const auto* record : contexts_->OrderedRecords(contexts_->used_))
      dictionaries[Bucket(record->first, true)].push_back(record->first);
    std::array<std::vector<std::string>, 16> indices;
    for (const auto& item : next_)
      indices[Bucket(item.first, false)].push_back(item.first);
    std::string dictionary_buckets, index_buckets;
    size_t total = 0;
    auto save = [&](bool dictionary, size_t bucket, const auto& keys) {
      if (keys.empty())
        return true;
      const auto& previous =
          dictionary ? previous_dictionary_chunks_ : previous_index_chunks_;
      auto prior = previous.find(bucket);
      bool unchanged = prior != previous.end() && prior->second.keys == keys;
      if (unchanged && !dictionary)
        for (const auto& key : keys) {
          auto old = previous_.find(key);
          if (old == previous_.end() || &old->second != next_.at(key)) {
            unchanged = false;
            break;
          }
        }
      const auto path = ChunkPath(dictionary, bucket);
      size_t size = 0;
      if (unchanged) {
        const auto& chunk = prior->second;
        size = chunk.payload->size();
        if (!RetainCheckedGenerationAdvice(path, chunk.path, chunk.identity,
                                           chunk.payload) &&
            !WriteGenerationAdvice(path, {*chunk.payload}))
          return false;
        RecordStatCounter("reuse.chunk.unchanged");
      } else {
        std::string bytes;
        for (const auto& key : keys) {
          if (dictionary) {
            AppendGraphString(key, &bytes);
            AppendGraphString(contexts_->Get(key), &bytes);
          } else {
            EncodeEntry(key, *next_.at(key), &bytes);
          }
        }
        size = bytes.size();
        if (size > kChunkLimit || !WriteGenerationAdvice(path, {bytes}))
          return false;
        RecordStatCounter("reuse.chunk.changed");
        RecordStatCounter("reuse.bytes.chunk_encoded", size);
      }
      if (size > kStorageLimit - total)
        return false;
      total += size;
      AppendGraphString(std::to_string(bucket),
                        dictionary ? &dictionary_buckets : &index_buckets);
      return true;
    };
    for (size_t i = 0; i < dictionaries.size(); ++i)
      if (!save(true, i, dictionaries[i])) {
        RecordStatCounter("resolved.save_failure");
        return;
      }
    for (size_t i = 0; i < indices.size(); ++i)
      if (!save(false, i, indices[i])) {
        RecordStatCounter("resolved.save_failure");
        return;
      }
    std::string root;
    for (std::string_view field :
         {std::string_view("resolved-store-v3"), std::string_view(identity_),
          std::string_view(selection_context_),
          std::string_view(dictionary_buckets),
          std::string_view(index_buckets)})
      AppendGraphString(field, &root);
    if (!WriteGenerationAdvice(path_, {root}))
      RecordStatCounter("resolved.save_failure");
    RecordStatCounter("resolved.storage_bytes", total + root.size());
  }
  struct DecodedFact {
    std::shared_ptr<const ObservationRecord> record;
    size_t encoded_size;
  };
  bool PreviousKeyReferences(std::string_view in) const {
    auto references = [&](std::string_view value) {
      std::string_view ids, id;
      if (!ConsumeGraphStringView(&value, &ids) || !value.empty())
        return false;
      while (!ids.empty())
        if (!ConsumeGraphStringView(&ids, &id) ||
            !contexts_->PreviouslyLoaded(id))
          return false;
      return true;
    };
    auto reference_syntax = [](std::string_view value) {
      const auto colon = value.find(':');
      return colon != std::string_view::npos && colon &&
             value.substr(0, colon).find_first_not_of("0123456789") ==
                 std::string_view::npos;
    };
    while (!in.empty()) {
      std::string_view name, value;
      if (!ConsumeGraphStringView(&in, &name) ||
          !ConsumeGraphStringView(&in, &value))
        return false;
      const bool descriptor =
          name == "vpaths" || name == "incoming_scope" ||
          name == "scope_programs" ||
          (name.substr(0, 5) == "rule." && value.substr(0, 7) != "inline:");
      if (descriptor && !contexts_->PreviouslyLoaded(value))
        return false;
      if (name == "used_rules" && !references(value))
        return false;
      if (name == "scope_programs") {
        auto program = contexts_->Get(std::string(value));
        while (!program.empty()) {
          std::string_view binding, descriptor;
          if (!ConsumeGraphStringView(&program, &binding) ||
              !ConsumeGraphStringView(&program, &descriptor) ||
              (reference_syntax(descriptor) &&
               !contexts_->PreviouslyLoaded(descriptor)))
            return false;
        }
      }
    }
    return true;
  }
  bool DecodeProof(std::string_view in, Proof* records) {
    size_t bytes = 0;
    while (!in.empty()) {
      std::string_view tag, value;
      if (records->size() == ObservationBlock::kRecordLimit ||
          !ConsumeGraphStringView(&in, &tag) ||
          !ConsumeGraphStringView(&in, &value))
        return false;
      const bool shared = tag == "ref";
      std::string id;
      if (shared) {
        id = value;
        if (!contexts_->PreviouslyLoaded(id))
          return false;
        auto found = decoded_facts_.find(id);
        if (found != decoded_facts_.end()) {
          if (found->second.encoded_size + 8 >
              ObservationBlock::kByteLimit - bytes)
            return false;
          bytes += found->second.encoded_size + 8;
          records->Share(found->second.record);
          RecordStatCounter("reuse.proof.shared_decoded");
          continue;
        }
        value = contexts_->Get(id);
        contexts_->Use(id);
      } else if (tag != "event") {
        return false;
      }
      if (value.empty() ||
          value.size() + 8 > ObservationBlock::kByteLimit - bytes)
        return false;
      bytes += value.size() + 8;
      auto record = std::make_shared<ObservationRecord>();
      if (!ObservationRecord::Decode(value, record.get()) ||
          !Node::Supported(*record) ||
          shared == (record->kind == ObservationKind::ResolutionChild ||
                     record->kind == ObservationKind::ResolutionScope))
        return false;
      if (shared)
        decoded_facts_.emplace(id, DecodedFact{record, value.size()});
      records->Share(std::move(record));
      RecordStatCounter("reuse.proof.decoded");
    }
    return true;
  }
  std::unordered_map<std::string, DecodedFact> decoded_facts_;
  ContextTable owned_contexts_;
  ContextTable* contexts_;
  std::string path_, identity_, selection_context_, previous_selection_context_;
  std::map<size_t, PriorChunk> previous_dictionary_chunks_,
      previous_index_chunks_;
  std::map<std::string, Entry> previous_, current_;
  std::map<std::string, const Entry*> next_;
  size_t retained_ = 0;
};
}  // namespace resolved_graph
#endif
