#!/usr/bin/env python3
"""Check arena adoption and live fallback across mixed-root edits."""

import json
import os
from pathlib import Path
import subprocess
import tempfile


def run_case(binary, mode):
    with tempfile.TemporaryDirectory(prefix="omktr-mixed-diagnostic-") as name:
        root = Path(name)
        (root / "clean.src").write_text("clean")
        (root / "change.src").write_text("change")
        makefile = (
            ".SUFFIXES:\nclean.cap: clean.src\n\t@printf clean > clean.cap\n"
            "change.cap: change.src\n\t@printf old > change.cap\n"
        )
        (root / "Makefile").write_text(makefile)
        env = os.environ.copy()
        env.pop("r", None)
        targets = ["change.cap", "clean.cap"] if mode in ("reverse", "observer_reverse") else ["clean.cap", "change.cap"]
        changed_makefile = makefile.replace("printf old", "printf new")
        if mode == "shared":
            changed_makefile = changed_makefile.replace("change.cap: change.src", "change.cap: clean.src")
        if mode.startswith("observer"):
            changed_makefile = changed_makefile.replace(
                "@printf new > change.cap",
                "@printf new > change.cap\n\t@printf '%s' '$(.VARIABLES)' > observer",
            )
        observations = []
        for sequence in range(1, 5):
            if sequence == 3:
                if mode == "alias":
                    for output in ("clean.cap", "change.cap"):
                        (root / output).unlink()
                        (root / output).symlink_to("missing.out")
                (root / "Makefile").write_text(changed_makefile)
            stats = root / f"stats-{sequence}.jsonl"
            subprocess.run(
                [str(binary), "--emit-ninja=.", "--internal-graph-capsules=reuse",
                 "--internal-capsule-engine=arena", "--internal-capsule-recipe-identity=full",
                 f"--stats-json={stats}", *targets],
                cwd=root, env=env, check=True,
            )
            subprocess.run(["ninja", "-j1", *targets], cwd=root, env=env, check=True)
            clean = (root / "clean.cap").read_text()
            changed = (root / "change.cap").read_text()
            if mode == "alias" and sequence >= 3:
                assert clean == changed and clean in ("clean", "new")
            else:
                assert clean == "clean"
                assert changed == ("new" if sequence >= 3 else "old")
            if sequence == 3:
                counters = {}
                for line in stats.read_text().splitlines():
                    counters.update(json.loads(line).get("counters", {}))
                assert counters["capsule.safety.loaded_generations"] > 0
                assert counters["capsule.batch_roots_compiled"] == 2
                assert counters.get("capsule.arena.authoritative_adoptions", 0) == (mode != "alias")
                assert counters.get("capsule.consumer_entries", 0) == (mode in ("mixed", "shared", "reverse"))
            if mode.startswith("observer") and sequence >= 3:
                observations.append((root / "observer").read_bytes())

        if observations:
            # Keep the path identical. Interned paths can affect .VARIABLES order.
            (root / "change.cap").unlink()
            (root / "observer").unlink()
            subprocess.run([str(binary), "--emit-ninja=.", "--internal-graph-capsules=off", *targets],
                           cwd=root, env=env, check=True)
            subprocess.run(["ninja", "-j1", *targets], cwd=root, env=env, check=True)
            assert observations == [(root / "observer").read_bytes()] * 2


if __name__ == "__main__":
    binary = Path(os.environ["OMKTR_BINARY"]).resolve()
    for case in ("mixed", "observer", "observer_reverse", "shared", "reverse", "alias"):
        run_case(binary, case)
