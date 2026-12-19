// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "timeline.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <queue>
#include <string_view>
#include <thread>
#include <unordered_map>

#include "flags.h"
#include "json_string.h"
#include "log.h"
#include "scoped_fd.h"
#include "timeutil.h"

namespace {

constexpr char kHeader[] =
    "{\"openmktrTimeline\":1,\"displayTimeUnit\":\"ms\",";

void ValidateDestination(const char* path) {
  struct stat st;
  if (lstat(path, &st)) {
    if (errno != ENOENT)
      PERROR("check --timeline destination");
    return;
  }
  if (S_ISREG(st.st_mode)) {
    ScopedFd file(open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW));
    char marker[sizeof(kHeader) - 1];
    if (file.get() >= 0 &&
        read(file.get(), marker, sizeof(marker)) ==
            static_cast<ssize_t>(sizeof(marker)) &&
        !memcmp(marker, kHeader, sizeof(marker)))
      return;
  }
  ERROR("--timeline refuses to replace a non-timeline file: %s", path);
}

using Micros = int64_t;

Micros ToMicros(double seconds) {
  return static_cast<Micros>(seconds * 1e6 + 0.5);
}

struct Event {
  const char* category;
  std::string name;
  Micros start;
  Micros duration;
  size_t lane;
  std::string attributes = {};
};

// Ninja logs contain output names and milliseconds relative to startup. Ignore
// malformed or stale rows. Never use the log to change the build decision.
bool ReadMillis(std::string_view* row, Micros* value) {
  auto tab = row->find('\t');
  if (tab == std::string_view::npos)
    return false;
  auto end = row->data() + tab;
  auto parsed = std::from_chars(row->data(), end, *value);
  if (parsed.ec != std::errc{} || parsed.ptr != end || *value < 0)
    return false;
  row->remove_prefix(tab + 1);
  return true;
}

// Only consume the flat records emitted by NinjaGenerator::EmitBuild. The
// timeline is observational. Never interpret variable references, includes or
// continuations. Other graphs keep their real .ninja_log timings without an
// inferred dependency path.
struct StaticEdge {
  std::vector<std::string> outputs, inputs;
  std::vector<size_t> dependents;
  size_t pending = 0;
  Micros duration = 0;
};

bool ParseBuild(std::string_view line, StaticEdge* edge) {
  bool inputs = false, skip_rule = false;
  while (!line.empty()) {
    if (line.front() == ' ') {
      line.remove_prefix(1);
      continue;
    }
    if (line.front() == ':') {
      if (inputs || edge->outputs.empty())
        return false;
      inputs = skip_rule = true;
      line.remove_prefix(1);
      continue;
    }
    std::string word;
    while (!line.empty() && line.front() != ' ' && line.front() != ':') {
      char c = line.front();
      line.remove_prefix(1);
      if (c == '$') {
        if (line.empty() ||
            (line.front() != '$' && line.front() != ' ' && line.front() != ':'))
          return false;
        c = line.front();
        line.remove_prefix(1);
      }
      word += c;
    }
    if (skip_rule) {
      skip_rule = false;
    } else if (word == "|@") {
      break;  // Validation edges do not delay the consuming recipe.
    } else if (word != "|" && word != "||") {
      (inputs ? edge->inputs : edge->outputs).push_back(std::move(word));
    }
  }
  return inputs && !skip_rule;
}

bool ReadBuilds(const std::string& path, std::vector<StaticEdge>* edges) {
  ScopedFd fd(
      open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
  struct stat st;
  if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode) ||
      st.st_size <= 0 || st.st_size > 64 * 1024 * 1024)
    return false;
  std::unique_ptr<FILE, decltype(&fclose)> file(fdopen(fd.get(), "r"), fclose);
  if (!file)
    return false;
  fd.release();
  char* buffer = nullptr;
  size_t size = 0;
  ssize_t length;
  bool valid = true;
  while ((length = getline(&buffer, &size, file.get())) > 0) {
    std::string_view line(buffer, length);
    if (line.back() == '\n')
      line.remove_suffix(1);
    if (line.substr(0, 8) == "include " || line.substr(0, 9) == "subninja " ||
        line.substr(0, 10) == "  dyndep =" ||
        (line.substr(0, 6) == "build " &&
         !ParseBuild(line.substr(6), &edges->emplace_back()))) {
      valid = false;
      break;
    }
  }
  free(buffer);
  return valid && !ferror(file.get()) && !edges->empty();
}

std::string ReadGeneration(const std::string& pointer) {
  char contents[4096];
  auto bytes = readlink(pointer.c_str(), contents, sizeof(contents));
  return bytes > 0 && static_cast<size_t>(bytes) < sizeof(contents)
             ? std::string(contents, bytes)
             : std::string();
}

}  // namespace

struct BuildTimeline::Impl {
  explicit Impl(const char* path, const char* mode) : file(path), mode(mode) {}

  struct Node {
    size_t id = 0;
    std::vector<size_t> parents;
    Micros duration = 0;
    size_t chain = 0;
    bool critical = false;
  };

  // The longest path ending at a node equals its measured recipe work plus
  // the maximum of its already-completed prerequisites. Store back pointers
  // rather than copying chains as the dependency depth grows.
  struct Chain {
    std::string name;
    Micros cost;
    size_t previous;
  };

  Micros SinceStart(double now) const { return ToMicros(now - origin); }

  size_t Worker() {
    return workers.try_emplace(std::this_thread::get_id(), workers.size() + 2)
        .first->second;
  }

  Node& Target(const std::string& name) {
    auto& node = nodes[name];
    if (!node.id)
      node.id = nodes.size();
    return node;
  }

  // Ninja does not publish worker IDs. Pack overlapping intervals into
  // separate display lanes, without attributing them to particular CPUs.
  void PackLanes(std::vector<Event>& rows, size_t first) {
    using Lane = std::pair<Micros, size_t>;
    std::priority_queue<Lane, std::vector<Lane>, std::greater<Lane>> lanes;
    std::stable_sort(
        rows.begin(), rows.end(),
        [](const Event& a, const Event& b) { return a.start < b.start; });
    for (auto& row : rows) {
      if (!lanes.empty() && lanes.top().first <= row.start) {
        row.lane = lanes.top().second;
        lanes.pop();
      } else {
        row.lane = first++;
      }
      lanes.emplace(row.start + row.duration, row.lane);
      events.push_back(std::move(row));
    }
  }

  bool NinjaCriticalPath(const std::string& path,
                         const std::vector<Event>& rows) {
    std::vector<StaticEdge> edges;
    if (!ReadBuilds(path, &edges))
      return false;
    std::unordered_map<std::string, size_t> producer;
    for (size_t i = 0; i < edges.size(); ++i)
      for (const auto& output : edges[i].outputs)
        if (!producer.emplace(output, i).second)
          return false;
    for (const auto& row : rows) {
      auto index = producer.find(row.name);
      if (index == producer.end())
        return false;
      auto& edge = edges[index->second];
      // Ninja logs one entry per output of a single build statement.
      edge.duration = std::max(edge.duration, row.duration);
    }

    std::vector<size_t> order;
    for (size_t i = 0; i < edges.size(); ++i) {
      auto& edge = edges[i];
      for (const auto& input : edge.inputs) {
        auto index = producer.find(input);
        if (index == producer.end())
          continue;
        auto& child = edges[index->second];
        child.dependents.push_back(i);
        ++edge.pending;
      }
      if (!edge.pending)
        order.push_back(i);
    }
    for (size_t i = 0; i < order.size(); ++i)
      for (size_t dependent : edges[order[i]].dependents)
        if (!--edges[dependent].pending)
          order.push_back(dependent);
    if (order.size() != edges.size())
      return false;

    for (size_t index : order) {
      const auto& edge = edges[index];
      const auto& name = edge.outputs.front();
      auto& target = Target(name);
      target.duration = edge.duration;
      size_t previous = 0;
      for (const auto& input : edge.inputs) {
        auto child = producer.find(input);
        if (child == producer.end())
          continue;
        const auto& dep = edges[child->second].outputs.front();
        Link(target, dep, &previous);
      }
      Accumulate(target, name, previous);
      for (size_t i = 1; i < edge.outputs.size(); ++i)
        aliases.emplace(edge.outputs[i], name);
    }
    return true;
  }

  void Link(Node& parent, const std::string& dependency, size_t* previous) {
    auto& child = Target(dependency);
    if (child.parents.empty() || child.parents.back() != parent.id)
      child.parents.push_back(parent.id);
    if (chains[child.chain].cost > chains[*previous].cost)
      *previous = child.chain;
  }

  void Accumulate(Node& node, const std::string& name, size_t predecessor) {
    node.chain = predecessor;
    if (node.duration) {
      node.chain = chains.size();
      chains.push_back(
          {name, chains[predecessor].cost + node.duration, predecessor});
      node.duration = 0;
      if (chains[node.chain].cost > chains[longest].cost)
        longest = node.chain;
    }
  }

  void AppendNinjaRows(FILE* log, const std::string& graph) {
    const Micros elapsed = ToMicros(GetMonotonicTime() - ninja_start);
    std::vector<Event> rows;
    char* line = nullptr;
    size_t capacity = 0;
    ssize_t length;
    while ((length = getline(&line, &capacity, log)) > 0) {
      std::string_view row(line, length);
      Micros start, end;
      if (!ReadMillis(&row, &start) || !ReadMillis(&row, &end) || end < start ||
          end > elapsed / 1000 + 1)
        continue;
      auto tab = row.find('\t');
      if (tab == std::string_view::npos)
        continue;
      row.remove_prefix(tab + 1);  // mtime
      tab = row.find('\t');
      if (!tab || tab == std::string_view::npos)
        continue;
      rows.push_back({"ninja", std::string(row.substr(0, tab)),
                      SinceStart(ninja_start) + start * 1000,
                      (end - start) * 1000, 0});
    }
    free(line);
    if (!rows.empty())
      static_graph = NinjaCriticalPath(graph, rows);
    PackLanes(rows, 2);
  }

  std::string Encode() {
    PackLanes(waits, workers.size() + 2);
    std::string json(kHeader);
    json += "\"mode\":" + JsonString(mode);
    if (ninja_start)
      json += ",\"ninjaLog\":" + JsonString(log_result) +
              ",\"staticGraph\":" + (static_graph ? "true" : "false");
    json += ",\"criticalPath\":";
    if (!longest) {
      json += "null";
    } else {
      std::vector<std::string> path;
      for (size_t i = longest; i; i = chains[i].previous) {
        nodes.at(chains[i].name).critical = true;
        path.push_back(JsonString(chains[i].name));
      }
      json += "{\"duration_us\":" + std::to_string(chains[longest].cost) +
              ",\"targets\":[";
      for (auto i = path.rbegin(); i != path.rend(); ++i) {
        if (i != path.rbegin())
          json += ',';
        json += *i;
      }
      json += "]}";
    }
    json += ",\"traceEvents\":[";
    bool first = true;
    for (const auto& event : events) {
      if (!first)
        json += ',';
      first = false;
      json += "{\"cat\":" + JsonString(event.category) +
              ",\"name\":" + JsonString(event.name) +
              ",\"pid\":1,\"tid\":" + std::to_string(event.lane) +
              ",\"ts\":" + std::to_string(event.start);
      if (event.duration)
        json += ",\"ph\":\"X\",\"dur\":" + std::to_string(event.duration);
      else
        json += ",\"ph\":\"i\",\"s\":\"t\"";
      json += ",\"args\":{\"mode\":" + JsonString(mode) + event.attributes;
      if (strcmp(event.category, "phase") && strcmp(event.category, "graph") &&
          (static_graph || strcmp(event.category, "ninja"))) {
        const auto alias = aliases.find(event.name);
        const Node& node =
            nodes.at(alias == aliases.end() ? event.name : alias->second);
        json += ",\"targetId\":" + std::to_string(node.id) + ",\"parentIds\":[";
        for (size_t j = 0; j < node.parents.size(); ++j) {
          if (j)
            json += ',';
          json += std::to_string(node.parents[j]);
        }
        json += node.critical ? "],\"critical\":true" : "],\"critical\":false";
      }
      json += "}}";
    }
    return json + "]}\n";
  }

  std::string file;
  std::string mode;
  const double origin = GetMonotonicTime();
  std::mutex mutex;
  std::unordered_map<std::thread::id, size_t> workers;
  std::unordered_map<std::string, Node> nodes;
  std::unordered_map<std::string, std::string> aliases;
  bool static_graph = false;
  std::vector<Chain> chains{{{}, 0, 0}};
  size_t longest = 0;
  std::vector<Event> events, waits;
  std::string pointer, previous_generation, log_path;
  const char* log_result = "unavailable";
  double ninja_start = 0;
  struct stat log_before = {};
  bool existing = false;
};

BuildTimeline::BuildTimeline(const char* file, const char* mode)
    : impl_(std::make_unique<Impl>(file, mode)) {
  ValidateDestination(file);
  g_flags.timeline = this;
}

BuildTimeline::~BuildTimeline() {
  g_flags.timeline = nullptr;
}

void BuildTimeline::Phase(const char* name, double start, double duration) {
  auto& trace = *impl_;
  std::lock_guard<std::mutex> lock(trace.mutex);
  trace.events.push_back(
      {"phase", name, trace.SinceStart(start), ToMicros(duration), 1});
}

void BuildTimeline::Dispatch(const std::string& name,
                             double ready,
                             double dispatched) {
  auto& trace = *impl_;
  std::lock_guard<std::mutex> lock(trace.mutex);
  trace.Target(name);
  trace.waits.push_back({"queue", name, trace.SinceStart(ready),
                         ToMicros(dispatched - ready), 0});
}

void BuildTimeline::Recipe(const std::string& name,
                           double queued,
                           double admitted,
                           double finished,
                           bool recursive,
                           int status) {
  auto& trace = *impl_;
  std::lock_guard<std::mutex> lock(trace.mutex);
  const size_t lane = trace.Worker();
  const Micros cost = ToMicros(finished - admitted);
  trace.Target(name).duration += cost;
  trace.events.push_back({"resource", name, trace.SinceStart(queued),
                          ToMicros(admitted - queued), lane});
  trace.events.push_back(
      {"recipe", name, trace.SinceStart(admitted), cost, lane,
       ",\"status\":" + std::to_string(status) +
           ",\"recursive\":" + (recursive ? "true" : "false")});
}

void BuildTimeline::Complete(const std::string& name,
                             const char* decision,
                             std::vector<std::string> dependencies) {
  auto& trace = *impl_;
  std::lock_guard<std::mutex> lock(trace.mutex);
  auto& node = trace.Target(name);
  size_t predecessor = 0;
  for (const auto& dep : dependencies)
    trace.Link(node, dep, &predecessor);
  trace.Accumulate(node, name, predecessor);
  trace.events.push_back({"target", name, trace.SinceStart(GetMonotonicTime()),
                          0, trace.Worker(),
                          ",\"decision\":" + JsonString(decision)});
}

void BuildTimeline::CheckGeneration(const std::string& pointer) {
  impl_->pointer = pointer;
  impl_->previous_generation = ReadGeneration(pointer);
}

void BuildTimeline::StartNinja(const std::string& log) {
  auto& trace = *impl_;
  auto current = ReadGeneration(trace.pointer);
  trace.events.push_back({"graph",
                          current.empty()                        ? "unknown"
                          : current == trace.previous_generation ? "reused"
                                                                 : "published",
                          trace.SinceStart(GetMonotonicTime()), 0, 1});
  trace.log_path = log;
  trace.existing = lstat(log.c_str(), &trace.log_before) == 0;
  trace.ninja_start = GetMonotonicTime();
}

void BuildTimeline::EndNinja(const std::string& graph) {
  auto& trace = *impl_;
  ScopedFd fd(open(trace.log_path.c_str(),
                   O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat st;
  if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode))
    return;
  if (trace.existing) {
    // Compaction can rewrite old entries with unrelated invocation times.
    const auto& old = trace.log_before;
    if (!S_ISREG(old.st_mode) || old.st_dev != st.st_dev ||
        old.st_ino != st.st_ino || old.st_size > st.st_size ||
        lseek(fd.get(), old.st_size, SEEK_SET) < 0) {
      trace.log_result = "replaced";
      return;
    }
  }
  std::unique_ptr<FILE, decltype(&fclose)> file(fdopen(fd.get(), "r"), fclose);
  if (!file)
    return;
  fd.release();
  trace.log_result = "appended";
  trace.AppendNinjaRows(file.get(), graph);
}

void BuildTimeline::Save() {
  const std::string data = impl_->Encode();
  const auto path = impl_->file.c_str();
  ValidateDestination(path);
  auto staging = impl_->file + ".XXXXXX";
  ScopedFd fd(mkstemp(staging.data()));
  if (fd.get() < 0)
    PERROR("create --timeline output");
  size_t offset = 0;
  while (offset != data.size()) {
    auto wrote = write(fd.get(), data.data() + offset, data.size() - offset);
    if (wrote < 0 && errno == EINTR)
      continue;
    if (wrote <= 0)
      break;
    offset += wrote;
  }
  if (offset != data.size() || close(fd.release()) ||
      rename(staging.c_str(), path)) {
    const int error = errno;
    unlink(staging.c_str());
    errno = error;
    PERROR("write --timeline output");
  }
}
