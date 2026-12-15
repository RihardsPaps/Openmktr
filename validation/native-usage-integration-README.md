<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Opt-in campaign resource measurements

The [campaign runner](campaign_measure.py) uses its normal timing and resource
accounting by default. Passing `native_usage=binding` to `Runner` adds the
[native supervisor](usage-forwarder-README.md) for a separate measurement
matrix. The [validator](campaign_native_usage.py) pins the image, source,
executable and musl hashes. Its checks require Linux, a waitable child process,
and access to the registered local artifacts. The repository does not
distribute the pinned executable.

## Binding format

The example shows the field names and the required ABI. Supply the actual
paths and identities for the registered environment. The `image_id` field
must equal `IMAGE_ID` in the validator.

```json
{
  "schema": 1,
  "prototype_only": true,
  "new_matrix_id": "NEW-reviewed-matrix-identity",
  "image_id": "sha256:ACTUAL_REVIEWED_IMAGE_DIGEST",
  "runtime_inspect": {"path": "/local/frozen/docker-inspect.json", "sha256": "ACTUAL_HASH"},
  "helper": {"path": "/local/frozen/usage-forwarder", "sha256": "000add89812a1305714c1716e4d39e5fcb010b407a07b2b7ef0b72fd38ca6dcf"},
  "source": {"path": "/local/frozen/usage_forwarder.c", "sha256": "08d026ca9289cbe1fdc18e2375d0c7dc4fa4e2dc78d0521a8d83141b9baa5d7b"},
  "abi": {
    "interpreter": {"path": "/lib/ld-musl-x86_64.so.1", "sha256": "3b36d705590fde647efe92504439c75add43890b20ff9d6bad30ad12fbf12c19"},
    "libc": {"path": "/lib/libc.so", "sha256": "3b36d705590fde647efe92504439c75add43890b20ff9d6bad30ad12fbf12c19"},
    "needed": ["libc.so"]
  },
  "targets": {
    "baseline": {"path": "/local/frozen/baseline", "sha256": "ACTUAL_BASELINE_HASH"},
    "candidate": {"path": "/local/frozen/candidate", "sha256": "ACTUAL_CANDIDATE_HASH"}
  }
}
```

## Validation and interpretation

The saved Docker inspection document must match the image and host name.
The check also examines live mounts, installed library aliases and file hashes.
Source, helper, inspection, receipt and target paths use the campaign's
local-volume checks. Both targets need distinct absolute paths even for a
same-binary control. Registration and verification can warm executable pages,
so these observations cannot establish cold-start performance.

The journal records the launched helper as `command` and the original target
as `requested_command`. Supply string arguments and a complete environment.
For byte arguments, use `os.fsdecode` to preserve undecodable bytes. The raw
receipt contains the full environment. Keep the directory owner-private
(mode 0700) and the receipt owner-readable and writable only (mode 0600).

A valid receipt must be a bounded regular file with one link. The validator
checks its contents against the expected invocation, executable identities,
process identifiers and termination status. It rejects missing, malformed
or changed receipts. The outer command status remains authoritative. Invalid
evidence on an otherwise successful command produces
`resource-evidence-invalid` and marks the observation incomplete.

[Tests](../tests/campaign_native_usage.py) exercise binding checks and receipt
validation. Keep resource interpretation separate from the campaign's
acceptance criteria.
