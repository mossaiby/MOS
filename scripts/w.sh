#!/bin/sh
# Run a command inside the MOS WSL build environment from Git Bash / Windows.
MSYS_NO_PATHCONV=1 exec wsl.exe -d Ubuntu-26.04 --cd /mnt/d/Research/AltOS -- bash -lc "$*"
