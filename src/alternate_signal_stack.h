// Copyright 2026 The Openmktr Authors. MPL-2.0; see LICENSE.
#ifndef ALTERNATE_SIGNAL_STACK_H_
#define ALTERNATE_SIGNAL_STACK_H_

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>

// Own the stack only while it is installed. A failed restore must retain its
// storage: the kernel may still use it for a later signal.
class AlternateSignalStack {
 public:
  AlternateSignalStack() {
    stack_t next = {};
    next.ss_size = SIGSTKSZ * 2;
    next.ss_sp = malloc(next.ss_size);
    storage_ = next.ss_sp;
    if (storage_ && sigaltstack(&next, &previous_) == 0)
      installed_ = true;
  }
  ~AlternateSignalStack() {
    if (installed_ && sigaltstack(&previous_, nullptr) != 0) {
      perror("sigaltstack restore");
      return;
    }
    free(storage_);
  }
  AlternateSignalStack(const AlternateSignalStack&) = delete;
  AlternateSignalStack& operator=(const AlternateSignalStack&) = delete;
  bool allocated() const { return storage_ != nullptr; }
  bool installed() const { return installed_; }

 private:
  void* storage_ = nullptr;
  stack_t previous_ = {};
  bool installed_ = false;
};

#endif  // ALTERNATE_SIGNAL_STACK_H_
