# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.
"""Independent graph switches used by cross-feature regression tests."""
import os

FEATURES = ("recursive", "monitor", "depfiles", "statement_replay", "pinned_recipes")
ALL_FEATURES = tuple("--internal-enable-graph-optimization=" + f for f in FEATURES)


def graph_flags(case):
    if case == "features":
        return ALL_FEATURES
    if case not in ("default", "off"):
        raise ValueError(case)
    return ("--internal-graph-optimizations=" + case,)


def test_features():
    value = os.environ.get("OMKTR_TEST_GRAPH_FEATURES")
    if not value:
        return ()
    names = value.split(",")
    if not set(names).issubset(FEATURES):
        raise ValueError("Unknown feature in OMKTR_TEST_GRAPH_FEATURES")
    return tuple("--internal-enable-graph-optimization=" + name for name in names)
