#!/usr/bin/env bash
set -euo pipefail

# Ignore unrelated third-party feeds on hosted runners.
sources=/etc/apt/sources.list.d/ubuntu.sources
if [[ ! -s "$sources" ]]; then
    echo "Missing or empty Ubuntu package source file: $sources" >&2
    exit 1
fi

options=(-o "Dir::Etc::sourcelist=$sources" -o Dir::Etc::sourceparts=-)
sudo apt-get "${options[@]}" update
sudo apt-get "${options[@]}" install -y "$@"
