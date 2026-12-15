// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "../src/monitor.h"

#include <sys/wait.h>
#include <unistd.h>
#include <fstream>
#include <string>
#include <vector>

int main(int argc, char** argv) {
  if (argc != 2)
    return 1;
  const std::string root = argv[1];
  CoverageLease lease;
  ChangeBatch initial;
  if (!SubscribeForCapsules({root}, {"content"}, &lease, &initial) ||
      initial.fallback_reason != "class requires strong validation" ||
      lease.path_classes != std::vector<std::string>{"content"})
    return 2;
  ObservationInterval unstarted;
  ChangeBatch changed;
  if (EndMonitorObservation(lease, {{0, "native-client-file"}}, true,
                            &unstarted, &changed))
    return 3;
  {
    std::ofstream prior(root + "/prior-file");
    prior << "prior";
    if (!prior)
      return 4;
  }
  ObservationInterval interval;
  if (!BeginMonitorObservation(lease, initial.cursor, &interval) ||
      !interval.started || interval.fallback_reason.empty())
    return 4;
  bool prior_found = false;
  for (const auto& path : interval.prior_changes)
    prior_found |= path.relative_path == "prior-file";
  if (!prior_found)
    return 4;
  {
    std::ofstream file(root + "/native-client-file");
    file << "value";
    if (!file)
      return 5;
  }
  if (!EndMonitorObservation(lease, {{0, "native-client-file"}}, true,
                             &interval, &changed) ||
      !interval.finished || !interval.affected ||
      interval.fallback_reason != "dependency changed during observation")
    return 6;
  if (EndMonitorObservation(lease, {{0, "native-client-file"}}, true, &interval,
                            &changed))
    return 7;
  bool found = false;
  for (const auto& path : changed.paths)
    found |= path.root_id == 0 && path.relative_path == "native-client-file";
  if (!found)
    return 8;
  {
    std::ofstream file(root + "/hardlink-source");
    file << "shared";
    if (!file)
      return 9;
  }
  if (link((root + "/hardlink-source").c_str(),
           (root + "/hardlink-alias").c_str()) != 0 ||
      symlink("native-client-file", (root + "/symlink-alias").c_str()) != 0)
    return 9;
  std::vector<MonitorPathCoverage> paths;
  if (!CheckMonitorCoverage(lease,
                            {{0, "native-client-file"},
                             {0, "missing"},
                             {0, ".git/config"},
                             {0, "hardlink-alias"},
                             {0, "symlink-alias"},
                             {kMonitorExternalRoot, "/tmp"},
                             {kMonitorExternalRoot, "/unsubscribed"}},
                            &paths) ||
      paths.size() != 7 ||
      paths[0].fallback_reason != "class requires strong validation" ||
      paths[1].fallback_reason !=
          "missing or inaccessible path requires scan" ||
      paths[2].fallback_reason != "excluded subtree requires scan" ||
      paths[3].fallback_reason != "hardlink alias requires scan" ||
      paths[4].fallback_reason != "symlink resolution requires scan" ||
      paths[5].fallback_reason != "monitor control namespace requires scan" ||
      paths[6].fallback_reason != "outside subscribed roots requires scan")
    return 9;
  if (CheckMonitorCoverage(lease, {{0, "../escape"}}, &paths))
    return 10;
  ObservationInterval quiet;
  if (!BeginMonitorObservation(lease, changed.cursor, &quiet))
    return 11;
  {
    std::ofstream unrelated(root + "/unrelated-file");
    unrelated << "other";
    if (!unrelated)
      return 11;
  }
  if (!EndMonitorObservation(lease, {{0, "native-client-file"}}, true, &quiet,
                             &changed) ||
      quiet.affected || quiet.uncovered || quiet.fallback_reason.empty() ||
      quiet.path_fallback_reasons !=
          std::vector<std::string>{"class requires strong validation"})
    return 11;
  ObservationInterval incomplete;
  if (!BeginMonitorObservation(lease, changed.cursor, &incomplete) ||
      !EndMonitorObservation(lease, {}, false, &incomplete, &changed) ||
      !incomplete.uncovered ||
      incomplete.fallback_reason != "incomplete dependency set")
    return 12;
  if (!ReleaseSubscription(lease))
    return 13;
  {
    MonitorAdoptionFence fence;
    if (!fence.Begin({root}, {"namespace"}))
      return 14;
    int channel[2];
    if (pipe(channel))
      return 15;
    const pid_t child = fork();
    if (child < 0)
      return 16;
    if (!child) {
      close(channel[0]);
      fence.DisownAfterFork();
      std::ifstream input(root + "/native-client-file");
      std::string value;
      if (!(input >> value) || value != "value")
        _exit(17);
      MonitorChildReceipt receipt;
      std::string encoded;
      if (!fence.CaptureChildAfterReads(&receipt) ||
          !EncodeMonitorChildReceipt(receipt, &encoded) ||
          write(channel[1], encoded.data(), encoded.size()) !=
              static_cast<ssize_t>(encoded.size()))
        _exit(17);
      close(channel[1]);
      _exit(0);
    }
    close(channel[1]);
    std::string encoded;
    char bytes[4096];
    ssize_t count;
    while ((count = read(channel[0], bytes, sizeof(bytes))) > 0)
      encoded.append(bytes, count);
    close(channel[0]);
    int status = 0;
    if (count < 0 || waitpid(child, &status, 0) != child ||
        !WIFEXITED(status) || WEXITSTATUS(status) != 0)
      return 18;
    MonitorChildReceipt receipt;
    if (!DecodeMonitorChildReceipt(encoded, &receipt) ||
        DecodeMonitorChildReceipt(encoded + "x", &receipt))
      return 19;
    {
      std::ofstream changed_after_child(root + "/native-client-file",
                                        std::ios::app);
      changed_after_child << "later";
      if (!changed_after_child)
        return 20;
    }
    MonitorAdoptionResult result;
    if (!fence.FinishAfterChild(receipt, {{0, "native-client-file"}}, true,
                                &result) ||
        !result.ordinary_validation_required || !result.interval.affected ||
        result.changes.cursor.sequence < receipt.after.sequence ||
        fence.FinishAfterChild(receipt, {{0, "native-client-file"}}, true,
                               &result))
      return 21;
  }
  {
    MonitorAdoptionFence fence;
    if (!fence.Begin({root}, {"namespace"}))
      return 22;
    MonitorChildReceipt receipt;
    if (!fence.CaptureChildAfterReads(&receipt))
      return 23;
    ++receipt.before.sequence;
    MonitorAdoptionResult result;
    if (fence.FinishAfterChild(receipt, {}, false, &result) ||
        !result.ordinary_validation_required)
      return 24;
  }
  return 0;
}
