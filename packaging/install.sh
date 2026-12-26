#!/bin/sh
# SPDX-License-Identifier: MPL-2.0
# Install a verified, extracted release archive in a user-owned prefix.
set -eu
case "${1:-}" in
    --versioned|--switch|--remove)
        exec python3 "$(dirname "$0")/install_version.py" "$@"
        ;;
esac
prefix=${1:-"$HOME/.local"}
case "$prefix" in /*) ;; *) echo "Supply an absolute prefix" >&2; exit 2 ;; esac
cd "$(dirname "$0")"
for file in bin/omktr libexec/openmktr share/openmktr; do
    if [ -e "$prefix/$file" ] || [ -L "$prefix/$file" ]; then
        echo "Already installed: $prefix/$file. Choose another prefix or remove the previous installation." >&2
        exit 1
    fi
done
mkdir -p "$prefix/bin" "$prefix/libexec" "$prefix/share/openmktr"
cp -R LICENSE NOTICE LICENSES docs README.txt runtime-dependencies.txt tools packaging "$prefix/share/openmktr/"
cp -p bin/omktr "$prefix/bin/"
cp -R libexec/openmktr "$prefix/libexec/"
printf 'Installed in %s/bin\n' "$prefix"
