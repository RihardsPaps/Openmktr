// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include <limits.h>
#include <unistd.h>

#include <cassert>
#include <cstdlib>
#include <fstream>

#include "fileutil.h"
#include "observation.h"
#include "session.h"

int main() {
  BuildSession session;
  char original[PATH_MAX];
  char temporary[] = "/tmp/omktr-exists-overloads-XXXXXX";
  assert(getcwd(original, sizeof(original)) && mkdtemp(temporary));
  assert(chdir(temporary) == 0);
  std::ofstream("input") << "snapshot witness";
  assert(!ObservationLog::Active());
  ScopedFileObservations snapshot;
  assert(Exists("input"));
  assert(snapshot.Identities().count("input") == 1);
  assert(Exists(std::string("input")));
  assert(snapshot.Identities().size() == 1);
  assert(Exists(std::string_view("input")));
  assert(snapshot.Identities().size() == 1);
  assert(unlink("input") == 0);
  assert(chdir(original) == 0 && rmdir(temporary) == 0);
}
