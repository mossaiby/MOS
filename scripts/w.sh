#!/bin/sh
# Run a command inside the MOS WSL build environment from Git Bash / Windows.
# The repository root is wherever this script lives, as a Windows path (wsl --cd accepts one).
root=$(cd "$(dirname "$0")/.." && pwd -W)
MSYS_NO_PATHCONV=1 exec wsl.exe -d Ubuntu-26.04 --cd "$root" -- bash -lc "$*"
