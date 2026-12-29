// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include <assert.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <new>
#include <thread>
#include <vector>

#include "eval.h"
#include "expr.h"
#include "file_cache.h"
#include "fileutil.h"
#include "flags.h"
#include "func.h"
#include "graph_optimization.h"
#include "incremental_eval.h"
#include "log.h"
#include "ninja_launcher.h"
#include "observation.h"
#include "parser.h"
#include "recipe_state.h"
#include "resolution_cache.h"
#include "selection_query.h"
#include "session.h"
#include "stats.h"
#include "symtab.h"
#include "var.h"

// Exercise collision handling and ownership at the dictionary boundary; Make
// fixtures separately cover observable mutation/replay and real budget
// pressure.
struct IncrementalEvaluatorTestPeer {
  static void Exercise() {
    BuildSession session;
    Evaluator evaluator;
    IncrementalEvaluator cache(&evaluator);
    auto variable = [](const std::string& text) {
      return new SimpleVar(text, VarOrigin::FILE, nullptr, Loc());
    };
    auto* first = variable("same-size-one");
    const auto original = cache.Fingerprint(first);
    assert(original);
    const size_t constructed = cache.fingerprint_constructed_bytes_;
    const size_t logical = cache.fingerprint_logical_bytes_;
    const auto duplicate = cache.Fingerprint(variable("same-size-one"));
    assert(duplicate == original);
    assert(cache.fingerprint_constructed_bytes_ == constructed);
    assert(cache.fingerprint_dictionary_hits_ == 1);
    assert(cache.fingerprint_logical_bytes_ == logical + original->size());

    // Put distinct canonical bytes into the exact bucket the next lookup will
    // search. A matching hash and length must never establish identity.
    const size_t hash = cache.fingerprints_.begin()->first;
    std::string collision = *original;
    const size_t text_offset = 1 + 8 + std::string("simple").size() + 8;
    collision.replace(text_offset, std::string("same-size-one").size(),
                      "same-size-two");
    IncrementalEvaluator colliding(&evaluator);
    colliding.fingerprints_.emplace(hash, collision);
    const auto distinct = colliding.Fingerprint(variable("same-size-one"));
    assert(distinct && *distinct == *original && *distinct != collision);
    assert(colliding.fingerprints_.size() == 2);
    assert(colliding.Fingerprint(variable("same-size-two")) != distinct);

    // The changed metadata is part of exact equality even with identical text.
    auto* readonly = variable("same-size-one");
    readonly->SetReadOnly();
    assert(cache.Fingerprint(readonly) != original);
    auto* appended = variable("same-size-one");
    appended->SetTargetAppend(Value::NewLiteral(""));
    assert(cache.Fingerprint(appended) != original);
    auto* assignment = variable("same-size-one");
    assignment->SetAssignOp(AssignOp::PLUS_EQ);
    assert(cache.Fingerprint(assignment) != original);
    auto* expression_one =
        new RecursiveVar(Value::NewLiteral("one"), VarOrigin::FILE, nullptr,
                         Loc(), "same-original");
    auto* expression_two =
        new RecursiveVar(Value::NewLiteral("two"), VarOrigin::FILE, nullptr,
                         Loc(), "same-original");
    assert(cache.Fingerprint(expression_one) !=
           cache.Fingerprint(expression_two));

    // Loading v8 canonical atoms uses the same index as live binding lookup.
    IncrementalEvaluator loaded(&evaluator);
    const auto restored = loaded.InternFingerprint(*original);
    assert(restored &&
           loaded.Fingerprint(variable("same-size-one")) == restored);
    assert(loaded.fingerprint_constructed_bytes_ == 0);
    assert(!loaded.InternFingerprint("malformed"));

    const std::string saved = *original;
    const size_t buckets = cache.fingerprints_.bucket_count();
    for (int i = 0; i < 10000; ++i)
      assert(cache.Fingerprint(variable("new-value-" + std::to_string(i))));
    assert(cache.fingerprints_.bucket_count() > buckets);
    assert(*original == saved && cache.Fingerprint(first) == original);

    // A saturated pool still permits exact hits, but does not construct a
    // prospective atom that cannot fit even at its logical minimum size.
    cache.fingerprint_bytes_ = 60 * 1024 * 1024;
    const size_t before_rejection = cache.fingerprint_constructed_bytes_;
    assert(cache.Fingerprint(variable("same-size-one")) == original);
    assert(!cache.Fingerprint(variable("cannot-fit")));
    assert(cache.fingerprint_constructed_bytes_ == before_rejection);
    assert(cache.fingerprint_unmaterialized_misses_ == 1);

    // Construction avoidance must not move the logical recording cutoff.
    loaded.enabled_ = true;
    loaded.recording_bytes_ = 128 * 1024 * 1024 - original->size();
    assert(!loaded.Fingerprint(variable("same-size-one")));
    assert(loaded.admission_disabled_ && *restored == saved);
    assert(loaded.fingerprint_constructed_bytes_ == 0);
  }
};

namespace {
void ExerciseEvaluatorPhases() {
  std::deque<std::string> sources;
  BuildSession session;
  // Restored runtime recipes construct an evaluator without the main program's
  // bootstrap/command-line sequence. Poison storage so omitted scalar
  // initialization is reproducible under UBSan rather than stack-dependent.
  alignas(Evaluator) unsigned char storage[sizeof(Evaluator)];
  std::memset(storage, 0xa5, sizeof(storage));
  auto* evaluator = new (storage) Evaluator;
  auto assign = [&](const char* name, VarOrigin origin) {
    std::vector<Stmt*> statements;
    sources.emplace_back(std::string(name) + " := value\n");
    Parse(sources.back(), Loc("phase.mk", 1), &statements);
    for (auto* statement : statements)
      statement->Eval(evaluator);
    assert(evaluator->EvalVar(Intern(name)) == "value");
    assert(evaluator->PeekVar(Intern(name))->Origin() == origin);
  };
  assign("DEFAULT_PHASE", VarOrigin::FILE);
  evaluator->in_bootstrap();
  assign("BOOTSTRAP_PHASE", VarOrigin::DEFAULT);
  evaluator->in_toplevel_makefile();
  assign("AFTER_BOOTSTRAP_PHASE", VarOrigin::FILE);
  evaluator->in_command_line();
  assign("COMMAND_PHASE", VarOrigin::COMMAND_LINE);
  evaluator->in_toplevel_makefile();
  assign("AFTER_COMMAND_PHASE", VarOrigin::FILE);
  evaluator->~Evaluator();
}

struct Counted : SessionAllocated<Counted> {
  explicit Counted(std::atomic<int>* count) : count(count) { ++*count; }
  ~Counted() { --*count; }
  std::atomic<int>* count;
};
struct Large : SessionAllocated<Large> {
  explicit Large(std::atomic<int>* count) : count(count) { ++*count; }
  ~Large() { --*count; }
  std::atomic<int>* count;
  char padding[100000] = {};
};
struct Throwing : SessionAllocated<Throwing> {
  Throwing() { throw std::runtime_error("constructor failed"); }
};
struct Tiny : SessionAllocated<Tiny> {
  char value = 1;
};
struct alignas(std::max_align_t) Aligned : SessionAllocated<Aligned> {
  char value = 2;
};
struct SharedCounter {
  std::atomic<int> value{0};
};

void ExerciseArena() {
  std::atomic<int> live{0};
  {
    BuildSession session;
    for (int i = 0; i < 2; ++i) {
      auto* tiny = new Tiny;
      assert(tiny->value == 1);
      delete tiny;
    }
    for (int i = 0; i < 10000; ++i) {
      auto* aligned = new Aligned;
      assert(reinterpret_cast<uintptr_t>(aligned) % alignof(Aligned) == 0);
      assert(aligned->value == 2);
      if (i % 2)
        delete aligned;
    }
    std::vector<Counted*> values;
    // Cross chunk boundaries, recycle early deletions, and leave live objects
    // for teardown. An inner session must not receive the outer object's free.
    for (int i = 0; i < 10000; ++i)
      values.push_back(new Counted(&live));
    {
      BuildSession inner;
      for (size_t i = 0; i < values.size(); i += 2)
        delete values[i];
    }
    for (int i = 0; i < 5000; ++i)
      new Counted(&live);
    auto* large = new Large(&live);
    delete large;
    new Large(&live);
    try {
      new Throwing;
      assert(false);
    } catch (const std::runtime_error&) {
    }
    assert(!session.FindService<SharedCounter>());
    std::vector<std::thread> workers;
    for (int i = 0; i < 4; ++i) {
      workers.emplace_back([&] {
        SessionBinding binding(&session);
        for (int j = 0; j < 10000; ++j) {
          auto* value = new Counted(&live);
          ++SessionService<SharedCounter>().value;
          if (j % 10)
            delete value;
        }
      });
    }
    for (auto& worker : workers)
      worker.join();
    assert(live == 14001);
    assert(session.allocations() == 19001);
    assert(SessionService<SharedCounter>().value == 40000);
    assert(session.FindService<SharedCounter>() ==
           &SessionService<SharedCounter>());
  }
  assert(live == 0);
}
}  // namespace

static void Exercise(int iteration) {
  BuildSession session;
  assert(!FindSymbol("SESSION_VALUE").IsValid());
  assert(!Intern(".SHELLSTATUS").PeekGlobalVar()->IsDefined());
  assert(GetParseErrors().empty());
  assert(GetShellCommandResults().empty());
  assert(Vars::used_env_vars().size() == 0);
  assert(Evaluator::used_undefined_vars().size() == 0);
  assert(!MakefileCacheManager::Get().requires_evaluation());
  assert(FilesystemObservationEpoch() == 0);
  assert(!g_log_no_exit && !g_last_error);
  Evaluator evaluator;
  std::vector<Stmt*> statements;
  Parse(
      "SESSION_VALUE := first\nSESSION_VALUE += second\n"
      "DEFERRED = $(SESSION_VALUE)\n"
      "$(eval NESTED = $(DEFERRED))\n"
      "FUNCTION = $(1)-$(2)\n"
      "CALLED := $(call FUNCTION,one,two)\n"
      "all: private LOCAL = value\n"
      "all:; @echo $(NESTED)\n",
      Loc("session.mk", 1), &statements);
  for (auto* statement : statements)
    statement->Eval(&evaluator);
  assert(evaluator.EvalVar(Intern("NESTED")) == "first second");
  assert(evaluator.EvalVar(Intern("CALLED")) == "one-two");
  Intern("SESSION_VALUE").GetGlobalVar()->SetDeprecated(" isolated");
  ShellStatusVar::SetValue(iteration);
  Vars::add_used_env_vars(Intern("SESSION_VALUE"));
  MakefileCacheManager::Get().RequireEvaluation();
  InvalidateFileObservations();
  auto* symbol_storage = g_symbols;
  {
    BuildSession inner;
    assert(!FindSymbol("SESSION_VALUE").IsValid());
    Intern("SESSION_VALUE")
        .SetGlobalVar(new SimpleVar("inner", VarOrigin::FILE, nullptr, Loc()));
    assert(Intern("SESSION_VALUE").PeekGlobalVar()->String() == "inner");
    g_log_no_exit = true;
    ERROR("captured inner error");
    assert(*g_last_error == "captured inner error");
  }
  assert(g_symbols == symbol_storage);
  assert(Intern("SESSION_VALUE").PeekGlobalVar()->String() == "first second");
  assert(!g_log_no_exit && !g_last_error);
  std::thread worker([&] {
    SessionBinding binding(&session);
    assert(Intern("SESSION_VALUE").PeekGlobalVar()->String() == "first second");
  });
  worker.join();
  try {
    ERROR("unwind this invocation");
  } catch (const BuildError& e) {
    assert(std::string(e.what()) == "unwind this invocation");
  }
  assert(session.allocations() > 0);
}
static void ExerciseVpathSnapshots() {
  BuildSession session;
  Evaluator evaluator;
  char directory[] = "/tmp/omktr-vpath-snapshots-XXXXXX";
  assert(mkdtemp(directory));
  const auto previous_directory = std::filesystem::current_path();
  std::filesystem::current_path(directory);
  std::filesystem::create_directory("first");
  std::filesystem::create_directory("second");
  auto create = [](const char* name) {
    FILE* file = fopen(name, "w");
    assert(file && fclose(file) == 0);
  };
  create("first/item");
  create("second/item");
  const Symbol item = Intern("item");
  evaluator.SetVpath("%", "first second");
  assert(ActiveFileObservationToken() == 0);
  {
    ScopedFileObservations outer;
    const uint64_t outer_token = ActiveFileObservationToken();
    assert(outer_token != 0);
    {
      BuildSession nested_session;
      assert(ActiveFileObservationToken() == 0);
      ScopedFileObservations nested_session_snapshot;
      assert(ActiveFileObservationToken() != 0);
    }
    assert(ActiveFileObservationToken() == outer_token);
    assert(evaluator.ResolveVpath(item) == "first/item");
    assert(evaluator.ResolveVpath(item) == "first/item");
    assert(outer.Identities().count("first/item") == 1);
    uint64_t nested_token = 0;
    {
      ScopedFileObservations nested;
      nested_token = ActiveFileObservationToken();
      assert(nested_token != 0 && nested_token != outer_token);
      assert(evaluator.ResolveVpath(item) == "first/item");
      // A result from the enclosing region must not omit this new region's
      // own positive and negative include-freshness observations.
      assert(nested.Identities().count("item") == 1);
      assert(nested.Identities().count("first/item") == 1);
    }
    assert(ActiveFileObservationToken() == outer_token);
    {
      ScopedFileObservations next;
      assert(ActiveFileObservationToken() != nested_token);
    }
    assert(evaluator.ResolveVpath(item) == "first/item");
    {
      ObservationLog proof;
      assert(evaluator.ResolveVpath(item) == "first/item");
      assert(proof.valid() && proof.records().size() >= 2);
    }
    const Symbol created = Intern("created");
    assert(evaluator.ResolveVpath(created).empty());
    {
      ScopedFilesystemEffect effect;
      assert(ActiveFileObservationToken() == 0);
      create("second/created");
      assert(evaluator.ResolveVpath(created) == "second/created");
    }
    assert(!outer.valid() && ActiveFileObservationToken() == 0);
    assert(evaluator.ResolveVpath(created) == "second/created");
  }
  {
    ScopedFileObservations observations;
    assert(ActiveFileObservationToken() != 0);
    assert(evaluator.ResolveVpath(item) == "first/item");
    evaluator.SetVpath("%", "second");
    assert(evaluator.ResolveVpath(item) == "second/item");
    evaluator.SetVpath("%", "first", false, true);
    assert(evaluator.ResolveVpath(item) == "first/item");
    evaluator.SetVpath("%", "", false, true);
    assert(evaluator.ResolveVpath(item) == "second/item");
    auto empty = std::unique_ptr<Value>(Value::NewLiteral(""));
    evaluator.EvalVpath(empty.get());
    assert(evaluator.ResolveVpath(item).empty());
    evaluator.SetVpath("%", "first second");
    assert(evaluator.ResolveVpath(item) == "first/item");
    {
      ScopedFilesystemEffect effect;
      assert(symlink("second/item", "item") == 0);
    }
  }
  {
    ScopedFileObservations observations;
    assert(evaluator.ResolveVpath(item) == "second/item");
    assert(evaluator.ResolveVpath(item) == "second/item");
    {
      ScopedFilesystemEffect effect;
      assert(unlink("item") == 0);
      assert(symlink("first/item", "item") == 0);
      assert(unlink("first/item") == 0);
    }
    // Preserve source-following aliases even after the provider disappears.
    assert(evaluator.ResolveVpath(item) == "first/item");
  }
  FileObservationCache shared;
  uint64_t shared_token = 0;
  {
    ScopedFileObservations first(true, &shared);
    shared_token = ActiveFileObservationToken();
    assert(shared_token != 0);
  }
  {
    ScopedFileObservations second(true, &shared);
    assert(ActiveFileObservationToken() == shared_token);
    InvalidateFileObservations();
    assert(ActiveFileObservationToken() == 0);
  }
  assert(ActiveFileObservationToken() == 0);
  std::filesystem::current_path(previous_directory);
  std::filesystem::remove_all(directory);
}

void ExerciseSelectionProofs() {
  BuildSession session;
  const auto previous = std::filesystem::current_path();
  char directory[] = "/tmp/omktr-selection-XXXXXX";
  assert(mkdtemp(directory));
  std::filesystem::current_path(directory);
  g_flags.ninja_dir = directory;
  g_flags.selection_queries = Flags::SelectionQueries::kReuse;
  const auto admit = [](std::string_view value) { return value == "yes"; };
  const auto membership = [](const ObservationRecord&) { return false; };
  {
    ObservationLog outer;
    Intern("proof-before");
    {
      ObservationLog inner;
      Intern("proof-child");
      struct stat metadata;
      assert(!ObserveFile("missing", &metadata));
    }
    {
      ObservationLog isolated(false);
      Intern("proof-isolated");
    }
    Intern("proof-after");
    const auto& records = outer.records();
    assert(outer.valid() && records.size() == 4);
    assert(records[0].fields[0] == "proof-before");
    assert(records[1].fields[0] == "proof-child");
    assert(records[2].kind == ObservationKind::Metadata);
    assert(records[3].fields[0] == "proof-after");
    assert(outer.block()->items[1].child);
  }
  {
    ObservationLog outer;
    {
      ObservationLog child;
      ObservationLog::Invalidate();
    }
    assert(!outer.valid());
  }
  {
    ObservationLog outer;
    {
      ObservationLog child;
      ScopedFilesystemEffect effect;
    }
    assert(!outer.valid());
  }
  {
    ObservationLog outer;
    Intern("overflow-parent");
    {
      ObservationLog child;
      for (size_t i = 0; i < ObservationBlock::kRecordLimit; ++i)
        ObservationLog::Record({ObservationKind::Intern, {"bounded"}});
      assert(child.valid());
    }
    assert(!outer.valid());
  }
  {
    ObservationLog outer;
    std::vector<std::unique_ptr<ObservationLog>> nested;
    for (size_t i = 0; i < ObservationBlock::kDepthLimit; ++i)
      nested.push_back(std::make_unique<ObservationLog>());
    Intern("depth-bounded");
    while (!nested.empty())
      nested.pop_back();
    assert(!outer.valid());
  }
  {
    FILE* plain = fopen("notdir", "w");
    assert(plain && fclose(plain) == 0);
    char bytes[PATH_MAX];
    ObservationRecord regular, missing;
    {
      ObservationLog proof;
      assert(ObserveReadlink("notdir", bytes, sizeof(bytes)) == -1);
      assert(errno == EINVAL);
      assert(ObserveReadlink("notdir/child", bytes, sizeof(bytes)) == -1);
      assert(errno == ENOTDIR);
      assert(proof.valid() && proof.records().size() == 2);
      regular = proof.records()[0];
      missing = proof.records()[1];
    }
    assert(regular.Validate() && missing.Validate());
    assert(unlink("notdir") == 0 && mkdir("notdir", 0700) == 0);
    assert(symlink("destination", "notdir/child") == 0);
    assert(!missing.Validate());
    assert(regular.Validate());  // EINVAL remains exact for a directory.
  }
  std::filesystem::create_directories("a");
  std::filesystem::create_directories("b");
  assert(symlink("first-provider", "a/link") == 0);
  assert(symlink("second-provider", "b/link") == 0);
  {
    ScopedFileObservations snapshot;
    char bytes[PATH_MAX];
    std::filesystem::current_path("a");
    ObservationRecord recorded;
    {
      ObservationLog proof;
      assert(ObserveReadlink("link", bytes, sizeof(bytes)) == 14);
      assert(std::string(bytes, 14) == "first-provider");
      assert(proof.valid() && proof.records().size() == 1);
      recorded = proof.records().front();
    }
    assert(recorded.Validate(nullptr, true));
    std::filesystem::current_path("../b");
    assert(!recorded.Validate(nullptr, true));
    assert(ObserveReadlink("link", bytes, sizeof(bytes)) == 15);
    assert(std::string(bytes, 15) == "second-provider");
    {
      ObservationLog bounded;
      assert(ObserveReadlink("link", bytes, 4) == 4);
      assert(std::string(bytes, 4) == "seco" && !bounded.valid());
    }
    {
      ScopedFilesystemEffect effect;
      assert(unlink("link") == 0 && symlink("changed", "link") == 0);
    }
    assert(ObserveReadlink("link", bytes, sizeof(bytes)) == 7);
    std::filesystem::current_path("..");
  }
  {
    int computed = 0;
    SelectionQueryCache cache("test", membership, nullptr);
    auto compute = [&] {
      ++computed;
      Intern("proof-computed");
      struct stat metadata;
      assert(!ObserveFile("missing", &metadata));
      return std::string("yes");
    };
    std::vector<ObservationRecord> cold;
    {
      ObservationLog parent;
      assert(cache.Resolve("query", compute, admit) == "yes");
      cold = parent.records();
    }
    {
      ObservationLog parent;
      assert(cache.Resolve("query", compute, admit) == "yes");
      assert(parent.records().size() == cold.size());
      for (size_t i = 0; i < cold.size(); ++i)
        assert(parent.records()[i].Encode() == cold[i].Encode());
    }
    assert(computed == 1);
    // Shadow executes authoritative pure computation once, without replaying
    // the old intern transcript into its parent's newly recorded transcript.
    g_flags.selection_queries = Flags::SelectionQueries::kShadow;
    {
      ObservationLog parent;
      assert(cache.Resolve("query", compute, admit) == "yes");
      assert(parent.records().size() == cold.size());
    }
    assert(computed == 2);
    g_flags.selection_queries = Flags::SelectionQueries::kReuse;
    int overflow = 0;
    auto huge = [&] {
      ++overflow;
      for (size_t i = 0; i <= ObservationBlock::kRecordLimit; ++i)
        ObservationLog::Record({ObservationKind::Intern, {"bounded"}});
      return std::string("yes");
    };
    cache.Resolve("overflow", huge, admit);
    cache.Resolve("overflow", huge, admit);
    assert(overflow == 2);
  }
  {
    SelectionQueryCache cache("test", membership, nullptr);
    assert(cache.Resolve(
               "query",
               [] {
                 assert(false);
                 return "yes";
               },
               admit) == "yes");
  }
  // Both malformed graph-cache envelopes and well-formed envelopes carrying
  // malformed query records must be ordinary cold misses.
  for (bool envelope : {false, true}) {
    const std::string path = std::string(directory) + "/.kati_selection";
    if (envelope) {
      std::string original, identity;
      assert(ReadGraphCache(path, &original));
      std::string_view data(original);
      assert(ConsumeGraphString(&data, &identity));
      std::string payload;
      AppendGraphString(identity, &payload);
      AppendGraphString(std::string(1024 * 1024 + 1, 'k'), &payload);
      assert(WriteGraphCache(path, payload));
    } else {
      FILE* file = fopen(path.c_str(), "w");
      assert(file && fputs("truncated", file) >= 0 && fclose(file) == 0);
    }
    int computed = 0;
    SelectionQueryCache cache("test", membership, nullptr);
    assert(cache.Resolve(
               "query",
               [&] {
                 ++computed;
                 return "yes";
               },
               admit) == "yes");
    assert(computed == 1);
  }
  std::filesystem::current_path(previous);
  std::filesystem::remove_all(directory);
}

int main() {
  {
    BuildSession session;
    session.Get<SharedCounter>();
    const auto shared = BuildSession::OwnedServiceSlot<SharedCounter>();
    const auto flags = BuildSession::OwnedServiceSlot<Flags>();
    assert(session.OwnedCapacityWithServices(1024 * 1024, {shared}));
    assert(!session.OwnedCapacityWithServices(1, {shared}));
    session.Get<Flags>();
    assert(!session.OwnedCapacityWithServices(1024 * 1024, {shared}));
    assert(session.OwnedCapacityWithServices(1024 * 1024, {shared, flags}));
  }
  {
    NinjaLaunchPlan plan;
    plan.ninja = "/path with spaces/ninja";
    plan.graph = "build.ninja";
    plan.public_graph = "./build.ninja";
    plan.jobs = "4";
    plan.exports.emplace_back("VALUE", "literal '$text'\nsecond line");
    plan.unsets.push_back("REMOVED");
    plan.directory_aliases.emplace("obj/.", ".kati-directory-marker-1.alias");
    NinjaLaunchPlan decoded;
    const std::string encoded = plan.Encode();
    assert(decoded.Decode(encoded) && decoded.Encode() == encoded);
    assert(!decoded.Decode(encoded.substr(0, encoded.size() - 1)));
    plan.directory_aliases["obj/."] = "-n";
    assert(!decoded.Decode(plan.Encode()));
    plan.directory_aliases.clear();
    plan.graph = "../build.ninja";
    assert(!decoded.Decode(plan.Encode()));
    plan.graph = "build.ninja";
    plan.unsets = {"BAD=NAME"};
    assert(!decoded.Decode(plan.Encode()));
    plan.unsets.clear();
    plan.exports.front().second = std::string("nul\0value", 9);
    assert(!decoded.Decode(plan.Encode()));
  }
  ExerciseArena();
  ExerciseEvaluatorPhases();
  IncrementalEvaluatorTestPeer::Exercise();
  ExerciseVpathSnapshots();
  ExerciseSelectionProofs();
  for (int i = 0; i < 100; ++i)
    Exercise(i);
  assert(BuildSession::Active() == nullptr);
  // Independent threads own disjoint sessions. Evaluation within each session
  // remains serialized; only immutable graph execution is shared with workers.
  std::thread first([] { Exercise(100); });
  std::thread second([] { Exercise(101); });
  first.join();
  second.join();
  BuildSession session;
  char directory[] = "/tmp/omktr-objects-XXXXXX";
  assert(mkdtemp(directory));
  const std::string base = std::string(directory) + "/same-hash";
  // A failed metadata probe below an ordinary file is a reusable negative
  // witness, just like ENOENT. Turning the parent into a directory and creating
  // the child must invalidate it. File-read errors retain their own contract.
  {
    const std::string parent = std::string(directory) + "/parent";
    const std::string child = parent + "/child";
    FILE* file = fopen(parent.c_str(), "w");
    assert(file && fclose(file) == 0);
    ObservationRecord missing{ObservationKind::Metadata, {child, "missing"}};
    assert(missing.Validate());
    assert(unlink(parent.c_str()) == 0);
    assert(missing.Validate());
    assert(mkdir(parent.c_str(), 0700) == 0);
    file = fopen(child.c_str(), "w");
    assert(file && fclose(file) == 0);
    assert(!missing.Validate());
  }
  {
    GraphObjectBatch objects;
    RecipeStateBatch records;
    std::vector<std::string> paths;
    for (int i = 0; i < 600; ++i)
      paths.push_back(PublishNinjaRecipeState(
          base + std::to_string(i), "OMKTR_RECIPE1\n" + std::to_string(i)));
    records.Flush();
    objects.Flush();
    for (int i = 0; i < 600; ++i) {
      std::string state;
      assert(ReadNinjaRecipeState(paths[i], &state));
      assert(state == "OMKTR_RECIPE1\n" + std::to_string(i));
      assert(PublishNinjaRecipeState(base + std::to_string(i), state) ==
             paths[i]);
      assert(NinjaRecipeStateOwner(paths[i]) == base + std::to_string(i));
    }
    const std::string changed =
        PublishNinjaRecipeState(base + "0", "OMKTR_RECIPE1\nchanged");
    assert(changed != paths[0]);
    records.Flush();
    objects.Flush();
    std::string state;
    assert(ReadNinjaRecipeState(paths[0], &state) &&
           state == "OMKTR_RECIPE1\n0");
    // Malformed, out-of-bounds and nonregular pack descriptors are misses.
    const std::string malformed = base + ".packed-1";
    for (const char* descriptor :
         {"/etc/passwd", "omktr-p1:../outside:0:1",
          "omktr-p1:.pack-1:99999999999999999999:1", "omktr-p1:.pack-1:0:1"}) {
      unlink(malformed.c_str());
      assert(symlink(descriptor, malformed.c_str()) == 0);
      assert(!ReadNinjaRecipeState(malformed, &state));
    }
    const auto fifo_pack = std::string(directory) + "/.pack-1";
    assert(mkfifo(fifo_pack.c_str(), 0600) == 0);
    assert(!ReadNinjaRecipeState(malformed, &state));
  }
  const std::string one = PublishGraphObject(base, "first");
  const std::string two = PublishGraphObject(base, "second");
  assert(one != two);
  assert(PublishGraphObject(base, "first") == one);
  std::string bytes;
  assert(ReadGraphCache(one, &bytes) && bytes == "first");
  assert(ReadGraphCache(two, &bytes) && bytes == "second");
  {
    const std::string prefix = base + "-family-";
    const std::string payload("a\0b", 3);
    const auto slot = prefix + GraphDigest(payload);
    assert(PublishRepeatedGraphObject(prefix, payload) == slot);
    assert(ReadGraphCache(slot, &bytes) && bytes == payload);
    // Replace a previously selected object with same-length, different
    // bytes. A memo hit still has to choose a collision slot, and deletion
    // must make the first slot available again.
    assert(WriteGraphCache(slot, "xyz"));
    assert(PublishRepeatedGraphObject(prefix, payload) == slot + ".1");
    assert(ReadGraphCache(slot, &bytes) && bytes == "xyz");
    assert(ReadGraphCache(slot + ".1", &bytes) && bytes == payload);
    assert(unlink(slot.c_str()) == 0);
    assert(symlink((slot + ".1").c_str(), slot.c_str()) == 0);
    assert(PublishRepeatedGraphObject(prefix, payload) == slot + ".1");
    assert(unlink(slot.c_str()) == 0);
    assert(PublishRepeatedGraphObject(prefix, payload) == slot);
    // A damaged wrapper around the right payload is not a match either.
    assert(chmod(slot.c_str(), 0600) == 0);
    FILE* damaged = fopen(slot.c_str(), "r+");
    // Skip the length-prefixed magic and the checksum length.
    assert(damaged && fseek(damaged, 8 + 12 + 8, SEEK_SET) == 0);
    assert(fputc('!', damaged) == '!' && fclose(damaged) == 0);
    assert(!ReadGraphCache(slot, &bytes));
    assert(PublishRepeatedGraphObject(prefix, payload) == slot + ".1");
    assert(!ReadGraphCache(slot, &bytes));
    assert(PublishRepeatedGraphObject(prefix, "xyz") ==
           prefix + GraphDigest("xyz"));
    const std::string large(64 * 1024 + 1, 'z');
    assert(ReadGraphCache(PublishRepeatedGraphObject(prefix, large), &bytes) &&
           bytes == large);
  }
  const std::string large_payload(64 * 1024 * 1024 + 1, 'x');
  const std::string large_object =
      PublishGraphObject(base + "-large", large_payload);
  assert(ReadGraphCache(large_object, &bytes) && bytes == large_payload);
  struct stat sealed;
  assert(stat(one.c_str(), &sealed) == 0);
  assert((sealed.st_mode & 07777) == 0400);
  const std::string raw = base + "-raw";
  assert(mkfifo(raw.c_str(), 0600) == 0);
  assert(PublishGraphObject(raw, "shell script", true) != raw);
  // A durability failure must prevent the caller from committing its graph.
  for (bool repeated : {false, true}) {
    auto publish = [&](const std::string& value) {
      return repeated ? PublishRepeatedGraphObject(base + "-pending", value)
                      : PublishGraphObject(base + "-pending", value);
    };
    {
      GraphObjectBatch batch;
      const auto pending = publish("pending");
      assert(unlink(pending.c_str()) == 0);
      bool failed = false;
      try {
        batch.Flush();
      } catch (const BuildError&) {
        failed = true;
      }
      assert(failed);
    }
    const std::string retry = repeated ? "pending" : "recovered";
    assert(ReadGraphCache(publish(retry), &bytes) && bytes == retry);
  }
  std::filesystem::remove_all(directory);
}
