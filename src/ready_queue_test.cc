// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "ready_queue.h"

#include <assert.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdexcept>

#include "session.h"

int main() {
  // Dependency depth consumes graph storage, not worker stacks or threads.
  std::vector<ReadyTask> chain(100000);
  for (size_t i = 1; i < chain.size(); ++i)
    chain[i].dependencies.push_back(i - 1);
  size_t next = 0;
  const auto inline_stats = RunReadyQueue(
      chain, 8, [&](size_t id, const auto&) { assert(id == next++); });
  assert(next == chain.size());
  assert(inline_stats.workers == 0);
  const auto wide = RunReadyQueue(std::vector<ReadyTask>(1024), 32,
                                  [](size_t, const auto&) {});
  assert(wide.workers == 0 && wide.inline_tasks == 1024);

  std::vector<ReadyTask> diamond(258);
  for (size_t i = 1; i < 257; ++i) {
    diamond[i].dependencies.push_back(0);
    diamond[257].dependencies.push_back(i);
  }
  for (size_t jobs : {1, 2, 8}) {
    std::vector<std::atomic<int>> visits(diamond.size());
    for (auto& count : visits)
      count.store(0);
    const auto stats =
        RunReadyQueue(diamond, jobs, [&](size_t id, const auto& admitted) {
          admitted();
          for (size_t dep : diamond[id].dependencies)
            assert(visits[dep].load() == 1);
          assert(visits[id].fetch_add(1) == 0);
        });
    assert(stats.workers <= jobs && stats.peak_active <= jobs);
    for (auto& count : visits)
      assert(count.load() == 1);
  }
  // A serial join must be able to wake the full pool for the next wave.
  // Require real overlap so a lost notification cannot pass as serial work.
  {
    constexpr size_t width = 16;
    std::vector<ReadyTask> waves(width * 2 + 1);
    for (size_t i = 0; i < width; ++i) {
      waves[width].dependencies.push_back(i);
      waves[width + 1 + i].dependencies.push_back(width);
    }
    std::mutex mutex;
    std::condition_variable started;
    size_t count[2] = {};
    const auto stats =
        RunReadyQueue(waves, width, [&](size_t id, const auto& admitted) {
          if (id == width)
            return;
          admitted();
          std::unique_lock<std::mutex> lock(mutex);
          size_t& wave = count[id > width];
          if (++wave == width)
            started.notify_all();
          else if (!started.wait_for(lock, std::chrono::seconds(5),
                                     [&] { return wave == width; }))
            throw std::runtime_error("ready workers did not resume");
        });
    assert(stats.workers == width - 1 && stats.peak_active == width);
  }
  bool threw = false;
  try {
    RunReadyQueue(diamond, 8, [](size_t, const auto&) {
      throw std::runtime_error("worker failed");
    });
  } catch (const std::runtime_error&) {
    threw = true;
  }
  assert(threw);
  // No worker may outlive the exception or retain a reference to the callback.
  RunReadyQueue(diamond, 2, [](size_t, const auto&) {});

  // The caller can be running a long task when a worker fails. Cancellation
  // must release that task before joining, and tasks retain the binding.
  {
    BuildSession session;
    std::mutex mutex;
    std::condition_variable cancelled;
    bool stop = false;
    std::atomic<size_t> participants{0};
    bool caught = false;
    try {
      RunReadyQueue(
          std::vector<ReadyTask>(2), 2,
          [&](size_t id, const auto& admitted) {
            ++participants;
            admitted();
            assert(BuildSession::Active() == &session);
            if (id == 1)
              throw std::runtime_error("cancel participant");
            std::unique_lock<std::mutex> lock(mutex);
            assert(cancelled.wait_for(lock, std::chrono::seconds(5),
                                      [&] { return stop; }));
          },
          [&] {
            std::lock_guard<std::mutex> lock(mutex);
            stop = true;
            cancelled.notify_all();
          });
    } catch (const std::runtime_error&) {
      caught = true;
    }
    assert(caught && participants == 2 && stop);
  }
  threw = false;
  try {
    RunReadyQueue({{{1}}, {{0}}}, 2, [](size_t, const auto&) {});
  } catch (const std::logic_error&) {
    threw = true;
  }
  assert(threw);
}
