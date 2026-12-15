// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#ifndef READY_QUEUE_H_
#define READY_QUEUE_H_

#include <cstddef>
#include <functional>
#include <vector>

// A resolved acyclic task graph. Workers never wait for prerequisite tasks:
// a shared coordinator makes tasks ready and records completion under one lock.
// The caller participates. An executing task calls its second argument when
// admitted to blocking work. The callback is valid only during that task.
// Metadata and no-op tasks need no extra worker or advance classification.
struct ReadyTask {
  std::vector<size_t> dependencies;
};

struct ReadyQueueStats {
  size_t workers = 0;
  size_t inline_tasks = 0;
  size_t peak_active = 0;
};

ReadyQueueStats RunReadyQueue(
    const std::vector<ReadyTask>& tasks,
    size_t jobs,
    const std::function<void(size_t, const std::function<void()>&)>& execute,
    const std::function<void()>& cancel = {});

#endif  // READY_QUEUE_H_
