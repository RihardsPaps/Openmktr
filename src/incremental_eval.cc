// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "incremental_eval.h"
#include "observation.h"

#include <limits.h>
#include <unistd.h>
#include <algorithm>

#include "eval.h"
#include "expr.h"
#include "fileutil.h"
#include "find.h"
#include "flags.h"
#include "func.h"
#include "graph_optimization.h"
#include "log.h"
#include "native_observation.h"
#include "stmt.h"
#include "strutil.h"
#include "var.h"

namespace {

constexpr size_t kMaximumIncrementalEvaluationCacheBytes = 8 * 1024 * 1024;
constexpr size_t kMaximumEvaluationMemoryBytes = 60 * 1024 * 1024;
constexpr size_t kMaximumFingerprintMemos = 65536;
constexpr size_t kFingerprintMemoBytes = 64;
thread_local IncrementalEvaluator* active_evaluation = nullptr;

// Borrow only while inspecting a binding or an immutable dictionary atom.
// The canonical v8 encoding stays unchanged; hashes only select candidates.
struct FingerprintView {
  char origin;
  std::string_view flavor;
  std::string_view text;
  std::string_view expression;
  std::string_view target_append;
  bool recursive = false;
  bool has_target_append = false;
  char defined;
  char readonly;
  char operation;

  size_t EncodedSize() const {
    return 1 + 8 + flavor.size() + 8 + text.size() +
           (recursive ? 8 + expression.size() : 0) + 3 +
           (has_target_append ? 8 + target_append.size() : 0);
  }

  size_t Hash() const {
    // libc++'s bulk string hash avoids a new byte-at-a-time hot loop. Each
    // field, including presence bits and empty fields, contributes separately.
    size_t result = static_cast<unsigned char>(origin);
    auto add = [&](size_t value) {
      result ^= value + size_t(0x9e3779b9) + (result << 6) + (result >> 2);
    };
    for (std::string_view field : {flavor, text, expression, target_append})
      add(std::hash<std::string_view>{}(field));
    add(recursive);
    add(has_target_append);
    add(static_cast<unsigned char>(defined));
    add(static_cast<unsigned char>(readonly));
    add(static_cast<unsigned char>(operation));
    return result;
  }

  bool operator==(const FingerprintView& other) const {
    return origin == other.origin && flavor == other.flavor &&
           text == other.text && expression == other.expression &&
           target_append == other.target_append &&
           recursive == other.recursive &&
           has_target_append == other.has_target_append &&
           defined == other.defined && readonly == other.readonly &&
           operation == other.operation;
  }

  static bool Decode(std::string_view bytes, FingerprintView* result) {
    if (bytes.empty() || bytes.front() < '0' || bytes.front() > '7')
      return false;
    result->origin = bytes.front();
    bytes.remove_prefix(1);
    if (!ConsumeGraphStringView(&bytes, &result->flavor) ||
        !ConsumeGraphStringView(&bytes, &result->text))
      return false;
    result->recursive = result->flavor == "recursive";
    if (result->recursive &&
        !ConsumeGraphStringView(&bytes, &result->expression))
      return false;
    if (bytes.size() < 3)
      return false;
    result->defined = bytes[0];
    result->readonly = bytes[1];
    result->operation = bytes[2];
    bytes.remove_prefix(3);
    result->has_target_append = !bytes.empty();
    if (result->has_target_append &&
        !ConsumeGraphStringView(&bytes, &result->target_append))
      return false;
    return bytes.empty();
  }

  std::string Encode() const {
    // Keep the existing append sequence and actual-capacity admission check.
    std::string result(1, origin);
    AppendGraphString(flavor, &result);
    AppendGraphString(text, &result);
    if (recursive)
      AppendGraphString(expression, &result);
    result += defined;
    result += readonly;
    result += operation;
    if (has_target_append)
      AppendGraphString(target_append, &result);
    return result;
  }
};

bool ConsumeCount(std::string_view* bytes, size_t maximum, size_t* result) {
  std::string_view text;
  if (!ConsumeGraphStringView(bytes, &text) || text.empty())
    return false;
  size_t value = 0;
  for (char c : text) {
    if (c < '0' || c > '9' || static_cast<size_t>(c - '0') > maximum ||
        value > (maximum - (c - '0')) / 10)
      return false;
    value = value * 10 + c - '0';
  }
  *result = value;
  return true;
}
}  // namespace

size_t IncrementalEvaluator::EntryBytes(const Entry& entry) const {
  size_t bytes = 256 + 2 * entry.key.size() + entry.result.size();
  for (const auto& read : entry.reads)
    bytes += 128 + 2 * read.first.size();
  for (const auto& condition : entry.preconditions)
    bytes += 96 + condition.first.size();
  for (const auto& event : entry.uses)
    bytes += 32 + event.size();
  for (const auto& operand : entry.operands) {
    bytes += 96 + operand.identity.size() + operand.value.size();
    for (const auto& event : operand.uses)
      bytes += 32 + event.size();
  }
  for (const auto& write : entry.writes)
    bytes += 160 + write.operation.size() + write.scope.size() +
             write.name.size() + write.value.size();
  return bytes;
}

void IncrementalEvaluator::EraseEntry(const std::string& key) {
  auto found = entries_.find(key);
  if (found != entries_.end()) {
    entries_bytes_ -= EntryBytes(found->second);
    entries_.erase(found);
  }
}

void IncrementalEvaluator::StoreEntry(Entry entry) {
  const size_t bytes = EntryBytes(entry);
  EraseEntry(entry.key);
  if (bytes > 4 * 1024 * 1024)
    return;
  const size_t overhead =
      fingerprint_bytes_ + kFingerprintMemoBytes * fingerprint_memo_.size();
  while (!entries_.empty() &&
         (entries_bytes_ + bytes + overhead > kMaximumEvaluationMemoryBytes ||
          entries_.size() >= 100000))
    EraseEntry(entries_.begin()->first);
  if (bytes + overhead > kMaximumEvaluationMemoryBytes)
    return;
  const std::string key = entry.key;
  entry.visited = true;
  entries_.emplace(key, std::move(entry));
  entries_bytes_ += bytes;
}

void RecordEvaluationIntern(std::string_view name) {
  if (active_evaluation)
    active_evaluation->Interned(name);
}

uint64_t IncrementalEvaluator::BeginLocal(std::string_view name,
                                          const Var* binding) {
  if (!enabled_ || admission_disabled_)
    return 0;
  const uint64_t token = ++local_token_;
  locals_.push_back(
      {token, std::string(name), binding, regions_.size(), states_.size()});
  return token;
}

void IncrementalEvaluator::EndLocal(uint64_t token) {
  if (!token)
    return;
  locals_.erase(std::remove_if(locals_.begin(), locals_.end(),
                               [&](const LocalBinding& binding) {
                                 return binding.token == token;
                               }),
                locals_.end());
}

EvaluationLocalBinding::EvaluationLocalBinding(Evaluator* evaluator,
                                               std::string_view name,
                                               const Var* binding)
    : evaluator_(evaluator->incremental_evaluator()),
      token_(evaluator_->BeginLocal(name, binding)) {}

EvaluationLocalBinding::~EvaluationLocalBinding() {
  evaluator_->EndLocal(token_);
}

void IncrementalEvaluator::Interned(std::string_view name) {
  if (admission_disabled_ || checking_state_ ||
      (regions_.empty() && (states_.empty() || !states_.back().reusable ||
                            states_.back().replay || !states_.back().depth)))
    return;
  const std::string event = "i" + std::string(name);
  for (auto& region : regions_) {
    if (!region.reusable)
      continue;
    if (region.entry.uses.size() >= 4096)
      region.reusable = false;
    else
      region.entry.uses.push_back(event);
  }
  if (!states_.empty()) {
    auto& state = states_.back();
    if (state.reusable && !state.replay && state.depth &&
        !state.operands.empty()) {
      auto& uses = state.operands.back().uses;
      if (++state.use_events > 4096)
        state.reusable = false;
      else
        uses.push_back(event);
    }
  }
}

void IncrementalEvaluator::Observe(std::string record) {
  if (!Observing() || checking_state_)
    return;
  if (record.size() > 1024 * 1024) {
    Effect();
    return;
  }
  const std::string event = "o" + record;
  for (auto& region : regions_) {
    if (!region.reusable)
      continue;
    region.observation_bytes += event.size();
    if (region.observation_bytes > 1024 * 1024 ||
        region.entry.uses.size() >= 4096)
      region.reusable = false;
    else
      region.entry.uses.push_back(event);
  }
  if (!states_.empty()) {
    auto& state = states_.back();
    if (state.reusable && !state.replay && state.depth) {
      state.observation_bytes += event.size();
      if (state.observation_bytes > 1024 * 1024 || ++state.use_events > 4096)
        state.reusable = false;
      else
        state.operands.back().uses.push_back(event);
    }
  }
}

bool IncrementalEvaluator::CheckObservation(std::string_view record,
                                            std::string* accepted) {
  ObservationRecord observation;
  const bool valid = ObservationRecord::Decode(record, &observation) &&
                     observation.kind != ObservationKind::Intern &&
                     observation.kind != ObservationKind::Metadata &&
                     observation.Validate(accepted);
  if (valid)
    ++observation_hits_;
  else
    ++observation_misses_;
  return valid;
}

void IncrementalEvaluator::ReplayObservation(std::string_view record) {
  const std::string original(record);
  std::string kind, argument, expected;
  if (!ConsumeGraphString(&record, &kind))
    return;
  if (kind == "file") {
    if (ConsumeGraphString(&record, &argument) &&
        ConsumeGraphString(&record, &expected) && record.empty())
      ReplayNativeFileRead(evaluator_, argument, expected == "missing");
  } else if (kind == "content") {
    std::string_view context, value;
    if (ConsumeGraphString(&record, &argument) &&
        ConsumeGraphStringView(&record, &context) &&
        ConsumeGraphString(&record, &expected) &&
        ConsumeGraphStringView(&record, &value) && record.empty())
      ReplayNativeFileRead(evaluator_, argument, expected == "missing");
  } else if (kind == "glob") {
    if (ConsumeGraphString(&record, &argument)) {
      std::vector<std::string> matches;
      while (!record.empty()) {
        if (!ConsumeGraphString(&record, &expected))
          return;
        matches.push_back(expected);
      }
      RecordNativeGlob(evaluator_, argument, matches);
    }
  } else if (kind == "find") {
    std::string shell, shellflag, packet;
    if (ConsumeGraphString(&record, &shell) &&
        ConsumeGraphString(&record, &shellflag) &&
        ConsumeGraphString(&record, &argument) &&
        ConsumeGraphString(&record, &packet) && record.empty())
      ReplayNativeFind(evaluator_, shell, shellflag, argument, packet);
  }
  Observe(original);
}

std::string IncrementalEvaluator::StatementIdentity(const Stmt* statement) {
  std::string key = "state-program-v1";
  auto text = [&](std::string_view value) { AppendGraphString(value, &key); };
  auto expression = [&](const Value* value) {
    text(value ? value->IncrementalIdentity() : std::string_view());
  };
  text(statement->loc().filename ? statement->loc().filename : "");
  text(std::to_string(statement->loc().lineno));
  if (const auto* s = dynamic_cast<const AssignStmt*>(statement)) {
    text("assign");
    expression(s->lhs);
    expression(s->rhs);
    text(s->orig_rhs);
    key += static_cast<char>(s->op);
    key += static_cast<char>(s->directive);
    key += s->is_final ? '1' : '0';
  } else if (const auto* s = dynamic_cast<const RuleStmt*>(statement)) {
    text("rule");
    expression(s->lhs);
    if (s->assignment_name)
      expression(s->assignment_name);
    expression(s->rhs);
    key += static_cast<char>(s->sep);
    key += s->has_literal_colon ? '1' : '0';
  } else if (const auto* s = dynamic_cast<const IfStmt*>(statement)) {
    text("conditional");
    key += static_cast<char>(s->op);
    expression(s->lhs);
    expression(s->rhs);
  } else if (const auto* s = dynamic_cast<const IncludeStmt*>(statement)) {
    text("include");
    expression(s->expr);
    key += s->should_exist ? '1' : '0';
  } else if (const auto* s = dynamic_cast<const ExportStmt*>(statement)) {
    text("export");
    expression(s->expr);
    key += s->is_export ? '1' : '0';
  } else if (const auto* s = dynamic_cast<const VpathStmt*>(statement)) {
    text("vpath");
    expression(s->expr);
  } else if (const auto* s = dynamic_cast<const UndefineStmt*>(statement)) {
    text("undefine");
    expression(s->lhs);
  } else if (const auto* s = dynamic_cast<const CommandStmt*>(statement)) {
    text("command");
    expression(s->expr);
    text(s->orig);
  } else {
    return {};
  }
  key += evaluator_->is_bootstrap_ ? '1' : '0';
  key += evaluator_->is_commandline_ ? '1' : '0';
  key += evaluator_->avoid_io() ? '1' : '0';
  key += evaluator_->current_scope() ? '1' : '0';
  key += evaluator_->last_rule_ ? '1' : '0';
  key += evaluator_->secondary_expansion_ ? '1' : '0';
  key += evaluator_->is_posix_ ? '1' : '0';
  key += evaluator_->IsEvaluatingCommand() ? '1' : '0';
  text(std::to_string(evaluator_->eval_depth()));
  if (!AppendScopeIdentity(&key))
    return {};
  return key;
}

bool IncrementalEvaluator::AppendScopeIdentity(std::string* key) {
  // Scope identities contain owned names, never process-local scope pointers.
  // Binding values are checked independently as ordered observations.
  AppendGraphString(evaluator_->current_scope() ? "target" : "global", key);
  if (evaluator_->current_scope()) {
    if (evaluator_->current_scope()->size() > 4096)
      return false;
    std::vector<std::string> names;
    for (const auto& binding : *evaluator_->current_scope())
      names.push_back(binding.first.str());
    std::sort(names.begin(), names.end());
    AppendGraphString(std::to_string(names.size()), key);
    for (const auto& name : names)
      AppendGraphString(name, key);
  }
  AppendGraphString(std::to_string(locals_.size()), key);
  for (const auto& binding : locals_) {
    FingerprintRef identity = Fingerprint(binding.binding);
    if (!identity)
      return false;
    AppendGraphString(binding.name, key);
    AppendGraphString(*identity, key);
    if (key->size() > 1024 * 1024)
      return false;
  }
  return true;
}

Var* IncrementalEvaluator::StateBinding(const std::string& observation) {
  Symbol name = FindSymbol(std::string_view(observation).substr(1));
  if (!name.IsValid())
    return Var::Undefined();
  if (observation.front() == 's')
    return evaluator_->PeekVarInCurrentScope(name);
  if (observation.front() == 'g')
    return name.PeekGlobalVar();
  return evaluator_->PeekVar(name);
}

bool IncrementalEvaluator::AdmitRecording() {
  if (!CanRecord())
    return false;
  const size_t hits = hits_ - window_hits_;
  const size_t misses = misses_ - window_misses_;
  // Test at expression boundaries as well as statements: one foreach can
  // contain millions of cold expansions without entering another statement.
  // The byte budget also bounds expensive fingerprinting with a good hit rate.
  const bool sample = hits + misses >= 65536;
  if ((sample && hits < misses / 20) || recording_bytes_ >= 128 * 1024 * 1024) {
    admission_disabled_ = true;
    for (auto& state : states_)
      state.reusable = false;
    for (auto& region : regions_)
      region.reusable = false;
    // Fingerprinting can close admission while a caller is validating an
    // entry through an iterator into entries_. Mark every active region
    // unusable immediately, but defer destroying entries until Save(), after
    // evaluation has unwound. No new replay may start after this cutoff.
    LOG_STAT("evaluation recording disabled after %zu hits and %zu misses",
             hits_, misses_);
    LOG_STAT("evaluation recording work: %zu bytes", recording_bytes_);
    return false;
  }
  if (sample) {
    window_hits_ = hits_;
    window_misses_ = misses_;
  }
  return true;
}

void IncrementalEvaluator::AccountRecording(size_t bytes) {
  if (admission_disabled_)
    return;
  // Saturate; source-controlled expansion sizes must not wrap the budget.
  recording_bytes_ += std::min(bytes, size_t(128 * 1024 * 1024));
  AdmitRecording();
}

bool IncrementalEvaluator::BeginStatement(const Stmt* statement) {
  // A validated prefix describes the filesystem before later applied effects.
  // Its ordered query replay must run before caches may inspect current state.
  if (!CanRecord() || HasValidatedEvaluationPrefix() || !AdmitRecording() ||
      !g_flags.GraphOptimizationEnabled("statement_replay"))
    return false;
  // Nested eval creates mutations inside an expansion. That expansion must
  // execute normally; its child statements can still replay independently.
  if (!states_.empty() && states_.back().depth)
    states_.back().reusable = false;
  for (auto& expression : regions_)
    expression.reusable = false;
  StateRegion state;
  state.entry.statement = true;
  state.entry.key = StatementIdentity(statement);
  AccountRecording(state.entry.key.size());
  if (admission_disabled_)
    return false;
  state.assignment = dynamic_cast<const AssignStmt*>(statement) != nullptr;
  state.source =
      std::string(statement->loc().filename ? statement->loc().filename : "") +
      ":" + std::to_string(statement->loc().lineno);
  state.kind = state.assignment                               ? "assign"
               : dynamic_cast<const RuleStmt*>(statement)     ? "rule"
               : dynamic_cast<const IncludeStmt*>(statement)  ? "include"
               : dynamic_cast<const IfStmt*>(statement)       ? "conditional"
               : dynamic_cast<const ExportStmt*>(statement)   ? "export"
               : dynamic_cast<const UndefineStmt*>(statement) ? "undefine"
               : dynamic_cast<const VpathStmt*>(statement)    ? "vpath"
               : dynamic_cast<const CommandStmt*>(statement)  ? "command"
                                                              : "unsupported";
  state.reusable = !state.entry.key.empty() && states_.size() < 128 &&
                   state.entry.key.size() <= 1024 * 1024;
  auto found = entries_.find(state.entry.key);
  if (state.reusable && found != entries_.end()) {
    checking_state_ = true;
    bool valid = true;
    for (const auto& name : found->second.read_order) {
      if (name.size() < 2 || name.find_first_of("vsg") != 0 ||
          Fingerprint(StateBinding(name)) != found->second.reads.at(name)) {
        valid = false;
        break;
      }
    }
    checking_state_ = false;
    valid = valid && !admission_disabled_ && found->second.statement;
    if (valid) {
      state.operands = found->second.operands;
      state.expected_writes = found->second.writes;
    }
    for (const auto& operand : state.operands)
      for (const auto& name : operand.uses)
        if (name.front() != 'i' && name.front() != 'o' &&
            !found->second.reads.count(name))
          valid = false;
    if (valid) {
      state.entry.reads = found->second.reads;
      state.entry.read_order = found->second.read_order;
      state.entry.preconditions = found->second.preconditions;
      state.entry.uses = found->second.uses;
      state.replay = true;
    } else {
      state.operands.clear();
      state.expected_writes.clear();
    }
  }
  state.reusable = state.reusable && !admission_disabled_;
  state.replay = state.replay && state.reusable;
  states_.push_back(std::move(state));
  return true;
}

void IncrementalEvaluator::StateWrite(std::string_view operation,
                                      std::string_view scope,
                                      std::string_view name,
                                      std::string_view value) {
  if (states_.empty() || !states_.back().reusable)
    return;
  RecordStateWrite({std::string(operation), std::string(scope),
                    std::string(name), std::string(value), nullptr});
}

void IncrementalEvaluator::RecordStateWrite(WriteRecord record) {
  if (states_.empty() || !states_.back().reusable)
    return;
  auto& state = states_.back();
  if (state.writes.size() >= 4096 || record.value.size() > 1024 * 1024) {
    state.reusable = false;
    return;
  }
  const size_t bytes = 160 + record.operation.size() + record.scope.size() +
                       record.name.size() + record.value.size();
  AccountRecording(bytes);
  if (admission_disabled_)
    return;
  state.write_bytes += bytes;
  if (state.write_bytes > 1024 * 1024) {
    state.reusable = false;
    return;
  }
  state.writes.push_back(std::move(record));
}

void IncrementalEvaluator::StateWriteVar(std::string_view scope,
                                         std::string_view name,
                                         Var* value) {
  if (states_.empty() || !states_.back().reusable)
    return;
  FingerprintRef fingerprint = Fingerprint(value);
  if (!fingerprint) {
    states_.back().reusable = false;
    return;
  }
  RecordStateWrite(
      {"binding", std::string(scope), std::string(name), {}, fingerprint});
}

void IncrementalEvaluator::StateRead(const std::string& name,
                                     Var* value,
                                     char kind,
                                     bool used) {
  if (states_.empty() || checking_state_)
    return;
  StateRegion& state = states_.back();
  if (!state.reusable || state.replay)
    return;
  for (auto binding = locals_.rbegin(); binding != locals_.rend(); ++binding)
    if (binding->name == name && binding->binding == value) {
      if (states_.size() <= binding->statements)
        return;
      break;
    }
  FingerprintRef fingerprint = Fingerprint(value);
  if (!fingerprint || name == ".VARIABLES" || name == ".KATI_SYMBOLS") {
    state.reusable = false;
    return;
  }
  const std::string observation = kind + name;
  if (state.entry.reads.size() >= 4096 &&
      !state.entry.reads.count(observation)) {
    state.reusable = false;
    return;
  }
  auto inserted = state.entry.reads.emplace(observation, fingerprint);
  if (inserted.second) {
    state.entry.read_order.push_back(observation);
    state.observation_bytes += observation.size() + sizeof(FingerprintRef);
    if (state.observation_bytes > 1024 * 1024)
      state.reusable = false;
  } else if (inserted.first->second != fingerprint)
    state.reusable = false;
  if (used && state.depth && !state.operands.empty()) {
    auto& uses = state.operands.back().uses;
    if (++state.use_events > 4096)
      state.reusable = false;
    else
      uses.push_back(observation);
  }
}

std::string IncrementalEvaluator::Operand(const Value* expression) {
  if (states_.empty() || !states_.back().reusable)
    return expression->Eval(evaluator_);
  const size_t index = states_.size() - 1;
  StateRegion& state = states_[index];
  const std::string identity(expression->IncrementalIdentity());
  if (state.replay) {
    std::vector<std::string> observations;
    bool valid = state.cursor < state.operands.size() &&
                 state.operands[state.cursor].identity == identity;
    if (valid) {
      checking_state_ = true;
      for (const auto& name : state.operands[state.cursor].uses) {
        if (name.front() == 'i')
          continue;
        if (name.front() == 'o') {
          std::string current;
          if (!CheckObservation(std::string_view(name).substr(1), &current)) {
            valid = false;
            break;
          }
          observations.push_back(std::move(current));
          continue;
        }
        if (Fingerprint(StateBinding(name)) != state.entry.reads.at(name)) {
          valid = false;
          break;
        }
      }
      checking_state_ = false;
    }
    if (valid && !admission_disabled_) {
      // Restore observation order at the operand's original execution point,
      // after any preceding mutations. Never intern names during validation.
      const OperandRecord& operand = state.operands[state.cursor++];
      size_t observation_index = 0;
      for (const auto& observation : operand.uses) {
        if (observation.front() == 'o') {
          ReplayObservation(observations[observation_index++]);
          continue;
        }
        Symbol name = Intern(std::string_view(observation).substr(1));
        if (observation.front() == 'i')
          continue;
        Var* value = observation.front() == 's'
                         ? evaluator_->LookupVarInCurrentScope(name)
                     : observation.front() == 'g'
                         ? evaluator_->LookupVarGlobal(name)
                         : evaluator_->LookupVar(name);
        value->Used(evaluator_, name);
      }
      return operand.value;
    }
    // An uncertain operation boundary falls through in the current state.
    // Earlier replayed operands were pure. No effects or invocation restart
    // are needed to recover, even after preceding statements executed effects.
    state.replay = false;
    state.operands.resize(state.cursor);
    state.expected_writes.clear();
    ++state_fallbacks_;
    return Operand(expression);
  }
  if (identity.empty() || state.operands.size() >= 4096) {
    state.reusable = false;
    return expression->Eval(evaluator_);
  }
  const size_t operand_index = state.operands.size();
  state.operands.push_back({identity, {}, {}});
  ++state.depth;
  std::string result = expression->Eval(evaluator_);
  // Nested eval may have reallocated states_; retain indices, not references.
  --states_[index].depth;
  states_[index].operands[operand_index].value = result;
  if (result.size() > 1024 * 1024)
    states_[index].reusable = false;
  return result;
}

void IncrementalEvaluator::EndStatement() {
  StateRegion state = std::move(states_.back());
  states_.pop_back();
  if (!state.reusable) {
    EraseEntry(state.entry.key);
    return;
  }
  if (state.replay) {
    if (state.cursor != state.operands.size()) {
      ++state_fallbacks_;
      EraseEntry(state.entry.key);
      return;
    }
    if (state.writes == state.expected_writes) {
      auto found = entries_.find(state.entry.key);
      if (found != entries_.end())
        found->second.visited = true;
      ++state_replays_;
      ++state_replay_kinds_[state.kind];
      if (g_flags.regen_debug)
        LOG_STAT("state replay: %s %s", state.source.c_str(),
                 state.kind.c_str());
      if (state.assignment)
        ++assignment_replays_;
      return;
    }
    // Includes revalidate source identities while walking their current child
    // regions. Replace the certificate with the accepted current mutations.
    ++state_fallbacks_;
  }
  state.entry.operands = std::move(state.operands);
  state.entry.writes = std::move(state.writes);
  if (EntryBytes(state.entry) > 1024 * 1024)
    return;
  StoreEntry(std::move(state.entry));
}

IncrementalEvaluator::IncrementalEvaluator(Evaluator* evaluator)
    : evaluator_(evaluator),
      enabled_(g_flags.generate_ninja && !g_flags.explain &&
               g_flags.GraphOptimizationEnabled("evaluation") &&
               !g_flags.dump_variable_assignment_trace &&
               !g_flags.dump_include_graph &&
               !g_flags.warn_undefined_variables) {
  if (!enabled_)
    return;
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd))) {
    enabled_ = false;
    return;
  }
  previous_active_ = active_evaluation;
  active_evaluation = this;
  identity_ = "evaluation-v8\n" + std::string(cwd) + "\n" +
              GetFileIdentity(GetExecutablePath()) + "\n" +
              g_flags.GraphOptimizationIdentity();
  AppendGraphString(GetExecutablePath(), &identity_);
  AppendGraphString(g_flags.evaluation_context, &identity_);
  identity_ += g_flags.use_find_emulator ? '1' : '0';
  identity_ += g_flags.werror_find_emulator ? '1' : '0';
  const std::string directory = g_flags.ninja_dir ? g_flags.ninja_dir : ".";
  path_ = directory + "/.kati_stamp.evaluation" +
          (g_flags.ninja_suffix ? g_flags.ninja_suffix : "");
  struct stat metadata;
  if (stat(path_.c_str(), &metadata) == 0 && metadata.st_size >= 0 &&
      static_cast<uint64_t>(metadata.st_size) >
          kMaximumIncrementalEvaluationCacheBytes) {
    // Large caches take longer to deserialize and validate than a cold graph
    // evaluation when the workload has poor region reuse. Keep the persistent
    // cache bounded; graph generation will still use in-process recording
    // until its normal admission check decides whether recording is useful.
    LOG_STAT("skipping incremental evaluation cache (%lld bytes)",
             static_cast<long long>(metadata.st_size));
    return;
  }
  std::string bytes;
  if (!ReadGraphCache(path_, &bytes))
    return;
  if (!Load(bytes)) {
    entries_.clear();
    entries_bytes_ = 0;
    fingerprints_.clear();
    fingerprint_bytes_ = 0;
    fingerprint_unique_bytes_ = 0;
  }
}

bool IncrementalEvaluator::Load(std::string_view bytes) {
  std::string_view view(bytes);
  std::string identity;
  if (!ConsumeGraphString(&view, &identity) || identity != identity_)
    return false;
  size_t count;
  if (!ConsumeCount(&view, 100000, &count))
    return false;
  std::vector<FingerprintRef> dictionary;
  for (size_t i = 0; i < count; ++i) {
    std::string value;
    if (!ConsumeGraphString(&view, &value) || value.empty() ||
        value.size() > 4 * 1024 * 1024)
      return false;
    const size_t previous_count = fingerprints_.size();
    FingerprintRef fingerprint = InternFingerprint(std::move(value));
    if (!fingerprint || fingerprints_.size() == previous_count)
      return false;
    dictionary.push_back(fingerprint);
  }
  auto reference = [&](FingerprintRef* result) {
    size_t index;
    if (dictionary.empty() ||
        !ConsumeCount(&view, dictionary.size() - 1, &index))
      return false;
    *result = dictionary[index];
    return true;
  };
  if (!ConsumeCount(&view, 100000, &count))
    return false;
  size_t loaded_bytes = 0;
  for (size_t entry_index = 0; entry_index < count; ++entry_index) {
    Entry entry;
    size_t kind, n;
    if (!ConsumeGraphString(&view, &entry.key) ||
        !ConsumeGraphString(&view, &entry.result) ||
        !ConsumeCount(&view, 1, &kind) || entry.key.empty() ||
        entry.key.size() > 1024 * 1024 || entry.result.size() > 1024 * 1024 ||
        !ConsumeCount(&view, 4096, &n))
      return false;
    entry.statement = kind != 0;
    if (entry.statement && !entry.result.empty())
      return false;
    for (size_t i = 0; i < n; ++i) {
      std::string name;
      FingerprintRef fingerprint;
      if (!ConsumeGraphString(&view, &name) || !reference(&fingerprint) ||
          !entry.reads.emplace(name, fingerprint).second)
        return false;
      entry.read_order.push_back(name);
    }
    if (!ConsumeCount(&view, 4096, &n))
      return false;
    for (size_t i = 0; i < n; ++i) {
      std::string name;
      FingerprintRef fingerprint;
      if (!ConsumeGraphString(&view, &name) || !reference(&fingerprint) ||
          !entry.preconditions.emplace(name, fingerprint).second)
        return false;
    }
    if (!ConsumeCount(&view, 4096, &n))
      return false;
    for (size_t i = 0; i < n; ++i) {
      std::string name;
      if (!ConsumeGraphString(&view, &name) || name.empty() ||
          (name.front() != 'i' && name.front() != 'v' && name.front() != 'o') ||
          (name.front() == 'v' && !entry.reads.count(name.substr(1))))
        return false;
      entry.uses.push_back(std::move(name));
    }
    if (!ConsumeCount(&view, entry.statement ? 4096 : 0, &n))
      return false;
    size_t total_uses = 0;
    for (size_t i = 0; i < n; ++i) {
      OperandRecord operand;
      size_t uses;
      if (!ConsumeGraphString(&view, &operand.identity) ||
          !ConsumeGraphString(&view, &operand.value) ||
          !ConsumeCount(&view, 4096, &uses) || operand.identity.empty() ||
          operand.identity.size() > 1024 * 1024 ||
          operand.value.size() > 1024 * 1024 || (total_uses += uses) > 4096)
        return false;
      for (size_t j = 0; j < uses; ++j) {
        std::string event;
        if (!ConsumeGraphString(&view, &event) || event.empty() ||
            event.find_first_of("iovsg") != 0 ||
            (event.front() != 'i' && event.front() != 'o' &&
             !entry.reads.count(event)))
          return false;
        operand.uses.push_back(std::move(event));
      }
      entry.operands.push_back(std::move(operand));
    }
    if (!ConsumeCount(&view, entry.statement ? 4096 : 0, &n))
      return false;
    for (size_t i = 0; i < n; ++i) {
      WriteRecord write;
      if (!ConsumeGraphString(&view, &write.operation) ||
          !ConsumeGraphString(&view, &write.scope) ||
          !ConsumeGraphString(&view, &write.name))
        return false;
      if (write.operation == "binding") {
        if (!reference(&write.binding))
          return false;
      } else if (!ConsumeGraphString(&view, &write.value) ||
                 write.value.size() > 1024 * 1024) {
        return false;
      }
      entry.writes.push_back(std::move(write));
    }
    const std::string key = entry.key;
    const size_t entry_bytes = EntryBytes(entry);
    loaded_bytes += entry_bytes;
    if (entry_bytes > 4 * 1024 * 1024 ||
        loaded_bytes + fingerprint_bytes_ > kMaximumEvaluationMemoryBytes ||
        !entries_.emplace(key, std::move(entry)).second)
      return false;
  }
  entries_bytes_ = loaded_bytes;
  return view.empty();
}

IncrementalEvaluator::~IncrementalEvaluator() {
  if (active_evaluation == this)
    active_evaluation = previous_active_;
}

Var* IncrementalEvaluator::PeekBinding(const std::string& name) {
  const Symbol symbol = FindSymbol(name);
  return symbol.IsValid() ? evaluator_->PeekVar(symbol) : Var::Undefined();
}

bool IncrementalEvaluator::AdmitFingerprint(size_t bytes) {
  if (fingerprints_.size() >= 100000 ||
      fingerprint_bytes_ + bytes + entries_bytes_ +
              kFingerprintMemoBytes * fingerprint_memo_.size() >
          kMaximumEvaluationMemoryBytes) {
    ++fingerprint_capacity_misses_;
    return false;
  }
  return true;
}

IncrementalEvaluator::FingerprintRef IncrementalEvaluator::InternFingerprint(
    std::string value) {
  FingerprintView fields;
  if (!FingerprintView::Decode(value, &fields))
    return nullptr;
  const size_t hash = fields.Hash();
  const auto candidates = fingerprints_.equal_range(hash);
  for (auto found = candidates.first; found != candidates.second; ++found)
    if (found->second == value)
      return &found->second;
  return StoreFingerprint(hash, std::move(value));
}

IncrementalEvaluator::FingerprintRef IncrementalEvaluator::StoreFingerprint(
    size_t hash,
    std::string value) {
  const size_t bytes = 64 + value.capacity();
  if (!AdmitFingerprint(bytes))
    return nullptr;
  auto inserted = fingerprints_.emplace(hash, std::move(value));
  fingerprint_bytes_ += bytes;
  fingerprint_unique_bytes_ += inserted->second.size();
  return &inserted->second;
}

IncrementalEvaluator::FingerprintRef IncrementalEvaluator::Fingerprint(
    const Var* value) {
  if (admission_disabled_)
    return nullptr;
  ++fingerprint_calls_;
  // Recipe automatic variables change with the active target even when
  // their raw definition and flavor are identical.
  if (value->IsRecipeAutomatic())
    return nullptr;
  if (value->Deprecated() || value->Obsolete() ||
      !value->VisibilityPrefix().empty() ||
      (strcmp(value->Flavor(), "simple") != 0 &&
       strcmp(value->Flavor(), "recursive") != 0 && value->IsDefined()))
    return nullptr;
  if (value->String().size() > 1024 * 1024)
    return nullptr;
  // ShellStatusVar also has simple flavor, but changes through session state.
  // Only these final classes have a complete Var mutation stamp contract.
  const auto* recursive = dynamic_cast<const RecursiveVar*>(value);
  const bool memoizable = dynamic_cast<const SimpleVar*>(value) || recursive;
  const uint64_t revision = memoizable ? value->FingerprintRevision() : 0;
  if (revision) {
    auto memo = fingerprint_memo_.find(value);
    if (memo != fingerprint_memo_.end() && memo->second.revision == revision) {
      FingerprintRef fingerprint = memo->second.fingerprint;
      ++fingerprint_memo_hits_;
      fingerprint_memo_bytes_ += fingerprint->size();
      fingerprint_referenced_bytes_ += fingerprint->size();
      return fingerprint;
    }
  }
  FingerprintView fields;
  fields.origin = '0' + static_cast<int>(value->Origin());
  fields.flavor = value->Flavor();
  fields.text = value->String();
  fields.recursive = recursive != nullptr;
  if (recursive) {
    fields.expression = recursive->Expression()->IncrementalIdentity();
    if (fields.expression.empty() || value->SelfReferential())
      return nullptr;
  }
  fields.defined = value->IsDefined() ? '1' : '0';
  fields.readonly = value->ReadOnly() ? '1' : '0';
  fields.operation = value->BindingOperation();
  fields.has_target_append = value->TargetAppend() != nullptr;
  if (value->TargetAppend())
    fields.target_append = value->TargetAppend()->IncrementalIdentity();
  const size_t logical_bytes = fields.EncodedSize();
  fingerprint_logical_bytes_ += logical_bytes;
  // Preserve the exact logical work cutoff even when no bytes are copied.
  AccountRecording(logical_bytes);
  if (admission_disabled_ || logical_bytes > 4 * 1024 * 1024)
    return nullptr;
  FingerprintRef fingerprint = nullptr;
  const size_t hash = fields.Hash();
  const auto candidates = fingerprints_.equal_range(hash);
  for (auto found = candidates.first; found != candidates.second; ++found) {
    FingerprintView existing;
    if (FingerprintView::Decode(found->second, &existing) &&
        fields == existing) {
      fingerprint = &found->second;
      ++fingerprint_dictionary_hits_;
      break;
    }
  }
  if (!fingerprint) {
    // The actual string may have spare capacity. This lower bound rejects
    // impossible admissions without allocating; near the limit the original
    // actual-capacity check in StoreFingerprint still decides admission.
    if (!AdmitFingerprint(64 + logical_bytes)) {
      ++fingerprint_unmaterialized_misses_;
      return nullptr;
    }
    std::string result = fields.Encode();
    fingerprint_constructed_bytes_ += result.size();
    // No dictionary mutations occurred after the complete exact lookup above.
    fingerprint = StoreFingerprint(hash, std::move(result));
  }
  if (fingerprint) {
    fingerprint_referenced_bytes_ += fingerprint->size();
    if (revision &&
        (!recursive ||
         recursive->Expression()->SupportsFingerprintMemoization()) &&
        (!value->TargetAppend() ||
         value->TargetAppend()->SupportsFingerprintMemoization())) {
      if (fingerprint_memo_.size() >= kMaximumFingerprintMemos)
        fingerprint_memo_.clear();
      if (fingerprint_bytes_ + entries_bytes_ +
              kFingerprintMemoBytes * (fingerprint_memo_.size() + 1) <=
          kMaximumEvaluationMemoryBytes)
        fingerprint_memo_[value] = {revision, fingerprint};
    }
  }
  return fingerprint;
}

bool IncrementalEvaluator::ShouldTrace(const Value* expression) {
  return CanRecord() && !HasValidatedEvaluationPrefix() && AdmitRecording() &&
         regions_.size() < 128 &&
         expression->IsIncrementalCandidate(
             g_flags.GraphOptimizationEnabled("statement_replay"));
}

bool IncrementalEvaluator::Begin(const Value* expression, std::string* output) {
  if (!enabled_)
    return false;
  const Loc& loc = expression->Location();
  std::string key = loc.filename ? loc.filename : "";
  key += ':' + std::to_string(loc.lineno);
  AppendGraphString(expression->IncrementalIdentity(), &key);
  key += evaluator_->avoid_io() ? '1' : '0';
  key += ':' + std::to_string(evaluator_->eval_depth());
  // Diagnostics and target-specific expansion use the caller's location.
  AppendGraphString(
      evaluator_->loc().filename ? evaluator_->loc().filename : "", &key);
  key += ':' + std::to_string(evaluator_->loc().lineno);
  if (!AppendScopeIdentity(&key))
    return BeginRegion({}, output, false);
  return BeginRegion(std::move(key), output,
                     !expression->IncrementalIdentity().empty());
}

bool IncrementalEvaluator::BeginRegion(std::string key,
                                       std::string* output,
                                       bool reusable) {
  AccountRecording(key.size());
  reusable = reusable && !admission_disabled_;
  reusable = reusable && !key.empty() && key.size() <= 1024 * 1024;
  auto found = reusable ? entries_.find(key) : entries_.end();
  if (found != entries_.end()) {
    bool valid = !found->second.statement;
    std::vector<std::string> observations;
    // Check assignment precedence before validating an RHS that ordinary
    // evaluation might skip. Validation must not intern obsolete names.
    for (const auto& condition : found->second.preconditions) {
      if (Fingerprint(PeekBinding(condition.first)) != condition.second) {
        valid = false;
        break;
      }
    }
    if (valid)
      for (const auto& name : found->second.read_order) {
        if (Fingerprint(PeekBinding(name)) != found->second.reads.at(name)) {
          valid = false;
          break;
        }
      }
    valid = valid && !admission_disabled_;
    if (valid)
      for (const auto& event : found->second.uses)
        if (event.front() == 'o') {
          std::string current;
          if (!CheckObservation(std::string_view(event).substr(1), &current)) {
            valid = false;
            break;
          }
          observations.push_back(std::move(current));
        }
    if (valid) {
      found->second.visited = true;
      // Repeat use tracking, not evaluation. This retains environment and
      // undefined-variable dependencies in the generated regeneration stamp.
      size_t observation_index = 0;
      for (const auto& event : found->second.uses) {
        if (event.front() == 'o') {
          ReplayObservation(observations[observation_index++]);
          continue;
        }
        Symbol name = Intern(std::string_view(event).substr(1));
        if (event.front() == 'v') {
          Var* value = evaluator_->LookupVar(name);
          value->Used(evaluator_, name);
        }
      }
      *output += found->second.result;
      ++hits_;
      return true;
    }
    ++changed_bindings_;
  } else {
    ++cold_regions_;
  }
  ++misses_;
  Region region;
  region.entry.key = std::move(key);
  region.reusable = reusable && !admission_disabled_;
  region.start = output->size();
  regions_.push_back(std::move(region));
  return false;
}

void IncrementalEvaluator::Read(const std::string& name, Var* value) {
  if (admission_disabled_)
    return;
  StateRead(name, value, 'v', true);
  if (admission_disabled_ || !enabled_ || regions_.empty())
    return;
  // Special built-ins observe more state than a variable's stored text.
  if (name == ".VARIABLES" || name == ".KATI_SYMBOLS") {
    Effect();
    return;
  }
  FingerprintRef fingerprint = Fingerprint(value);
  if (!fingerprint) {
    Effect();
    return;
  }
  for (size_t index = 0; index < regions_.size(); ++index) {
    Region& region = regions_[index];
    if (!region.reusable)
      continue;
    bool local = false;
    for (auto binding = locals_.rbegin(); binding != locals_.rend(); ++binding)
      if (binding->name == name && binding->binding == value) {
        local = index < binding->expressions;
        break;
      }
    if (local)
      continue;
    if (region.entry.uses.size() >= 4096) {
      region.reusable = false;
      continue;
    }
    region.entry.uses.push_back("v" + name);
    if (region.entry.reads.size() >= 4096 && !region.entry.reads.count(name)) {
      region.reusable = false;
      region.entry.reads.clear();
      region.entry.read_order.clear();
      continue;
    }
    auto inserted = region.entry.reads.emplace(name, fingerprint);
    if (inserted.second)
      region.entry.read_order.push_back(name);
    if (inserted.second) {
      region.observation_bytes += name.size() + sizeof(FingerprintRef);
      if (region.observation_bytes > 1024 * 1024)
        region.reusable = false;
    }
    if (!inserted.second && inserted.first->second != fingerprint)
      region.reusable = false;
  }
}

void IncrementalEvaluator::Effect() {
  InvalidateFileObservations();
  if (!enabled_ || admission_disabled_)
    return;
  ++effects_;
  if (!states_.empty())
    states_.back().reusable = false;
  for (Region& region : regions_)
    region.reusable = false;
}

void IncrementalEvaluator::End(std::string* output) {
  if (!enabled_)
    return;
  Region region = std::move(regions_.back());
  regions_.pop_back();
  if (region.reusable) {
    if (output->size() < region.start ||
        output->size() - region.start > 1024 * 1024 ||
        region.entry.reads.size() > 4096 ||
        region.entry.key.size() > 1024 * 1024)
      return;
    region.entry.result = output->substr(region.start);
    StoreEntry(std::move(region.entry));
  }
}

void IncrementalEvaluator::Save() {
  if (!enabled_)
    return;
  if (admission_disabled_) {
    // Validation has unwound. Keep complete entries actually used or captured
    // in this invocation, without preserving an unproductive inherited cache.
    for (auto it = entries_.begin(); it != entries_.end();) {
      auto current = it++;
      if (!current->second.visited)
        EraseEntry(current->first);
    }
  }
  LOG_STAT(
      "evaluation fingerprints: %zu calls, %zu constructed bytes, "
      "%zu memo hits, %zu memo reused bytes",
      fingerprint_calls_, fingerprint_constructed_bytes_,
      fingerprint_memo_hits_, fingerprint_memo_bytes_);
  LOG_STAT(
      "evaluation fingerprint materialization: %zu logical bytes, "
      "%zu dictionary hits, %zu rejected before construction",
      fingerprint_logical_bytes_, fingerprint_dictionary_hits_,
      fingerprint_unmaterialized_misses_);
  LOG_STAT(
      "evaluation fingerprint dictionary: %zu atoms, %zu unique bytes, "
      "%zu referenced bytes, %zu capacity misses",
      fingerprints_.size(), fingerprint_unique_bytes_,
      fingerprint_referenced_bytes_, fingerprint_capacity_misses_);
  LOG_STAT("state program replays: %zu, %zu boundary fallbacks", state_replays_,
           state_fallbacks_);
  LOG_STAT("native observations: %zu validated, %zu invalidated",
           observation_hits_, observation_misses_);
  for (const auto& kind : state_replay_kinds_)
    LOG_STAT("state operation replays (%s): %zu", kind.first.c_str(),
             kind.second);
  if (entries_.empty()) {
    unlink(path_.c_str());
    LOG_STAT("evaluation regions: %zu hits, %zu misses, %zu effect barriers",
             hits_, misses_, effects_);
    return;
  }
  std::unordered_map<FingerprintRef, size_t> ids;
  std::vector<FingerprintRef> dictionary;
  size_t dictionary_bytes = 0;
  size_t entry_count = 0;
  std::string records;
  for (const auto& item : entries_) {
    const Entry& entry = item.second;
    std::string record;
    std::unordered_map<FingerprintRef, size_t> added_ids;
    std::vector<FingerprintRef> added;
    size_t added_bytes = 0;
    auto text = [&](std::string_view value) {
      AppendGraphString(value, &record);
    };
    auto number = [&](size_t value) { text(std::to_string(value)); };
    auto reference = [&](FingerprintRef fingerprint) {
      auto existing = ids.find(fingerprint);
      if (existing != ids.end()) {
        number(existing->second);
        return;
      }
      auto inserted = added_ids.emplace(fingerprint, ids.size() + added.size());
      if (inserted.second) {
        added.push_back(fingerprint);
        added_bytes += 8 + fingerprint->size();
      }
      number(inserted.first->second);
    };
    text(entry.key);
    text(entry.result);
    number(entry.statement ? 1 : 0);
    number(entry.reads.size());
    for (const auto& name : entry.read_order) {
      text(name);
      reference(entry.reads.at(name));
    }
    number(entry.preconditions.size());
    for (const auto& condition : entry.preconditions) {
      text(condition.first);
      reference(condition.second);
    }
    number(entry.uses.size());
    for (const auto& event : entry.uses)
      text(event);
    number(entry.operands.size());
    for (const auto& operand : entry.operands) {
      text(operand.identity);
      text(operand.value);
      number(operand.uses.size());
      for (const auto& event : operand.uses)
        text(event);
    }
    number(entry.writes.size());
    for (const auto& write : entry.writes) {
      text(write.operation);
      text(write.scope);
      text(write.name);
      if (write.binding)
        reference(write.binding);
      else
        text(write.value);
    }
    const size_t header = 8 + identity_.size() + 8 +
                          std::to_string(ids.size() + added.size()).size() + 8 +
                          std::to_string(entry_count + 1).size();
    // The graph envelope is three lengths, a 12-byte magic and a checksum
    // of at most 20 digits. Reserve 64 bytes so the writer obeys the loader's
    // file-size bound, not just its payload bound.
    if (header + dictionary_bytes + added_bytes + records.size() +
            record.size() >
        kMaximumIncrementalEvaluationCacheBytes - 64)
      continue;
    for (FingerprintRef fingerprint : added) {
      ids.emplace(fingerprint, dictionary.size());
      dictionary.push_back(fingerprint);
    }
    dictionary_bytes += added_bytes;
    records += record;
    ++entry_count;
  }
  std::string bytes;
  AppendGraphString(identity_, &bytes);
  AppendGraphString(std::to_string(dictionary.size()), &bytes);
  for (FingerprintRef fingerprint : dictionary)
    AppendGraphString(*fingerprint, &bytes);
  AppendGraphString(std::to_string(entry_count), &bytes);
  bytes += records;
  WriteGraphCache(path_, bytes);
  LOG_STAT(
      "evaluation dictionary persistence: %zu entries, %zu atoms, "
      "%zu payload bytes",
      entry_count, dictionary.size(), bytes.size());
  LOG_STAT("evaluation regions: %zu hits, %zu misses, %zu effect barriers",
           hits_, misses_, effects_);
  LOG_STAT("assignment region replays: %zu", assignment_replays_);
  LOG_STAT("evaluation misses: %zu changed bindings, %zu cold regions",
           changed_bindings_, cold_regions_);
}

EvaluationRegion::EvaluationRegion(Evaluator* evaluator,
                                   const Value* expression,
                                   std::string* output)
    : evaluator_(evaluator->incremental_evaluator()),
      output_(output),
      reused_(false),
      active_(evaluator_->ShouldTrace(expression)) {
  if (active_)
    reused_ = evaluator_->Begin(expression, output);
}

EvaluationRegion::~EvaluationRegion() {
  if (active_ && !reused_)
    evaluator_->End(output_);
}
