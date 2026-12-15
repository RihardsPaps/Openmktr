// FORK MODIFICATION NOTICE (2026)
// Validate canonical sidecar order without rebuilding the wire.
// Track discovery and semantic changes directly on input and query cells.
// Route discovered inputs through ordinary ledger verification.
// Remove the unshipped ledger wire format and its unused input metadata.
// Compare live safety projections directly with their owned binding bytes.
// Report caught bound lookup allocation failures to scoped consumers.
// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_queries.h"

#include <limits.h>

#include <algorithm>
#include <charconv>
#include <limits>
#include <new>

#include "eval.h"
#include "fact_stats.h"
#include "fileutil.h"
#include "generation.h"
#include "graph_optimization.h"
#include "stats.h"
#include "strutil.h"

namespace capsule_arena {
bool VisitResolutionEventOrder(
    std::string_view order,
    size_t fact_count,
    size_t operation_count,
    const std::function<bool(ResolutionEventKind, size_t)>& visitor) {
  if (!visitor || fact_count > ObservationBlock::kRecordLimit ||
      operation_count > ObservationBlock::kRecordLimit - fact_count ||
      order.size() != fact_count + operation_count ||
      static_cast<size_t>(std::count(order.begin(), order.end(), 'f')) !=
          fact_count ||
      static_cast<size_t>(std::count(order.begin(), order.end(), 'o')) !=
          operation_count)
    return false;

  size_t fact = 0, operation = 0;
  for (char next : order)
    if (!(next == 'f' ? visitor(ResolutionEventKind::kFact, fact++)
                      : visitor(ResolutionEventKind::kOperation, operation++)))
      return false;
  return true;
}

std::string GlobalBindingBytes(std::string_view name,
                               std::string_view descriptor) {
  std::string bytes;
  AppendGraphString("global-binding-v1", &bytes);
  AppendGraphString(name, &bytes);
  bytes.append(descriptor);
  return bytes;
}

namespace {
constexpr size_t kExpressionLimit = 8192;
constexpr size_t kBoundSafetyLimit = 2 * 1024 * 1024;

// v1 safety projections frame the selected scope, the three exact binding
// descriptor fields, and both target-specific export bits. Only global reads
// with no target export state have a corresponding global-binding atom.
bool GlobalBindingAtom(std::string_view name,
                       std::string_view projection,
                       std::string* atom) {
  std::string_view field;
  if (name.empty() || !ConsumeGraphStringView(&projection, &field))
    return false;
  if (field == "uninterned" && projection.empty()) {
    std::string descriptor;
    AppendGraphString("uninterned", &descriptor);
    *atom = GlobalBindingBytes(name, descriptor);
    return atom->size() <= kBoundSafetyLimit;
  }
  if (field != "global")
    return false;
  const std::string_view start = projection;
  if (!ConsumeGraphStringView(&projection, &field))
    return false;
  if (field != "absent")
    for (int i = 0; i < 2; ++i)
      if (!ConsumeGraphStringView(&projection, &field))
        return false;
  const auto descriptor = start.substr(0, start.size() - projection.size());
  if (!ConsumeGraphStringView(&projection, &field) || field != "not-exported" ||
      !ConsumeGraphStringView(&projection, &field) ||
      field != "not-unexported" || !projection.empty())
    return false;
  *atom = GlobalBindingBytes(name, descriptor);
  return atom->size() <= kBoundSafetyLimit;
}

bool BoundOrdinal(std::string_view text, uint32_t* value) {
  uint32_t parsed = 0;
  const auto result =
      std::from_chars(text.data(), text.data() + text.size(), parsed);
  if (text.empty() || result.ec != std::errc() ||
      result.ptr != text.data() + text.size() || !parsed ||
      std::to_string(parsed) != text)
    return false;
  *value = parsed;
  return true;
}

bool ReadSafetyRow(std::string_view* bytes,
                   std::string_view* expressions,
                   std::string_view* flags,
                   std::string_view* reads) {
  std::string_view item;
  return ConsumeGraphStringView(bytes, &item) &&
         ConsumeGraphStringView(&item, expressions) && !expressions->empty() &&
         ConsumeGraphStringView(&item, flags) && flags->size() == 10 &&
         flags->find_first_not_of("01") == flags->npos &&
         ConsumeGraphStringView(&item, reads) && item.empty();
}

// Enforce aggregate and per-row limits before allocating any indexes.
bool BoundedSafetyV1(std::string_view bytes) {
  std::string_view schema;
  if (!ConsumeGraphStringView(&bytes, &schema) ||
      schema != "safety-certificates-v1")
    return false;
  size_t certificates = 0, expressions_count = 0, reads_count = 0;
  size_t names_bytes = 0;
  const auto rows = bytes;
  while (!bytes.empty()) {
    std::string_view expressions, flags, reads, field;
    if (++certificates > 4096 ||
        !ReadSafetyRow(&bytes, &expressions, &flags, &reads))
      return false;
    size_t row_expressions = 0, row_reads = 0;
    while (!expressions.empty()) {
      if (++expressions_count > 32768 || ++row_expressions > kExpressionLimit ||
          !ConsumeGraphStringView(&expressions, &field) || field.empty())
        return false;
    }
    while (!reads.empty()) {
      std::string_view name;
      if (++reads_count > 16384 || ++row_reads > 8192 ||
          !ConsumeGraphStringView(&reads, &name) ||
          name.size() > 1024 * 1024 - names_bytes ||
          !ConsumeGraphStringView(&reads, &field))
        return false;
      names_bytes += name.size();
    }
  }
  // Decoding numbers atoms on first use and groups rows by sorted key.
  // Binding IDs never change the relative order of expression IDs.
  std::map<std::string_view, uint32_t> ids;
  std::vector<uint32_t> prior, key;
  bytes = rows;
  while (!bytes.empty()) {
    std::string_view item, expressions, expression;
    if (!ConsumeGraphStringView(&bytes, &item) ||
        !ConsumeGraphStringView(&item, &expressions))
      return false;
    key.clear();
    while (!expressions.empty()) {
      if (!ConsumeGraphStringView(&expressions, &expression))
        return false;
      key.push_back(ids.try_emplace(expression, ids.size()).first->second);
    }
    if (key < prior)
      return false;
    key.swap(prior);
  }
  return certificates != 0;
}
}  // namespace
bool GlobalBindingProjectionAtom(std::string_view name,
                                 std::string_view projection,
                                 std::string* atom) {
  return atom && GlobalBindingAtom(name, projection, atom);
}
std::optional<std::string> SafetyCertificates::EncodeRow(
    const std::vector<uint32_t>& key,
    const SafetyCertificate& certificate) const {
  if (key.empty() || key.size() > kExpressionLimit)
    return {};
  std::string item, expressions, reads;
  for (uint32_t id : key) {
    auto bytes = atoms_.Read(ExprId{id});
    if (!bytes)
      return {};
    AppendGraphString(*bytes, &expressions);
  }
  const auto& s = certificate.summary;
  std::string flags;
  for (bool flag : {s.any_automatic, s.enumeration, s.io, s.dynamic,
                    s.automatic_dynamic, s.conservative, s.automatic_freshness,
                    s.references_make, s.may_recurse, s.observable_message})
    flags += flag ? '1' : '0';
  for (const auto& read : certificate.reads) {
    auto bytes = atoms_.Read(read.projection);
    if (!bytes)
      return {};
    AppendGraphString(read.name, &reads);
    AppendGraphString(*bytes, &reads);
  }
  AppendGraphString(expressions, &item);
  AppendGraphString(flags, &item);
  AppendGraphString(reads, &item);
  return item;
}
std::optional<size_t> SafetyCertificates::OwnedCapacityBound(
    size_t limit) const {
  size_t total = 0;
  auto add = [&](size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  if (!add(1, sizeof(SafetyCertificates) + 4096) ||
      !add(certificates_.size(),
           sizeof(decltype(certificates_)::value_type) + 128))
    return {};
  const auto atoms = atoms_.OwnedCapacityBound(limit - total);
  if (!atoms || !add(*atoms, 1))
    return {};
  for (const auto& entry : certificates_) {
    if (!add(entry.first.capacity(), sizeof(uint32_t)) ||
        !add(entry.second.capacity(), sizeof(SafetyCertificate)) ||
        !add(2, 128))
      return {};
    for (const auto& certificate : entry.second) {
      if (!add(certificate.reads.capacity(), sizeof(SafetyRead)) ||
          !add(1, 128))
        return {};
      for (const auto& read : certificate.reads)
        if (!add(read.name.capacity(), 1) || !add(1, 128))
          return {};
    }
  }
  return total;
}

std::string SafetyCertificates::Encode() const {
  std::string result;
  AppendGraphString("safety-certificates-v1", &result);
  for (const auto& entry : certificates_)
    for (const auto& certificate : entry.second) {
      const auto item = EncodeRow(entry.first, certificate);
      if (!item)
        return {};
      AppendGraphString(*item, &result);
    }
  return result.size() <= 8 * 1024 * 1024 ? result : std::string();
}

bool SafetyCertificates::Decode(std::string_view bytes) {
  if (bytes.size() > 8 * 1024 * 1024)
    return false;
  SafetyCertificates decoded;
  std::string_view schema;
  if (!ConsumeGraphStringView(&bytes, &schema) ||
      schema != "safety-certificates-v1")
    return false;
  while (!bytes.empty()) {
    std::string_view expressions, flags, reads;
    if (decoded.count_ >= 4096 ||
        !ReadSafetyRow(&bytes, &expressions, &flags, &reads))
      return false;
    std::vector<uint32_t> key;
    while (!expressions.empty()) {
      std::string_view expression;
      if (key.size() >= kExpressionLimit ||
          !ConsumeGraphStringView(&expressions, &expression) ||
          expression.empty())
        return false;
      const auto id = decoded.atoms_.Intern<ExprId>(expression);
      if (!id)
        return false;
      key.push_back(id.index);
    }
    SafetyCertificate certificate;
    certificate.loaded = true;
    auto& s = certificate.summary;
    bool* fields[] = {&s.any_automatic,
                      &s.enumeration,
                      &s.io,
                      &s.dynamic,
                      &s.automatic_dynamic,
                      &s.conservative,
                      &s.automatic_freshness,
                      &s.references_make,
                      &s.may_recurse,
                      &s.observable_message};
    for (size_t i = 0; i < 10; ++i)
      *fields[i] = flags[i] == '1';
    while (!reads.empty()) {
      std::string_view name, value;
      if (certificate.reads.size() >= 8192 ||
          !ConsumeGraphStringView(&reads, &name) ||
          !ConsumeGraphStringView(&reads, &value) ||
          name.size() > 1024 * 1024 - decoded.names_bytes_)
        return false;
      decoded.names_bytes_ += name.size();
      auto id = decoded.atoms_.Intern<BindingId>(value);
      if (!id)
        return false;
      certificate.reads.push_back({std::string(name), id});
    }
    decoded.certificates_[key].push_back(std::move(certificate));
    ++decoded.count_;
  }
  *this = std::move(decoded);
  return true;
}
std::vector<uint32_t> SafetyCertificates::Key(
    const std::vector<std::string_view>& expressions) {
  std::vector<uint32_t> key;
  if (expressions.size() > kExpressionLimit)
    return {};
  for (std::string_view bytes : expressions) {
    if (bytes.empty())
      return {};
    ExprId id = atoms_.Intern<ExprId>(bytes);
    if (!id)
      return {};
    key.push_back(id.index);
  }
  return key;
}

std::optional<SafetySummary> SafetyCertificates::Find(
    const std::vector<uint32_t>& key,
    const Projection& projection,
    const BoundProjection& bound,
    bool fresh_only,
    bool* loaded) {
  if (key.empty())
    return {};
  auto found = certificates_.find(key);
  if (found == certificates_.end())
    return {};
  for (const SafetyCertificate& certificate : found->second) {
    if (fresh_only && certificate.loaded)
      continue;
    bool equal = true;
    for (size_t i = 0; i < certificate.reads.size(); ++i) {
      const SafetyRead& read = certificate.reads[i];
      if (bound && bound_atoms_ &&
          certificate.bound_globals.size() == certificate.reads.size() &&
          bound(read.name, certificate.bound_globals[i], bound_atoms_)) {
        RecordStatCounter("capsule.safety.bound_projection_hits");
        continue;
      }
      auto bytes = projection(read.name);
      // The certificate already identifies the exact atom in this table.
      // A miss must not spend the atom budget on an unrelated binding.
      const auto expected = atoms_.Read(read.projection);
      if (!bytes || !expected || *bytes != *expected) {
        equal = false;
        break;
      }
    }
    if (equal) {
      if (loaded)
        *loaded = certificate.loaded;
      if (certificate.loaded)
        RecordStatCounter("capsule.safety.retained_hits");
      return certificate.summary;
    }
    if (certificate.loaded)
      RecordStatCounter("capsule.safety.retained_projection_misses");
  }
  return {};
}

void SafetyCertificates::StageGlobalBindings(
    AtomTable::Builder& graph_atoms) const {
  size_t bytes = 0, examined = 0, reads = 0;
  for (const auto& entry : certificates_)
    for (const auto& certificate : entry.second) {
      if (certificate.loaded)
        continue;
      for (const auto& read : certificate.reads) {
        const auto projection = atoms_.Read(read.projection);
        std::string atom;
        if (++reads > 16384 || !projection ||
            projection->size() > kBoundSafetyLimit - examined)
          return;
        examined += projection->size();
        if (!GlobalBindingAtom(read.name, *projection, &atom))
          continue;
        if (atom.size() > kBoundSafetyLimit - bytes ||
            !graph_atoms.Intern<BindingId>(atom))
          return;
        bytes += atom.size();
      }
    }
}

std::optional<std::string> SafetyCertificates::EncodeBound(
    const std::shared_ptr<const AtomTable>& graph_atoms) const {
  if (!graph_atoms)
    return {};
  std::string v1, index;
  AppendGraphString("safety-certificates-v1", &v1);
  size_t examined = 0, projection_bytes = 0, reads = 0;
  for (const auto& entry : certificates_)
    for (const auto& certificate : entry.second) {
      if (certificate.loaded)
        continue;
      std::string row;
      bool global = true;
      for (const auto& read : certificate.reads) {
        const auto projection = atoms_.Read(read.projection);
        std::string atom;
        if (++reads > 16384 || !projection ||
            projection->size() > kBoundSafetyLimit - projection_bytes)
          return {};
        projection_bytes += projection->size();
        if (!GlobalBindingAtom(read.name, *projection, &atom)) {
          RecordStatCounter("capsule.safety.bound_encoding_invalid_projection");
          global = false;
          break;
        }
        const BindingId id = graph_atoms->FindExact<BindingId>(atom);
        if (!id) {
          RecordStatCounter("capsule.safety.bound_encoding_missing_atom");
          global = false;
          break;
        }
        AppendGraphString(std::to_string(id.index), &row);
      }
      if (!global) {
        RecordStatCounter("capsule.safety.bound_encoding_skipped_binding");
        continue;
      }
      const auto charge = [&](size_t amount) {
        if (amount > kBoundSafetyLimit - examined)
          return false;
        examined += amount;
        return true;
      };
      for (uint32_t id : entry.first) {
        const auto expression = atoms_.Read(ExprId{id});
        if (!expression || !charge(expression->size()) || !charge(8))
          return {};
      }
      for (const auto& read : certificate.reads) {
        const auto projection = atoms_.Read(read.projection);
        if (!projection || !charge(projection->size()) ||
            !charge(read.name.size()) || !charge(16))
          return {};
      }
      if (!charge(row.size()) || !charge(60))
        return {};
      const auto item = EncodeRow(entry.first, certificate);
      if (!item)
        return {};
      AppendGraphString(*item, &v1);
      AppendGraphString(row, &index);
    }
  if (!BoundedSafetyV1(v1))
    return {};
  std::string wire;
  AppendGraphString("safety-id-sidecar-v1", &wire);
  AppendGraphString(v1, &wire);
  AppendGraphString(index, &wire);
  if (wire.size() > kBoundSafetyLimit)
    return {};
  return wire;
}

std::optional<SafetySummary> SafetyCertificates::FindBound(
    const std::vector<std::string_view>& expressions,
    const BoundProjection& bound,
    bool* allocation_failed) const {
  if (!bound_atoms_ || !bound || expressions.empty() ||
      expressions.size() > kExpressionLimit)
    return {};
  try {
    std::vector<uint32_t> key;
    key.reserve(expressions.size());
    for (const auto expression : expressions) {
      const auto id = atoms_.FindExact<ExprId>(expression);
      if (!id) {
        const char* counter = key.empty() ? "capsule.safety.bound_first_missing"
                              : key.size() == 1
                                  ? "capsule.safety.bound_second_missing"
                                  : "capsule.safety.bound_later_missing";
        RecordStatCounter(counter);
        return {};
      }
      key.push_back(id.index);
    }
    const auto found = certificates_.find(key);
    if (found == certificates_.end()) {
      RecordStatCounter("capsule.safety.bound_key_missing");
      return {};
    }
    for (const auto& certificate : found->second) {
      if (certificate.bound_globals.size() != certificate.reads.size())
        continue;
      bool equal = true;
      for (size_t i = 0; i < certificate.reads.size(); ++i) {
        if (!bound(certificate.reads[i].name, certificate.bound_globals[i],
                   bound_atoms_)) {
          equal = false;
          break;
        }
      }
      if (equal) {
        RecordStatCounter("capsule.safety.bound_certificate_hits");
        return certificate.summary;
      }
    }
    RecordStatCounter("capsule.safety.bound_projection_missing");
    return {};
  } catch (const std::bad_alloc&) {
    if (allocation_failed)
      *allocation_failed = true;
    return {};
  }
}

bool SafetyCertificates::DecodeBound(
    std::string_view bytes,
    std::shared_ptr<const AtomTable> graph_atoms) {
  if (!graph_atoms || bytes.size() > kBoundSafetyLimit)
    return false;
  std::string_view schema, v1, index;
  if (!ConsumeGraphStringView(&bytes, &schema) ||
      schema != "safety-id-sidecar-v1" ||
      !ConsumeGraphStringView(&bytes, &v1) ||
      !ConsumeGraphStringView(&bytes, &index) || !bytes.empty())
    return false;
  SafetyCertificates decoded;
  if (!BoundedSafetyV1(v1) || !decoded.Decode(v1))
    return false;
  for (auto& entry : decoded.certificates_) {
    for (auto& certificate : entry.second) {
      std::string_view row;
      if (!ConsumeGraphStringView(&index, &row))
        return false;
      for (const auto& read : certificate.reads) {
        std::string_view text;
        uint32_t ordinal;
        const auto projection = decoded.atoms_.Read(read.projection);
        std::string atom;
        if (!ConsumeGraphStringView(&row, &text) ||
            !BoundOrdinal(text, &ordinal) || !projection ||
            !GlobalBindingAtom(read.name, *projection, &atom) ||
            graph_atoms->Get(BindingId{ordinal}) != atom)
          return false;
        certificate.bound_globals.push_back(BindingId{ordinal});
      }
      if (!row.empty())
        return false;
    }
  }
  if (!index.empty())
    return false;
  decoded.bound_atoms_ = std::move(graph_atoms);
  *this = std::move(decoded);
  return true;
}

bool FindBoundScopedSafetyWire(
    std::string_view wire,
    const std::vector<std::string_view>& expressions,
    const std::shared_ptr<const AtomTable>& graph_atoms,
    const SafetyCertificates::BoundProjection& bound,
    bool* allocation_failed) try {
  if (!graph_atoms || !bound || wire.size() > kBoundSafetyLimit ||
      expressions.empty() || expressions.size() > 69)
    return false;
  std::string_view schema, v1, index;
  if (!ConsumeGraphStringView(&wire, &schema) ||
      schema != "safety-id-sidecar-v1" || !ConsumeGraphStringView(&wire, &v1) ||
      !ConsumeGraphStringView(&wire, &index) || !wire.empty() ||
      !BoundedSafetyV1(v1) || !ConsumeGraphStringView(&v1, &schema) ||
      schema != "safety-certificates-v1")
    return false;
  bool matched = false;
  while (!v1.empty()) {
    std::string_view encoded_expressions, flags, reads, ordinals;
    if (!ReadSafetyRow(&v1, &encoded_expressions, &flags, &reads) ||
        !ConsumeGraphStringView(&index, &ordinals))
      return false;
    size_t expression_index = 0;
    bool equal = flags == "0000000000";
    while (!encoded_expressions.empty()) {
      std::string_view field;
      if (!ConsumeGraphStringView(&encoded_expressions, &field))
        return false;
      if (expression_index >= expressions.size() ||
          field != expressions[expression_index])
        equal = false;
      ++expression_index;
    }
    equal &= expression_index == expressions.size();
    while (!reads.empty()) {
      std::string_view name, projection, ordinal_text;
      uint32_t ordinal;
      std::string atom;
      if (!ConsumeGraphStringView(&reads, &name) ||
          !ConsumeGraphStringView(&reads, &projection) || name.size() > 1024 ||
          projection.size() > 32 * 1024 ||
          !ConsumeGraphStringView(&ordinals, &ordinal_text) ||
          !BoundOrdinal(ordinal_text, &ordinal) ||
          !GlobalBindingAtom(name, projection, &atom) ||
          graph_atoms->Get(BindingId{ordinal}) != atom)
        return false;
      if (equal && !bound(name, BindingId{ordinal}, graph_atoms))
        equal = false;
    }
    if (!ordinals.empty())
      return false;
    matched |= equal;
  }
  return index.empty() && matched;
} catch (const std::bad_alloc&) {
  if (allocation_failed)
    *allocation_failed = true;
  return false;
}

bool SafetyCertificates::Insert(const std::vector<uint32_t>& key,
                                const SafetySummary& summary,
                                const std::vector<std::string>& names,
                                const Projection& projection) {
  if (key.empty() || key.size() > kExpressionLimit || count_ >= 4096 ||
      names.size() > 8192)
    return false;
  size_t bytes = 0;
  SafetyCertificate certificate;
  certificate.summary = summary;
  for (const std::string& name : names) {
    if (name.size() > 1024 * 1024 - bytes)
      return false;
    bytes += name.size();
    auto value = projection(name);
    if (!value)
      return false;
    BindingId id = atoms_.Intern<BindingId>(*value);
    if (!id)
      return false;
    certificate.reads.push_back({name, id});
  }
  if (bytes > 1024 * 1024 - names_bytes_)
    return false;
  names_bytes_ += bytes;
  certificates_[key].push_back(std::move(certificate));
  ++count_;
  return true;
}

namespace {
constexpr size_t kCellLimit = 200000;
constexpr size_t kEdgeLimit = 200000;
constexpr size_t kValueLimit = 2 * 1024 * 1024;

bool DirectoryKey(const InputCell& input,
                  std::string_view* pattern,
                  std::string_view* context) {
  std::string_view key = input.canonical_key;
  return input.domain == Domain::kNamespace &&
         ConsumeGraphStringView(&key, pattern) &&
         ConsumeGraphStringView(&key, context) && key.empty() &&
         !context->empty() && context->size() <= PATH_MAX + 256 &&
         IsDirectoryMembershipPattern(*pattern);
}

bool CanonicalAbsolutePath(std::string_view path) {
  if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX ||
      path.find('\0') != path.npos)
    return false;
  if (path == "/")
    return true;
  path.remove_prefix(1);
  for (;;) {
    const size_t slash = path.find('/');
    const auto component = path.substr(0, slash);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (slash == path.npos)
      return true;
    path.remove_prefix(slash + 1);
  }
}
bool SameOwner(const std::shared_ptr<const void>& left,
               const std::shared_ptr<const void>& right) {
  return left && right && left == right && !left.owner_before(right) &&
         !right.owner_before(left);
}
}  // namespace

QueryLedger::QueryLedger(size_t byte_limit,
                         std::shared_ptr<ComponentSnapshot::Reservation> charge)
    : charge_(std::move(charge)),
      byte_limit_(std::clamp(byte_limit, size_t{4096}, kByteLimit)) {}

bool QueryLedger::BeginRevision() {
  if (revision_ == UINT64_MAX || input_revision_ == UINT64_MAX ||
      !visiting_.empty())
    return false;
  ++revision_;
  ++input_revision_;
  unchecked_ = input_counts_;
  filesystem_epoch_ = FilesystemObservationEpoch();
  filesystem_epoch_known_ = true;
  return true;
}

bool QueryLedger::Charge(size_t bytes) {
  if (bytes > byte_limit_ - owned_bytes() || (charge_ && !charge_->Grow(bytes)))
    return false;
  owned_bytes_ += bytes;
  return true;
}

uint32_t QueryLedger::Value(std::string_view bytes) {
  auto found = values_.find(bytes);
  if (found != values_.end())
    return found->second;
  if (bytes.size() > kValueLimit || values_.size() == kCellLimit ||
      !Charge(256 + bytes.size() * 2))
    return 0;
  const uint32_t id = values_.size() + 1;
  if (value_index_.size() == value_index_.capacity())
    value_index_.reserve(
        std::min(kCellLimit, std::max<size_t>(1, value_index_.size() * 2)));
  auto inserted = values_.emplace(std::string(bytes), id);
  value_index_.push_back(&inserted.first->first);
  return id;
}

DependencyId QueryLedger::SetInput(InputKind kind,
                                   Domain domain,
                                   std::string_view key,
                                   std::string_view exact_value) {
  if (!visiting_.empty())
    return {};
  return SetInputImpl(kind, domain, key, exact_value);
}

DependencyId QueryLedger::SetInputImpl(InputKind kind,
                                       Domain domain,
                                       std::string_view key,
                                       std::string_view exact_value) {
  const auto edge = InternInput(kind, domain, key, exact_value, false);
  const auto id = edge.dependency;
  if (!id.index || !UpdateInput(id.index, edge.observed_result) ||
      (kind == InputKind::kDirectory && !IndexDirectory(id.index)))
    return {};
  return id;
}

QueryEdge QueryLedger::InternInput(InputKind kind,
                                   Domain domain,
                                   std::string_view key,
                                   std::string_view value,
                                   bool historical) {
  if (domain >= Domain::kCount || kind > InputKind::kEnvironment ||
      key.size() > kValueLimit)
    return {};
  auto index_key = std::make_pair(kind, std::string(key));
  auto found = input_index_.find(index_key);
  if (found != input_index_.end() &&
      inputs_[found->second - 1].domain != domain)
    return {};
  const uint32_t exact = Value(value);
  if (!exact)
    return {};
  if (found == input_index_.end()) {
    if (inputs_.size() == kCellLimit || !Charge(512 + key.size() * 2))
      return {};
    inputs_.push_back({kind, domain, {}, historical ? exact : 0});
    ++input_counts_[static_cast<size_t>(domain)];
    ++unchecked_[static_cast<size_t>(domain)];
    found = input_index_.emplace(std::move(index_key), inputs_.size()).first;
    inputs_.back().canonical_key = found->first.second;
  }
  return {{found->second, false}, exact};
}

bool QueryLedger::UpdateInput(uint32_t index,
                              uint32_t value,
                              bool record_stats) {
  auto& cell = inputs_[index - 1];
  const auto domain = cell.domain;
  if (cell.exact_value_id != value) {
    // Mutations can occur at effect boundaries inside one request. A memo
    // verified earlier in that request must not survive such a mutation.
    if (revision_ == UINT64_MAX)
      return false;
    ++revision_;
    cell.exact_value_id = value;
    last_changed_[static_cast<size_t>(domain)] = revision_;
    ++counters_.changed_inputs;
    if (record_stats)
      RecordStatCounter("capsule.query.semantic_input_changes");
    DirtyDependants({index, false}, record_stats);
  }
  if (cell.checked_at != input_revision_)
    --unchecked_[static_cast<size_t>(domain)];
  cell.checked_at = input_revision_;
  return true;
}

DependencyId QueryLedger::Query(std::string_view key) {
  auto found = query_index_.find(key);
  if (found != query_index_.end())
    return {found->second, true};
  if (key.size() > kValueLimit || queries_.size() == kCellLimit ||
      !Charge(768 + key.size() * 2))
    return {};
  queries_.emplace_back();
  const uint32_t id = queries_.size();
  query_index_.emplace(std::string(key), id);
  return {id, true};
}

const QueryCell* QueryLedger::Cell(DependencyId id) const {
  return id.query && id.index && id.index <= queries_.size()
             ? &queries_[id.index - 1]
             : nullptr;
}

const InputCell* QueryLedger::Input(DependencyId id) const {
  return !id.query && id.index && id.index <= inputs_.size()
             ? &inputs_[id.index - 1]
             : nullptr;
}

const std::set<uint32_t>& QueryLedger::Dependants(DependencyId id) const {
  static const std::set<uint32_t> empty;
  auto found = reverse_.find(id);
  return found == reverse_.end() ? empty : found->second;
}

uint32_t QueryLedger::Domains(DependencyId id) const {
  return id.query ? queries_[id.index - 1].domains
                  : uint32_t{1}
                        << static_cast<uint8_t>(inputs_[id.index - 1].domain);
}

bool QueryLedger::TraceCurrent(const std::vector<QueryEdge>& edges) const {
  size_t examined = 0;
  std::set<uint32_t> seen;
  const auto check = [&](const auto& self, const std::vector<QueryEdge>& trace,
                         size_t depth) -> bool {
    if (depth > 64)
      return false;
    for (const auto& edge : trace) {
      if (++examined > kEdgeLimit)
        return false;
      if (!edge.dependency.query) {
        const auto* cell = Input(edge.dependency);
        if (!cell || cell->checked_at != input_revision_ ||
            cell->exact_value_id != edge.observed_result)
          return false;
        continue;
      }
      const auto* cell = Cell(edge.dependency);
      if (!cell || cell->dirty || cell->result_id != edge.observed_result)
        return false;
      // A later sibling may change a leaf below this earlier query. Walk
      // stale traces when committing the parent, without eagerly marking all
      // ancestors dirty before the intermediate result has been compared.
      if (cell->verified_at != revision_ &&
          seen.insert(edge.dependency.index).second &&
          !self(self, cell->ordered_dependency_edges, depth + 1))
        return false;
    }
    return true;
  };
  return check(check, edges, 0);
}

std::optional<uint32_t> QueryLedger::VerifyId(DependencyId id,
                                              const Recompute& recompute,
                                              const CurrentInput& current,
                                              size_t depth) {
  if (!id.index || depth > 64)
    return {};
  if (!id.query) {
    if (id.index > inputs_.size())
      return {};
    if (inputs_[id.index - 1].checked_at != input_revision_) {
      if (!current)
        return {};
      const InputKind kind = inputs_[id.index - 1].kind;
      const auto value = current(inputs_[id.index - 1]);
      const uint32_t exact = value ? Value(*value) : 0;
      const bool completed = exact && UpdateInput(id.index, exact);
      RecordFactCheck("ledger", kind, completed);
      if (!completed)
        return {};
    }
    return inputs_[id.index - 1].exact_value_id;
  }
  if (id.index > queries_.size())
    return {};
  auto scratch = GenerationDraftBudget()->ReserveExact(512);
  if (!scratch || !visiting_.insert(id.index).second)
    return {};
  struct Leave {
    std::set<uint32_t>* visiting;
    uint32_t id;
    ~Leave() { visiting->erase(id); }
  } leave{&visiting_, id.index};
  const auto& existing = queries_[id.index - 1];
  const uint32_t previous = existing.result_id;
  if (previous && !existing.dirty && existing.verified_at == revision_)
    return previous;
  if (previous) {
    // A domain shortcut requires complete current input validation, including
    // equal-valued projections. An unchecked input is never a certificate.
    bool unchanged = existing.verified_at != 0 && !existing.dirty &&
                     last_query_change_ <= existing.verified_at &&
                     last_trace_domain_change_ <= existing.verified_at;
    for (size_t i = 0; unchanged && i < unchecked_.size(); ++i)
      if ((existing.domains & (uint32_t{1} << i)) &&
          (unchecked_[i] || last_changed_[i] > existing.verified_at))
        unchanged = false;
    if (unchanged) {
      queries_[id.index - 1].verified_at = revision_;
      queries_[id.index - 1].dirty = false;
      ++counters_.domain_cutoffs;
      RecordStatCounter("capsule.query.domain_cutoffs");
      return previous;
    }
    unchanged = true;
    uint32_t domains = 0;
    // Callbacks can append cells, but visiting_ protects this trace from
    // replacement. Reacquire by index after each recursive verification.
    const size_t count = existing.ordered_dependency_edges.size();
    for (size_t i = 0; i < count; ++i) {
      const auto edge = queries_[id.index - 1].ordered_dependency_edges[i];
      ++counters_.visited_edges;
      RecordStatCounter("capsule.query.visited_edges");
      auto value = VerifyId(edge.dependency, recompute, current, depth + 1);
      if (!value)
        return {};
      domains |= Domains(edge.dependency);
      if (*value != edge.observed_result) {
        unchanged = false;
        RecordStatCounter("capsule.query.ordered_value_cutoffs");
        RecordStatCounter("capsule.query.obsolete_edges_skipped",
                          count - i - 1);
        break;  // Never read an obsolete tail, even for a non-branch value.
      }
    }
    if (unchanged) {
      // A later sibling may have projected a value read by an earlier child.
      // Never overwrite that child's invalidation with a parent green memo.
      if (!TraceCurrent(queries_[id.index - 1].ordered_dependency_edges))
        return {};
      queries_[id.index - 1].domains = domains;
      queries_[id.index - 1].verified_at = revision_;
      queries_[id.index - 1].dirty = false;
      return previous;
    }
  }
  Reads reads(this, &recompute, &current, depth + 1, scratch);
  if (!recompute)
    return {};
  const uint64_t effect_epoch = FilesystemObservationEpoch();
  auto answer = recompute(id.index, reads);
  ++counters_.recomputations;
  RecordStatCounter("capsule.query.recomputations");
  if (!answer || !reads.complete_ || reads.edges_.size() > kEdgeLimit ||
      effect_epoch != FilesystemObservationEpoch() ||
      FilesystemEffectsActive() || !TraceCurrent(reads.edges_))
    return {};
  const uint32_t result = Value(*answer);
  if (!result)
    return {};
  constexpr size_t kScratchLimit = 16 * 1024 * 1024;
  if (owned_bytes() > kScratchLimit ||
      reads.edges_.size() > (kScratchLimit - owned_bytes()) / 512 ||
      !scratch->Grow(owned_bytes() + reads.edges_.size() * 512))
    return {};
  ReverseIndex reverse_additions;
  const auto memberships =
      StageTraceMemberships(id, reads.edges_, &reverse_additions);
  if (effect_epoch != FilesystemObservationEpoch() ||
      FilesystemEffectsActive() || revision_ == UINT64_MAX)
    return {};
  PublishReverseEdges(&reverse_additions);
  const uint64_t dirty_before = counters_.dirty_queries;
  InstallTrace(id, result, std::move(reads.edges_), reads.domains_,
               memberships);
  if (previous == result)
    RecordStatCounter("capsule.query.recomputed_equal");
  if (counters_.dirty_queries != dirty_before)
    RecordStatCounter("capsule.query.dirty_queries",
                      counters_.dirty_queries - dirty_before);
  return result;
}

std::set<DependencyId> QueryLedger::StageTraceMemberships(
    DependencyId id,
    const std::vector<QueryEdge>& edges,
    ReverseIndex* additions) const {
  std::set<DependencyId> memberships;
  for (const auto& edge : edges)
    if (memberships.insert(edge.dependency).second &&
        !Dependants(edge.dependency).count(id.index))
      (*additions)[edge.dependency].insert(id.index);
  return memberships;
}

void QueryLedger::PublishReverseEdges(ReverseIndex* reverse_additions) {
  reverse_.merge(*reverse_additions);
  for (auto& [dependency, users] : *reverse_additions)
    reverse_.find(dependency)->second.merge(users);
}

void QueryLedger::InstallTrace(
    DependencyId id,
    uint32_t result,
    std::vector<QueryEdge> edges,
    uint32_t domains,
    const std::set<DependencyId>& staged_memberships) {
  RetireScopedDomains(id.index);
  auto& cell = queries_[id.index - 1];
  const uint32_t previous = cell.result_id;
  const bool changed = result != previous;
  const bool domain_changed = domains != cell.domains;
  if (previous && (changed || domain_changed)) {
    ++revision_;
    if (changed)
      last_query_change_ = revision_;
    // Equal results stop semantic propagation. Their new reads can still
    // introduce a domain omitted by an ancestor's old shortcut.
    if (domain_changed)
      last_trace_domain_change_ = revision_;
  }
  // Replace the trace even on equal recomputation. In particular a new branch
  // must become a reverse dependency before a later edit of that branch.
  for (const auto& edge : cell.ordered_dependency_edges) {
    if (staged_memberships.count(edge.dependency))
      continue;
    auto found = reverse_.find(edge.dependency);
    if (found != reverse_.end()) {
      found->second.erase(id.index);
      if (found->second.empty())
        reverse_.erase(found);
    }
  }
  cell.ordered_dependency_edges = std::move(edges);
  cell.domains = domains;
  cell.verified_at = revision_;
  cell.dirty = false;
  cell.complete_trace_generation = generation_;
  if (changed) {
    cell.changed_at = revision_;
    if (previous)
      DirtyDependants(id, false);
  } else {
    ++counters_.recomputed_equal;
  }
  cell.result_id = result;
}

std::optional<std::string_view> QueryLedger::Reads::Read(DependencyId id) {
  auto value = ledger_->VerifyId(id, *recompute_, *current_, depth_);
  if (!value || edges_.size() == kEdgeLimit || !scratch_->Grow(256) ||
      !ledger_->Charge(256)) {
    complete_ = false;
    return {};
  }
  edges_.push_back({id, *value});
  domains_ |= ledger_->Domains(id);
  return *ledger_->value_index_[*value - 1];
}

std::optional<std::string_view> QueryLedger::Reads::Observe(
    const ObservationRecord& record) {
  return Read(ledger_->ObserveImpl(record));
}

std::optional<std::string_view> QueryLedger::Reads::Project(
    const InputProjection& input) {
  const auto id =
      ledger_->SetInputImpl(input.kind, input.domain, input.key, input.value);
  if (input.path && !ledger_->IndexPath(id, *input.path)) {
    complete_ = false;
    return {};
  }
  return Read(id);
}

void QueryLedger::DirtyDependants(DependencyId dependency, bool record_stats) {
  // Dirty direct users only. Each demanded query checks its earlier
  // dependencies in order, and equal results stop semantic propagation.
  for (uint32_t query : Dependants(dependency)) {
    auto& cell = queries_[query - 1];
    if (!cell.dirty) {
      ++counters_.dirty_queries;
      if (record_stats)
        RecordStatCounter("capsule.query.dirty_queries");
    }
    cell.dirty = true;
  }
}

bool QueryLedger::IndexPath(DependencyId input, std::string_view path) {
  const auto* cell = Input(input);
  if (!cell || cell->kind == InputKind::kDirectory || path.size() > kValueLimit)
    return false;
  auto found = path_index_.find(path);
  if (found != path_index_.end() && found->second.count(input.index))
    return true;
  if (!Charge(256 + path.size() * 2))
    return false;
  path_index_[std::string(path)].insert(input.index);
  return true;
}

bool QueryLedger::IndexDirectory(uint32_t id) {
  std::string_view pattern, context, root, unused;
  if (!DirectoryKey(inputs_[id - 1], &pattern, &context) ||
      !ConsumeGraphStringView(&context, &unused) || unused.empty() ||
      !ConsumeGraphStringView(&context, &unused) || unused.empty() ||
      !ConsumeGraphStringView(&context, &root) ||
      !ConsumeGraphStringView(&context, &unused) || unused.empty() ||
      !ConsumeGraphStringView(&context, &unused) || unused.empty() ||
      !context.empty() || !CanonicalAbsolutePath(root))
    return false;

  const auto directory = pattern.substr(0, pattern.find('/'));
  char storage[PATH_MAX];
  size_t size = root.size();
  if (size + (root != "/") + directory.size() >= sizeof(storage))
    return false;
  root.copy(storage, size);
  if (root != "/")
    storage[size++] = '/';
  directory.copy(storage + size, directory.size());
  const std::string_view path(storage, size + directory.size());
  const auto found = directory_paths_.find(path);
  if (found != directory_paths_.end() && found->second.count(id))
    return true;
  if (!Charge(256 + path.size() * 2))
    return false;
  directory_paths_[std::string(path)].insert(id);
  RecordStatCounter("capsule.query.directory_indexed_inputs");
  return true;
}

void QueryLedger::DiscoverPath(std::string_view path) {
  if (!visiting_.empty())
    return;
  bool matched = false;
  const auto discover = [&](uint32_t id) {
    if (!matched) {
      matched = true;
      ++counters_.physical_changes;
      RecordStatCounter("capsule.query.physical_changes");
      // Expire already-verified same-request memos. Input value changes are
      // established by an ordinary current read, separately from discovery.
      if (revision_ == UINT64_MAX)
        discovery_overflow_ = true;
      else
        ++revision_;
    }
    if (discovery_overflow_)
      return;
    auto& cell = inputs_[id - 1];
    if (cell.checked_at == input_revision_)
      ++unchecked_[static_cast<size_t>(cell.domain)];
    cell.checked_at = 0;
  };
  const auto exact = path_index_.find(path);
  if (exact != path_index_.end())
    for (uint32_t id : exact->second)
      discover(id);
  if (directory_paths_.empty() || !CanonicalAbsolutePath(path))
    return;

  bool directory_match = false;
  std::optional<std::string> current_context;
  const auto discover_directory = [&](const auto& ids, std::string_view child) {
    if (!current_context)
      current_context = ObservationResolutionContext({});
    if (current_context->empty())
      return;
    for (uint32_t id : ids) {
      std::string_view pattern, context;
      if (!Dependants({id, false}).empty() &&
          DirectoryKey(inputs_[id - 1], &pattern, &context) &&
          context == *current_context &&
          (child.empty() || DirectoryMembershipChildMatches(pattern, child))) {
        directory_match = true;
        discover(id);
      }
    }
  };
  const auto directory = directory_paths_.find(path);
  if (directory != directory_paths_.end())
    discover_directory(directory->second, {});
  const size_t slash = path.rfind('/');
  if (slash != 0) {
    const auto parent = directory_paths_.find(path.substr(0, slash));
    if (parent != directory_paths_.end())
      discover_directory(parent->second, path.substr(slash + 1));
  }
  std::string prefix(path);
  if (path != "/")
    prefix += '/';
  for (auto descendant = directory_paths_.lower_bound(prefix);
       descendant != directory_paths_.end() &&
       HasPrefix(descendant->first, prefix);
       ++descendant)
    discover_directory(descendant->second, {});
  if (directory_match)
    RecordStatCounter("capsule.query.directory_physical_changes");
}

bool QueryLedger::ReconcileObservations(
    const ObservationReadMonitor::Changes& changes) {
  if (changes.empty())
    return true;
  if (!visiting_.empty())
    return false;
  for (const auto& path : changes.paths)
    DiscoverPath(path);
  // An unindexed alias, ancestor or coverage gap can affect an earlier read.
  // Strict mode has no namespace certificate, so expire every checked input
  // before retrying instead of assuming an unmatched event is irrelevant.
  return !discovery_overflow_ && BeginRevision();
}

bool QueryLedger::BindGeneration(std::shared_ptr<const void> owner,
                                 uint64_t generation) {
  if (!owner || !generation || !visiting_.empty())
    return false;
  auto prior = owner_.lock();
  if (generation_ == generation && SameOwner(prior, owner))
    return true;
  if (generation_ && generation <= generation_)
    return false;
  if (!BeginRevision())
    return false;
  while (!scoped_domain_users_.empty())
    RetireScopedDomains(scoped_domain_users_.begin()->first);
  owner_ = owner;
  generation_ = generation;
  return true;
}

bool QueryLedger::AttachComponent(uint64_t component, DependencyId query) {
  if (!component || !Cell(query) || !visiting_.empty())
    return false;
  auto found = components_.find(component);
  if (found != components_.end())
    return found->second.query == query;
  if (!Charge(512))
    return false;
  components_.emplace(component,
                      ComponentCell{query, Cell(query)->result_id, {}});
  return true;
}

void QueryLedger::TrackScopedDomain(uint64_t component,
                                    ScopedDomainKind kind) try {
  const auto entry = components_.find(component);
  if (!generation_ || owner_.expired() || !visiting_.empty() ||
      FilesystemEffectsActive() || entry == components_.end() ||
      entry->second.scoped_domain.generation)
    return;
  // The plan is optional. Bound both planning work and persistent membership.
  // The normal verifier remains available if this scope does not fit.
  constexpr size_t kPlanLimit = 256;
  constexpr size_t kDraftBytes = 512 * kPlanLimit;
  auto scratch = GenerationDraftBudget()->ReserveExact(kDraftBytes);
  if (!scratch)
    return;
  std::set<uint32_t> queries;
  std::map<uint32_t, uint32_t> inputs;
  ScopedDomainPlan plan;
  bool has_namespace_projection = false;
  bool has_catalogue = false;
  bool has_scope = false;
  const auto collect = [&](const auto& self, DependencyId id,
                           size_t depth) -> bool {
    const auto* cell = Cell(id);
    // SeedQuery and committed recomputation supply complete traces. A decoded
    // historical cell cannot supply this proof on its own.
    if (!cell || cell->complete_trace_generation != generation_ || depth > 64)
      return false;
    if (!queries.insert(id.index).second)
      return true;
    for (const auto& edge : cell->ordered_dependency_edges) {
      if (++plan.ordered_edges > kPlanLimit)
        return false;
      if (edge.dependency.query) {
        const auto* child = Cell(edge.dependency);
        if (!child || child->result_id != edge.observed_result ||
            !self(self, edge.dependency, depth + 1))
          return false;
        continue;
      }
      const auto* input = Input(edge.dependency);
      if (!input)
        return false;
      switch (input->kind) {
        case InputKind::kDirectory:
          if (kind != ScopedDomainKind::kDirectory)
            return false;
          has_namespace_projection = true;
          [[fallthrough]];
        case InputKind::kExists:
        case InputKind::kFileKind:
          if (input->domain != Domain::kNamespace)
            return false;
          break;
        case InputKind::kReadlink:
          has_namespace_projection = true;
          [[fallthrough]];
        case InputKind::kProvider:
          if (kind != ScopedDomainKind::kMappedProvider ||
              input->domain != Domain::kNamespace)
            return false;
          break;
        case InputKind::kRule:
          if (input->domain != Domain::kCatalogue)
            return false;
          has_catalogue = true;
          break;
        case InputKind::kBinding:
          if (input->domain != Domain::kScope)
            return false;
          has_scope = true;
          break;
        default:
          return false;
      }
      auto [expected, inserted] =
          inputs.emplace(edge.dependency.index, edge.observed_result);
      if (inserted)
        plan.inputs.push_back(edge);
      else if (expected->second != edge.observed_result)
        return false;
    }
    return true;
  };
  if (!collect(collect, entry->second.query, 0) || !has_namespace_projection ||
      queries.size() < 2 ||
      (kind == ScopedDomainKind::kMappedProvider &&
       (!has_catalogue || !has_scope)))
    return;
  plan.bytes = 256 * (queries.size() + plan.inputs.size());
  if (plan.bytes > byte_limit_ - owned_bytes())
    return;
  if (charge_) {
    plan.charge = charge_->ReserveSibling(plan.bytes);
    if (!plan.charge)
      return;
  }
  plan.queries.assign(queries.begin(), queries.end());
  decltype(scoped_domain_users_) staged;
  for (uint32_t query : plan.queries)
    staged[query].insert(component);
  // Staging owns all allocations. These node transfers do not allocate.
  scoped_domain_users_.merge(staged);
  for (auto& [query, users] : staged)
    scoped_domain_users_.find(query)->second.merge(users);
  plan.generation = generation_;
  plan.kind = kind;
  scoped_domain_bytes_ += plan.bytes;
  entry->second.scoped_domain = std::move(plan);
  RecordStatCounter("capsule.query.scoped_domain_plans_installed");
} catch (const std::bad_alloc&) {
  // Local staging and its reservation unwind before authority is published.
}

void QueryLedger::RetireScopedDomains(uint32_t query) {
  auto affected = scoped_domain_users_.extract(query);
  size_t retired_count = 0;
  while (!affected.empty()) {
    auto& members = affected.mapped();
    const auto first = members.begin();
    const uint64_t component = *first;
    members.erase(first);
    if (members.empty())
      affected = {};
    auto& slot = components_.find(component)->second.scoped_domain;
    auto retired = std::exchange(slot, ScopedDomainPlan{});
    for (uint32_t prior : retired.queries) {
      if (prior == query)
        continue;
      const auto users = scoped_domain_users_.find(prior);
      users->second.erase(component);
      if (users->second.empty())
        scoped_domain_users_.erase(users);
    }
    scoped_domain_bytes_ -= retired.bytes;
    ++retired_count;
  }
  if (retired_count) {
    try {
      RecordStatCounter("capsule.query.scoped_domain_plans_retired",
                        retired_count);
    } catch (const std::bad_alloc&) {
      // Optional diagnostics must not interrupt a trace commit.
    }
  }
}

bool QueryLedger::SeedComponent(uint64_t component,
                                const std::shared_ptr<const void>& owner,
                                uint64_t generation,
                                std::string_view key,
                                std::string_view retained_value,
                                const std::vector<InputProjection>& reads,
                                bool complete_trace) {
  if (!component || components_.count(component) || reads.size() > kEdgeLimit)
    return false;
  std::vector<OrderedRead> ordered;
  ordered.reserve(reads.size());
  for (const auto& read : reads)
    ordered.emplace_back(std::cref(read));
  const auto id = SeedQuery(owner, generation, key, retained_value, ordered,
                            complete_trace);
  return id.index && AttachComponent(component, id);
}

std::optional<QueryEdge> QueryLedger::SeedInput(const InputProjection& read) {
  const auto edge =
      InternInput(read.kind, read.domain, read.key, read.value, true);
  const auto id = edge.dependency;
  if (!id.index || (read.path && !IndexPath(id, *read.path)) ||
      (read.kind == InputKind::kDirectory && !IndexDirectory(id.index)))
    return {};
  // A different retained component may have observed an older answer for
  // this same input. Store its expectation on the edge, not in the cell.
  return edge;
}

DependencyId QueryLedger::SeedQuery(const std::shared_ptr<const void>& owner,
                                    uint64_t generation,
                                    std::string_view key,
                                    std::string_view retained_value,
                                    const std::vector<OrderedRead>& reads,
                                    bool complete_trace) {
  if (!complete_trace || key.empty() || reads.size() > kEdgeLimit ||
      !visiting_.empty() || !SameOwner(owner_.lock(), owner) ||
      generation != generation_)
    return {};
  const auto id = Query(key);
  if (!id.index || Cell(id)->result_id)
    return {};
  const uint32_t result = Value(retained_value);
  if (!result || !Charge(reads.size() * 256))
    return {};
  std::vector<QueryEdge> edges;
  edges.reserve(reads.size());
  uint32_t domains = 0;
  for (const auto& read : reads) {
    if (const auto* child = std::get_if<ChildRead>(&read)) {
      const auto* cell = Cell(child->query);
      if (!cell || !cell->result_id ||
          *value_index_[cell->result_id - 1] != child->exact_result)
        return {};
      edges.push_back({child->query, cell->result_id});
    } else {
      const auto edge = SeedInput(
          std::get<std::reference_wrapper<const InputProjection>>(read));
      if (!edge)
        return {};
      edges.push_back(*edge);
    }
    domains |= Domains(edges.back().dependency);
  }
  for (const auto& edge : edges)
    reverse_[edge.dependency].insert(id.index);
  auto& cell = queries_[id.index - 1];
  cell.result_id = result;
  cell.changed_at = revision_;
  cell.domains = domains;
  cell.ordered_dependency_edges = std::move(edges);
  cell.complete_trace_generation = generation_;
  return id;
}

bool QueryLedger::ReplaceComponent(uint64_t component,
                                   const std::shared_ptr<const void>& owner,
                                   uint64_t generation,
                                   std::string_view value,
                                   const std::vector<InputProjection>& reads,
                                   uint64_t capture_epoch) {
  const auto found = components_.find(component);
  if (found == components_.end() || reads.size() > kEdgeLimit)
    return false;
  QueryCapture capture{found->second.query, value, {}};
  capture.reads.reserve(reads.size());
  for (const auto& read : reads)
    capture.reads.emplace_back(std::cref(read));
  return ReplaceQueries(owner, generation, {std::move(capture)}, capture_epoch);
}

bool QueryLedger::ReplaceQueries(const std::shared_ptr<const void>& owner,
                                 uint64_t generation,
                                 const std::vector<QueryCapture>& captures,
                                 uint64_t capture_epoch) {
  if (!SameOwner(owner_.lock(), owner) || generation != generation_ ||
      captures.empty() || captures.size() > ObservationBlock::kRecordLimit ||
      !visiting_.empty() || FilesystemEffectsActive() ||
      capture_epoch != FilesystemObservationEpoch())
    return false;
  struct StagedTrace {
    DependencyId query;
    uint32_t result;
    std::vector<QueryEdge> edges;
    std::set<DependencyId> memberships;
    uint32_t domains = 0;
  };
  std::vector<StagedTrace> staged;
  staged.reserve(captures.size());
  std::map<uint32_t, size_t> by_query;
  std::map<uint32_t, uint32_t> fresh_inputs;
  ReverseIndex reverse_additions;
  size_t edge_count = 0;
  for (const auto& capture : captures) {
    if (!Cell(capture.query) || capture.value.size() > kValueLimit ||
        capture.reads.size() > ObservationBlock::kRecordLimit - edge_count ||
        by_query.count(capture.query.index))
      return false;
    const auto result = Value(capture.value);
    if (!result || !Charge(capture.reads.size() * 256))
      return false;
    StagedTrace trace{capture.query, result, {}, {}};
    trace.edges.reserve(capture.reads.size());
    for (const auto& read : capture.reads) {
      if (const auto* child = std::get_if<ChildRead>(&read)) {
        const auto found = by_query.find(child->query.index);
        if (!child->query.query || found == by_query.end())
          return false;
        const auto& dependency = staged[found->second];
        if (*value_index_[dependency.result - 1] != child->exact_result)
          return false;
        trace.edges.push_back({child->query, dependency.result});
        trace.domains |= dependency.domains;
      } else {
        const auto edge = SeedInput(
            std::get<std::reference_wrapper<const InputProjection>>(read));
        if (!edge)
          return false;
        auto [prior, inserted] =
            fresh_inputs.emplace(edge->dependency.index, edge->observed_result);
        if (!inserted && prior->second != edge->observed_result)
          return false;
        trace.edges.push_back(*edge);
        trace.domains |= Domains(edge->dependency);
      }
    }
    trace.memberships =
        StageTraceMemberships(capture.query, trace.edges, &reverse_additions);
    edge_count += capture.reads.size();
    by_query.emplace(capture.query.index, staged.size());
    staged.push_back(std::move(trace));
  }
  if (FilesystemEffectsActive() ||
      capture_epoch != FilesystemObservationEpoch() ||
      input_revision_ == UINT64_MAX ||
      fresh_inputs.size() + staged.size() + 1 > UINT64_MAX - revision_)
    return false;
  // Transfer preallocated index entries before the result/trace commit.
  // Rejected staging can leave charged, unchecked interned values and paths,
  // but cannot install a child trace or an existing input's new value.
  PublishReverseEdges(&reverse_additions);
  const auto before = counters_;
  for (const auto& [input, value] : fresh_inputs)
    UpdateInput(input, value, false);
  for (auto& trace : staged) {
    ++counters_.recomputations;
    InstallTrace(trace.query, trace.result, std::move(trace.edges),
                 trace.domains, trace.memberships);
  }
  // These are historical capture values. Every future verifier must check
  // its external inputs, even if an effect begins after the commit fence.
  const bool expired = BeginRevision();
  const auto record = [](const char* name, uint64_t count) {
    if (count)
      RecordStatCounter(name, count);
  };
  record("capsule.query.recomputations",
         counters_.recomputations - before.recomputations);
  record("capsule.query.recomputed_equal",
         counters_.recomputed_equal - before.recomputed_equal);
  record("capsule.query.semantic_input_changes",
         counters_.changed_inputs - before.changed_inputs);
  record("capsule.query.dirty_queries",
         counters_.dirty_queries - before.dirty_queries);
  return expired;
}

std::optional<QueryLedger::ComponentResult> QueryLedger::VerifyComponent(
    uint64_t component,
    const std::shared_ptr<const void>& owner,
    uint64_t generation,
    const Recompute& recompute,
    const CurrentInput& current,
    ObservationReadMonitor* monitor,
    const std::function<bool()>& complete_provider) {
  auto found = components_.find(component);
  if (!SameOwner(owner_.lock(), owner) || generation != generation_ ||
      found == components_.end())
    return {};
  const uint64_t epoch = FilesystemObservationEpoch();
  const auto id = found->second.query;
  std::optional<std::string_view> value;
  bool shallow = false;
  const auto& plan = found->second.scoped_domain;
  if (!monitor && current && visiting_.empty() && !discovery_overflow_ &&
      plan.generation == generation && filesystem_epoch_known_ &&
      filesystem_epoch_ == epoch && !FilesystemEffectsActive() &&
      Cell(id)->verified_at != revision_ &&
      (plan.kind != ScopedDomainKind::kMappedProvider || complete_provider)) {
    RecordStatCounter("capsule.query.scoped_domain_attempts");
    bool unchanged = true;
    for (const auto& read : plan.inputs) {
      const auto exact = VerifyId(read.dependency, recompute, current, 0);
      // Check freshness before comparison. Incomplete authority declines the
      // shortcut and lets the caller choose ordinary resolution.
      if (!exact || epoch != FilesystemObservationEpoch() ||
          FilesystemEffectsActive()) {
        RecordStatCounter("capsule.query.scoped_domain_refused");
        return {};
      }
      RecordStatCounter("capsule.query.scoped_domain_inputs_compared");
      if (*exact != read.observed_result) {
        unchanged = false;
        RecordStatCounter("capsule.query.scoped_domain_changed");
        break;  // Preserve the original verifier's obsolete-tail cutoff.
      }
    }
    if (unchanged) {
      if (plan.kind == ScopedDomainKind::kMappedProvider &&
          !complete_provider()) {
        RecordStatCounter("capsule.query.scoped_domain_refused");
        return {};
      }
      value = *value_index_[Cell(id)->result_id - 1];
      shallow = true;
    }
  }
  bool ordinary = false;
  if (monitor) {
    const auto changes = monitor->Reconcile();
    if (!ReconcileObservations(changes) || !BeginRevision())
      return {};
    if (changes.incomplete) {
      monitor->UseOrdinaryOnly();
      ordinary = true;
      RecordStatCounter("capsule.journal.fallback_ordinary");
    }
  }
  unsigned monitored_attempts = 0;
  for (int attempt = 0; !value && attempt < 3; ++attempt) {
    value = Verify(id, recompute, current);
    if (!monitor || ordinary)
      break;
    ++monitored_attempts;
    const auto changes = monitor->Reconcile();
    if (changes.empty())
      break;
    if (!ReconcileObservations(changes) || !value)
      return {};
    if (changes.incomplete) {
      monitor->UseOrdinaryOnly();
      ordinary = true;
      RecordStatCounter("capsule.journal.fallback_ordinary");
      value.reset();
      continue;
    }
    if (monitored_attempts >= 2)
      return {};
    // Reads may intersect an earlier path in the trace while the monitor
    // was bracketing a later, disjoint path. Retry the entire pure proof.
    RecordStatCounter("capsule.journal.component_retries");
    value.reset();
  }
  if (!value || epoch != FilesystemObservationEpoch() ||
      FilesystemEffectsActive())
    return {};
  auto& cell = queries_[id.index - 1];
  if (shallow) {
    cell.verified_at = revision_;
    cell.dirty = false;
    RecordStatCounter("capsule.query.scoped_domain_shallow_hits");
    if (plan.kind == ScopedDomainKind::kMappedProvider)
      RecordStatCounter("capsule.query.scoped_provider_domain_shallow_hits");
    RecordStatCounter("capsule.query.scoped_domain_queries_skipped",
                      plan.queries.size() - 1);
    RecordStatCounter("capsule.query.scoped_domain_edges_skipped",
                      plan.ordered_edges);
  }
  const bool changed = found->second.accepted_result != cell.result_id;
  found->second.accepted_result = cell.result_id;
  if (!changed) {
    ++counters_.pruned_components;
    RecordStatCounter("capsule.query.pruned_components");
  }
  return ComponentResult{owner,           generation,          component,
                         cell.changed_at, std::string(*value), changed};
}

DependencyId QueryLedger::Observe(const ObservationRecord& record) {
  if (!visiting_.empty())
    return {};
  return ObserveImpl(record);
}

std::optional<InputProjection> QueryLedger::ProjectObservation(
    const ObservationRecord& record) {
  InputKind kind;
  Domain domain = Domain::kNamespace;
  size_t key_fields = 1;
  switch (record.kind) {
    case ObservationKind::Exists:
      kind = InputKind::kExists;
      key_fields = 2;
      break;
    case ObservationKind::FileKind:
      kind = InputKind::kFileKind;
      key_fields = 2;
      break;
    case ObservationKind::Provider:
      kind = InputKind::kProvider;
      key_fields = 2;
      break;
    case ObservationKind::Readlink:
      kind = InputKind::kReadlink;
      key_fields = 2;
      break;
    case ObservationKind::DirectoryMembership:
      if (!ValidDirectoryMembership(record))
        return {};
      kind = InputKind::kDirectory;
      key_fields = 2;
      break;
    case ObservationKind::Content:
      kind = InputKind::kContent;
      domain = Domain::kContent;
      key_fields = 2;
      break;
    case ObservationKind::OutputReceipt:
      kind = InputKind::kOutputReceipt;
      domain = Domain::kFreshness;
      key_fields = 2;
      break;
    case ObservationKind::Metadata:
    case ObservationKind::File:
      kind = InputKind::kFreshness;
      domain = Domain::kFreshness;
      break;
    case ObservationKind::SelectionMembership:
      kind = InputKind::kRule;
      domain = Domain::kCatalogue;
      if (record.fields.size() == 3 && (record.fields[0] == "declared" ||
                                        record.fields[0] == "prerequisite")) {
        key_fields = 2;
      } else if (record.fields.size() != 2) {
        return {};
      }
      if (record.fields.back() != "0" && record.fields.back() != "1")
        return {};
      break;
    default:
      return {};
  }
  // Recording admitted only ordinary reusable error classes. Re-read validation
  // happens in the fresh request, rather than accepting a cached true answer.
  if (record.fields.size() <= key_fields ||
      record.fields[key_fields - 1].empty() ||
      record.fields[0].find('\0') != std::string::npos)
    return {};
  if (kind == InputKind::kProvider) {
    if (record.fields.size() != 4 || record.fields[1].empty())
      return {};
  } else if (kind == InputKind::kExists || kind == InputKind::kFileKind) {
    if (record.fields.size() != 4 || record.fields[1].empty() ||
        (record.fields[3] != "0" &&
         record.fields[3] != std::to_string(ENOENT) &&
         record.fields[3] != std::to_string(ENOTDIR)) ||
        (kind == InputKind::kExists && record.fields[2] != "0" &&
         record.fields[2] != "1"))
      return {};
    const bool present = record.fields[3] == "0";
    if (kind == InputKind::kExists) {
      if ((record.fields[2] == "1") != present)
        return {};
    } else {
      uint32_t file_kind;
      const auto& text = record.fields[2];
      auto result =
          std::from_chars(text.data(), text.data() + text.size(), file_kind);
      if (result.ec != std::errc() || result.ptr != text.data() + text.size() ||
          (file_kind != 0 && file_kind != S_IFREG && file_kind != S_IFDIR &&
           file_kind != S_IFCHR && file_kind != S_IFBLK &&
           file_kind != S_IFIFO && file_kind != S_IFSOCK) ||
          (file_kind != 0) != present)
        return {};
    }
  } else if (kind == InputKind::kContent) {
    if (record.fields.size() != 4 ||
        (record.fields[2] != "regular" && record.fields[2] != "missing") ||
        (record.fields[2] == "missing" && !record.fields[3].empty()) ||
        record.fields[3].size() > kObservedContentLimit)
      return {};
  } else if (kind == InputKind::kOutputReceipt) {
    if (record.fields.size() != 3 ||
        record.fields[2].size() > kObservedContentLimit ||
        !HasPrefix(record.fields[2], "OMKTR_RECIPE1\n"))
      return {};
  } else if (kind == InputKind::kFreshness) {
    if (record.fields.size() != 2 || record.fields[1] == "unreadable" ||
        record.fields[1] == "unstable")
      return {};
  } else if (kind == InputKind::kReadlink) {
    if (record.fields.size() != 5 ||
        (record.fields[3] != "0" &&
         record.fields[3] != std::to_string(EINVAL) &&
         record.fields[3] != std::to_string(ENOENT) &&
         record.fields[3] != std::to_string(ENOTDIR)))
      return {};
  }
  std::string key;
  if (kind == InputKind::kRule)
    AppendGraphString("selection-membership", &key);
  size_t bytes = 32;
  for (const auto& field : record.fields) {
    if (field.size() > kValueLimit - bytes ||
        kValueLimit - bytes - field.size() < 8)
      return {};
    bytes += field.size() + 8;
  }
  for (size_t i = 0; i < key_fields; ++i)
    AppendGraphString(record.fields[i], &key);
  ObservationRecord normalized = record;
  if (normalized.kind == ObservationKind::File)
    normalized.kind = ObservationKind::Metadata;
  const bool index_path =
      kind != InputKind::kRule && kind != InputKind::kDirectory;
  return InputProjection{
      kind, domain, std::move(key), normalized.Encode(),
      index_path ? std::optional<std::string>(record.fields[0]) : std::nullopt};
}

DependencyId QueryLedger::ObserveImpl(const ObservationRecord& record) {
  auto projection = ProjectObservation(record);
  if (!projection)
    return {};
  const auto id = SetInputImpl(projection->kind, projection->domain,
                               projection->key, projection->value);
  return !projection->path || IndexPath(id, *projection->path) ? id
                                                               : DependencyId{};
}

std::optional<std::string> QueryLedger::RefreshRuntimeObservation(
    const InputCell& input,
    const Evaluator* evaluator,
    const CurrentMembership& membership,
    ObservationReadMonitor* monitor) {
  if (input.kind == InputKind::kDirectory) {
    // Directory batches currently have no complete journal authority. Keep
    // the untrusted key borrowed until the checked reader reserves scratch.
    std::string_view pattern, context;
    const auto route =
        monitor ? FactCensusRoute::kJournalFallback : FactCensusRoute::kScan;
    ScopedFactCensusRoute census(route);
    if (monitor || !DirectoryKey(input, &pattern, &context)) {
      RecordFactObservationInContext(ObservationKind::DirectoryMembership, {},
                                     {}, false);
      return {};
    }
    std::optional<std::string> value;
    const bool current = VisitCurrentDirectoryMembership(
        pattern, context, [&](const ObservationRecord& fresh) {
          value = fresh.Encode();
          return true;
        });
    RecordStatCounter(current ? "capsule.query.directory_reads"
                              : "capsule.query.directory_refusals");
    return current ? std::move(value) : std::nullopt;
  }
  // The old encoded record supplies only the lexical query and context. Its
  // expected answer is replaced by an ordinary read before equality comparison.
  // canonical_key is length-prefixed lexical fields, not a validation result.
  ObservationRecord query;
  std::string_view key(input.canonical_key);
  std::string path, context;
  if (!ConsumeGraphString(&key, &path) || path.empty() ||
      path.find('\0') != std::string::npos)
    return {};
  switch (input.kind) {
    case InputKind::kExists:
    case InputKind::kFileKind:
      if (!ConsumeGraphString(&key, &context) || !key.empty())
        return {};
      query = {input.kind == InputKind::kExists ? ObservationKind::Exists
                                                : ObservationKind::FileKind,
               {path, context, "", ""}};
      break;
    case InputKind::kReadlink:
      if (!ConsumeGraphString(&key, &context) || !key.empty())
        return {};
      query = {ObservationKind::Readlink, {path, context, "", "", ""}};
      break;
    case InputKind::kProvider:
      if (!evaluator || !ConsumeGraphString(&key, &context) || !key.empty())
        return {};
      query = {ObservationKind::Provider, {path, context, "", ""}};
      break;
    case InputKind::kContent:
      if (!ConsumeGraphString(&key, &context) || !key.empty())
        return {};
      query = {ObservationKind::Content, {path, context, "", ""}};
      break;
    case InputKind::kOutputReceipt:
      if (!ConsumeGraphString(&key, &context) || !key.empty())
        return {};
      query = {ObservationKind::OutputReceipt, {path, context, ""}};
      break;
    case InputKind::kFreshness:
      if (!key.empty())
        return {};
      query = {ObservationKind::Metadata, {path, ""}};
      break;
    case InputKind::kRule: {
      if (!membership || path != "selection-membership" ||
          !ConsumeGraphString(&key, &context))
        return {};
      query = {ObservationKind::SelectionMembership, {context}};
      if (!key.empty()) {
        std::string target;
        if ((context != "declared" && context != "prerequisite") ||
            !ConsumeGraphString(&key, &target) || !key.empty())
          return {};
        query.fields.push_back(std::move(target));
      }
      query.fields.emplace_back();
      ScopedFactCensusRoute census(FactCensusRoute::kScan);
      const auto current = membership(query);
      RecordFactObservation(query, current.has_value());
      if (!current)
        return {};
      query.fields.back() = *current ? "1" : "0";
      return query.Encode();
    }
    default:
      return {};
  }
  ObservationRecord current;
  if (monitor && evaluator)
    monitor->CheckEvaluator(evaluator);
  const auto refresh =
      [&](ObservationRecord* result,
          std::shared_ptr<const ObservationBlock>* ordered_reads) {
        return query.kind == ObservationKind::Provider
                   ? evaluator->CurrentProviderObservation(
                         path, context, result, false, ordered_reads)
                   : query.Refresh(result);
      };
  bool accepted;
  if (monitor && query.kind != ObservationKind::Content &&
      query.kind != ObservationKind::OutputReceipt) {
    accepted = monitor->Read(query, &current, refresh);
  } else {
    ScopedFactCensusRoute census(monitor ? FactCensusRoute::kJournalFallback
                                         : FactCensusRoute::kScan);
    std::shared_ptr<const ObservationBlock> ordered_reads;
    accepted = refresh(&current, &ordered_reads);
    RecordFactObservation(query, accepted);
  }
  return accepted ? std::optional<std::string>(current.Encode()) : std::nullopt;
}

std::optional<std::string_view> QueryLedger::Verify(
    DependencyId id,
    const Recompute& recompute,
    const CurrentInput& current) {
  if (FilesystemEffectsActive() || discovery_overflow_)
    return {};
  const uint64_t epoch = FilesystemObservationEpoch();
  if (!filesystem_epoch_known_) {
    filesystem_epoch_ = epoch;
    filesystem_epoch_known_ = true;
  } else if (filesystem_epoch_ != epoch) {
    if (!BeginRevision())
      return {};
  }
  auto value = VerifyId(id, recompute, current, 0);
  if (FilesystemEffectsActive() || epoch != FilesystemObservationEpoch())
    return {};
  return value ? std::optional<std::string_view>(*value_index_[*value - 1])
               : std::nullopt;
}
}  // namespace capsule_arena
