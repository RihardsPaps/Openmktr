// FORK MODIFICATION NOTICE (2026)
// Distinguish directive replacement from raw export state restoration.
// Track individual graph switches independently of default behavior.
// Verify duplicate child and edge names in the resolved graph wire format.
// Check exact emission sizing and graph-cache wire bytes.
// Require obsolete private preparation bytes to miss the current reader.
// Exercise production aggregate source views and trace order.
// Check malformed records and publication changes through the live readers.
// Check actual generation staging charges and release on discard.
// Exercise typed graph ownership and replay through the production preflight.
// Verify that rejected safety projections consume no atom capacity.
// Check dense VPATH IDs and in-place span replacement.
// Check retained VPATH edge bounds and snapshot replacement.
// Test charged nested emission decoding under sidecar pressure.
// Compare bounded evaluation checkpoints and raw mutation invalidation.
// Check scoped inspection restoration after an injected allocation failure.
// Exercise request-sidecar pressure and release through live aliases.
// Check bounded scoped sidecar scans and malformed input refusal.
// Refuse partial reservations before scoped safety memo allocation.
// Check bounded multi-binding scope identity and mutation invalidation.
// Check canonical scope decoding and bounded frozen descriptor reuse.
// Check exact missing-binding atoms for retained safety projections.
// Exercise batch ticket transfer for a single retired typed page.
// Refuse admission-summary scratch under shared draft pressure.
// Check bounded owned launch input acquisition for a real generation.
// Check retained recipe descriptor and pack bindings.
// Check bounded resident generation advice charges and draft refusal.
// Check stored and current scoped arena identities agree.
// Refuse emission records that embed a duplicate rule declaration.
// Check bounded multi-root typed receipt framing and truncation.
// Refuse optional aggregate capture without a writable atom budget.
// Refuse a record-free summary for a staged graph-only owner.
// Refuse typed direct acquisition before undersized root decoding.
// Check shared accepted ownership across raw stores and typed component leases.
// Check pre-allocation capacity refusal for checked capsule payload owners.
// Check stored and current scoped arena identities agree.
// Refuse emission records that embed a duplicate rule declaration.
// Check bounded multi-root typed receipt framing and truncation.
// Round-trip bounded typed owner references without legacy records.
// Check bounded resident worker delta framing and refusal.
// Stream bounded aggregate observations and refuse nested or rejected records.
// Preserve compact trace occurrence order and duplicate negative checks.
// Reject retained aggregate edges with changed target or input order.
// Check snapshot source and launch bindings in retained emission headers.
// Verify nested alternate signal stacks restore their prior owner.
// Check scoped views survive unrelated Var mutations.
// Compare current producer safety with ordinary node inspection.
// Check VPATH provider observations against candidate and catalogue changes.
// Check atomic refusal and grouped replay for prepared components.
// Check frozen arena scope invalidation and copy isolation.
// Check owned semantic atom generations and ordered red/green query traces.
// Check reachable replacement admission without raising ownership limits.
// Check native offset snapshot bounds, selective loading and immutable pages.
// Check typed capsule probes against complete filesystem identity fields.
// Add checked terminal graph capsules and direct Ninja consumer reuse.
// Check non-recording region-scoped filesystem fact validation.
// Check owned resolved records, decoder refusals, and failed index publication.
// Verify immutable preparation view lifetimes and exact streamed/no-write
// saves. Check emission and preparation bounds, exact keys and incomplete
// records. Own invocation state and publish coherent generations with typed
// freshness. Verify owned, C-string and bounded-view filesystem probes across
// mutations. Cover conservative depfile inference and reject ambiguous shell
// commands. Exercise quoted literal arguments and decline shell-dependent
// depfile paths. Round-trip shared Kbuild header ownership without repeating
// absolute paths. Exercise long fixdep lists and reject unsupported dependency
// syntax. Keep scoped index paths alive after releasing the immutable
// transport. Fork modifications are covered by MPL-2.0; see docs/LICENSING.md
// and NOTICE.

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

#include "ninja.h"
#include "capsule_arena.h"
#include "capsule_queries.h"
#include "capsule_snapshot.h"
#include "capsule_worker_delta.h"
#include "session.h"

#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <new>

#if defined(__linux__)
#include <sys/syscall.h>
#endif

#include "alternate_signal_stack.h"
#include "command.h"
#include "emission_cache.h"
#include "eval.h"
#include "file_cache.h"
#include "fileutil.h"
#include "flags.h"
#include "generation.h"
#include "graph_capsule.h"
#include "graph_import.h"
#include "graph_optimization.h"
#include "log.h"
#include "recipe_preparation.h"
#include "recipe_state.h"
#include "regen.h"
#include "resolved_graph.h"
#include "stats.h"
#include "testutil.h"
#include "version.h"
#include "vpath_graph.h"

#if defined(__linux__)
namespace {
enum class GraphIoFault {
  kNone,
  kShortEintr,
  kWrite,
  kClose,
  kRename,
  kRenameDirect
};
struct GraphIoFaultState {
  GraphIoFault fault = GraphIoFault::kNone;
  const char* destination = nullptr;
  const char* prefix = nullptr;
  int fd = -1;
  size_t calls = 0;
  int error = 0;
  char temporary[PATH_MAX] = {};
};
thread_local GraphIoFaultState graph_io_fault;

bool FaultDescriptor(int fd) {
  if (graph_io_fault.fault == GraphIoFault::kNone)
    return false;
  if (graph_io_fault.fd >= 0)
    return fd == graph_io_fault.fd;
  char descriptor[64], path[PATH_MAX];
  snprintf(descriptor, sizeof(descriptor), "/proc/self/fd/%d", fd);
  const ssize_t size =
      syscall(SYS_readlinkat, AT_FDCWD, descriptor, path, sizeof(path));
  const size_t prefix = strlen(graph_io_fault.prefix);
  if (size < 0 || static_cast<size_t>(size) >= sizeof(path) ||
      prefix > sizeof(path) - 7 || size != static_cast<ssize_t>(prefix + 6) ||
      memcmp(path, graph_io_fault.prefix, prefix) != 0)
    return false;
  memcpy(graph_io_fault.temporary, path, size);
  graph_io_fault.temporary[size] = 0;
  graph_io_fault.fd = fd;
  return true;
}
}  // namespace

// Interpose only in this test executable. Unarmed calls, including sanitizer
// runtime operations, pass directly through the same Linux syscall.
extern "C" ssize_t writev(
    int fd,
    const struct iovec* vectors,
    int count) noexcept(noexcept(::writev(fd, vectors, count))) {
  if (FaultDescriptor(fd)) {
    ++graph_io_fault.calls;
    const auto fault = graph_io_fault.fault;
    if (fault == GraphIoFault::kShortEintr || fault == GraphIoFault::kWrite) {
      if (graph_io_fault.calls == 1) {
        assert(count > 0 && count <= 16);
        struct iovec shortened[16];
        size_t budget = vectors[0].iov_len + 2;
        int used = 0;
        for (int i = 0; i < count && budget; ++i) {
          const size_t size = std::min(budget, vectors[i].iov_len);
          shortened[used++] = {vectors[i].iov_base, size};
          budget -= size;
        }
        return syscall(SYS_writev, fd, shortened, used);
      }
      if (graph_io_fault.calls == 2) {
        graph_io_fault.error = errno = EINTR;
        return -1;
      }
      if (fault == GraphIoFault::kWrite) {
        graph_io_fault.error = errno = ENOSPC;
        return -1;
      }
    }
  }
  return syscall(SYS_writev, fd, vectors, count);
}

extern "C" int close(int fd) noexcept(noexcept(::close(fd))) {
  const bool fail = graph_io_fault.fault == GraphIoFault::kClose &&
                    graph_io_fault.fd >= 0 && graph_io_fault.fd == fd;
  const int result = syscall(SYS_close, fd);
  if (fail) {
    graph_io_fault.error = errno = EIO;
    return -1;
  }
  return result;
}

extern "C" int rename(const char* from,
                      const char* to) noexcept(noexcept(::rename(from, to))) {
  if (graph_io_fault.fault == GraphIoFault::kRenameDirect &&
      strcmp(to, graph_io_fault.destination) == 0) {
    graph_io_fault.error = errno = EIO;
    return -1;
  }
  if (graph_io_fault.fault == GraphIoFault::kRename && graph_io_fault.fd >= 0 &&
      strcmp(to, graph_io_fault.destination) == 0 &&
      strcmp(from, graph_io_fault.temporary) == 0) {
    graph_io_fault.error = errno = EIO;
    return -1;
  }
  return syscall(SYS_renameat, AT_FDCWD, from, AT_FDCWD, to);
}
#endif

namespace {

#if defined(__linux__)
class ScopedGraphIoFault {
 public:
  ScopedGraphIoFault(GraphIoFault fault, const std::string& destination)
      : destination_(destination), prefix_(destination + ".tmp.") {
    assert(graph_io_fault.fault == GraphIoFault::kNone);
    graph_io_fault.fault = fault;
    graph_io_fault.destination = destination_.c_str();
    graph_io_fault.prefix = prefix_.c_str();
  }
  ~ScopedGraphIoFault() { graph_io_fault = {}; }

 private:
  std::string destination_, prefix_;
};
#endif

std::string ReadTestBytes(const std::string& path);

class CapsuleTestSource : public capsule_arena::ComponentSnapshot::Source {
 public:
  explicit CapsuleTestSource(const std::pmr::string* bytes) : bytes_(bytes) {}
  size_t size() const override { return bytes_->size(); }
  bool Read(char* output, size_t size) override {
    if (size != bytes_->size())
      return false;
    std::memcpy(output, bytes_->data(), size);
    return true;
  }

 private:
  const std::pmr::string* bytes_;
};

void TestGraphCapsuleRecord(bool direct_fixture = false) {
  graph_capsule::Record packet;
  packet.key = "query";
  packet.incoming_scope = packet.effective_scope = "scope";
  graph_capsule::Producer root, leaf;
  root.names = {"root.cap", "root.cap", "", ""};
  root.flags = "10000000000000";
  root.scope = "scope";
  root.key = "query";
  root.result_identity = "result";
  root.line = root.rule_line = "0";
  root.output_kind = "regular";
  root.inputs[0] = {"source"};
  root.preparation = "prepared";
  root.emission = "fragment";
  leaf.names = {"source", "source", "", ""};
  leaf.flags = "00000000000000";
  leaf.scope = "scope";
  leaf.key = "source query";
  leaf.result_identity = "source result";
  leaf.line = leaf.rule_line = "0";
  leaf.output_kind = "regular";
  leaf.leaf = true;
  resolved_graph::ChildQuery query;
  query.raw = query.query = query.edge = query.producer = "source";
  query.parent = "root.cap";
  query.context = "scope";
  query.interface = "interface";
  std::string request;
  AppendGraphString("0", &request);
  AppendGraphString("0", &request);
  query.AppendTo(&request);
  root.operations.push_back(
      {graph_capsule::Operation::Kind::kChild, "1", request});
  packet.producers = {root, leaf};
  packet.preparation_order = {0};
  const std::string encoded = packet.Encode();
  graph_capsule::Record decoded;
  assert(graph_capsule::Record::Decode(encoded, &decoded));
  assert(decoded.Encode() == encoded);
  for (size_t length = 0; length < encoded.size(); ++length)
    assert(!graph_capsule::Record::Decode(
        std::string_view(encoded).substr(0, length), &decoded));
  assert(!graph_capsule::Record::Decode(encoded + "x", &decoded));
  char temporary[] = "/tmp/omktr-capsule-store-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/index";
  auto contexts = std::make_shared<resolved_graph::ContextTable>();
  {
    graph_capsule::Store store(path, "namespace", "globals", contexts);
    auto foreign = std::make_shared<graph_capsule::ArenaGeneration>();
    assert(!store.FindArena(foreign, {}));
    assert(store.Replace("root.cap", packet));
    assert(store.SummarizeAdmission());
    auto budget = GenerationDraftBudget();
    const size_t remaining = 16 * 1024 * 1024 - budget->retained_bytes();
    auto pressure = budget->Reserve(remaining);
    assert(pressure && pressure->bytes() == remaining);
    assert(!store.SummarizeAdmission());
    pressure.reset();
    assert(store.SummarizeAdmission());
    assert(store.Save());
  }
  {
    using namespace capsule_arena;
    const std::string overlap_path = std::string(temporary) + "/overlap";
    const std::string globals(direct_fixture ? 1024 * 1024 : 65536, 'g');
    {
      graph_capsule::Store writer(overlap_path, "namespace", globals, contexts);
      assert(writer.Replace("root.cap", packet));
      assert(writer.Save());
    }
    auto& request_budget = graph_capsule::Current().snapshot_budget;
    const auto previous_budget = request_budget;
    const auto loads_raw = [&](size_t limit) {
      request_budget = std::make_shared<ComponentSnapshot::Budget>(limit);
      graph_capsule::Store reader(
          overlap_path, "namespace", globals,
          std::make_shared<resolved_graph::ContextTable>());
      return reader.Find("root.cap") == encoded;
    };
    size_t low = 1, high = direct_fixture ? 8 * 1024 * 1024 : 1024 * 1024;
    assert(loads_raw(high));
    while (low < high) {
      const size_t middle = low + (high - low) / 2;
      if (loads_raw(middle))
        high = middle;
      else
        low = middle + 1;
    }
    const size_t limit = low + 1024;
    auto shared = std::make_shared<ComponentSnapshot::Budget>(limit);
    request_budget = shared;
    std::shared_ptr<const ArenaSnapshot> last_alias;
    std::shared_ptr<ComponentSnapshot::Reservation> page_charge;
    if (direct_fixture) {
      g_flags.generate_ninja = true;
      g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
      g_flags.capsule_arena_snapshot = true;
      std::string root, schema, identity, global_name, direct_globals;
      assert(ReadGraphCache(ReadGenerationAdvicePath(".kati_capsules"), &root));
      std::string_view fields(root);
      assert(ConsumeGraphString(&fields, &schema) &&
             schema == "terminal-capsule-store-v2" &&
             ConsumeGraphString(&fields, &identity) &&
             ConsumeGraphString(&fields, &global_name));
      if (!global_name.empty())
        assert(ReadGraphCache(
            std::filesystem::path(ReadGenerationAdvicePath(".kati_capsules"))
                .parent_path()
                .append(global_name)
                .string(),
            &direct_globals));
      assert(!graph_capsule::Store::OpenDirectComponent(
          ".kati_capsules", identity, direct_globals, "all", 1024));
      assert(shared->retained_bytes() == 0);
      auto direct = graph_capsule::Store::OpenDirectComponent(
          ".kati_capsules", identity, direct_globals, "all", limit);
      assert(direct && direct.root.page);
      last_alias = direct.root.page;
      page_charge = direct.root.page_charge.lock();
      direct = {};
      g_flags.generate_ninja = false;
    } else {
      AtomTable::Builder atoms_builder;
      const auto name = atoms_builder.Intern<NameId>("typed");
      const auto scope = atoms_builder.Intern<ScopeId>("scope");
      const auto shape = atoms_builder.Intern<InputListId>("shape");
      auto atoms = atoms_builder.Freeze(1);
      GraphPages::Builder builder(atoms);
      GraphNode node;
      node.names[0] = node.names[1] = name;
      node.scope = scope;
      node.shape = shape;
      assert(builder.AddNode(node));
      auto graph = builder.Freeze();
      ComponentSnapshot::Bundle bundle;
      assert(ComponentSnapshot::Build(*graph, limit, &bundle));
      auto reservation = shared->Reserve(limit);
      assert(reservation && reservation->bytes() == limit);
      auto index = ComponentSnapshot::OpenIndex(
          bundle.index, atoms,
          [&](uint32_t page,
              size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
            if (page >= bundle.pages.size())
              return {};
            return std::make_unique<CapsuleTestSource>(&bundle.pages[page]);
          },
          limit, reservation, limit);
      assert(index && reservation->Reduce(index->owned_bytes()));
      auto typed = index->Open(atoms.get(), name, limit);
      assert(typed.page);
      auto old_budget = graph_capsule::OldOwnerBudget();
      assert(old_budget->retained_bytes() == 0);
      for (size_t revision = 0; revision < 100; ++revision) {
        auto next = index->Open(atoms.get(), name, limit);
        assert(next.page && next.page != typed.page);
        auto ticket = typed.page_charge.lock();
        auto previous = typed.page;
        assert(ticket && ComponentSnapshot::Reservation::TransferAll(
                             &ticket, 1, shared, old_budget));
        typed = std::move(next);
        ticket.reset();
        assert(old_budget->retained_bytes() == previous->bytes_owned());
        previous.reset();
        assert(old_budget->retained_bytes() == 0);
      }
      last_alias = typed.page;
      page_charge = typed.page_charge.lock();
      typed.page.reset();
      typed.page_charge.reset();
      index.reset();
      reservation.reset();
    }
    {
      graph_capsule::Store refused(
          overlap_path, "namespace", globals,
          std::make_shared<resolved_graph::ContextTable>());
      assert(refused.Find("root.cap").empty());
    }
    assert(shared->retained_bytes() > 0);
    assert(page_charge && page_charge->bytes() == last_alias->bytes_owned());
    const size_t page_bytes = page_charge->bytes();
    const size_t accepted_before = shared->retained_bytes();
    auto old = graph_capsule::OldOwnerBudget();
    auto unrelated = std::make_shared<ComponentSnapshot::Budget>(page_bytes);
    assert(old->retained_bytes() == 0);
    assert(!ComponentSnapshot::Reservation::TransferAll(&page_charge, 1,
                                                        unrelated, old));
    auto pressure = old->Reserve(64 * 1024 * 1024);
    assert(pressure && pressure->bytes() == 64 * 1024 * 1024);
    assert(!ComponentSnapshot::Reservation::TransferAll(&page_charge, 1, shared,
                                                        old));
    assert(shared->retained_bytes() == accepted_before);
    pressure.reset();
    assert(ComponentSnapshot::Reservation::TransferAll(&page_charge, 1, shared,
                                                       old));
    assert(shared->retained_bytes() == accepted_before - page_bytes);
    assert(old->retained_bytes() == page_bytes);
    page_charge.reset();
    assert(old->retained_bytes() == page_bytes);
    last_alias.reset();
    assert(old->retained_bytes() == 0);
    assert(shared->retained_bytes() == 0);
    {
      graph_capsule::Store reader(
          overlap_path, "namespace", globals,
          std::make_shared<resolved_graph::ContextTable>());
      assert(reader.Find("root.cap") == encoded);
      assert(shared->retained_bytes() > 0);
    }
    assert(shared->retained_bytes() == 0);
    request_budget = previous_budget;
    {
      BuildSession older_request;
      graph_capsule::Store older(
          overlap_path, "namespace", globals,
          std::make_shared<resolved_graph::ContextTable>());
      assert(older.Find("root.cap") == encoded);
      auto owner_budget = graph_capsule::Current().snapshot_budget;
      assert(owner_budget && owner_budget->retained_bytes() > 0);
      {
        BuildSession newer_request;
        graph_capsule::Store newer(
            overlap_path, "namespace", globals,
            std::make_shared<resolved_graph::ContextTable>());
        assert(newer.Find("root.cap") == encoded);
        assert(graph_capsule::Current().snapshot_budget == owner_budget);
      }
      assert(owner_budget->retained_bytes() > 0);
    }
  }
  const std::string prior = ReadTestBytes(path);
  {
    graph_capsule::Store store(path, "namespace", "globals",
                               std::make_shared<resolved_graph::ContextTable>(),
                               graph_capsule::Store::kLimit, true, 1536);
    assert(store.Find("root.cap").empty());
    assert(ReadTestBytes(path) == prior);
  }
  {
    graph_capsule::Store store(path, "namespace", "globals", contexts);
    assert(store.Find("root.cap") == encoded);
    auto changed = packet;
    changed.key = "changed";
    changed.producers[0].key = "changed";
    assert(store.Replace("root.cap", changed));
#if defined(__linux__)
    ScopedGraphIoFault fault(GraphIoFault::kRename, path);
    assert(!store.Save());
    assert(ReadTestBytes(path) == prior);
#endif
  }
  {
    graph_capsule::Store store(path, "namespace", "globals", contexts);
    assert(store.Find("root.cap") == encoded);
    assert(store.Save());  // The empty reachable snapshot deletes the root.
  }
  {
    graph_capsule::Store store(path, "namespace", "globals", contexts);
    assert(store.Find("root.cap").empty());
  }
  DIR* directory = opendir(temporary);
  assert(directory);
  while (const struct dirent* entry = readdir(directory)) {
    const std::string name(entry->d_name);
    if (name != "." && name != "..")
      assert(unlink((std::string(temporary) + "/" + name).c_str()) == 0);
  }
  assert(closedir(directory) == 0);
  assert(rmdir(temporary) == 0);
  packet.producers[0].operations[0].value = "0";
  assert(!graph_capsule::Record::Decode(packet.Encode(), &decoded));
  packet.producers[0].operations[0].value = "01";
  assert(!graph_capsule::Record::Decode(packet.Encode(), &decoded));
  packet.producers[0].operations[0].value = "1";
  packet.producers[0].operations.push_back(packet.producers[0].operations[0]);
  assert(!graph_capsule::Record::Decode(packet.Encode(), &decoded));
  packet.producers[0].operations.pop_back();
  packet.preparation_order.clear();
  assert(!graph_capsule::Record::Decode(packet.Encode(), &decoded));
}

void TestOffsetRootAdmissionBudget() {
  char temporary[] = "/tmp/omktr-offset-budget-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/index";
  auto values = std::make_shared<resolved_graph::ContextTable>();
  graph_capsule::Record packet;
  AppendGraphString("padding", &packet.key);
  AppendGraphString(std::string(1500, 'x'), &packet.key);
  packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
  graph_capsule::Producer producer;
  producer.names = {"old", "old", "", ""};
  producer.flags = "00000000000000";
  producer.scope = packet.effective_scope;
  producer.key = packet.key;
  producer.result_identity = values->Bind("result");
  producer.line = producer.rule_line = "0";
  producer.output_kind = "regular";
  producer.leaf = true;
  packet.producers.push_back(producer);
  const size_t budget = packet.Encode().size() + values->size_bytes() + 128;
  const bool previous = g_flags.capsule_offset_snapshot;
  g_flags.capsule_offset_snapshot = true;
  {
    graph_capsule::Store writer(path, "namespace", "globals", values, budget);
    assert(writer.values()->BindScope(nullptr) == packet.effective_scope);
    assert(writer.values()->Bind("result") == producer.result_identity);
    assert(writer.Replace("old", packet));
    assert(writer.Save());
  }
  {
    graph_capsule::Store reader(
        path, "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>(), budget);
    assert(reader.Find("old") == packet.Encode());
    assert(reader.OpenRecord("old"));
    assert(reader.Retain("old"));
    auto second = packet;
    second.producers[0].names[0] = second.producers[0].names[1] = "new";
    // Both roots individually fit. Their combined owned bytes do not.
    assert(!reader.Replace("new", second));
    auto smaller = packet;
    smaller.key.clear();
    AppendGraphString("padding", &smaller.key);
    AppendGraphString("small", &smaller.key);
    smaller.producers[0].key = smaller.key;
    assert(reader.Replace("old", smaller));
    // Rejected drafts can fill the transient dictionary without belonging to
    // this root's reachable snapshot. A bounded existing-root repair still
    // fits; an additional owned root remains inadmissible above.
    assert(!reader.values()->Bind(std::string(budget, 'u')).empty());
    assert(reader.Replace("old", smaller));
    assert(reader.Save());
  }
  g_flags.capsule_offset_snapshot = previous;
  DIR* directory = opendir(temporary);
  assert(directory);
  while (const struct dirent* entry = readdir(directory)) {
    const std::string name(entry->d_name);
    if (name != "." && name != "..")
      assert(unlink((std::string(temporary) + "/" + name).c_str()) == 0);
  }
  closedir(directory);
  assert(rmdir(temporary) == 0);
}

void TestCompiledCapsuleFacts() {
  char name[] = "/tmp/omktr-capsule-facts-XXXXXX";
  const int descriptor = mkstemp(name);
  assert(descriptor >= 0);
  close(descriptor);
  const std::string identity = GetFileIdentity(name);
  auto compile = [&](ObservationKind kind, std::vector<std::string> fields) {
    ObservationRecord record{kind, std::move(fields)}, decoded;
    assert(ObservationRecord::Decode(record.Encode(), &decoded));
    return graph_capsule::FactSlot::Compile(
        std::make_shared<const ObservationRecord>(std::move(decoded)), 7);
  };
  auto exact = compile(ObservationKind::Metadata, {name, identity});
  assert(exact && exact->index == 7 && exact->MatchesFilesystem());
  {
    ObservationLog observer(false, false);
    assert(exact->MatchesFilesystem());
    assert(observer.records().empty());
  }
  // The existing canonical formatter is the independent identity authority.
  // Every consumed scalar, including ctime and subsecond fields, must differ.
  std::vector<std::string> fields;
  std::string_view rest(identity);
  while (!rest.empty()) {
    const auto end = rest.find(':');
    fields.emplace_back(rest.substr(0, end));
    if (end == std::string_view::npos)
      break;
    rest.remove_prefix(end + 1);
  }
  assert(fields.size() == 8);
  for (size_t changed = 0; changed < fields.size(); ++changed) {
    std::string altered;
    for (size_t i = 0; i < fields.size(); ++i) {
      if (i)
        altered += ':';
      altered += i == changed ? (fields[i] == "0" ? "1" : "0") : fields[i];
    }
    auto different = compile(ObservationKind::Metadata, {name, altered});
    assert(different && !different->MatchesFilesystem());
  }
  for (const std::string& malformed :
       {"0" + identity, identity + ":0",
        identity.substr(identity.find(':') + 1),
        std::string("18446744073709551616:0:0:0:0:0:0:0"),
        std::string("0:0:0:9223372036854775808:0:0:0:0")})
    assert(!compile(ObservationKind::Metadata, {name, malformed}));
  auto missing = compile(ObservationKind::Metadata, {name, "missing"});
  assert(missing && !missing->MatchesFilesystem());
  unlink(name);
  InvalidateFileObservations();
  assert(missing->MatchesFilesystem());
  assert(symlink("first-target", name) == 0);
  InvalidateFileObservations();
  auto link =
      compile(ObservationKind::Readlink,
              {name, std::to_string(PATH_MAX), "12", "0", "first-target"});
  assert(link && link->MatchesFilesystem());
  {
    ObservationLog observer(false, false);
    assert(link->MatchesFilesystem());
    assert(observer.records().empty());
  }
  unlink(name);
  assert(symlink("other-target", name) == 0);
  InvalidateFileObservations();
  assert(!link->MatchesFilesystem());
  assert(!compile(
      ObservationKind::Readlink,
      {name, std::to_string(PATH_MAX), "-1", std::to_string(EACCES), ""}));
  unlink(name);
}

void TestCapsulePreparationBlocks() {
  RecipePreparationRecord record;
  record.variant = "static-v1";
  record.target = "target";
  record.context = "capsule-full-context-v1";
  record.key = "capsule-full-input-v1";
  record.proof_path = record.owner = record.success = "static-v1";
  AppendGraphString("capsule-full-input-v1", &record.proof);
  std::string command;
  for (const char* value : {"echo yes", "", "", "", "", "", "/bin/sh", "-c"})
    AppendGraphString(value, &command);
  AppendGraphString("0000000", &command);
  AppendGraphString("", &command);
  AppendGraphString("", &command);
  AppendGraphString(std::to_string(static_cast<size_t>(-1)), &command);
  AppendGraphString(command, &record.command);
  for (size_t i = 0; i < 64; ++i)
    record.events.push_back({'i', "a repeated owned name", "", ""});
  resolved_graph::ContextTable values;
  {
    BuildSession isolated;
    struct ExtraService {};
    assert(
        resolved_graph::ContextTable::SessionScopeCapacityBound(1024 * 1024));
    isolated.Get<ExtraService>();
    assert(
        !resolved_graph::ContextTable::SessionScopeCapacityBound(1024 * 1024));
  }
  {
    BuildSession isolated;
    struct Temporary : SessionAllocated<Temporary> {};
    auto* value = new Temporary;
    delete value;
    assert(
        !resolved_graph::ContextTable::SessionScopeCapacityBound(1024 * 1024));
  }
  assert(!values.OwnedCapacityBound(1));
  const auto empty_capacity = values.OwnedCapacityBound(1024 * 1024);
  assert(empty_capacity);
  const std::string sealed =
      graph_capsule::SealPreparation(record.Encode(), &values);
  assert(!sealed.empty());
  const auto filled_capacity = values.OwnedCapacityBound(1024 * 1024);
  assert(filled_capacity && *filled_capacity > *empty_capacity);
  assert(values.RecordCount() == 1);
  auto loaded = std::make_shared<resolved_graph::ContextTable>();
  assert(loaded->Decode(values.Encode()));
  auto open_packet = [&](std::string packet) {
    return graph_capsule::OpenPreparation(loaded->Bind(packet), loaded);
  };
  assert(open_packet(sealed));
  auto obsolete = sealed;
  obsolete.replace(obsolete.find("capsule-preparation-program-v2"),
                   sizeof("capsule-preparation-program-v2") - 1,
                   "capsule-preparation-program-v1");
  assert(!open_packet(obsolete));
  auto fresh = std::make_shared<resolved_graph::ContextTable>();
  const auto fresh_id =
      fresh->Bind(graph_capsule::SealPreparation(record.Encode(), fresh.get()));
  assert(!fresh_id.empty() && !graph_capsule::OpenPreparation(fresh_id, fresh));
  for (size_t length = 0; length < sealed.size(); ++length)
    assert(!open_packet(sealed.substr(0, length)));
  assert(!open_packet(sealed + "x"));
  auto corrupt = sealed;
  corrupt.back() ^= 1;
  assert(!open_packet(corrupt));

  record.events = {{'i', "component-test-uninterned", "", ""},
                   {'i', "component-test-second", "", ""},
                   {'i', "component-test-uninterned", "", ""},
                   {'l', "component-test-uninterned", "", ""},
                   {'p', "component-test-uninterned", "", ""}};
  auto writer = std::make_shared<resolved_graph::ContextTable>();
  const auto pure_id = writer->Bind(
      graph_capsule::SealPreparation(record.Encode(), writer.get()));
  auto owner = std::make_shared<resolved_graph::ContextTable>();
  assert(owner->Decode(writer->Encode()));
  auto pure_handle = graph_capsule::OpenPreparation(pure_id, owner);
  assert(pure_handle);
  assert(!graph_capsule::PreparedConsumerCapacityBound(*pure_handle,
                                                       owner.get(), 1));
  assert(graph_capsule::PreparedConsumerCapacityBound(*pure_handle, owner.get(),
                                                      1024 * 1024));
  assert(!graph_capsule::PreparedConsumerCapacityBound(
      *pure_handle, writer.get(), 1024 * 1024));

  // Use the same typed graph owner as the resolver, including across sessions.
  std::string scope;
  assert(resolved_graph::ScopeIdentity(nullptr, &scope));
  auto make_graph = [&](std::string_view target, std::string_view scope_bytes,
                        std::string_view encoded) {
    using namespace capsule_arena;
    AtomTable::Builder atoms;
    GraphNode node;
    node.names[0] = node.names[1] = atoms.Intern<NameId>(target);
    node.scope = atoms.Intern<ScopeId>(scope_bytes);
    node.shape = atoms.Intern<InputListId>("shape");
    node.preparation = atoms.Intern<PreparedTemplateId>(encoded);
    GraphPages::Builder builder(atoms.Freeze(1));
    assert(builder.AddNode(node));
    auto graph = builder.Freeze();
    assert(graph && graph->RefAt(0));
    return GraphHandle{graph, *graph->RefAt(0)};
  };
  auto open = [](const capsule_arena::GraphHandle& graph) {
    return graph_capsule::OpenTypedPreparedTemplate(
        graph, BuildSession::Current().NewRequestSidecar());
  };
  auto graph = make_graph("target", scope, record.Encode());
  const auto symbols_before = SessionSymbols().size();
  assert(open(graph));
  assert(!open(make_graph("other", scope, record.Encode())));
  auto truncated = record.Encode();
  truncated.pop_back();
  assert(!open(make_graph("target", scope, truncated)));
  for (char kind : {'o', 'e'}) {
    auto unsafe = record;
    unsafe.events.push_back({kind, "artifact", "bytes", "path"});
    assert(!open(make_graph("target", scope, unsafe.Encode())));
  }
  auto foreign = graph;
  ++foreign.ref.generation;
  assert(!open(foreign));
  assert(SessionSymbols().size() == symbols_before);
  Evaluator evaluator;
  const auto epoch = evaluator.recipe_snapshot_epoch();
  graph_capsule::ComponentSafetySummary safe{2, 0, 0, epoch,
                                             FilesystemObservationEpoch()};
  graph_capsule::ComponentSafetySummary another{3, 0, 0, epoch,
                                                FilesystemObservationEpoch()};
  assert(graph_capsule::MergeComponentSafety(&safe, another));
  assert(safe.safe == 5 &&
         graph_capsule::ComponentSafetyAllowsReplay(safe, &evaluator));
  auto invalid = another;
  invalid.effect_epoch++;
  assert(!graph_capsule::MergeComponentSafety(&safe, invalid));
  assert(safe.safe == 5);
  invalid = another;
  invalid.safe = UINT64_MAX;
  assert(!graph_capsule::MergeComponentSafety(&safe, invalid));
  assert(safe.safe == 5);
  auto unknown = safe;
  unknown.unknown = 1;
  assert(!graph_capsule::ComponentSafetyAllowsReplay(unknown, &evaluator));
  auto unsafe = safe;
  unsafe.unsafe = 1;
  assert(!graph_capsule::ComponentSafetyAllowsReplay(unsafe, &evaluator));
  {
    std::vector<Value*> commands{Value::NewLiteral("echo pure")};
    auto expected = std::make_shared<
        std::pmr::vector<graph_capsule::ReplayExpressionIdentity>>();
    const auto& loc = commands.front()->Location();
    expected->emplace_back(loc.filename ? loc.filename : "", loc.lineno,
                           commands.front()->IncrementalIdentity());
    graph_capsule::ProducerReplayInput one;
    one.prepared = open(graph);
    one.output = one.lexical_name = "target";
    one.lexical_output = Intern("target");
    one.inputs_validated = true;
    one.commands = &commands;
    one.expected_commands = expected;
    auto plan =
        [&](const std::pmr::vector<graph_capsule::ProducerReplayInput>& inputs,
            const capsule_arena::GraphHandle& source, bool current = true) {
          return graph_capsule::PreflightPreparedReplay(
              inputs, source.owner, 1, &evaluator, epoch, safe.effect_epoch,
              [current] { return current; });
        };
    // No earlier operation can escape a later producer refusal.
    auto invalid = one;
    invalid.inputs_validated = false;
    assert(!plan({one, invalid}, graph));
    invalid = one;
    invalid.prepared = open(make_graph("target", scope, record.Encode()));
    assert(invalid.prepared && !plan({one, invalid}, graph));
    invalid = one;
    invalid.lexical_name = "other";
    assert(!plan({one, invalid}, graph));
    invalid = one;
    invalid.output = "other";
    assert(!plan({one, invalid}, graph));
    const auto scoped = make_graph("target", "nonempty-scope", record.Encode());
    invalid = one;
    invalid.prepared = open(scoped);
    assert(invalid.prepared && !plan({invalid}, scoped));
    assert(!plan({one}, graph, false));
    assert(!graph_capsule::PreflightPreparedReplay(
        {one}, graph.owner, 1, &evaluator, epoch + 1, safe.effect_epoch,
        [] { return true; }));
    assert(!graph_capsule::PreflightPreparedReplay(
        {one}, graph.owner, 1, &evaluator, epoch, safe.effect_epoch + 1,
        [] { return true; }));
    assert(
        !plan(std::pmr::vector<graph_capsule::ProducerReplayInput>(8193, one),
              graph));
    auto big = record;
    big.events.assign(8192, {'i', "component-test-uninterned", "", ""});
    const auto large = make_graph("target", scope, big.Encode());
    auto many = one;
    many.prepared = open(large);
    assert(many.prepared &&
           !plan(std::pmr::vector<graph_capsule::ProducerReplayInput>(25, many),
                 large));
    {
      ObservationLog observer(false, false);
      assert(!graph_capsule::ComponentSafetyAllowsReplay(safe, &evaluator));
      assert(!plan({one}, graph));
    }
    auto accepted = plan({one, one}, graph);
    assert(accepted && !FindSymbol("component-test-uninterned").IsValid());
    assert(graph_capsule::ApplyPreparedReplay(accepted, graph.owner, 1,
                                              &evaluator));
    assert(FindSymbol("component-test-uninterned").IsValid());
    assert(FindSymbol("component-test-uninterned").val() <
           FindSymbol("component-test-second").val());
  }
  graph_capsule::PreparedTemplateHandle retained;
  graph_capsule::PreparedReplayHandle stale_plan;
  auto stale_owner = graph.owner;
  int stale_checks = 0;
  {
    BuildSession origin;
    retained = open(graph);
    assert(retained);
  }
  {
    BuildSession request;
    Evaluator fresh;
    std::vector<Value*> commands{Value::NewLiteral("echo pure")};
    assert(commands[0]->ExistingIncrementalIdentity().empty());
    const auto identity = commands[0]->IncrementalIdentity();
    assert(!identity.empty() &&
           commands[0]->ExistingIncrementalIdentity() == identity);
    graph_capsule::ProducerReplayInput input;
    input.prepared = retained;
    input.inputs_validated = true;
    input.output = input.lexical_name = "target";
    input.commands = &commands;
    auto expected = std::make_shared<
        std::pmr::vector<graph_capsule::ReplayExpressionIdentity>>();
    expected->push_back({commands[0]->Location().filename
                             ? commands[0]->Location().filename
                             : "",
                         commands[0]->Location().lineno,
                         std::string(commands[0]->IncrementalIdentity())});
    input.expected_commands = expected;
    input.lexical_output = Intern("target");
    auto demand_owner = graph.owner;
    bool demand_current = true;
    const Symbol diagnostic = Intern("REPLAY_META_DIAGNOSTIC");
    const Symbol shell_flags = Intern(".SHELLFLAGS");
    Loc metadata_loc("replay-metadata.mk", 1);
    for (int kind = 0; kind != 4; ++kind) {
      Var* binding =
          kind == 3 ? static_cast<Var*>(new RecursiveVar(
                          Value::NewLiteral("value"), VarOrigin::FILE, nullptr,
                          metadata_loc, "value"))
                    : static_cast<Var*>(new SimpleVar("value", VarOrigin::FILE,
                                                      nullptr, metadata_loc));
      if (kind == 0)
        binding->SetDeprecated(" deprecated");
      else if (kind == 1)
        binding->SetObsolete(" obsolete");
      else if (kind == 2)
        binding->SetVisibilityPrefix({"restricted/"}, diagnostic.c_str());
      else
        binding->SetSelfReferential();
      diagnostic.SetGlobalVar(binding);
      shell_flags.SetGlobalVar(new RecursiveVar(
          ParseExpr(&metadata_loc, "$(REPLAY_META_DIAGNOSTIC)"),
          VarOrigin::FILE, nullptr, metadata_loc, "$(REPLAY_META_DIAGNOSTIC)"));
      bool pure = true;
      graph_capsule::CurrentProducerSafety(
          commands, nullptr, input.lexical_output, false, false, &fresh, &pure);
      assert(!pure);
      assert(!FindSymbol("component-test-uninterned").IsValid());
    }
    shell_flags.SetGlobalVar(
        new SimpleVar("-c", VarOrigin::FILE, nullptr, metadata_loc));
    const uint64_t effect_epoch = FilesystemObservationEpoch();
    Loc loc("producer-replay.mk", 1);
    std::vector<Value*> dynamic{ParseExpr(&loc, "$(shell echo dynamic)")};
    input.commands = &dynamic;
    auto dynamic_expected = std::make_shared<
        std::pmr::vector<graph_capsule::ReplayExpressionIdentity>>();
    dynamic_expected->push_back(
        {dynamic[0]->Location().filename ? dynamic[0]->Location().filename : "",
         dynamic[0]->Location().lineno,
         std::string(dynamic[0]->IncrementalIdentity())});
    input.expected_commands = dynamic_expected;
    input.has_actual_inputs = true;
    assert(graph_capsule::CurrentProducerSafety(
               dynamic, nullptr, input.lexical_output, true, false, &fresh) ==
           graph_capsule::ProducerSafety::kSafe);
    assert(!graph_capsule::PreflightPreparedReplay(
        {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] { return demand_current; }));
    assert(!FindSymbol("component-test-uninterned").IsValid());
    input.commands = &commands;
    input.expected_commands = dynamic_expected;
    input.has_actual_inputs = false;
    assert(!graph_capsule::PreflightPreparedReplay(
        {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] { return demand_current; }));
    input.expected_commands = expected;
    for (const char* special : {"MAKE", "MAKEOVERRIDES"}) {
      for (const char* expression : {"$(.KATI_SYMBOLS)", "$(shell echo bad)"}) {
        const Symbol symbol = Intern(special);
        symbol.SetGlobalVar(new RecursiveVar(
            ParseExpr(&metadata_loc, expression), VarOrigin::FILE, nullptr,
            metadata_loc, expression));
        assert(!graph_capsule::PreflightPreparedReplay(
            {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
            effect_epoch, [&] { return demand_current; }));
        assert(!FindSymbol("component-test-uninterned").IsValid());
      }
      Intern(special).SetGlobalVar(
          new SimpleVar("safe", VarOrigin::FILE, nullptr, metadata_loc));
    }
    Vars nonempty_scope;
    input.scope = &nonempty_scope;
    assert(!graph_capsule::PreflightPreparedReplay(
        {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] { return demand_current; }));
    input.scope = nullptr;
    auto plan = graph_capsule::PreflightPreparedReplay(
        {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] { return demand_current; });
    stale_plan = graph_capsule::PreflightPreparedReplay(
        {input}, stale_owner, 9, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] {
          ++stale_checks;
          return true;
        });
    assert(plan && stale_plan &&
           !FindSymbol("component-test-uninterned").IsValid());
    auto names =
        graph_capsule::CertifyValueOnlyNames(plan, demand_owner, 7, &fresh);
    assert(names && graph_capsule::ValidateValueOnlyNames(names, &fresh));
    assert(
        graph_capsule::ValidatePreparedReplay(plan, demand_owner, 7, &fresh));
    assert(!FindSymbol("component-test-uninterned").IsValid());
    auto other_owner = std::make_shared<int>(1);
    assert(!graph_capsule::ApplyPreparedReplay(plan, other_owner, 7, &fresh));
    demand_current = false;
    assert(!graph_capsule::ValidateValueOnlyNames(names, &fresh));
    assert(
        !graph_capsule::ValidatePreparedReplay(plan, demand_owner, 7, &fresh));
    assert(!graph_capsule::ApplyPreparedReplay(plan, demand_owner, 7, &fresh));
    assert(!FindSymbol("component-test-uninterned").IsValid());
    demand_current = true;
    auto scope_change = graph_capsule::PreflightPreparedReplay(
        {input}, demand_owner, 7, &fresh, fresh.recipe_snapshot_epoch(),
        effect_epoch, [&] {
          if (!demand_current)
            fresh.set_current_scope(&nonempty_scope);
          return true;
        });
    assert(scope_change);
    demand_current = false;
    assert(!graph_capsule::ApplyPreparedReplay(scope_change, demand_owner, 7,
                                               &fresh));
    fresh.set_current_scope(nullptr);
    demand_current = true;
    assert(!graph_capsule::ApplyPreparedReplay(plan, demand_owner, 8, &fresh));
    g_flags.warn_undefined_variables = true;
    assert(!graph_capsule::ApplyPreparedReplay(plan, demand_owner, 7, &fresh));
    g_flags.warn_undefined_variables = false;
    assert(graph_capsule::ApplyPreparedReplay(plan, demand_owner, 7, &fresh));
    assert(FindSymbol("component-test-uninterned").IsValid());
    assert(!FindSymbol("component-test-not-provided").IsValid());
    assert(!graph_capsule::ValidateValueOnlyNames(names, &fresh));
    assert(!graph_capsule::ApplyPreparedReplay(plan, demand_owner, 7, &fresh));
    assert(
        !graph_capsule::ValidatePreparedReplay(plan, demand_owner, 7, &fresh));
  }
  {
    BuildSession later;
    Evaluator fresh;
    const int before = stale_checks;
    assert(!graph_capsule::ApplyPreparedReplay(stale_plan, stale_owner, 9,
                                               &fresh));
    assert(stale_checks == before);
  }
  {
    BuildSession same_session;
    alignas(Evaluator) unsigned char storage[sizeof(Evaluator)];
    auto* first = new (storage) Evaluator();
    std::vector<Value*> commands{Value::NewLiteral("echo pure")};
    auto expected = std::make_shared<
        std::pmr::vector<graph_capsule::ReplayExpressionIdentity>>();
    expected->push_back({commands[0]->Location().filename
                             ? commands[0]->Location().filename
                             : "",
                         commands[0]->Location().lineno,
                         std::string(commands[0]->IncrementalIdentity())});
    graph_capsule::ProducerReplayInput input;
    input.prepared = retained;
    input.inputs_validated = true;
    input.output = input.lexical_name = "target";
    input.commands = &commands;
    input.expected_commands = expected;
    input.lexical_output = Intern("target");
    auto demand = graph.owner;
    int calls = 0;
    auto old = graph_capsule::PreflightPreparedReplay(
        {input}, demand, 1, first, first->recipe_snapshot_epoch(),
        FilesystemObservationEpoch(), [&] {
          ++calls;
          return true;
        });
    assert(old);
    first->~Evaluator();
    auto* second = new (storage) Evaluator();
    const int before = calls;
    assert(!graph_capsule::ApplyPreparedReplay(old, demand, 1, second));
    assert(calls == before);
    second->~Evaluator();
  }
}

void TestCurrentProducerSafety() {
  BuildSession session;
  Evaluator evaluator;
  DepNode node(Intern("producer-safety"), false, false);
  node.lexical_output = node.output;
  Loc loc("producer-safety.mk", 1);
  auto& globals = graph_capsule::Current().global_definitions;
  globals["projection-sentinel"] = "unchanged";
  std::string global_bytes;
  std::map<std::string, std::string, std::less<>> definitions;
  definitions["caller-sentinel"] = "unchanged";
  const bool projected = graph_capsule::CurrentGlobalProjection(
      &evaluator, &global_bytes, &definitions);
  assert(globals.at("projection-sentinel") == "unchanged");
  if (!projected)
    assert(definitions.at("caller-sentinel") == "unchanged");
  for (const char* expression :
       {"echo pure", "$(.VARIABLES)", "$(shell echo dynamic)",
        "$(KATI_deprecated_var NAME)"}) {
    node.cmds = {ParseExpr(&loc, expression)};
    for (bool input : {false, true}) {
      node.actual_inputs.clear();
      if (input)
        node.actual_inputs.push_back(Intern("producer-input"));
      for (bool export_all : {false, true}) {
        node.export_all_variables = export_all;
        const bool ordinary = graph_capsule::FrontendSafe(node, &evaluator);
        bool pure_replay = false;
        const auto producer = graph_capsule::CurrentProducerSafety(
            node.cmds, node.rule_vars, node.lexical_output, input, export_all,
            &evaluator, &pure_replay);
        if (std::string_view(expression) == "echo pure")
          assert(pure_replay == ordinary);
        else
          assert(!pure_replay);
        assert(producer != graph_capsule::ProducerSafety::kUnknown);
        assert((producer == graph_capsule::ProducerSafety::kSafe) == ordinary);
      }
    }
  }
  {
    Vars original;
    Vars scoped;
    scoped.emplace(Intern("scope-inspection-binding"),
                   new SimpleVar("value", VarOrigin::FILE, nullptr, loc));
    evaluator.set_current_scope(&original);
    node.cmds = {ParseExpr(&loc, "echo pure")};
    graph_capsule::ScopedSafetyMemo memo;
    const bool expected = graph_capsule::CurrentScopedPureSafety(
        node.cmds, &scoped, node.lexical_output, false, &evaluator, {}, &memo);
    assert(evaluator.current_scope() == &original);
    assert(setenv("OMKTR_TEST_SCOPED_INSPECTION_ALLOCATION", "1", 1) == 0);
    const bool allowed = graph_capsule::CurrentScopedPureSafety(
        node.cmds, &scoped, node.lexical_output, false, &evaluator, {}, &memo);
    assert(!getenv("OMKTR_TEST_SCOPED_INSPECTION_ALLOCATION"));
    assert(allowed == expected && evaluator.current_scope() == &original);
    evaluator.set_current_scope(nullptr);
  }
  assert(graph_capsule::CurrentProducerSafety(node.cmds, nullptr, Symbol{},
                                              false, false, &evaluator) ==
         graph_capsule::ProducerSafety::kUnknown);
  const Symbol lazy = Intern("safety-lazy-binding");
  int restorations = 0;
  lazy.SetLazyGlobalVar(VarOrigin::FILE, [&] {
    ++restorations;
    return new SimpleVar("restored", VarOrigin::FILE, nullptr, loc);
  });
  node.cmds = {ParseExpr(&loc, "$(safety-lazy-binding)")};
  bool pure = true;
  assert(graph_capsule::CurrentProducerSafety(
             node.cmds, nullptr, node.lexical_output, false, false, &evaluator,
             &pure) == graph_capsule::ProducerSafety::kUnsafe);
  assert(!pure && restorations == 0 && !lazy.PeekMaterializedGlobalVar());
  lazy.SetGlobalVar(new SimpleVar("pure", VarOrigin::FILE, nullptr, loc));
  assert(restorations == 1);
  assert(graph_capsule::CurrentProducerSafety(
             node.cmds, nullptr, node.lexical_output, false, false, &evaluator,
             &pure) == graph_capsule::ProducerSafety::kSafe);
  assert(pure);
}

void TestVpathGraphOwner() {
  using vpath_graph::Graph;
  using vpath_graph::Owner;
  const Graph::Edge boundary(Graph::kSlots - 1, Graph::kSlots - 1, true);
  assert(boundary.lexical() == Graph::kSlots - 1);
  assert(boundary.selected() == Graph::kSlots - 1);
  assert(boundary.source());
  assert(!Graph::Edge(0, Graph::kSlots - 1, false).source());

  auto stage = [](Graph& draft, std::string_view target, uint32_t count,
                  bool source) {
    const auto output = draft.Bind(target);
    const auto parent = draft.Bind("parent");
    const auto lexical = draft.Bind("input");
    const auto selected = draft.Bind("provider/input");
    assert(output < Graph::kSlots && parent < Graph::kSlots &&
           lexical < Graph::kSlots && selected < Graph::kSlots);
    std::fill_n(draft.edges, count, Graph::Edge(lexical, selected, source));
    draft.nodes[output].parent = parent;
    draft.nodes[output].count = count;
    draft.size = count;
    draft.components = 1;
  };
  const auto budget = graph_capsule::AcceptedBudget();
  const size_t before = budget->retained_bytes();
  {
    Owner base;
    {
      Owner draft;
      draft.Prepare();
      assert(draft.get());
      stage(*draft.get(), "old", Graph::kEdges, false);
      base.Commit(draft);
      assert(base.get() && base.get() != draft.get());
      assert(budget->retained_bytes() == before + 2 * sizeof(Graph));
    }
    assert(budget->retained_bytes() == before + sizeof(Graph));
    assert(base.get()->Name(base.get()->Find("old")) == "old");
    assert(base.get()->size == Graph::kEdges);

    {
      Owner draft;
      draft.Prepare();
      assert(draft.get());
      stage(*draft.get(), "new", 2, false);
      base.Commit(draft);
      assert(base.get()->names == 4 && base.get()->size == 2);
    }
    {
      Owner draft;
      draft.Prepare();
      assert(draft.get());
      draft.get()->Bind("input");
      stage(*draft.get(), "new", 1, true);
      base.Commit(draft);
    }
    const Graph& graph = *base.get();
    assert(graph.names == 4 && graph.size == 2 && graph.components == 1);
    assert(graph.Find("old") == Graph::kSlots);
    const auto& span = graph.nodes[graph.Find("new")];
    assert(span.count == 1 && graph.Name(span.parent) == "parent");
    const auto& edge = graph.edges[span.first];
    assert(graph.Name(edge.lexical()) == "input");
    assert(graph.Name(edge.selected()) == "provider/input");
    assert(edge.source());
  }
  assert(budget->retained_bytes() == before);
}

void TestVpathProviderObservation() {
  char directory[] = "/tmp/omktr-vpath-provider-XXXXXX";
  assert(mkdtemp(directory));
  const std::string first = std::string(directory) + "/first";
  const std::string second = std::string(directory) + "/second";
  assert(mkdir(first.c_str(), 0700) == 0);
  assert(mkdir(second.c_str(), 0700) == 0);
  const std::string name = "vpath-provider-test-" + std::to_string(getpid());
  const std::string later = second + "/" + name;
  const std::string earlier = first + "/" + name;
  {
    std::ofstream out(later);
    out << "later";
  }
  Evaluator evaluator;
  evaluator.SetVpath("%", first + ":" + second);
  ObservationRecord provider;
  bool found = false;
  {
    ObservationLog observations(false, false);
    assert(evaluator.ResolveVpath(Intern(name)) == later);
    for (const auto& record : observations.records())
      if (record.kind == ObservationKind::Provider) {
        provider = record;
        found = true;
      }
  }
  assert(found && evaluator.ProviderObservationCurrent(provider));
  ObservationRecord current;
  assert(
      evaluator.CurrentProviderObservation(name, provider.fields[1], &current));
  assert(current.fields == provider.fields);
  assert(
      !evaluator.CurrentProviderObservation(name, "wrong-context", &current));
  ScopedFileObservations enclosing;
  assert(!Exists(earlier));
  {
    std::ofstream out(earlier);
    out << "earlier";
  }
  assert(!evaluator.ProviderObservationCurrent(provider));
  assert(
      evaluator.CurrentProviderObservation(name, provider.fields[1], &current));
  assert(current.fields[2] == earlier && current.fields != provider.fields);
  assert(unlink(earlier.c_str()) == 0);
  assert(evaluator.ProviderObservationCurrent(provider));
  evaluator.SetVpath("%", second + ":" + first);
  assert(!evaluator.ProviderObservationCurrent(provider));
  const std::string too_long(PATH_MAX, 'x');
  assert(!evaluator.CurrentProviderObservation(
      too_long, ObservationResolutionContext(too_long), &current));
  const std::string embedded_nul("bad\0name", 8);
  assert(!evaluator.CurrentProviderObservation(
      embedded_nul, ObservationResolutionContext(embedded_nul), &current));
  evaluator.SetVpath("%", too_long);
  assert(!evaluator.CurrentProviderObservation(name, provider.fields[1],
                                               &current));
  assert(unlink(later.c_str()) == 0);
  assert(rmdir(first.c_str()) == 0);
  assert(rmdir(second.c_str()) == 0);
  assert(rmdir(directory) == 0);
}

void TestAutomaticPreludeProjection() {
  BuildSession session;
  Evaluator evaluator;
  const Symbol percent = Intern("%");
  percent.SetGlobalVar(new SimpleVar("user", VarOrigin::FILE, nullptr, Loc()));
  assert(!graph_capsule::AutomaticPreludeAvailable());
  percent.SetGlobalVar(Var::Undefined());
  assert(graph_capsule::AutomaticPreludeAvailable());
  std::string before;
  std::map<std::string, std::string, std::less<>> definitions_before;
  const char* original_r = getenv("r");
  const bool had_r = original_r != nullptr;
  const std::string saved_r = original_r ? original_r : "";
  assert(unsetenv("r") == 0);
  char cwd[PATH_MAX];
  assert(getcwd(cwd, sizeof(cwd)));
  std::string predicted, after_r;
  std::map<std::string, std::string, std::less<>> predicted_definitions,
      after_r_definitions;
  assert(graph_capsule::CurrentGlobalProjection(
      &evaluator, &predicted, &predicted_definitions, nullptr, cwd));
  assert(getenv("r") == nullptr);
  assert(setenv("r", cwd, 1) == 0);
  assert(graph_capsule::CurrentGlobalProjection(
      &evaluator, &after_r, &after_r_definitions, nullptr, cwd));
  assert(predicted == after_r && predicted_definitions == after_r_definitions);
  assert(setenv("r", "unexpected", 1) == 0);
  std::string wrong_r;
  assert(!graph_capsule::CurrentGlobalProjection(
      &evaluator, &wrong_r, &after_r_definitions, nullptr, cwd));
  if (had_r)
    assert(setenv("r", saved_r.c_str(), 1) == 0);
  else
    assert(unsetenv("r") == 0);
  assert(graph_capsule::CurrentGlobalProjection(&evaluator, &before,
                                                &definitions_before));
  {
    CommandEvaluator command_evaluator(&evaluator);
    std::string after;
    std::map<std::string, std::string, std::less<>> definitions_after;
    assert(graph_capsule::CurrentGlobalProjection(
        &evaluator, &after, &definitions_after, &command_evaluator));
    assert(before == after && definitions_before == definitions_after);
    Evaluator other;
    std::string wrong;
    assert(!graph_capsule::CurrentGlobalProjection(
        &other, &wrong, &definitions_after, &command_evaluator));
    percent.SetGlobalVar(
        new SimpleVar("mutation", VarOrigin::FILE, nullptr, Loc()));
    std::string changed;
    assert(!graph_capsule::CurrentGlobalProjection(
        &evaluator, &changed, &definitions_after, &command_evaluator));
  }
}

void TestAlternateSignalStack() {
  stack_t initial = {};
  assert(sigaltstack(nullptr, &initial) == 0);
  for (int i = 0; i < 8; ++i) {
    AlternateSignalStack outer;
    assert(outer.allocated() && outer.installed());
    stack_t outer_state = {};
    assert(sigaltstack(nullptr, &outer_state) == 0);
    {
      AlternateSignalStack inner;
      assert(inner.allocated() && inner.installed());
      stack_t inner_state = {};
      assert(sigaltstack(nullptr, &inner_state) == 0);
      assert(inner_state.ss_sp != outer_state.ss_sp);
    }
    stack_t restored_outer = {};
    assert(sigaltstack(nullptr, &restored_outer) == 0);
    assert(restored_outer.ss_sp == outer_state.ss_sp);
    assert(restored_outer.ss_size == outer_state.ss_size);
  }
  stack_t restored = {};
  assert(sigaltstack(nullptr, &restored) == 0);
  assert(restored.ss_flags == initial.ss_flags);
  if (!(initial.ss_flags & SS_DISABLE)) {
    assert(restored.ss_sp == initial.ss_sp);
    assert(restored.ss_size == initial.ss_size);
  }
}

void TestVpathProofPublicationRefusal() {
  char directory[] = "/tmp/omktr-vpath-proof-XXXXXX";
  assert(mkdtemp(directory));
  {
    BuildSession request;
    g_flags.generate_ninja = true;
    g_flags.ninja_dir = directory;
    const std::string path = std::string(directory) + "/batch";
    std::shared_ptr<const ObservationBlock> reads;
    {
      ObservationLog log(false, false);
      assert(!Exists(path));
      reads = log.block();
    }
    assert(reads && reads->records == 1);
    const uint64_t epoch = FilesystemObservationEpoch();
    assert(!RecordVpathObservationProof(*reads, epoch + 1));
    auto deep = reads;
    for (size_t i = 0; i < ObservationBlock::kDepthLimit; ++i) {
      auto parent = std::make_shared<ObservationBlock>();
      parent->items.push_back({{}, deep});
      deep = parent;
    }
    assert(!RecordVpathObservationProof(*deep, epoch));
    RecordVpathExists(path, false, ENOENT);
    {
      std::ofstream out(path);
      out << "changed";
    }
    assert(!RecordVpathObservationProof(*reads, epoch));
    std::shared_ptr<const ObservationBlock> conflicting;
    {
      ObservationLog log(false, false);
      assert(Exists(path));
      conflicting = log.block();
    }
    assert(conflicting && !RecordVpathObservationProof(*conflicting, epoch));
    assert(unlink(path.c_str()) == 0);
    assert(RecordVpathObservationProof(*reads, epoch));
    assert(PublishVpathRegenProof());
    assert(unlink((GetNinjaStampFilename() + ".vpath").c_str()) == 0);
  }
  {
    BuildSession request;
    g_flags.generate_ninja = true;
    g_flags.ninja_dir = directory;
    const std::string missing = std::string(directory) + "/missing";
    RecordVpathExists(missing, false, ENOENT);
    const std::string proof = GetNinjaStampFilename() + ".vpath";
    // Renaming a regular temporary proof over a directory must fail even when
    // the test runs as root; the ordinary stamp must then demand evaluation.
    assert(mkdir(proof.c_str(), 0700) == 0);
    assert(!PublishVpathRegenProof());
    assert(MakefileCacheManager::Get().requires_evaluation());
    assert(rmdir(proof.c_str()) == 0);
  }
#if defined(__linux__)
  {
    BuildSession request;
    g_flags.generate_ninja = true;
    g_flags.ninja_dir = directory;
    const std::string proof = GetNinjaStampFilename() + ".vpath";
    RecordVpathExists(std::string(directory) + "/missing", false, ENOENT);
    assert(PublishVpathRegenProof());
    const std::string prior = ReadTestBytes(proof);
    RecordVpathExists(std::string(directory) + "/other", false, ENOENT);
    {
      ScopedGraphIoFault fault(GraphIoFault::kRenameDirect, proof);
      assert(!PublishVpathRegenProof());
    }
    assert(MakefileCacheManager::Get().requires_evaluation());
    assert(ReadTestBytes(proof) == prior);
    assert(unlink(proof.c_str()) == 0);
  }
#endif
  {
    BuildSession request;
    g_flags.generate_ninja = true;
    g_flags.ninja_dir = directory;
    RecordVpathExists(std::string(directory) + "/unknown", false, EACCES);
    assert(!PublishVpathRegenProof());
    assert(MakefileCacheManager::Get().requires_evaluation());
  }
  assert(rmdir(directory) == 0);
}

void TestCanonicalEmission() {
  {
    BuildSession session;
    g_flags.generate_ninja = true;
    Evaluator evaluator;
    assert(evaluator.exports().empty());
    Intern("MAKE").SetGlobalVar(
        new SimpleVar("make-tool", VarOrigin::FILE, nullptr, Loc()));
    Intern("MAKEFLAGS")
        .SetGlobalVar(new SimpleVar("-k", VarOrigin::FILE, nullptr, Loc()));
    Intern("MAKEOVERRIDES")
        .SetGlobalVar(new SimpleVar("", VarOrigin::FILE, nullptr, Loc()));
    char directory[] = "/tmp/omktr-env-proof-XXXXXX";
    char cwd[PATH_MAX];
    assert(mkdtemp(directory) && getcwd(cwd, sizeof(cwd)));
    const std::string expected =
        std::string("#!/bin/sh\n# Generated by kati ") + kGitVersion +
        "\n\nexport MAKELEVEL=" + std::to_string(g_flags.make_level + 1) +
        "\nexport KATI_GRAPH_SETTINGS='" +
        g_flags.GraphOptimizationTransport() +
        "'\nexport 'MAKE'='make-tool'\nexport 'MAKEFLAGS'='-k'\n"
        "export 'MAKEOVERRIDES'=''\n";
    const std::string path = PublishGraphObject(
        std::string(directory) + "/env-" + GraphDigest(expected), expected,
        true);
    graph_capsule::StaticLaunchEnvironment projection;
    assert(graph_capsule::CurrentStaticLaunchEnvironment(&evaluator, directory,
                                                         cwd, &projection));
    assert(projection.bytes == expected && projection.snapshot == path);
    const std::string owned_env =
        graph_capsule::EncodeStaticLaunchEnvironment(projection);
    graph_capsule::StaticLaunchEnvironment decoded_env;
    assert(
        graph_capsule::DecodeStaticLaunchEnvironment(owned_env, &decoded_env));
    assert(decoded_env.bytes == projection.bytes &&
           decoded_env.snapshot == projection.snapshot &&
           decoded_env.prefix == projection.prefix &&
           decoded_env.workspace_prefix == projection.workspace_prefix);
    std::string literal_identity;
    AppendGraphString("literal", &literal_identity);
    AppendGraphString("make-tool", &literal_identity);
    assert(!FindSymbol("make-tool").IsValid());
    Intern("MAKE").SetGlobalVar(
        new RecursiveVar(Value::RestoreLazyRecipeExpression(literal_identity),
                         VarOrigin::FILE, nullptr, Loc(), "make-tool"));
    assert(graph_capsule::CurrentStaticLaunchEnvironment(&evaluator, directory,
                                                         cwd, &projection));
    assert(!FindSymbol("make-tool").IsValid());
    std::string reference_identity;
    AppendGraphString("reference", &reference_identity);
    AppendGraphString("unmaterialized-env-canary", &reference_identity);
    Intern("MAKE").SetGlobalVar(new RecursiveVar(
        Value::RestoreLazyRecipeExpression(reference_identity), VarOrigin::FILE,
        nullptr, Loc(), "$(unmaterialized-env-canary)"));
    assert(!graph_capsule::CurrentStaticLaunchEnvironment(&evaluator, directory,
                                                          cwd, &projection));
    assert(!FindSymbol("unmaterialized-env-canary").IsValid());
    Intern("MAKE").SetGlobalVar(
        new SimpleVar("changed", VarOrigin::FILE, nullptr, Loc()));
    assert(!graph_capsule::CurrentStaticLaunchEnvironment(&evaluator, directory,
                                                          cwd, &projection));
    Intern("MAKE").SetGlobalVar(new SimpleVar(std::string(600000, '\''),
                                              VarOrigin::FILE, nullptr, Loc()));
    assert(!graph_capsule::CurrentStaticLaunchEnvironment(&evaluator, directory,
                                                          cwd, &projection));
    assert(unlink(path.c_str()) == 0);
    assert(rmdir(directory) == 0);
  }
  {
    BuildSession session;
    char directory[] = "/tmp/omktr-emission-owner-XXXXXX";
    assert(mkdtemp(directory));
    std::unordered_set<std::string> occupied;
    EmissionRecord fragment;
    fragment.target = "out.o";
    fragment.recipe_owner = graph_capsule::ExpectedRetainedEmissionOwner(
        fragment.target, directory, occupied);
    assert(!fragment.recipe_owner.empty());
    const std::string bytes =
        std::string("OMKTR_RECIPE1\nout.o") + '\0' + "literal";
    std::string path;
    {
      RecipeStateBatch batch;
      path = PublishNinjaRecipeState(fragment.recipe_owner, bytes);
      batch.Flush();
    }
    fragment.publications.push_back({true, fragment.recipe_owner, bytes, path});
    assert(graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), fragment.recipe_owner,
        directory));
    assert(!graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), "wrong", directory));
    char descriptor[128];
    const ssize_t descriptor_size =
        readlink(path.c_str(), descriptor, sizeof(descriptor));
    assert(descriptor_size > 0 &&
           static_cast<size_t>(descriptor_size) < sizeof(descriptor));
    const std::string saved_descriptor(descriptor, descriptor_size);
    assert(unlink(path.c_str()) == 0);
    {
      RecipeStateBatch batch;
      assert(
          PublishNinjaRecipeStateFresh(fragment.recipe_owner, bytes).empty());
    }
    assert(symlink(saved_descriptor.c_str(), path.c_str()) == 0);
    {
      RecipeStateBatch batch(true);
      assert(PublishNinjaRecipeStateFresh(fragment.recipe_owner, bytes) ==
             path);
      assert(batch.FinalizeRequiredDescriptors() &&
             batch.RetainedPacksCurrent());
      assert(unlink(path.c_str()) == 0);
      assert(!batch.RetainedPacksCurrent());
      assert(symlink("omktr-p1:.pack-1:0:1", path.c_str()) == 0);
      assert(!batch.RetainedPacksCurrent());
      assert(unlink(path.c_str()) == 0);
      assert(symlink(saved_descriptor.c_str(), path.c_str()) == 0);
      assert(batch.RetainedPacksCurrent());
      const auto proofs = batch.TakeRequiredDescriptors();
      assert(proofs.descriptors.size() == 1 && proofs.packs.size() == 1);
      assert(RecipeDescriptorCurrent(proofs.descriptors[0], proofs.packs[0]));
    }
    const std::string later = path + ".1";
    assert(rename(path.c_str(), later.c_str()) == 0);
    assert(symlink("invalid-descriptor", path.c_str()) == 0);
    fragment.publications.front().path = later;
    assert(graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), fragment.recipe_owner,
        directory));
    {
      RecipeStateBatch batch;
      assert(PublishNinjaRecipeStateFresh(fragment.recipe_owner, bytes) ==
             later);
    }
    assert(unlink(path.c_str()) == 0);
    assert(!graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), fragment.recipe_owner,
        directory));
    assert(rename(later.c_str(), path.c_str()) == 0);
    fragment.publications.front().path = path;
    const std::string oversized_pack = std::string(directory) + "/.pack-124";
    {
      std::ofstream out(oversized_pack);
      out << "short";
    }
    const std::string distant = path + ".17";
    assert(rename(path.c_str(), distant.c_str()) == 0);
    for (int i = 0; i < 17; ++i) {
      const std::string slot = path + (i ? "." + std::to_string(i) : "");
      assert(symlink("omktr-p1:.pack-124:0:1048576", slot.c_str()) == 0);
    }
    fragment.publications.front().path = distant;
    assert(!graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), fragment.recipe_owner,
        directory));
    for (int i = 0; i < 17; ++i) {
      const std::string slot = path + (i ? "." + std::to_string(i) : "");
      assert(unlink(slot.c_str()) == 0);
    }
    assert(rename(distant.c_str(), path.c_str()) == 0);
    assert(unlink(oversized_pack.c_str()) == 0);
    fragment.publications.front().path = path;
    occupied.insert(fragment.recipe_owner);
    assert(graph_capsule::ExpectedRetainedEmissionOwner(
               fragment.target, directory, occupied) != fragment.recipe_owner);
    std::string state, pack;
    assert(ReadPackedRecipeState(path, &state, &pack));
    assert(unlink(pack.c_str()) == 0);
    // The ordinary pack cache still holds an open FD; preflight must not use
    // it.
    assert(!graph_capsule::RetainedEmissionPublicationCurrent(
        fragment, fragment.publications.front(), fragment.recipe_owner,
        directory));
    {
      RecipeStateBatch batch;
      assert(PublishNinjaRecipeStateFresh(fragment.recipe_owner, bytes) !=
             path);
    }
    assert(unlink(path.c_str()) == 0);
    const std::string corrupt_pack = std::string(directory) + "/.pack-123";
    {
      std::ofstream out(corrupt_pack);
      out << "garbage!";
    }
    const std::string corrupt = fragment.recipe_owner + ".packed-123";
    for (int i = 0; i < 3; ++i) {
      const std::string slot = corrupt + (i ? "." + std::to_string(i) : "");
      assert(symlink("omktr-p1:.pack-123:0:8", slot.c_str()) == 0);
    }
    size_t budget = 16;
    assert(!ReadPackedRecipeStateFresh(corrupt, &state, &budget) &&
           budget == 8);
    assert(!ReadPackedRecipeStateFresh(corrupt + ".1", &state, &budget) &&
           budget == 0);
    assert(!ReadPackedRecipeStateFresh(corrupt + ".2", &state, &budget) &&
           budget == 0);
    for (int i = 0; i < 3; ++i) {
      const std::string slot = corrupt + (i ? "." + std::to_string(i) : "");
      assert(unlink(slot.c_str()) == 0);
    }
    assert(unlink(corrupt_pack.c_str()) == 0);
    assert(rmdir(directory) == 0);
  }
  EmissionRecord record;
  record.target = "target";
  record.key = std::string("scope\0command", 13);
  record.rule_key = "exact rule bytes";
  EmissionRuleNames names;
  record.rule_name = names.Name(record.rule_key);
  assert(record.rule_name == names.Name(record.rule_key));
  assert(record.rule_name != names.Name("different rule bytes"));
  EmissionRuleNames collisions(
      [](std::string_view) { return std::string("0"); });
  assert(collisions.Name("first") == "omktr_rule_0");
  assert(collisions.Name("second") == "omktr_rule_0_1");
  assert(collisions.Name("first") == "omktr_rule_0");
  assert(collisions.Name("second") == "omktr_rule_0_1");
  EmissionRuleNames reserved([](std::string_view) { return std::string("0"); });
  assert(reserved.Reserve("omktr_rule_0_7", "old sparse rule"));
  assert(reserved.Name("old sparse rule") == "omktr_rule_0_7");
  assert(reserved.Name("inserted rule") == "omktr_rule_0");
  assert(!reserved.Reserve("omktr_rule_0_7", "conflicting rule"));
  assert(!reserved.Reserve("omktr_rule_0_07", "noncanonical"));
  assert(!reserved.Reserve("arbitrary", "invalid"));
  record.rule = "rule " + record.rule_name + "\n command = echo ok\n";
  record.edge = "build target: " + record.rule_name + "\n";
  record.publications.push_back({false, "base", "payload", "path"});
  record.interns = {".", "target", ".", "environment"};
  record.dependencies = {"path"};
  record.depfiles = {"target.d", "/absolute/target.d"};
  record.replacements.push_back({0, 5, "replacement"});
  const std::string encoded = record.Encode();
  EmissionRecord decoded;
  assert(EmissionRecord::Decode(encoded, &decoded));
  auto malformed = record;
  malformed.edge.insert(0, malformed.rule);
  assert(!EmissionRecord::Decode(malformed.Encode(), &decoded));
  malformed = record;
  malformed.rule = "rule different\n command = echo ok\n";
  assert(!EmissionRecord::Decode(malformed.Encode(), &decoded));
  const auto legacy_env = EmissionRecord::LaunchEnvironmentReference(encoded);
  assert(legacy_env && legacy_env->empty());
  assert(decoded.Encode() == encoded);
  for (size_t length = 0; length < encoded.size(); ++length)
    assert(!EmissionRecord::Decode(std::string_view(encoded).substr(0, length),
                                   &decoded));
  assert(!EmissionRecord::Decode(encoded + "x", &decoded));
  record.launch_environment_id = "12345:0";
  const std::string with_environment = record.Encode();
  assert(EmissionRecord::Decode(with_environment, &decoded));
  const auto env_ref =
      EmissionRecord::LaunchEnvironmentReference(with_environment);
  assert(env_ref && *env_ref == record.launch_environment_id);
  assert(!EmissionRecord::LaunchEnvironmentReference(with_environment + "x"));
  assert(decoded.launch_environment_id == record.launch_environment_id);
  EmissionRecord rekeyed;
  const std::string canonical = record.Encode("canonical-key");
  assert(record.EncodedSize("canonical-key", canonical.size()) ==
         canonical.size());
  assert(!record.EncodedSize("canonical-key", canonical.size() - 1));
  assert(EmissionRecord::Decode(canonical, &rekeyed));
  assert(rekeyed.key == "canonical-key" && record.key != rekeyed.key);
  record.launch_environment_id.clear();
  record.replacements.front().offset = record.edge.size() + 1;
  assert(!EmissionRecord::Decode(record.Encode(), &decoded));
  record.replacements.front().offset = 0;
  record.replacements.front().length = record.edge.size() + 1;
  assert(!EmissionRecord::Decode(record.Encode(), &decoded));
  record.replacements.clear();
  char temporary[] = "/tmp/omktr-emission-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/cache";
  EmissionCache writer;
  assert(writer.Retain(record));
  assert(!writer.Retain(record));
  assert(writer.Save(path, "context"));
  EmissionCache reader;
  reader.Load(path, "context");
  assert(reader.Find(record.target, record.key));
  assert(!reader.Find(record.target, record.key + "x"));
  reader.Load(path, "different context");
  assert(!reader.Find(record.target, record.key));
  std::string duplicate;
  AppendGraphString("emission-cache-v1", &duplicate);
  AppendGraphString("context", &duplicate);
  AppendGraphString(record.Encode(), &duplicate);
  AppendGraphString(record.Encode(), &duplicate);
  assert(WriteGraphCache(path, duplicate));
  reader.Load(path, "context");
  assert(!reader.Find(record.target, record.key));
  assert(unlink(path.c_str()) == 0);
  assert(rmdir(temporary) == 0);
}

void TestGenerationAdviceStagingCharge() {
  BuildSession session;
  char directory[] = "/tmp/omktr-advice-charge-XXXXXX";
  assert(mkdtemp(directory));
  g_flags.generate_ninja = true;
  g_flags.enabled_graph_optimizations.emplace_back("statement_replay");
  g_flags.resolved_subgraphs = Flags::IncrementalEmission::kReuse;
  g_flags.ninja_dir = directory;
  assert(GenerationAdviceEnabled());
  const std::string path = std::string(directory) + "/.kati_emission";
  assert(ReadGenerationAdvicePath(path) == path);
  assert(GenerationAdviceStagedCapacity() == 0);
  const auto capacity = GenerationSessionCapacityBound(64 * 1024);
  assert(capacity && *capacity &&
         GenerationSessionCapacityBound(*capacity) == capacity);
  assert(!GenerationSessionCapacityBound(*capacity - 1));
  assert(WriteGenerationAdvice(path, {"draft"}));
  assert(!GenerationSessionCapacityBound(64 * 1024));
  const size_t charge = GenerationAdviceStagedCapacity();
  assert(charge >= path.size() + 5 && charge <= 64 * 1024);
  DiscardStagedGenerationAdvice(std::vector<std::string>{".kati_emission"}, 1);
  assert(GenerationAdviceStagedCapacity() == 0);
  assert(rmdir(directory) == 0);
}

void TestRecipePreparationRecord() {
  RecipePreparationRecord record;
  record.target = "target";
  record.key = "exact-node-and-scope";
  record.command = "prepared-command";
  record.proof_path = "proof";
  record.proof = "complete-proof-bytes";
  record.owner = "owner";
  record.success = "complete-success-bytes";
  record.events = {{'i', "NAME", "", ""},
                   {'p', "NAME", "", ""},
                   {'o', "base", "payload", "path"},
                   {'e', "", "", ""}};
  RecipePreparationCache writer;
  record.context = writer.BindContext("complete-global-bindings");
  assert(!record.context.empty());
  assert(record.context == writer.BindContext("complete-global-bindings"));
  const std::string bytes = record.Encode();
  RecipePreparationRecordView view;
  for (size_t size = 0; size < bytes.size(); ++size)
    assert(!RecipePreparationRecordView::Decode(
        std::string_view(bytes).substr(0, size), &view));
  assert(RecipePreparationRecordView::Decode(bytes, &view));
  assert(view.encoded == bytes && view.events.size() == record.events.size());
  size_t index = 0;
  for (const auto& event : view.events) {
    const auto& expected = record.events[index++];
    assert(event.kind == expected.kind && event.name == expected.name &&
           event.bytes == expected.bytes && event.result == expected.result);
  }
  assert(index == record.events.size());
  assert(!RecipePreparationRecordView::Decode(bytes + "x", &view));
  record.events.front().kind = 'x';
  assert(!RecipePreparationRecordView::Decode(record.Encode(), &view));
  record.events.front().kind = 'i';
  char temporary[] = "/tmp/omktr-preparation-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/cache";
  assert(writer.Retain(record));
  assert(writer.Save(path, "invocation"));
  RecipePreparationCache reader;
  reader.Load(path, "invocation");
  const auto same_context = reader.BindContext("complete-global-bindings");
  const auto changed_context = reader.BindContext("changed-global-bindings");
  assert(same_context != changed_context);
  assert(reader.Find(record.target, same_context, record.key));
  assert(!reader.Find(record.target, changed_context, record.key));
  assert(!reader.Find(record.target, same_context, record.key + "changed"));
  assert(reader.Retain(*reader.Find(record.target, same_context, record.key)));
  assert(reader.Save(path, "invocation"));
  // A digest-selected context occupied by different complete bytes cannot
  // identify a query, even in a validly checksummed synthetic cache.
  std::string contexts, collision;
  AppendGraphString(GraphDigest("new-context"), &contexts);
  AppendGraphString("old-context", &contexts);
  AppendGraphString("recipe-preparation-v2", &collision);
  AppendGraphString("invocation", &collision);
  AppendGraphString(contexts, &collision);
  assert(WriteGraphCache(path, collision));
  RecipePreparationCache collision_reader;
  collision_reader.Load(path, "invocation");
  assert(collision_reader.BindContext("new-context") ==
         GraphDigest("new-context") + ".1");
  assert(unlink(path.c_str()) == 0);
  assert(rmdir(temporary) == 0);
}

std::string ReadTestBytes(const std::string& path) {
  std::ifstream stream(path, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(stream), {});
}

RecipePreparationRecord PreparationTestRecord(const std::string& context) {
  RecipePreparationRecord record;
  record.target = "target";
  record.context = context;
  record.key = "exact-node-and-scope";
  record.command = "prepared-command";
  record.proof_path = "proof";
  record.proof = "complete-proof-bytes";
  record.owner = "owner";
  record.success = "complete-success-bytes";
  record.events = {{'i', "NAME", "", ""},
                   {'p', "NAME", "", ""},
                   {'o', "base", "payload", "path"},
                   {'e', "", "", ""}};
  return record;
}

void TestResolvedRecords() {
  DepNode original(Intern("result"), false, true);
  original.has_rule = true;
  original.is_default_target = true;
  original.low_resolution = true;
  original.precious = true;
  original.intermediate = true;
  original.oneshell = true;
  original.ignore_errors = true;
  original.silent = true;
  original.export_all_variables = true;
  original.output_pattern = Intern("%.out");
  original.loc = Loc("Makefile", 7);
  original.rule_loc = Loc("Makefile", 6);
  original.actual_inputs = {Intern("a"), Intern("b"), Intern("a")};
  original.actual_order_only_inputs = {Intern("order")};
  original.actual_validations = {Intern("validate")};
  DepNode a(Intern("a"), false, false);
  DepNode b(Intern("b"), false, false);
  DepNode order(Intern("order"), false, false);
  DepNode validate(Intern("validate"), false, false);
  original.deps = {{a.output, &a}, {b.output, &b}, {a.output, &a}};
  original.order_onlys = {{order.output, &order}};
  original.validations = {{validate.output, &validate}};
  original.cmds.push_back(Value::NewLiteral("echo result"));
  resolved_graph::Node owned, decoded, roundtrip;
  assert(resolved_graph::Node::Capture(original, &owned));
  const std::string bytes = owned.Encode();
  assert(resolved_graph::Node::Decode(bytes, &decoded));
  assert(decoded.Encode() == bytes);
  assert(decoded.MatchesCommands(original.cmds));
  DepNode restored(Intern("result"), false, false);
  decoded.Materialize(&restored);
  restored.loc = original.loc;
  restored.rule_loc = original.rule_loc;
  restored.cmds = original.cmds;
  restored.deps = original.deps;
  restored.order_onlys = original.order_onlys;
  restored.validations = original.validations;
  assert(resolved_graph::Node::Capture(restored, &roundtrip));
  assert(roundtrip.Encode() == bytes);
  for (size_t length = 0; length < bytes.size(); ++length)
    assert(!resolved_graph::Node::Decode(
        std::string_view(bytes).substr(0, length), &roundtrip));
  assert(!resolved_graph::Node::Decode(bytes + "x", &roundtrip));
  auto invalid = owned;
  invalid.flags[0] = '2';
  assert(!resolved_graph::Node::Decode(invalid.Encode(), &roundtrip));
  // Mutate each redundant wire column independently of the child queries.
  std::string column;
  resolved_graph::Strings({"a", "b", "a"}, &column);
  const size_t columns = bytes.find(column + column);
  assert(columns != std::string::npos);
  for (size_t offset : {columns, columns + column.size()}) {
    auto corrupt = bytes;
    corrupt[offset + 16] = 'x';
    assert(!resolved_graph::Node::Decode(corrupt, &roundtrip));
    corrupt.replace(offset, column.size(), std::string(8, '\0'));
    assert(!resolved_graph::Node::Decode(corrupt, &roundtrip));
  }
  invalid = owned;
  invalid.commands[0].bytes = "invalid";
  assert(!resolved_graph::Node::Decode(invalid.Encode(), &roundtrip));
  original.MutableDoubleColon();
  assert(!resolved_graph::Node::Capture(original, &roundtrip));

  {
    resolved_graph::ContextTable contexts;
    resolved_graph::ContextTable colliding(
        [](std::string_view) { return std::string("forced"); });
    const auto first_collision = colliding.Bind("first");
    const auto second_collision = colliding.Bind("second");
    assert(first_collision != second_collision);
    assert(colliding.Bind("first") == first_collision);
    std::string sparse;
    AppendGraphString(second_collision, &sparse);
    AppendGraphString("second", &sparse);
    resolved_graph::ContextTable sparse_loaded(
        [](std::string_view) { return std::string("forced"); });
    assert(sparse_loaded.Decode(sparse));
    assert(sparse_loaded.Bind("second") == second_collision);
    assert(sparse_loaded.Bind("other") == first_collision);
    assert(sparse_loaded.Get(second_collision) == "second");
    assert(sparse_loaded.PreviouslyLoaded(second_collision));
    assert(!sparse_loaded.PreviouslyLoaded(first_collision));

    std::string wrong;
    AppendGraphString(second_collision, &wrong);
    AppendGraphString("changed", &wrong);
    assert(!sparse_loaded.Decode(wrong));
    resolved_graph::ContextTable first_owner(
        [](std::string_view) { return std::string("forced"); });
    resolved_graph::ContextTable second_owner(
        [](std::string_view) { return std::string("forced"); });
    auto first_parent = owned, second_parent = owned;
    first_parent.queries[0][0].interface =
        first_owner.Bind("old child interface");
    second_parent.queries[0][0].interface =
        second_owner.Bind("new child interface");
    assert(first_parent.queries[0][0].interface ==
           second_parent.queries[0][0].interface);
    // Other child contracts must also be present in each owner.
    for (size_t kind = 0; kind < 3; ++kind)
      for (size_t i = kind == 0 ? 1 : 0; i < first_parent.queries[kind].size();
           ++i) {
        first_parent.queries[kind][i].interface =
            first_owner.Bind("unchanged child");
        second_parent.queries[kind][i].interface =
            second_owner.Bind("unchanged child");
      }
    const auto old_inputs = first_parent.StaticInputs(&first_owner);
    const auto new_inputs = second_parent.StaticInputs(&second_owner);
    assert(old_inputs && new_inputs && *old_inputs != *new_inputs);

    Vars scope;
    const Symbol name = Intern("scope_revision_probe");
    auto* value = new SimpleVar("one", VarOrigin::FILE, nullptr, Loc());
    scope.emplace(name, value);
    assert(setenv("OMKTR_TEST_BINDING_UNWIND", "scope_revision_probe", 1) == 0);
    resolved_graph::binding_identity_failure_env = "OMKTR_TEST_BINDING_UNWIND";
    try {
      std::string identity;
      resolved_graph::BindingIdentity(name, value, &identity);
      assert(false);
    } catch (const std::bad_alloc&) {
      assert(scope.Peek(name) == value && value->String() == "one");
    }
    resolved_graph::binding_identity_failure_env = nullptr;
    std::string binding_after_unwind;
    assert(resolved_graph::BindingIdentity(name, value, &binding_after_unwind));
    {
      Vars destination;
      const Symbol original_name = Intern("scope_copy_destination");
      auto* original = new SimpleVar("old", VarOrigin::FILE, nullptr, Loc());
      destination.emplace(original_name, original);
      Vars source;
      source.emplace(name, value);
      source.SetExported(name, true);
      assert(contexts.ArenaScope(&source, true));
      const auto destination_token = destination.ScopeToken();
      const auto destination_revision = destination.ScopeRevision();
      for (bool assignment : {false, true}) {
        assert(setenv("OMKTR_TEST_VARS_COPY_ALLOCATION", "scope_revision_probe",
                      1) == 0);
        try {
          if (assignment)
            destination = source;
          else
            Vars copy(source);
          assert(false);
        } catch (const std::bad_alloc&) {
          assert(!getenv("OMKTR_TEST_VARS_COPY_ALLOCATION"));
          assert(scope.Peek(name) == value && value->String() == "one");
          assert(destination.Peek(original_name) == original &&
                 original->String() == "old");
          assert(destination.ScopeToken() == destination_token &&
                 destination.ScopeRevision() == destination_revision);
        }
      }
      source.ClearBorrowed();
    }
    // Exercise controlled freezes, copied scopes and raw Var mutations.
    auto arena_first = contexts.ArenaScope(&scope, true);
    assert(arena_first && contexts.ArenaScope(&scope) == arena_first);
    std::string single_scope_bytes;
    assert(resolved_graph::ScopeIdentity(&scope, &single_scope_bytes));
    assert(resolved_graph::BoundedExactScopeBytes(single_scope_bytes));
    assert(contexts.ArenaStoredScope(contexts.BindScope(&scope)) ==
           arena_first);
    const auto first_scope_descriptor = contexts.BindScope(&scope);
    Vars equally_frozen(scope);
    assert(contexts.ArenaScope(&equally_frozen, true) == arena_first);
    assert(contexts.BindScope(&equally_frozen) == first_scope_descriptor);
    assert(!contexts.ArenaStoredScope(contexts.Bind("malformed scope")));
    Vars arena_copy(scope);
    assert(contexts.ArenaScope(&arena_copy) == arena_first);
    scope.SetExported(name, true);
    assert(!contexts.ArenaScope(&scope));
    auto arena_exported = contexts.ArenaScope(&scope, true);
    assert(arena_exported && arena_exported != arena_first);
    assert(contexts.ArenaStoredScope(contexts.BindScope(&scope)) ==
           arena_exported);
    assert(contexts.ArenaScope(&arena_copy) == arena_first);
    arena_copy.SetExported(name, false);
    auto arena_unexported = contexts.ArenaScope(&arena_copy, true);
    assert(arena_unexported && arena_unexported != arena_exported);
    // A later directive replaces the earlier one. Raw scope records can
    // still contain both bits, which must remain distinct in the arena.
    const auto unexported_names = arena_copy.unexported();
    arena_copy.SetExported(name, true);
    assert(contexts.ArenaScope(&arena_copy, true) == arena_exported);
    arena_copy.RestoreExportState(scope.exported(), unexported_names);
    auto arena_both = contexts.ArenaScope(&arena_copy, true);
    assert(arena_both && arena_both != arena_exported &&
           arena_both != arena_unexported);
    assert(contexts.ArenaStoredScope(contexts.BindScope(&arena_copy)) ==
           arena_both);
    value->SetOrigin(VarOrigin::OVERRIDE);
    assert(!contexts.ArenaScope(&scope));
    assert(!contexts.ArenaScope(&arena_copy));
    assert(contexts.ArenaScope(&scope, true));
    value->SetOrigin(VarOrigin::FILE);
    resolved_graph::ContextTable other_context;
    assert(!other_context.ArenaScope(&scope));
    assert(other_context.ArenaScope(&scope, true));
    assert(!contexts.ArenaScope(&scope));
    auto restored = contexts.ArenaScope(&scope, true);
    assert(restored);
    auto* arena_replacement =
        new SimpleVar("replacement", VarOrigin::FILE, nullptr, Loc());
    const Symbol extra = Intern("arena_extra_probe");
    scope.emplace(extra, arena_replacement);
    assert(!contexts.ArenaScope(&scope));
    assert(contexts.ArenaScope(&scope, true) != restored);
    scope.erase(extra);
    assert(!contexts.ArenaScope(&scope));
    assert(contexts.ArenaScope(&scope, true) == restored);
    scope.Set(name, arena_replacement);
    assert(!contexts.ArenaScope(&scope));
    assert(contexts.ArenaScope(&scope, true) != restored);
    assert(contexts.ArenaScope(&arena_copy, true));
    scope = arena_copy;
    assert(contexts.ArenaScope(&scope) == contexts.ArenaScope(&arena_copy));
    auto copied = contexts.ArenaScope(&scope);
    {
      ScopedVar scoped(&scope, name, arena_replacement);
      assert(!contexts.ArenaScope(&scope));
      assert(contexts.ArenaScope(&scope, true) != copied);
    }
    assert(!contexts.ArenaScope(&scope));
    assert(contexts.ArenaScope(&scope, true) == copied);
    scope.clear();
    assert(!contexts.ArenaScope(&scope));
    assert(contexts.ArenaScope(&scope, true) != copied);
    delete arena_replacement;
    scope = Vars();
    scope.emplace(name, value);
    const auto first = contexts.BindScope(&scope);
    assert(!first.empty() && first == contexts.BindScope(&scope));
    value->SetOrigin(VarOrigin::OVERRIDE);
    const auto second = contexts.BindScope(&scope);
    assert(first != second);
    scope.SetExported(name, true);
    const auto exported = contexts.BindScope(&scope);
    assert(second != exported);
    Vars identical;
    identical.emplace(name, value);
    identical.SetExported(name, true);
    assert(exported == contexts.BindScope(&identical));
    auto* replacement = new SimpleVar("two", VarOrigin::FILE, nullptr, Loc());
    scope.Set(name, replacement);
    const auto replaced = contexts.BindScope(&scope);
    assert(replaced != exported && replaced == contexts.BindScope(&scope));
    scope.erase(name);
    assert(contexts.BindScope(&scope) != replaced);
    scope.emplace(name, value);
    assert(contexts.BindScope(&scope) == exported);
    {
      ScopedVar scoped(&scope, name, replacement);
      assert(contexts.BindScope(&scope) == replaced);
    }
    assert(contexts.BindScope(&scope) == exported);
    scope.SetExported(name, false);
    assert(contexts.BindScope(&scope) != exported);
    scope = identical;
    assert(contexts.BindScope(&scope) == exported);
    resolved_graph::ContextTable collision(
        [](std::string_view) { return std::string("collision"); });
    Vars collision_scope(scope);
    const auto collision_first = collision.BindScope(&collision_scope);
    const auto collision_first_id =
        collision.ArenaScope(&collision_scope, true);
    assert(collision.ArenaStoredScope(collision_first) == collision_first_id);
    collision_scope.Set(name, replacement);
    const auto collision_second = collision.BindScope(&collision_scope);
    const auto collision_second_id =
        collision.ArenaScope(&collision_scope, true);
    assert(collision_first != collision_second &&
           collision_first_id != collision_second_id);
    assert(collision.ArenaStoredScope(collision_second) == collision_second_id);
    collision_scope.clear();
    try {
      std::unique_ptr<Vars, BorrowedVarsDeleter> borrowed(new Vars(scope));
      assert(borrowed->Peek(name) == value);
      throw 1;
    } catch (int error) {
      assert(error == 1 && scope.Peek(name) == value &&
             value->String() == "one");
    }
    scope.clear();
    identical.clear();
    arena_copy.clear();
    equally_frozen.clear();
    delete value;
    delete replacement;
    {
      Vars merged;
      const Symbol a = Intern("scope-checkpoint-a");
      const Symbol b = Intern("scope-checkpoint-b");
      merged.emplace(b,
                     new SimpleVar("second", VarOrigin::FILE, nullptr, Loc()));
      merged.emplace(a,
                     new SimpleVar("first", VarOrigin::FILE, nullptr, Loc()));
      merged.SetExported(a, true);
      resolved_graph::EvaluatedScopeCheckpoint checkpoint;
      assert(checkpoint.Capture(&merged));
      std::string exact;
      assert(resolved_graph::ScopeIdentity(&merged, &exact));
      assert(checkpoint.Matches(&merged, exact));
      assert(!checkpoint.Matches(&merged, exact + "x"));
      const auto fence = checkpoint.revision_fence();
      SimpleVar unrelated("other", VarOrigin::FILE, nullptr, Loc());
      assert(checkpoint.Matches(&merged, exact));
      assert(fence.Current(&merged));
      unrelated.SetOrigin(VarOrigin::OVERRIDE);
      assert(checkpoint.Matches(&merged, exact));
      assert(fence.Current(&merged));
      merged.SetExported(b, false);
      assert(!fence.Current(&merged));
      assert(!checkpoint.Matches(&merged, exact));
      assert(checkpoint.Capture(&merged));
      exact.clear();
      assert(resolved_graph::ScopeIdentity(&merged, &exact));
      assert(checkpoint.Matches(&merged, exact));
      merged.Peek(a)->SetReadOnly();
      assert(!checkpoint.Matches(&merged, exact));
    }
    {
      Vars pair;
      pair.emplace(Intern("scope-canonical-a"),
                   new SimpleVar("a", VarOrigin::FILE, nullptr, Loc()));
      pair.emplace(Intern("scope-canonical-b"),
                   new SimpleVar("b", VarOrigin::FILE, nullptr, Loc()));
      std::string bytes;
      assert(resolved_graph::ScopeIdentity(&pair, &bytes));
      assert(resolved_graph::BoundedExactScopeBytes(bytes));
      std::string_view input(bytes), field;
      std::vector<std::string> fields;
      while (!input.empty()) {
        assert(ConsumeGraphStringView(&input, &field));
        fields.emplace_back(field);
      }
      assert(fields.size() == 4);
      std::swap(fields[0], fields[1]);
      std::string reversed;
      for (const auto& part : fields)
        AppendGraphString(part, &reversed);
      assert(!resolved_graph::BoundedExactScopeBytes(reversed));
      resolved_graph::ContextTable reverse_first;
      assert(!reverse_first.ArenaScopeFromBytes(reversed));
      assert(!reverse_first.ArenaStoredScope(reverse_first.Bind(reversed)));
      const auto canonical = reverse_first.BindScope(&pair);
      const auto typed = reverse_first.ArenaScope(&pair, true);
      assert(typed && reverse_first.ArenaStoredScope(canonical) == typed);
      assert(reverse_first.ArenaScopeFromBytes(bytes) == typed);
      assert(reverse_first.BindScope(&pair) == canonical);

      resolved_graph::ContextTable full_cache;
      const auto saved = full_cache.BindScope(&pair);
      const auto saved_typed = full_cache.ArenaScope(&pair, true);
      assert(saved_typed && full_cache.ArenaStoredScope(saved) == saved_typed);
      bool filled = false;
      for (int i = 0; i < 8192; ++i) {
        Vars next;
        next.emplace(
            Intern("scope-cache-fill"),
            new SimpleVar(std::to_string(i), VarOrigin::FILE, nullptr, Loc()));
        const auto descriptor = full_cache.BindScope(&next);
        const auto before = full_cache.ArenaStoredScopeCacheCharge();
        assert(!descriptor.empty() && full_cache.ArenaStoredScope(descriptor));
        if (full_cache.ArenaStoredScopeCacheCharge() == before) {
          filled = true;
          break;
        }
      }
      assert(filled);
      assert(!full_cache.ArenaStoredScope(full_cache.Bind(reversed)));
      assert(full_cache.ArenaStoredScope(saved) == saved_typed);
      assert(full_cache.ArenaScope(&pair, true) == saved_typed);
      assert(full_cache.BindScope(&pair) == saved);
    }
  }

  char temporary[] = "/tmp/omktr-resolved-record-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/index";
  {
    resolved_graph::Cache cache(path, "context");
    cache.Retain("exact", owned);
    cache.Save();
  }
  const std::string prior = ReadTestBytes(path);
  {
    resolved_graph::Cache cache(path, "context");
    assert(cache.Find("result", "exact"));
    assert(!cache.Find("result", "changed"));
    const auto* immutable = cache.Find("result", "exact");
    cache.Reuse("exact", *immutable);
    for (size_t i = 0; i < 256; ++i) {
      auto added = owned;
      added.names[0] = added.names[1] = "node" + std::to_string(i);
      for (auto& group : added.queries)
        group.clear();
      for (size_t kind = 2; kind < 5; ++kind)
        added.lists[kind].clear();
      added.observations.clear();
      cache.Retain("new", added);
    }
    assert(cache.Find("result", "exact") == immutable);
    assert(immutable->Encode() == bytes);
    cache.Retain("changed", owned);
#if defined(__linux__)
    ScopedGraphIoFault fault(GraphIoFault::kRename, path);
    cache.Save();
    assert(ReadTestBytes(path) == prior);
#endif
  }
  {
    resolved_graph::Cache cache(path, "context");
    assert(cache.Find("result", "exact"));
    cache.Save();  // An empty reachable set removes stale entries.
  }
  resolved_graph::Cache empty(path, "context");
  assert(!empty.Find("result", "exact"));
  unlink(path.c_str());
  rmdir(temporary);
}

void TestStreamedGraphCache() {
  char temporary[] = "/tmp/omktr-streamed-cache-XXXXXX";
  assert(mkdtemp(temporary));
  char resolved[PATH_MAX];
  assert(realpath(temporary, resolved));
  const std::string original = std::string(resolved) + "/old";
  const std::string streamed = std::string(resolved) + "/streamed";
  std::string payload;
  for (size_t i = 0; i < 24; ++i)
    payload.append("zero\0one\nlast", 13);
  std::vector<std::string_view> pieces;
  for (size_t i = 0; i < payload.size(); i += 5) {
    pieces.emplace_back();
    pieces.push_back(std::string_view(payload).substr(i, 5));
  }
  pieces.emplace_back();
  assert(WriteGraphCache(original, payload));
  assert(ReadTestBytes(original) ==
         EncodeGraphCache(payload, GraphDigest(payload)));
  GraphCacheIo written;
  assert(WriteGraphCacheParts(streamed, pieces, &written));
  assert(ReadTestBytes(original) == ReadTestBytes(streamed));
  assert(written.checksum_bytes == payload.size());
  assert(written.written_bytes == ReadTestBytes(streamed).size());
  GraphCacheIo read;
  std::string decoded;
  assert(ReadGraphCache(streamed, &decoded, nullptr, &read));
  assert(decoded == payload && read.checksum_bytes == payload.size());
  assert(read.read_bytes == written.written_bytes);
  assert(!read.file_identity.empty());
  assert(!ReadGraphCache(streamed + "missing", &decoded, nullptr, &read));
  assert(read.file_identity.empty());
#if defined(__linux__)
  for (auto fault : {GraphIoFault::kShortEintr, GraphIoFault::kWrite,
                     GraphIoFault::kClose, GraphIoFault::kRename}) {
    assert(WriteGraphCache(streamed, "prior-payload"));
    const auto prior = ReadTestBytes(streamed);
    const auto identity = GetFileIdentity(streamed);
    GraphCacheIo io;
    bool ok;
    size_t calls;
    int error;
    {
      ScopedGraphIoFault inject(fault, streamed);
      ok = WriteGraphCacheParts(streamed, pieces, &io);
      calls = graph_io_fault.calls;
      error = graph_io_fault.error;
    }
    assert(io.checksum_bytes == payload.size());
    if (fault == GraphIoFault::kShortEintr) {
      assert(ok && calls >= 5 && error == EINTR);
      assert(ReadTestBytes(streamed) == ReadTestBytes(original));
      assert(io.written_bytes == ReadTestBytes(original).size());
    } else {
      assert(!ok && error == (fault == GraphIoFault::kWrite ? ENOSPC : EIO));
      assert(ReadTestBytes(streamed) == prior);
      assert(GetFileIdentity(streamed) == identity);
      assert(io.written_bytes > 0);
      if (fault == GraphIoFault::kWrite)
        assert(calls == 3 && io.written_bytes < ReadTestBytes(original).size());
      else
        assert(io.written_bytes == ReadTestBytes(original).size());
    }
    DIR* directory = opendir(temporary);
    assert(directory);
    while (const struct dirent* entry = readdir(directory))
      assert(std::string_view(entry->d_name).find("streamed.tmp.") != 0);
    assert(closedir(directory) == 0);
  }
#endif
  // An empty payload with many empty pieces still publishes the exact wrapper.
  assert(WriteGraphCache(original, ""));
  GraphCacheIo empty;
  assert(WriteGraphCacheParts(streamed, std::vector<std::string_view>(33),
                              &empty));
  assert(ReadTestBytes(streamed) == ReadTestBytes(original));
  assert(empty.checksum_bytes == 0 && empty.written_bytes > 0);
  assert(unlink(original.c_str()) == 0);
  assert(unlink(streamed.c_str()) == 0);
  assert(rmdir(temporary) == 0);
}

void TestPreparationViewStorage() {
  char temporary[] = "/tmp/omktr-preparation-views-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/cache";
  RecipePreparationCache writer;
  const std::string context = writer.BindContext("full-context");
  auto record = PreparationTestRecord(context);
  const std::string encoded = record.Encode();
  assert(writer.Retain(record));
  assert(writer.Save(path, "invocation"));
  std::string contexts, canonical;
  AppendGraphString(context, &contexts);
  AppendGraphString("full-context", &contexts);
  AppendGraphString("recipe-preparation-v2", &canonical);
  AppendGraphString("invocation", &canonical);
  AppendGraphString(contexts, &canonical);
  AppendGraphString(encoded, &canonical);
  std::string saved;
  assert(ReadGraphCache(path, &saved) && saved == canonical);
  assert(writer.io().record_encoded_bytes == encoded.size());
  assert(writer.io().save_checksum_bytes == canonical.size());
  RecipePreparationCache reader;
  reader.Load(path, "invocation");
  const auto* loaded = reader.Find(record.target, context, record.key);
  assert(loaded && loaded->encoded == encoded);
  assert(reader.io().field_copy_bytes == 0);
  const std::string file_identity = GetFileIdentity(path);
  assert(reader.Retain(*loaded));
  assert(reader.Save(path, "invocation"));
  assert(reader.io().no_write == 1 && reader.io().written_bytes == 0);
  assert(reader.io().save_checksum_bytes == 0);
  assert(reader.io().record_encoded_bytes == 0);
  assert(GetFileIdentity(path) == file_identity);
  // Both deque pools grow while the old lookup and retained record stay live.
  for (size_t i = 0; i < 256; ++i) {
    std::string mutable_context = "new-context-" + std::to_string(i);
    assert(!reader.BindContext(mutable_context).empty());
    mutable_context.assign(4096, 'x');
    auto fresh = record;
    fresh.target = "new-target-" + std::to_string(i);
    fresh.proof.assign(512 + i, 'p');
    assert(reader.Retain(fresh));
  }
  record.target.assign(4096, 'x');
  record.proof.assign(8192, 'x');
  assert(loaded->target == "target" && loaded->encoded == encoded);
  assert(loaded->events.size() == 4);
  size_t event_count = 0;
  for (const auto& event : loaded->events) {
    assert(event.kind != 0);
    ++event_count;
  }
  assert(event_count == 4);
  assert(reader.Save(path, "invocation"));
  assert(reader.io().no_write == 1 && reader.io().written_bytes > 0);
  RecipePreparationCache verify;
  verify.Load(path, "invocation");
  assert(verify.Find("target", context, "exact-node-and-scope"));
  assert(verify.Find("new-target-255", context, "exact-node-and-scope"));
  assert(unlink(path.c_str()) == 0);
  assert(rmdir(temporary) == 0);
}

void TestPreparationNoWriteRefusals() {
  char temporary[] = "/tmp/omktr-preparation-no-write-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string path = std::string(temporary) + "/cache";
  RecipePreparationCache writer;
  const std::string context = writer.BindContext("full-context");
  const auto record = PreparationTestRecord(context);
  assert(writer.Retain(record));
  for (int change = 0; change < 12; ++change) {
    assert(writer.Save(path, "invocation"));
    const std::string original = ReadTestBytes(path);
    RecipePreparationCache reader;
    reader.Load(path, "invocation");
    const auto* loaded = reader.Find(record.target, context, record.key);
    assert(loaded);
    if (change != 4) {
      if (change == 5 || change == 7 || change == 10 || change == 11) {
        auto fresh = record;
        if (change == 5)
          fresh.proof += "changed-generation";
        else if (change == 7)
          fresh.context = reader.BindContext("different-context");
        else if (change == 11)
          fresh.target =
              "targat";  // Same size and count, different target set.
        assert(reader.Retain(fresh));
      } else {
        assert(reader.Retain(*loaded));
      }
    }
    if (change <= 2 || change == 6) {
      assert(unlink(path.c_str()) == 0);
      if (change == 1) {
        assert(mkdir(path.c_str(), 0700) == 0);
      } else if (change == 2) {
        assert(WriteGraphCache(path, "corrupt-replacement"));
      } else if (change == 6) {
        const std::string other = path + ".other";
        assert(writer.Save(other, "invocation"));
        assert(symlink(other.c_str(), path.c_str()) == 0);
      }
    } else if (change == 3) {
      // Even an exact replacement changes the observed raw file identity.
      const std::string other = path + ".other";
      assert(writer.Save(other, "invocation"));
      assert(rename(other.c_str(), path.c_str()) == 0);
      assert(ReadTestBytes(path) == original);
    } else if (change == 9) {
      const std::string before = GetFileIdentity(path);
      int fd = open(path.c_str(), O_WRONLY);
      assert(fd >= 0);
      const char bad = 0;
      assert(pwrite(fd, &bad, 1, 0) == 1);
      assert(close(fd) == 0);
      assert(GetFileIdentity(path) != before);
    }
    const std::string identity =
        change == 8 ? "changed-invocation" : "invocation";
    assert(reader.Save(path, identity) == (change != 1));
    assert(reader.io().no_write == 0 && reader.io().written_bytes > 0);
    if (change == 1)
      assert(rmdir(path.c_str()) == 0);
    else
      assert(unlink(path.c_str()) == 0);
    if (change == 6)
      assert(unlink((path + ".other").c_str()) == 0);
  }
  assert(rmdir(temporary) == 0);
}

void TestPreparationLogicalCapacity() {
  RecipePreparationCache cache;
  std::string context_bytes(RecipePreparationCache::kLimit / 2, 'c');
  const auto context = cache.BindContext(context_bytes);
  assert(!context.empty());
  context_bytes += 'c';
  assert(cache.BindContext(context_bytes).empty());
  auto record = PreparationTestRecord(context);
  record.target = "100000";
  const size_t overhead = record.Encode().size() - record.proof.size();
  record.proof.assign(RecipePreparationCache::kRecordLimit - overhead, 'p');
  assert(record.Encode().size() == RecipePreparationCache::kRecordLimit);
  for (int i = 0; i < 16; ++i) {
    record.target = std::to_string(100000 + i);
    assert(cache.Retain(record) == (i < 15));
  }
  assert(cache.retained_bytes() ==
         15 * (RecipePreparationCache::kRecordLimit + 8));
  RecipePreparationCache oversized;
  assert(oversized.BindContext(std::string(
             context_bytes.data(), context_bytes.size() - 1)) == context);
  record.proof += 'p';
  assert(!oversized.Retain(record));
  assert(oversized.retained_bytes() == 0);
}

void TestLongKbuildDependencyList() {
  char temporary[] = "/tmp/omktr-kbuild-index-XXXXXX";
  assert(mkdtemp(temporary));
  const std::string directory(temporary);
  const std::string record = directory + "/.main.o.cmd";
  const std::string source = "source_main.o := main.c\n";
  auto publish = [&](const std::string& text) {
    FILE* file = fopen(record.c_str(), "w");
    assert(file);
    assert(fwrite(text.data(), 1, text.size(), file) == text.size());
    assert(fclose(file) == 0);
  };
  std::string dependencies = "deps_main.o := \\\n";
  for (int i = 0; i < 4000; ++i)
    dependencies +=
        "  $(wildcard include/config/CFG" + std::to_string(i) + ") \\\n";
  dependencies += "  include/config/SPACE\\ NAME\n";
  publish(source + dependencies);
  KbuildDependencyIndex index;
  index.Read(directory, directory);
  assert(index.complete);
  assert(index.objects.size() == 1);
  assert(index.Inputs(directory).size() == 4003);
  assert(index.Covers(directory + "/include/config/CFG3999"));
  assert(index.Covers(directory + "/include/config/SPACE NAME"));
  char proof_name[] = "/tmp/omktr-kbuild-proof-XXXXXX";
  int descriptor = mkstemp(proof_name);
  assert(descriptor >= 0);
  close(descriptor);
  assert(WriteGraphCache(proof_name, index.TreeProof()));
  const std::string object = directory + "/main.o";
  descriptor = open(object.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
  assert(descriptor >= 0);
  close(descriptor);
  assert(ValidateImportedGraph(proof_name));
  const std::string unknown = directory + "/unknown.o";
  descriptor = open(unknown.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
  assert(descriptor >= 0);
  close(descriptor);
  assert(!ValidateImportedGraph(proof_name));
  assert(unlink(unknown.c_str()) == 0);
  assert(unlink(object.c_str()) == 0);
  assert(symlink(record.c_str(), object.c_str()) == 0);
  assert(!ValidateImportedGraph(proof_name));
  assert(unlink(object.c_str()) == 0);
  descriptor = open(object.c_str(), O_CREAT | O_WRONLY | O_EXCL, 0600);
  assert(descriptor >= 0);
  close(descriptor);
  index.Read(directory, directory);
  assert(index.complete && WriteGraphCache(proof_name, index.TreeProof()));
  assert(unlink(object.c_str()) == 0);
  assert(ValidateImportedGraph(proof_name));
  assert(unlink(record.c_str()) == 0);
  assert(!ValidateImportedGraph(proof_name));
  assert(unlink(proof_name) == 0);
  for (const std::string& invalid :
       {"$(UNKNOWN)", "$(wildcard include/BROKEN", "$(wildcard include/*.h)"}) {
    publish(source + "deps_main.o := " + invalid + "\n");
    index.Read(directory, directory);
    assert(!index.complete);
  }
  assert(unlink(record.c_str()) == 0);
  assert(rmdir(directory.c_str()) == 0);
}

void TestSharedKbuildDependencyIndex() {
  KbuildDependencyIndex index;
  index.complete = true;
  std::vector<std::string> headers;
  std::string root = "/source";
  for (int part = 0; part < 8; ++part)
    root += "/" + std::string(64, 's');
  for (int i = 0; i < 128; ++i)
    headers.push_back(root + "/header" + std::to_string(i) + ".h");
  std::sort(headers.begin(), headers.end());
  std::vector<Symbol> symbols;
  for (const std::string& header : headers)
    symbols.push_back(Intern(header));
  std::sort(symbols.begin(), symbols.end());
  for (int i = 0; i < 128; ++i)
    index.objects["/build/group" + std::to_string(i / 64) + "/object" +
                  std::to_string(i) + ".o"] = symbols;
  index.covered_inputs.insert(symbols.begin(), symbols.end());
  const std::string encoded = index.Encode();
  for (auto& object : index.objects)
    std::reverse(object.second.begin(), object.second.end());
  assert(index.Encode() == encoded);
  for (auto& object : index.objects)
    std::sort(object.second.begin(), object.second.end());
  // The dependency relation has over 8 MiB of repeated absolute header names.
  // The immutable transport should grow with shared IDs, not those spellings.
  assert(encoded.size() < 1024 * 1024);
  KbuildDependencyIndex restored;
  assert(restored.Decode(encoded));
  assert(restored.complete);
  assert(restored.objects == index.objects);
  assert(restored.covered_inputs == index.covered_inputs);
  assert(restored.Inputs("/build") == headers);
  assert(restored.Covers(headers.front()));
  assert(restored.Decode(encoded, "/build/group0"));
  assert(restored.complete && restored.objects.size() == 64);
  assert(restored.Inputs("/build/group0") == headers);
  assert(restored.Inputs("/build/group1").empty());
  // Previously published v2 records use first-seen dictionary order rather
  // than lexical IDs. They must remain readable with the compact storage.
  std::string legacy, dictionary, references;
  for (const char* path : {"/source/z.h", "/source/a.h"})
    AppendGraphString(path, &dictionary);
  references.append("\1\0\0\0\0\0\0\0", 8);
  for (const std::string& part :
       {std::string("kbuild-dependencies-v2"), std::string("1"), dictionary,
        std::string("/build/legacy.o"), references})
    AppendGraphString(part, &legacy);
  assert(restored.Decode(legacy));
  assert(restored.Inputs("/build") ==
         (std::vector<std::string>{"/source/a.h", "/source/z.h"}));
  legacy.back() = static_cast<char>(0xff);
  assert(!restored.Decode(legacy));
  const std::string kept = "/source/scoped-unique-header.h";
  const std::string skipped = "/source/unscoped-unique-header.h";
  assert(!FindSymbol(skipped).IsValid());
  {
    std::string payload, names;
    AppendGraphString(kept, &names);
    AppendGraphString(skipped, &names);
    for (const std::string& part :
         {std::string("kbuild-dependencies-v2"), std::string("1"), names,
          std::string("/build/keep/one.o"), std::string(4, '\0'),
          std::string("/build/skip/two.o"), std::string("\1\0\0\0", 4)})
      AppendGraphString(part, &payload);
    assert(restored.Decode(payload, "/build/keep"));
    assert(!FindSymbol(skipped).IsValid());
    KbuildDependencyIndex invalid;
    payload.back() = static_cast<char>(0xff);
    assert(!invalid.Decode(payload, "/build/keep"));
  }
  assert(restored.complete);
  assert(restored.Inputs("/build/keep") == (std::vector<std::string>{kept}));
}

void TestNonRecordingFacts() {
  char temporary[] = "/tmp/omktr-facts-XXXXXX";
  char* directory = mkdtemp(temporary);
  assert(directory);
  const std::string path = std::string(directory) + "/source";
  const std::string link = std::string(directory) + "/link";
  {
    ObservationLog passive(false);
    assert(passive.DisableRecording());
    assert(ObservationLog::Active() && !ObservationLog::Recording());
    const Symbol added = Intern("passive_intern_is_still_observable");
    assert(added.IsValid() && FindSymbol(added.str()).IsValid());
    assert(passive.records().empty() && !passive.block());
    {
      ScopedFilesystemEffect effect;
    }
    assert(!passive.valid());
  }
  {
    ObservationLog passive(false);
    assert(passive.DisableRecording());
    {
      ObservationLog nested;
      ObservationLog::Invalidate();
    }
    assert(!passive.valid());
  }
  {
    ObservationLog passive(false);
    assert(passive.DisableRecording());
    ObservationLog::RecordBlock(nullptr);
    assert(!passive.valid());
  }
  {
    size_t records = 0;
    ObservationLog::AggregateStream stream =
        [&](const ObservationRecord& fact) {
          ++records;
          return fact.kind == ObservationKind::Intern && records == 1;
        };
    ObservationLog aggregate(&stream);
    ObservationLog::Record({ObservationKind::Intern, {"first"}});
    assert(aggregate.valid() && records == 1 && !aggregate.block());
    ObservationLog::Record({ObservationKind::Intern, {"second"}});
    assert(!aggregate.valid() && records == 2);
  }
  {
    ObservationLog::AggregateStream stream = [](const ObservationRecord&) {
      return true;
    };
    ObservationLog aggregate(&stream);
    {
      ObservationLog nested;
      ObservationLog::Record({ObservationKind::Intern, {"nested"}});
    }
    assert(!aggregate.valid());
  }
  ObservationFactValidator facts;
  ObservationRecord absent{ObservationKind::Metadata, {path, "missing"}};
  facts.BeginRegion();
  {
    ObservationLog transcript;
    assert(facts.Validate(absent));
    assert(facts.Validate(absent));
    ObservationRecord different{ObservationKind::Metadata, {path, "wrong"}};
    assert(!facts.Validate(different));
    assert(transcript.records().empty());
  }
  {
    ScopedFilesystemEffect effect;
    int fd = open(path.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    close(fd);
    assert(symlink("source", link.c_str()) == 0);
  }
  facts.BeginRegion();
  struct stat metadata;
  assert(stat(path.c_str(), &metadata) == 0);
  ObservationRecord present{ObservationKind::Metadata,
                            {path, GetFileIdentityFromStat(metadata)}};
  assert(!facts.Validate(absent));
  assert(facts.Validate(present));
  ObservationRecord target{
      ObservationKind::Readlink,
      {link, std::to_string(PATH_MAX), "6", "0", "source"}};
  {
    ObservationLog transcript;
    assert(facts.Validate(target));
    assert(facts.Validate(target));
    assert(transcript.records().empty());
  }
  {
    ScopedFilesystemEffect effect;
    assert(unlink(link.c_str()) == 0);
    assert(symlink("missing", link.c_str()) == 0);
    assert(unlink(path.c_str()) == 0);
  }
  // A stale region cannot reuse an old answer even before BeginRegion.
  assert(!facts.Validate(target));
  facts.BeginRegion();
  assert(facts.Validate(absent));
  assert(!facts.Validate(target));
  // Relative spellings refer to distinct namespaces, even at the same epoch.
  char cwd[PATH_MAX];
  assert(getcwd(cwd, sizeof(cwd)));
  assert(chdir(directory) == 0);
  facts.BeginRegion();
  ObservationRecord relative{
      ObservationKind::Readlink,
      {"link", std::to_string(PATH_MAX), "7", "0", "missing"}};
  assert(facts.Validate(relative));
  assert(chdir("/") == 0);
  facts.BeginRegion();
  assert(!facts.Validate(relative));
  assert(chdir(cwd) == 0);
  assert(unlink(link.c_str()) == 0);
  assert(rmdir(directory) == 0);
}

void TestOwnedFilesystemPaths() {
  char temporary[] = "/tmp/omktr-owned-path-XXXXXX";
  int fd = mkstemp(temporary);
  assert(fd >= 0);
  close(fd);
  const std::string name(temporary);
  const std::string buffer = name + "-not-part-of-the-view";
  const std::string_view view(buffer.data(), name.size());
  std::string embedded = name;
  embedded.append("\0suffix", 7);
  for (bool cached : {false, true}) {
    ScopedFileObservations observations(cached);
    const double stamp = GetTimestamp(name);
    assert(stamp >= 0);
    for (int repeat = 0; repeat < 2; ++repeat) {
      assert(Exists(name) && Exists(name.c_str()) && Exists(view));
      assert(Exists(embedded) && !Exists(buffer));
      ASSERT_EQ(GetTimestamp(name.c_str()), stamp);
      ASSERT_EQ(GetTimestamp(view), stamp);
      ASSERT_EQ(GetTimestamp(embedded), stamp);
      ASSERT_EQ(GetTimestamp(buffer), -2.0);
    }
    {
      ScopedFilesystemEffect effect;
      const int removed = unlink(name.c_str());
      assert(removed == 0);
    }
    assert(!Exists(name) && !Exists(view) && !Exists(embedded));
    ASSERT_EQ(GetTimestamp(name), -2.0);
    {
      ScopedFilesystemEffect effect;
      fd = open(name.c_str(), O_CREAT | O_EXCL | O_WRONLY, 0600);
      assert(fd >= 0);
      close(fd);
    }
    assert(Exists(name) && Exists(view) && Exists(embedded));
    assert(GetTimestamp(name) >= 0);
  }
  const int removed = unlink(name.c_str());
  assert(removed == 0);
}

std::string GetDepfile(std::string cmd, std::string* new_cmd) {
  new_cmd->clear();
  std::string r;
  if (GetDepfileFromCommand(&cmd, &r)) {
    *new_cmd = cmd;
    return r;
  }
  return "";
}

void TestGetDepfile() {
  std::string new_cmd;
  ASSERT_EQ(GetDepfile("clang -c source.c -MMD -o out.o", &new_cmd),
            "out.d.tmp");
  ASSERT_EQ(new_cmd,
            "( clang -c source.c -MMD -o out.o ) && cp 'out.d' 'out.d.tmp'");
  ASSERT_EQ(
      GetDepfile("ccache clang++ -c source.cc -MD -MFdeps.d -oout.o", &new_cmd),
      "deps.d.tmp");
  ASSERT_EQ(GetDepfile("clang -c source.c -MD -o old.o -o new.o -MF old.d "
                       "-MF new.d",
                       &new_cmd),
            "new.d.tmp");
  ASSERT_EQ(GetDepfile("clang\t-c\tsource.c\t-MMD\t-o\tout.o", &new_cmd),
            "out.d.tmp");
  // A .P-looking macro is a literal argument, not an Android removal command.
  ASSERT_EQ(
      GetDepfile("clang -c source.c -MMD -o out.o -DNAME=out.P", &new_cmd),
      "out.d.tmp");
  const char* ambiguous[] = {
      "clang -c source.c -MMD",
      "clang -c source.c -MMD -o",
      "clang -c source.c -MMD -o out.o -MF",
      "clang -c source.c -o out.o",
      "clang -coverage source.c -MMD -o out.o",
      "clang -c source.c -MMDsuffix -o out.o",
      "echo ' -c -MD -o out.o '",
      "clang -c source.c -MMD -o 'space name.o'",
      "clang -c source.c -MMD -o space\\ name.o",
      "clang -c source.c -MMD -o $OUTPUT",
      "clang -c source.c -MMD -o out.o # comment",
      "clang -c source.c -MMD -o out.o; false",
      "clang -c source.c -MMD -o out.o && clang -c second.c -o second.o",
      "echo -MD && clang -c source.c -o out.o",
      "clang -c source.c -MMD -o out.o | cat",
      "clang -c source.c -MMD -o out.o > log",
      "clang -c source.c -MMD -o out.o\nfalse",
      "wrapper clang -c source.c -MMD -o out.o",
      "clang @flags -c source.c -MMD -o out.o",
      "clang -c source.c -MMD -o out.o -MF -",
      "clang -c source.c -MMD -o out.o -E",
      "clang -c source.c -MMD -o out.o -Xclang -E",
      "clang -c source.c -include -MD -o out.o",
      "clang -c source.c -D -MD -o out.o",
      "clang -c source.c -MMD -o out.o -unknown-option",
      "clang -c source.s -MMD -o out.o",
  };
  for (const char* command : ambiguous) {
    std::string cmd = command;
    std::string depfile;
    assert(!GetDepfileFromCommand(&cmd, &depfile));
    ASSERT_EQ(cmd, command);
    ASSERT_EQ(depfile, "");
  }
  assert(!g_last_error);
}

void TestOffsetCapsuleSnapshot() {
  using graph_capsule::OffsetSnapshot;
  const std::string large(OffsetSnapshot::kPage + 32, 'x');
  std::string root;
  AppendGraphString("payload", &root);
  AppendGraphString("payload", &root);
  OffsetSnapshot::Builder builder;
  assert(builder.Add(false, "large", large));
  assert(builder.Add(true, "target", root));
  OffsetSnapshot::Bundle bundle;
  assert(builder.Finish("page", &bundle));
  std::set<std::string> loaded;
  auto open = [&](OffsetSnapshot::Bundle& source) {
    return OffsetSnapshot::Open(
        source.directory, [&](const std::string& name, std::string* output) {
          loaded.insert(name);
          for (const auto& page : source.pages)
            if (page.first == name) {
              *output = page.second;
              return true;
            }
          return false;
        });
  };
  auto snapshot = open(bundle);
  assert(snapshot);
  std::string bytes;
  assert(snapshot->Root("target", &bytes));
  ASSERT_EQ(bytes, root);
  assert(loaded.size() < bundle.pages.size());
  bool present = false;
  assert(snapshot->Atom("large", &bytes, &present) && present);
  ASSERT_EQ(bytes, large);
  assert(loaded.size() == bundle.pages.size());
  assert(snapshot->Atom("absent", &bytes, &present) && !present);
  for (size_t field :
       {size_t(0), size_t(1), size_t(2), size_t(3), size_t(4), size_t(5),
        size_t(6), size_t(7), size_t(8), size_t(9), size_t(10), size_t(11),
        size_t(12), size_t(13), size_t(14), size_t(15)}) {
    auto corrupt = bundle;
    const uint32_t invalid = UINT32_MAX;
    std::memcpy(corrupt.directory.data() + field * 4, &invalid, 4);
    assert(!open(corrupt));
  }
  auto corrupt = bundle;
  const uint32_t invalid = 2;
  std::memcpy(corrupt.pages[0].second.data(), &invalid, 4);
  auto rejected = open(corrupt);
  assert(rejected && !rejected->Atom("large", &bytes, &present));
  corrupt = bundle;
  OffsetSnapshot::Header layout;
  OffsetSnapshot::Row target;
  std::memcpy(layout.data(), corrupt.directory.data(), sizeof(layout));
  std::memcpy(target.data(), corrupt.directory.data() + layout[11],
              sizeof(target));
  OffsetSnapshot::Cell cell;
  std::memcpy(&cell, corrupt.pages[0].second.data() + target[2] * sizeof(cell),
              sizeof(cell));
  assert(cell.kind == 1);
  std::memcpy(corrupt.pages[layout[7] + cell.offset / OffsetSnapshot::kPage]
                      .second.data() +
                  cell.offset % OffsetSnapshot::kPage,
              &target[2], 4);
  rejected = open(corrupt);
  assert(rejected && !rejected->Root("target", &bytes));
  // The checked mapping owns its bytes even if the source buffer changes.
  for (auto& page : bundle.pages)
    page.second.clear();
  assert(snapshot->Root("target", &bytes));
  ASSERT_EQ(bytes, root);
}

void TestRelaxedDepfiles() {
  std::string command = "clang -c source.c -MMD -MF 'space name.d' -o out.o";
  std::string depfile;
  assert(GetDepfileFromCommand(&command, &depfile, true, false));
  ASSERT_EQ(depfile, "space name.d");
  for (const char* source : {"clang -c source.c -MMD -MF \"$DEPFILE\" -o out.o",
                             "clang -c source.c -MMD -o out.o # -MF ignored.d",
                             "clang @flags -c source.c -MMD -o out.o",
                             "clang -c source.c -MMD -o ''",
                             "nasm -f elf64 -MD '' -o out.o source.asm"}) {
    command = source;
    depfile.clear();
    assert(!GetDepfileFromCommand(&command, &depfile, true, false));
    ASSERT_EQ(command, source);
    ASSERT_EQ(depfile, "");
  }
}

}  // namespace

void TestArenaAtoms() {
  using namespace capsule_arena;
  auto layer_charge = std::make_shared<int>(1);
  std::weak_ptr<int> weak_charge = layer_charge;
  AtomTable::Builder charged(nullptr, 1024, nullptr, layer_charge);
  layer_charge.reset();
  assert(charged.Intern<NameId>("base"));
  auto base_owner = charged.Freeze(1);
  assert(base_owner && base_owner->CapacityOwnersPresent() &&
         !weak_charge.expired());
  std::shared_ptr<const AtomTable> child_owner;
  {
    AtomTable::Builder child(base_owner);
    assert(child.Intern<NameId>("child"));
    child_owner = child.Freeze(2);
  }
  base_owner.reset();
  assert(child_owner && !child_owner->CapacityOwnersPresent() &&
         !weak_charge.expired());
  child_owner.reset();
  assert(weak_charge.expired());
  auto context_charge = std::make_shared<int>(1);
  std::weak_ptr<int> weak_context_charge = context_charge;
  std::shared_ptr<const AtomTable> context_owner;
  {
    resolved_graph::ContextTable contexts;
    assert(contexts.SetArenaCapacityOwner(context_charge));
    context_charge.reset();
    assert(contexts.ArenaAtoms().Intern<NameId>("context"));
    assert(!contexts.SetArenaCapacityOwner(std::make_shared<int>(2)));
    context_owner = contexts.FreezeArenaAtoms();
  }
  assert(context_owner && !weak_context_charge.expired());
  context_owner.reset();
  assert(weak_context_charge.expired());
  auto tiny_budget = std::make_shared<ComponentSnapshot::Budget>(4096);
  auto held = tiny_budget->ReserveExact(4095);
  assert(held && held->bytes() == 4095);
  assert(!tiny_budget->ReserveExact(4096));
  assert(tiny_budget->retained_bytes() == 4095);
  held.reset();
  auto full = tiny_budget->ReserveExact(4096);
  assert(full && full->bytes() == 4096);
  full.reset();
  assert(tiny_budget->retained_bytes() == 0);
  auto atom_budget = std::make_shared<ComponentSnapshot::Budget>(8192);
  {
    auto reservation = atom_budget->Reserve(4096);
    assert(reservation && reservation->bytes() == 4096);
    auto memory = std::make_shared<ReservationMemoryResource>(reservation);
    AtomTable::Builder bounded(nullptr, 128 * 1024, nullptr, reservation,
                               memory);
    assert(bounded.Intern<NameId>("short"));
    const size_t before = atom_budget->retained_bytes();
    assert(before > 4096);
    assert(!bounded.Intern<NameId>(std::string(65536, 'x')));
    assert(atom_budget->retained_bytes() == before);
    auto bounded_owner = bounded.Freeze(1);
    assert(bounded_owner && bounded_owner->CapacityOwnersPresent() &&
           bounded_owner->FindExact<NameId>("short"));
    reservation.reset();
    memory.reset();
    assert(atom_budget->retained_bytes() == before);
    bounded_owner.reset();
  }
  assert(!atom_budget->retained_bytes());
  graph_capsule::Record capacity_record;
  assert(!graph_capsule::RecordCapacityBound(capacity_record, nullptr, 1));
  const auto empty_record_capacity =
      graph_capsule::RecordCapacityBound(capacity_record, nullptr, 1024 * 1024);
  assert(empty_record_capacity);
  capacity_record.producers.emplace_back();
  capacity_record.producers.back().names[0] = std::string(300, 'n');
  const auto populated_record_capacity =
      graph_capsule::RecordCapacityBound(capacity_record, nullptr, 1024 * 1024);
  assert(populated_record_capacity &&
         *populated_record_capacity > *empty_record_capacity);
  graph_capsule::Family capacity_family;
  assert(!graph_capsule::FamilyCapacityBound(capacity_family, nullptr, 1));
  const auto empty_family_capacity =
      graph_capsule::FamilyCapacityBound(capacity_family, nullptr, 1024 * 1024);
  assert(empty_family_capacity);
  capacity_family.roots.emplace_back();
  capacity_family.roots.back().record =
      std::make_shared<const graph_capsule::Record>(capacity_record);
  const auto populated_family_capacity =
      graph_capsule::FamilyCapacityBound(capacity_family, nullptr, 1024 * 1024);
  assert(populated_family_capacity &&
         *populated_family_capacity > *empty_family_capacity);
  auto collide = +[](std::string_view) -> uint64_t { return 7; };
  AtomTable::Builder builder(nullptr, 64, collide);
  auto first = builder.Intern<NameId>("first");
  auto second = builder.Intern<NameId>("second");
  auto rule = builder.Intern<RuleId>("first");
  assert(first && second && rule);
  assert(first != second);
  assert(first == builder.Intern<NameId>("first"));
  assert(first.index != rule.index);
  auto base = builder.Freeze(10);
  assert(base && !builder.Freeze(11));
  assert(base->Get(first) == "first");
  assert(base->Get(NameId{rule.index}).empty());
  assert(base->Get(NameId{}).empty());
  AtomTable::Builder delta(base, 64);
  assert(delta.Intern<NameId>("first") == first);
  auto third = delta.Intern<NameId>("third");
  assert(!delta.Intern<NameId>(std::string(64, 'x')));
  assert(!delta.Freeze(10));
  auto next = delta.Freeze(11);
  assert(next && next->Get(third) == "third");
  auto charge = next->OwnedCapacityBound(1024 * 1024);
  assert(charge && *charge > next->payload_bytes());
  assert(!next->CompactSuffix(base, *charge, *charge));
  auto compacted = next->CompactSuffix(base, *charge, 1024 * 1024);
  assert(compacted && compacted->Extends(*base));
  assert(compacted->Get(first) == "first" && compacted->Get(third) == "third");
  assert(next->Get(third) == "third");  // An older reader remains valid.
  std::vector<std::shared_ptr<const AtomTable>> old_readers;
  auto current = next;
  for (unsigned revision = 0; revision < 100; ++revision) {
    AtomTable::Builder update(current, 1024 * 1024);
    const auto id =
        update.Intern<NameId>("revision-" + std::to_string(revision));
    assert(id);
    auto updated = update.Freeze(current->generation() + 1);
    assert(updated);
    old_readers.push_back(current);
    if (updated->depth() >= 48) {
      size_t live = 0;
      std::vector<const AtomTable*> survivors;
      for (const auto& reader : old_readers) {
        survivors.push_back(reader.get());
        const auto owned = reader->OwnedCapacityBound(16 * 1024 * 1024 - live);
        assert(owned);
        live += *owned;
      }
      assert(!AtomTable::SurvivingCapacityBound(survivors, 1024));
      const auto unique =
          AtomTable::SurvivingCapacityBound(survivors, 16 * 1024 * 1024);
      assert(unique && *unique > 0 && *unique <= live + 128 * 1024);
      updated = updated->CompactSuffix(base, live, 16 * 1024 * 1024);
      assert(updated &&
             updated->Get(id) == "revision-" + std::to_string(revision));
    }
    current = std::move(updated);
  }
  assert(old_readers.front()->Get(third) == "third");
  const auto snapshot = next->Encode();
  auto restored_owner = AtomTable::Decode(snapshot);
  assert(restored_owner && restored_owner->Get(first) == "first" &&
         restored_owner->Get(third) == "third");
  assert(!AtomTable::Decode(snapshot.substr(0, snapshot.size() - 1)));
  assert(base->Get(third).empty());
  base.reset();
  assert(next->Get(first) == "first");
  assert(next->payload_bytes() == 21);
  AtomTable::Builder scopes;
  auto x = scopes.Intern<NameId>("X");
  auto y = scopes.Intern<NameId>("Y");
  auto one = scopes.Intern<BindingId>("origin=file;flavor=simple;value=1");
  auto two = scopes.Intern<BindingId>("origin=file;flavor=simple;value=2");
  ScopeBinding xv{one, ExportState::kExported};
  ScopeBinding yv{two, ExportState::kUnexported};
  auto sx = scopes.BindScope({}, x, xv);
  auto sy = scopes.BindScope({}, y, yv);
  assert(sx && sy);
  auto xy = scopes.BindScope(*sx, y, yv);
  auto yx = scopes.BindScope(*sy, x, xv);
  assert(xy && yx && *xy == *yx);
  assert(scopes.LookupScope(*xy, x) == xv);
  assert(scopes.LookupScope(*sx, y) == ScopeBinding{});
  auto removed = scopes.BindScope(*xy, y, {});
  assert(removed && *removed == *sx);
  assert(scopes.BindScope(*sx, x, xv) == sx);
  auto frozen = scopes.Freeze(1);
  AtomTable::Builder scope_delta(frozen);
  assert(scope_delta.LookupScope(*xy, y) == yv);
  auto replacement = scope_delta.BindScope(*xy, x, yv);
  assert(replacement && *replacement != *xy);
  assert(scopes.LookupScope(*xy, x) == std::nullopt);
  assert(scope_delta.LookupScope(*xy, x) == xv);
  assert(!scope_delta.BindScope(*xy, NameId{one.index}, xv));
}

void TestArenaFlagIdentity() {
  Flags legacy;
  assert(legacy.capsule_engine == Flags::CapsuleEngine::kLegacy);
  assert(legacy.capsule_validation == Flags::CapsuleValidation::kScan);
  assert(legacy.capsule_refresh == Flags::CapsuleRefresh::kRestart);
  assert(legacy.capsule_admission == Flags::CapsuleAdmission::kForced);
  legacy.graph_capsules = Flags::IncrementalEmission::kReuse;
  Flags arena;
  arena.graph_capsules = Flags::IncrementalEmission::kReuse;
  arena.capsule_engine = Flags::CapsuleEngine::kArena;
  assert(arena.GraphOptimizationIdentity() !=
         legacy.GraphOptimizationIdentity());
  assert(arena.GraphOptimizationTransport().find(":capsule_engine=arena") !=
         std::string::npos);
  arena.disabled_graph_optimizations.push_back("graph_capsules");
  assert(!arena.ArenaCapsules());
}

void TestSafetyCertificates() {
  using namespace capsule_arena;
  std::string uninterned, absent, malformed, uninterned_atom, absent_atom;
  AppendGraphString("uninterned", &uninterned);
  AppendGraphString("global", &absent);
  AppendGraphString("absent", &absent);
  AppendGraphString("not-exported", &absent);
  AppendGraphString("not-unexported", &absent);
  assert(GlobalBindingProjectionAtom("MISSING", uninterned, &uninterned_atom));
  assert(GlobalBindingProjectionAtom("MISSING", absent, &absent_atom));
  assert(uninterned_atom != absent_atom);
  malformed = absent.substr(0, absent.size() - 1);
  assert(!GlobalBindingProjectionAtom("MISSING", malformed, &absent_atom));
  SafetyCertificates certificates;
  assert(!certificates.OwnedCapacityBound(1));
  const auto empty_capacity = certificates.OwnedCapacityBound(1024 * 1024);
  assert(empty_capacity);
  const auto key = certificates.Key({"expression bytes"});
  std::map<std::string, std::string, std::less<>> bindings{
      {"X", "scope:file:simple:1:exported"}, {"Y", "global:undefined"}};
  auto projection = [&](std::string_view name) -> std::optional<std::string> {
    auto found = bindings.find(name);
    if (found == bindings.end())
      return {};
    return found->second;
  };
  SafetySummary summary;
  summary.any_automatic = true;
  certificates.Insert(key, summary, {"X", "Y"}, projection);
  const auto populated_capacity = certificates.OwnedCapacityBound(1024 * 1024);
  assert(populated_capacity && *populated_capacity > *empty_capacity);
  assert(certificates.Find(key, projection)->any_automatic);
  bindings["UNREAD"] = "changed";
  assert(certificates.Find(key, projection));
  for (const std::string& value :
       {"scope:file:simple:2:exported", "global:file:simple:1:exported",
        "scope:file:simple:1:unexported"}) {
    bindings["X"] = value;
    assert(!certificates.Find(key, projection));
  }
  bindings["X"] = "scope:file:simple:1:exported";
  bindings["Y"] = "global:file:simple:defined";
  assert(!certificates.Find(key, projection));
  // Probing a changed binding must not intern it in the certificate owner.
  assert(certificates.OwnedCapacityBound(1024 * 1024) == populated_capacity);
  bindings["Y"] = "global:undefined";
  assert(certificates.Find(key, projection));
  assert(!certificates.Find(certificates.Key({"different expression"}),
                            projection));
  assert(!certificates.Find({}, projection));
  const std::string encoded = certificates.Encode();
  SafetyCertificates loaded;
  assert(!encoded.empty() && loaded.Decode(encoded));
  const auto loaded_key = loaded.Key({"expression bytes"});
  assert(loaded.Find(loaded_key, projection)->any_automatic);
  bindings["X"] = "scope:file:simple:1:both-export-bits";
  assert(!loaded.Find(loaded_key, projection));
  assert(!loaded.Decode(encoded.substr(0, encoded.size() - 1)));
  bindings["X"] = "scope:file:simple:1:exported";
  assert(loaded.Find(loaded_key, projection));
  std::vector<std::string_view> boundary(8192, "x");
  const auto boundary_key = certificates.Key(boundary);
  assert(boundary_key.size() == 8192);
  certificates.Insert(boundary_key, summary, {}, projection);
  SafetyCertificates boundary_loaded;
  assert(boundary_loaded.Decode(certificates.Encode()));
  assert(boundary_loaded.Find(boundary_loaded.Key(boundary), projection));
  boundary.push_back("x");
  assert(certificates.Key(boundary).empty());
  certificates.Insert(std::vector<uint32_t>(8193, 1), summary, {}, projection);
  SafetyCertificates after_refusal;
  assert(after_refusal.Decode(certificates.Encode()));

  SafetyCertificates scoped;
  const std::vector<std::string_view> fields{"scoped-owned-safety-v1",
                                             "scope",
                                             "output",
                                             "metadata",
                                             "options",
                                             "recipe"};
  const auto scoped_key = scoped.Key(fields);
  auto global_projection =
      [&](std::string_view name) -> std::optional<std::string> {
    return name == "MISSING" ? std::optional<std::string>(absent)
                             : std::nullopt;
  };
  assert(scoped.Insert(scoped_key, {}, {"MISSING"}, global_projection));
  AtomTable::Builder atoms(nullptr, 1024 * 1024);
  scoped.StageGlobalBindings(atoms);
  auto owner = atoms.Freeze(1);
  assert(owner);
  const auto wire = scoped.EncodeBound(owner);
  assert(wire);
  const auto match = [&](std::string_view name, BindingId id,
                         const std::shared_ptr<const AtomTable>& actual) {
    return name == "MISSING" && actual == owner &&
           actual->Get(id) == absent_atom;
  };
  assert(FindBoundScopedSafetyWire(*wire, fields, owner, match));
  SafetyCertificates decoded;
  assert(decoded.DecodeBound(*wire, owner));
  bool allocation_failed = false;
  const auto throwing = [](std::string_view, BindingId,
                           const std::shared_ptr<const AtomTable>&) -> bool {
    throw std::bad_alloc();
  };
  assert(!FindBoundScopedSafetyWire(*wire, fields, owner, throwing,
                                    &allocation_failed));
  assert(allocation_failed);
  allocation_failed = false;
  assert(!decoded.FindBound(fields, throwing, &allocation_failed));
  assert(allocation_failed);
  allocation_failed = false;
  auto mismatched = fields;
  mismatched[1] = "not-scope";
  assert(!decoded.FindBound(mismatched, match, &allocation_failed));
  assert(!allocation_failed);
  assert(decoded.FindBound(fields, match, &allocation_failed));
  AtomTable::Builder other_atoms(nullptr, 1024 * 1024);
  auto other_owner = other_atoms.Freeze(1);
  assert(other_owner && other_owner != owner);
  assert(!FindBoundScopedSafetyWire(*wire, fields, other_owner, match));
  std::string damaged = *wire;
  damaged[damaged.size() / 2] ^= 1;
  assert(!FindBoundScopedSafetyWire(damaged, fields, owner, match));
  auto different = fields;
  different[1] = "other-scope";
  assert(!FindBoundScopedSafetyWire(*wire, different, owner, match));
  assert(!FindBoundScopedSafetyWire(
      *wire, fields, owner,
      [](std::string_view, BindingId, const auto&) { return false; }));
  for (size_t length = 0; length < wire->size(); ++length)
    assert(!FindBoundScopedSafetyWire(std::string_view(*wire).substr(0, length),
                                      fields, owner, match));
  assert(!FindBoundScopedSafetyWire(*wire + "x", fields, owner, match));

  SafetyCertificates grouped;
  const auto grouped_a = grouped.Key(fields);
  const auto grouped_b = grouped.Key(different);
  assert(grouped.Insert(grouped_a, {}, {"MISSING"}, global_projection));
  assert(grouped.Insert(grouped_b, {}, {"MISSING"}, global_projection));
  assert(grouped.Insert(grouped_a, {}, {"MISSING"}, global_projection));
  const auto canonical_wire = grouped.EncodeBound(owner);
  assert(canonical_wire);
  std::string_view wrapped(*canonical_wire), schema, v1, index;
  assert(ConsumeGraphStringView(&wrapped, &schema) &&
         ConsumeGraphStringView(&wrapped, &v1) &&
         ConsumeGraphStringView(&wrapped, &index) && wrapped.empty());
  std::string_view v1_schema, rows[3], indexes[3];
  assert(ConsumeGraphStringView(&v1, &v1_schema));
  for (size_t i = 0; i < 3; ++i) {
    assert(ConsumeGraphStringView(&v1, &rows[i]));
    assert(ConsumeGraphStringView(&index, &indexes[i]));
  }
  assert(v1.empty() && index.empty());
  std::string reordered_v1, reordered_index, reordered;
  AppendGraphString(v1_schema, &reordered_v1);
  for (size_t i : {size_t{0}, size_t{2}, size_t{1}}) {
    AppendGraphString(rows[i], &reordered_v1);
    AppendGraphString(indexes[i], &reordered_index);
  }
  AppendGraphString(schema, &reordered);
  AppendGraphString(reordered_v1, &reordered);
  AppendGraphString(reordered_index, &reordered);
  SafetyCertificates rejected;
  assert(!rejected.DecodeBound(reordered, owner));
  assert(!FindBoundScopedSafetyWire(reordered, fields, owner, match));

  std::string_view row = rows[0], expressions, flags, read_fields;
  assert(ConsumeGraphStringView(&row, &expressions) &&
         ConsumeGraphStringView(&row, &flags) &&
         ConsumeGraphStringView(&row, &read_fields) && row.empty());
  std::string oversized_reads, oversized_ordinals;
  for (size_t i = 0; i < 8193; ++i) {
    oversized_reads.append(read_fields);
    oversized_ordinals.append(indexes[0]);
  }
  std::string oversized_row, oversized_v1, oversized_index, oversized_wire;
  AppendGraphString(expressions, &oversized_row);
  AppendGraphString(flags, &oversized_row);
  AppendGraphString(oversized_reads, &oversized_row);
  AppendGraphString(v1_schema, &oversized_v1);
  AppendGraphString(oversized_row, &oversized_v1);
  AppendGraphString(oversized_ordinals, &oversized_index);
  AppendGraphString(schema, &oversized_wire);
  AppendGraphString(oversized_v1, &oversized_wire);
  AppendGraphString(oversized_index, &oversized_wire);
  assert(!rejected.DecodeBound(oversized_wire, owner));
  assert(!FindBoundScopedSafetyWire(oversized_wire, fields, owner, match));
}

void TestArenaQueries() {
  using namespace capsule_arena;
  QueryLedger ledger;
  auto branch =
      ledger.SetInput(InputKind::kBinding, Domain::kScope, "branch", "a");
  auto a = ledger.SetInput(InputKind::kContent, Domain::kContent, "a", "1");
  auto b = ledger.SetInput(InputKind::kContent, Domain::kContent, "b", "1");
  auto selected = ledger.Query("selected");
  auto arithmetic = ledger.Query("input + 1");
  auto top = ledger.Query("parent");
  size_t selected_calls = 0, arithmetic_calls = 0, top_calls = 0;
  QueryLedger::Recompute compute =
      [&](uint32_t id,
          QueryLedger::Reads& reads) -> std::optional<std::string> {
    if (id == selected.index) {
      ++selected_calls;
      auto selector = reads.Read(branch);
      if (!selector)
        return {};
      auto value = reads.Read(*selector == "a" ? a : b);
      return value ? std::optional<std::string>(*value) : std::nullopt;
    }
    if (id == arithmetic.index) {
      ++arithmetic_calls;
      auto value = reads.Read(selected);
      if (!value)
        return {};
      return std::to_string(std::stoi(std::string(*value)) + 1);
    }
    ++top_calls;
    auto value = reads.Read(arithmetic);
    return value ? std::optional<std::string>(*value) : std::nullopt;
  };
  assert(ledger.Verify(top, compute) == "2");
  assert(selected_calls == 1 && arithmetic_calls == 1 && top_calls == 1);
  assert(ledger.Dependants(a).count(selected.index));
  const auto changed = ledger.Cell(selected)->changed_at;
  assert(ledger.BeginRevision());
  // Unknown current inputs must not be certified by last revision's values.
  assert(!ledger.Verify(top, compute));
  ledger.SetInput(InputKind::kBinding, Domain::kScope, "branch", "b");
  ledger.SetInput(InputKind::kContent, Domain::kContent, "a", "1");
  ledger.SetInput(InputKind::kContent, Domain::kContent, "b", "1");
  assert(ledger.Verify(top, compute) == "2");
  assert(ledger.Cell(selected)->changed_at == changed);
  assert(!ledger.Dependants(a).count(selected.index));
  assert(ledger.Dependants(b).count(selected.index));
  assert(selected_calls == 2 && arithmetic_calls == 1 && top_calls == 1);
  // Changing a non-branch operand must recompute the arithmetic consumer.
  // This mutation is deliberately inside the same request/revision interval.
  ledger.SetInput(InputKind::kContent, Domain::kContent, "b", "7");
  assert(ledger.Verify(top, compute) == "8");
  assert(selected_calls == 3 && arithmetic_calls == 2 && top_calls == 2);
  assert(ledger.BeginRevision());
  ledger.SetInput(InputKind::kBinding, Domain::kScope, "branch", "b");
  ledger.SetInput(InputKind::kContent, Domain::kContent, "a", "99");
  ledger.SetInput(InputKind::kContent, Domain::kContent, "b", "7");
  assert(ledger.Verify(top, compute) == "8");
  assert(selected_calls == 3 && arithmetic_calls == 2 && top_calls == 2);
  // A changed earlier dependency must stop the obsolete trace. Here the old
  // tail becomes deliberately unavailable and only the new branch can succeed.
  assert(ledger.BeginRevision());
  ledger.SetInput(InputKind::kBinding, Domain::kScope, "branch", "a");
  ledger.SetInput(InputKind::kContent, Domain::kContent, "a", "4");
  assert(ledger.Verify(top, compute) == "5");
  assert(!ledger.Dependants(b).count(selected.index));
  auto cycle = ledger.Query("cycle");
  QueryLedger::Recompute recursive =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    reads.Read(cycle);
    return "invalid";
  };
  assert(!ledger.Verify(cycle, recursive));
  assert(!ledger.Cell(cycle)->result_id);
  assert(ledger.counters().recomputed_equal == 1);
  auto mutation = ledger.Query("refuse mutation during pure verification");
  QueryLedger::Recompute mutate =
      [&](uint32_t, QueryLedger::Reads& reads) -> std::optional<std::string> {
    assert(!ledger.BeginRevision());
    assert(!ledger.SetInput(InputKind::kContent, Domain::kContent, "a", "bad")
                .index);
    auto value = reads.Read(a);
    return value ? std::optional<std::string>(*value) : std::nullopt;
  };
  assert(ledger.Verify(mutation, mutate) == "4");
}

static void TestCompactAggregateTraceOrder() {
  std::string wire("ACT1");
  AppendGraphString("context", &wire);
  wire.append("\1\0\1", 3);
  const std::pmr::vector<std::string_view> sources{"source"};
  std::vector<std::string> seen;
  auto record = [&](const ObservationRecord& fact) {
    seen.push_back((fact.kind == ObservationKind::Intern ? "I:" : "E:") +
                   fact.fields[0]);
    return true;
  };
  assert(VisitCompactAggregateTrace(wire, "all", "output", sources, record));
  assert((seen ==
          std::vector<std::string>{"I:", "E:all", "E:output", "I:source.o",
                                   "I:source.c", "E:source.c", "E:source.c",
                                   "E:source", "I:source", "I:output"}));
  size_t negatives = 0;
  assert(!VisitCompactAggregateTrace(
      wire, "all", "output", sources, [&](const ObservationRecord& fact) {
        return fact.kind != ObservationKind::Exists ||
               fact.fields[0] != "source.c" || ++negatives != 2;
      }));
  assert(negatives == 2);
}

void TestWorkerDeltaCodec() {
  capsule_worker_delta::Delta input;
  input.base = "0";
  input.published = "/checked/generation";
  input.manifest_identity = "manifest identity";
  input.semantics = "semantic identity";
  input.values.emplace_back("digest:0", "owned bytes");
  input.roots.emplace_back("root", "record");
  input.atoms.push_back({1, capsule_arena::AtomKind::kName, "root"});
  capsule_arena::ResolutionKey key{{1}, {}, {}, {}, {}, 0, 0, 0};
  input.tuples.push_back({key, "root"});
  std::string bytes;
  assert(capsule_worker_delta::Encode(input, &bytes));
  capsule_worker_delta::Delta decoded;
  assert(capsule_worker_delta::Decode(bytes, &decoded));
  assert(decoded.base == input.base && decoded.roots == input.roots &&
         decoded.values == input.values && decoded.atoms.size() == 1 &&
         decoded.tuples.size() == 1);
  assert(!capsule_worker_delta::Decode(
      std::string_view(bytes).substr(0, bytes.size() - 1), &decoded));
  assert(decoded.roots == input.roots);  // Refusal is transactional.
  bytes.push_back('x');
  assert(!capsule_worker_delta::Decode(bytes, &decoded));
  capsule_worker_delta::Delta typed;
  typed.base = "7";
  typed.published = "/checked/generation";
  typed.manifest_identity = "pending";
  typed.semantics = "semantic identity";
  typed.typed_target = "all";
  typed.typed_base = "checked base owner";
  assert(capsule_worker_delta::Encode(typed, &bytes));
  assert(capsule_worker_delta::Decode(bytes, &decoded));
  assert(decoded.typed_target == "all" &&
         decoded.typed_base == typed.typed_base && decoded.roots.empty() &&
         decoded.atoms.empty());
  typed.typed_roots = 2;
  assert(capsule_worker_delta::Encode(typed, &bytes));
  assert(capsule_worker_delta::Decode(bytes, &decoded));
  assert(decoded.typed_roots == 2 &&
         decoded.typed_target == typed.typed_target);
  assert(!capsule_worker_delta::Decode(
      std::string_view(bytes).substr(0, bytes.size() - 1), &decoded));
  typed.typed_roots = capsule_worker_delta::kTypedRootLimit + 1;
  assert(!capsule_worker_delta::Encode(typed, &bytes));
  typed.typed_roots = 2;
  typed.typed_base.assign(513, 'x');
  assert(!capsule_worker_delta::Encode(typed, &bytes));
  bytes.push_back('x');
  assert(!capsule_worker_delta::Decode(bytes, &decoded));
  auto old = std::make_shared<graph_capsule::ArenaGeneration>();
  old->targets.emplace(key, "root");
  auto changed = std::make_shared<graph_capsule::ArenaGeneration>();
  changed->parent = old;
  changed->replaced_targets.insert("root");
  auto different = key;
  different.rule.index = 7;
  changed->targets.emplace(different, "root");
  // Neither an old tuple nor a same-target new tuple proves correspondence
  // to the imported packet until an independent semantic pairing exists.
  assert(!changed->FindTarget(key));
  assert(!changed->FindTarget(different));
}

static void TestAggregateBudgetPressure() {
  BuildSession session;
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  g_flags.capsule_engine = Flags::CapsuleEngine::kArena;
  g_flags.capsule_full_context = true;
  g_flags.capsule_validation = Flags::CapsuleValidation::kScan;
  g_flags.capsule_refresh = Flags::CapsuleRefresh::kRestart;
  g_flags.capsule_admission = Flags::CapsuleAdmission::kForced;
  Evaluator evaluator;
  auto& state = graph_capsule::Current();
  state.enabled = true;
  state.evaluator = &evaluator;
  state.recipe_epoch = evaluator.recipe_snapshot_epoch();
  state.values = std::make_shared<resolved_graph::ContextTable>();
  state.snapshot_budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(1024);
  auto denied = graph_capsule::AcceptedBudget()->Reserve(4096);
  assert(denied && denied->bytes() == 1024);
  denied.reset();
  DepNode root(Intern("pressure-root"), true, false);
  DepNode a(Intern("pressure-a"), false, false);
  DepNode b(Intern("pressure-b"), false, false);
  DepNode c(Intern("pressure-c"), false, false);
  for (DepNode* node : {&root, &a, &b, &c})
    node->lexical_output = node->output;
  root.cmds.push_back(Value::NewLiteral("echo pure"));
  state.demand_roots = {&root};
  state.all_nodes = {&root, &a, &b, &c};
  state.aggregate_actions.insert(&root);
  assert(graph_capsule::AggregateCaptureConfigured());
  assert(graph_capsule::Enabled());
  assert(!graph_capsule::Store::ResidentRequest());
  assert(evaluator.vpaths().empty() && !evaluator.current_scope());
  assert(evaluator.recipe_snapshot_epoch() == state.recipe_epoch);
  assert(!FilesystemEffectsActive());
  graph_capsule::PrepareAggregateCapture();
  assert(state.aggregate_actions.empty() &&
         !state.values->ArenaCapacityWritable());
  // The early refusal must not have created an unmetered atom builder.
  auto marker = std::make_shared<int>(1);
  assert(state.values->SetArenaCapacityOwner(marker));
  state.values = std::make_shared<resolved_graph::ContextTable>();
  auto budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(8192);
  auto charge = budget->Reserve(4096);
  assert(charge && charge->bytes() == 4096);
  auto resource =
      std::make_shared<capsule_arena::ReservationMemoryResource>(charge);
  assert(state.values->SetArenaCapacityOwner(charge, resource));
  graph_capsule::PrepareAggregateCapture();
  assert(graph_capsule::Capturing(&root));
}
static void TestAggregateEmissionHeader() {
  EmissionRecord fragment;
  fragment.target = "output";
  fragment.rule_name = "rule1";
  fragment.rule = "rule rule1\n description = test\n command = true\n";
  fragment.edge =
      "build output: rule1 left right || /tmp/env\n omktr_command = true\n";
  fragment.dependencies = {"left", "right"};
  fragment.publications.push_back({true, "base", "bytes", "path"});
  fragment.replacements.push_back({3, 5, "replace"});
  const auto ordinary_encoding = fragment.Encode("replacement");
  const auto metered_encoding =
      fragment.EncodePmr("replacement", std::pmr::get_default_resource());
  assert(std::string_view(metered_encoding) == ordinary_encoding);
  BuildSession session;
  DepNode left(Intern("left"), false, false),
      right(Intern("right"), false, false);
  const std::pmr::vector<capsule_arena::NodeView> ordered{
      capsule_arena::NodeView(&left), capsule_arena::NodeView(&right)};
  assert(
      AggregateEmissionHeaderMatches(fragment, "output", ordered, "/tmp/env"));
  assert(
      !AggregateEmissionHeaderMatches(fragment, "other", ordered, "/tmp/env"));
  assert(!AggregateEmissionHeaderMatches(fragment, "output",
                                         {ordered[1], ordered[0]}, "/tmp/env"));
  assert(!AggregateEmissionHeaderMatches(fragment, "output", {ordered.front()},
                                         "/tmp/env"));
  assert(!AggregateEmissionHeaderMatches(fragment, "output", ordered,
                                         "/tmp/other"));
  fragment.edge = "build output: rule1 left wrong || /tmp/env\n";
  assert(
      !AggregateEmissionHeaderMatches(fragment, "output", ordered, "/tmp/env"));
  fragment.edge = "build output: rule1 left right || /tmp/env\n";
  fragment.rule = "rule other\n command = true\n";
  assert(
      !AggregateEmissionHeaderMatches(fragment, "output", ordered, "/tmp/env"));
}

static void TestRequestSidecarCapacity() {
  BuildSession session;
  constexpr size_t kMiB = capsule_admission::kMiB;
  const auto accepted = graph_capsule::AcceptedBudget();
  const auto drafts = GenerationDraftBudget();
  const size_t accepted_before = accepted->retained_bytes();
  const size_t drafts_before = drafts->retained_bytes();
  assert(!session.RequestSidecarBytes());

  auto first = session.NewRequestSidecar();
  auto root = std::allocate_shared<graph_capsule::AggregateRootRequest>(
      capsule_arena::SharedResourceAllocator<
          graph_capsule::AggregateRootRequest>(first),
      first.get());
  auto fragment = std::allocate_shared<EmissionRecord>(
      capsule_arena::SharedResourceAllocator<EmissionRecord>(first),
      first.get());
  fragment->edge.resize(14 * kMiB, 's');
  root->fragments.push_back(fragment);
  const size_t first_bytes = session.RequestSidecarBytes();
  assert(first_bytes > 14 * kMiB);

  {
    auto second = session.NewRequestSidecar();
    const size_t both = session.RequestSidecarBytes();
    assert(both > first_bytes);
    try {
      EmissionRecord source;
      source.target = "large";
      source.key = "key";
      source.edge.assign(640 * 1024, 'e');
      source.publications.emplace_back(false, "/base",
                                       std::string(640 * 1024, 'p'), "/path");
      EmissionRecord decoded(second.get());
      static_cast<void>(EmissionRecord::Decode(source.Encode(), &decoded));
      assert(false);
    } catch (const std::bad_alloc&) {
      assert(session.RequestSidecarBytes() >= both &&
             session.RequestSidecarBytes() <= 15 * kMiB);
    }
    std::pmr::vector<uint32_t> independent(16, 42, second.get());
    assert(independent[0] == 42);
    assert(session.RequestSidecarBytes() <= 15 * kMiB);
  }
  assert(session.RequestSidecarBytes() == first_bytes);
  std::shared_ptr<const std::pmr::string> alias(root->fragments.front(),
                                                &fragment->edge);
  root.reset();
  fragment.reset();
  first.reset();
  assert(alias->front() == 's' && alias->size() == 14 * kMiB);
  assert(session.RequestSidecarBytes() == first_bytes);
  alias.reset();
  assert(!session.RequestSidecarBytes());
  {
    auto retry = session.NewRequestSidecar();
    EmissionRecord source;
    source.target = "large";
    source.key = "key";
    source.edge.assign(80 * 1024, 'e');
    source.publications.emplace_back(false, "/base",
                                     std::string(80 * 1024, 'p'), "/path");
    const std::string wire = source.Encode();
    EmissionRecord decoded(retry.get());
    assert(EmissionRecord::Decode(wire, &decoded));
    assert(decoded.edge == source.edge &&
           decoded.publications.front().bytes ==
               source.publications.front().bytes);
    assert(!EmissionRecord::Decode(
        std::string_view(wire).substr(0, wire.size() - 1), &decoded));
    assert(decoded.edge == source.edge &&
           decoded.publications.front().bytes ==
               source.publications.front().bytes);
  }
  assert(!session.RequestSidecarBytes());
  assert(accepted->retained_bytes() == accepted_before);
  assert(drafts->retained_bytes() == drafts_before);
}

int main(int argc, char** argv) {
  BuildSession session;
  if (argc == 5 && !strcmp(argv[1], "--owned-graph-check")) {
    g_flags.stats_json = argv[4];
    GenerationReader reader(argv[2],
                            GenerationReader::EmissionValidation::kOwnedLoader);
    assert(reader.valid());
    assert(ValidateGenerationEmissionBinding(
        "omktr_emission_dir = " + reader.directory() + "\n",
        reader.directory()));
    assert(!ValidateGenerationEmissionBinding("omktr_emission_dir = $q\n",
                                              reader.directory()));
    assert(!ValidateGenerationEmissionBinding("omktr_emission_dir = /missing\n",
                                              reader.directory()));
    assert(!reader.OpenOwnedEmissionGraph("missing.ninja"));
    assert(!reader.OpenOwnedEmissionGraph("../build.ninja"));
    assert(!reader.OpenOwnedEmissionGraph(argv[3], 1));
    assert(!reader.OpenOwnedEmissionGraph(argv[3], 40 * 1024 * 1024));
    assert(!reader.OpenOwnedEmissionGraph(argv[3], 40 * 1024 * 1024 + 1));
    const auto accepted = graph_capsule::AcceptedBudget();
    const auto draft = GenerationDraftBudget();
    const size_t draft_before = draft->retained_bytes();
    const size_t accepted_before = accepted->retained_bytes();
    auto pressure = accepted->Reserve(128 * 1024 * 1024);
    assert(pressure && pressure->bytes() > 1024 * 1024);
    assert(!reader.OpenOwnedEmissionGraph(argv[3]));
    assert(draft->retained_bytes() == draft_before);
    assert(pressure->Reduce(pressure->bytes() - 1024 * 1024));
    const size_t pressure_bytes = pressure->bytes();
    ReportAllStats();
    auto graph = reader.OpenOwnedEmissionGraph(argv[3], 41 * 1024 * 1024);
    assert(graph && graph->descriptor() >= 0);
    const size_t charged = graph->charged_bytes();
    struct stat sealed;
    const long page = sysconf(_SC_PAGESIZE);
    assert(page > 0 && fstat(graph->descriptor(), &sealed) == 0 &&
           sealed.st_size > 0);
    const size_t rounded = (sealed.st_size + page - 1) / page * page;
    assert(charged == rounded + 4096 && charged <= 1024 * 1024);
    assert(draft->retained_bytes() == draft_before);
    assert(accepted->retained_bytes() ==
           accepted_before + pressure_bytes + charged);
    const int fd = graph->descriptor();
    auto alias = graph;
    graph.reset();
    assert(fcntl(fd, F_GETFD) >= 0);
    assert(accepted->retained_bytes() ==
           accepted_before + pressure_bytes + charged);
    alias.reset();
    assert(fcntl(fd, F_GETFD) < 0);
    assert(accepted->retained_bytes() == accepted_before + pressure_bytes);
    pressure.reset();
    assert(accepted->retained_bytes() == accepted_before);
    ReportAllStats();
    return 0;
  }
  g_log_no_exit = true;
  if (argc == 2 && std::string_view(argv[1]) == "--capsule-budget-overlap") {
    TestGraphCapsuleRecord(true);
    return g_failed ? 1 : 0;
  }
  TestCompactAggregateTraceOrder();
  TestAggregateBudgetPressure();
  TestRequestSidecarCapacity();
  TestWorkerDeltaCodec();
  TestAggregateEmissionHeader();
  TestArenaAtoms();
  TestArenaFlagIdentity();
  TestSafetyCertificates();
  TestArenaQueries();
  TestGetDepfile();
  TestCanonicalEmission();
  TestGenerationAdviceStagingCharge();
  TestGraphCapsuleRecord();
  TestOffsetRootAdmissionBudget();
  TestOffsetCapsuleSnapshot();
  TestCapsulePreparationBlocks();
  TestCurrentProducerSafety();
  TestVpathGraphOwner();
  TestVpathProviderObservation();
  TestAutomaticPreludeProjection();
  TestAlternateSignalStack();
  TestVpathProofPublicationRefusal();
  TestCompiledCapsuleFacts();
  TestRecipePreparationRecord();
  TestStreamedGraphCache();
  TestResolvedRecords();
  TestPreparationViewStorage();
  TestPreparationNoWriteRefusals();
  TestPreparationLogicalCapacity();
  TestRelaxedDepfiles();
  TestOwnedFilesystemPaths();
  TestNonRecordingFacts();
  TestSharedKbuildDependencyIndex();
  TestLongKbuildDependencyList();
  assert(!g_failed);
}
