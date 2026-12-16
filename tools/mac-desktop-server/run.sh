#!/bin/sh
# Builds and runs the Mac desktop server (macOS 14+, needs Xcode or the
# Command Line Tools: `xcode-select --install`).
#
#   ./run.sh          # port 4274
#   ./run.sh 5000     # another port
set -e
cd "$(dirname "$0")"
if [ ! -x .build/mac-desktop-server ] || [ MacDesktopServer.swift -nt .build/mac-desktop-server ]; then
    mkdir -p .build
    echo "Compiling mac-desktop-server..."
    swiftc -O -o .build/mac-desktop-server MacDesktopServer.swift
fi
exec .build/mac-desktop-server "$@"
