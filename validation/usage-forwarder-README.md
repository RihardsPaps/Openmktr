<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Native process measurement prototype

The [campaign runner](campaign_measure.py) normally launches each tool
directly. Its optional [native supervisor](usage_forwarder.c) starts the
target after the Python process has been replaced. This separates the
target's resource measurements from the Python runner's previous high-water
mark. The existing runner measurements remain available for comparison.

To inspect the protocol on Linux with the reference toolchain, use an empty
private directory and a target with a controlled environment. The receipt
**includes the full environment, command line and working directory**.
Keep it local and out of source control.

```sh
umask 077
scratch=$(mktemp -d)
clang -std=c17 -O2 -Wall -Wextra -Werror -fuse-ld=lld \
  validation/usage_forwarder.c -o "$scratch/usage-forwarder"
env -i PATH=/usr/bin:/bin "$scratch/usage-forwarder" \
  --receipt "$scratch/inner.json" -- /bin/sh -c 'exit 0'
```

Use absolute paths to the target and receipt. The supervisor uses `execve`
directly, with no executable search or implicit shell. It creates a fresh
receipt with exclusive access. The [integration checks](native-usage-integration-README.md)
require exact executable, source, image and runtime identities. A locally
compiled probe may differ from the pinned binary.

| Measurement | Scope |
| --- | --- |
| Outer wall time | Includes supervisor startup and receipt publication. |
| Inner wall time | Covers the interval immediately before fork through the blocking `wait4`. |
| Inner CPU time | Covers the target and descendants accounted for through its wait chain. Do not add it to outer CPU time. |
| Inner maximum RSS | Includes pre-exec memory. It cannot establish the simultaneous peak of a whole process tree. |

A receipt alone cannot establish that every descendant finished. A timeout,
interruption or failed outer command still fails the run. The prototype does
not qualify a project or establish a performance or memory improvement.
