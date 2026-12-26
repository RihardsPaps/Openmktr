// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "ready_queue.h"
#include "session.h"

#include <algorithm>
#include <condition_variable>
#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>

ReadyQueueStats RunReadyQueue(
    const std::vector<ReadyTask>& tasks,
    size_t jobs,
    const std::function<void(size_t, const std::function<void()>&)>& execute,
    const std::function<void()>& cancel) {
  ReadyQueueStats stats;
  if (tasks.empty())
    return stats;
  jobs = std::max(size_t{1}, std::min(jobs, tasks.size()));
  std::vector<size_t> remaining(tasks.size());
  std::vector<std::vector<size_t>> dependents(tasks.size());
  std::deque<size_t> ready;
  for (size_t id = 0; id < tasks.size(); ++id) {
    for (size_t dependency : tasks[id].dependencies) {
      if (dependency >= tasks.size())
        throw std::logic_error("invalid task dependency");
      // Each task contributes all its edges together. Repeated inputs and
      // grouped outputs need just one completion per producer.
      auto& consumers = dependents[dependency];
      if (!consumers.empty() && consumers.back() == id)
        continue;
      consumers.push_back(id);
      ++remaining[id];
    }
    if (!remaining[id])
      ready.push_back(id);
  }

  // One shared coordinator owns readiness. A completing participant updates
  // it directly, avoiding a completion queue and a second thread round trip
  // before newly unblocked work can start. The caller also executes tasks.
  std::mutex mutex;
  std::condition_variable available;
  std::exception_ptr failure;
  bool stopping = false;
  size_t active = 0;
  size_t blocking = 0;
  size_t finished = 0;
  std::vector<std::thread> workers;
  BuildSession* session = BuildSession::Active();
  std::function<void()> work;
  work = [&]() {
    try {
      std::unique_lock<std::mutex> lock(mutex);
      for (;;) {
        available.wait(
            lock, [&] { return stopping || !ready.empty() || active == 0; });
        if (stopping)
          return;
        if (ready.empty())
          throw std::logic_error("cycle in ready task graph");
        const size_t id = ready.front();
        ready.pop_front();
        ++active;
        stats.peak_active = std::max(stats.peak_active, active);
        lock.unlock();
        bool admitted = false;
        execute(id, [&] {
          if (admitted)
            return;
          admitted = true;
          // Only expand when all participants are busy. With a shared
          // jobserver, this leaves one prospective reader instead of a
          // full local pool blocked in every recursive invocation.
          std::lock_guard<std::mutex> guard(mutex);
          ++blocking;
          if (!stopping && !ready.empty() && blocking > workers.size() &&
              blocking < jobs) {
            workers.emplace_back([&] {
              SessionBinding binding(session);
              work();
            });
          }
        });
        lock.lock();
        if (stopping)
          return;
        if (admitted)
          --blocking;
        else
          ++stats.inline_tasks;
        --active;
        if (++finished == tasks.size()) {
          stopping = true;
          lock.unlock();
          available.notify_all();
          return;
        }
        // The completing worker takes the next task under this same lock.
        // Including the caller, at most workers.size() others can be idle.
        size_t idle = workers.size() - active;
        for (size_t dependent : dependents[id]) {
          if (--remaining[dependent] != 0)
            continue;
          if (!ready.empty() && idle) {
            --idle;
            available.notify_one();
          }
          ready.push_front(dependent);
        }
      }
    } catch (...) {
      {
        std::lock_guard<std::mutex> lock(mutex);
        if (!failure)
          failure = std::current_exception();
        stopping = true;
      }
      available.notify_all();
      if (cancel)
        cancel();
    }
  };
  work();
  // No further participant can extend workers once stopping is set.
  for (auto& worker : workers)
    worker.join();
  if (failure)
    std::rethrow_exception(failure);
  stats.workers = workers.size();
  return stats;
}
