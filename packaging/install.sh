#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Install a verified, extracted release archive in a user-owned prefix.
set -eu
prefix=${1:-"$HOME/.local"}
case "$prefix" in /*) ;; *) echo "Supply an absolute prefix" >&2; exit 2 ;; esac
cd "$(dirname "$0")"
mkdir -p "$prefix/bin" "$prefix/share/openmktr"
for file in bin/omktr bin/omktr-workspace bin/omktr-compare; do
    if [ -e "$prefix/$file" ] || [ -L "$prefix/$file" ]; then
        echo "Already installed: $prefix/$file. Choose another prefix or remove the previous installation." >&2
        exit 1
    fi
done
cp -R LICENSE NOTICE LICENSES docs README.txt runtime-dependencies.txt tools packaging "$prefix/share/openmktr/"
cp -p bin/omktr bin/omktr-workspace bin/omktr-compare "$prefix/bin/"
printf 'Installed in %s/bin\n' "$prefix"
