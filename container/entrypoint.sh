#!/bin/sh
# Checks the mounted folder, then runs the command: a tool of the release, as the guides write it.
set -eu

# A key made in a container that is then removed would lock its user out of the Hub
if ! grep -q " /data " /proc/mounts; then
    echo "[-] No folder is mounted on /data: the Hub's SSH key and the backups would be lost." >&2
    echo "    Add -v \"\$PWD/harmony-ng:/data\" to docker run. Nothing was changed." >&2
    exit 1
fi
if ! { mkdir -p -m 700 /data/.ssh && [ -w /data ] && [ -w /data/.ssh ]; } 2>/dev/null; then
    echo "[-] User $(id -u) of the container cannot write to the folder mounted on /data." >&2
    echo "    Make the folder before the first run, and add --user \"\$(id -u):\$(id -g)\". Nothing was changed." >&2
    exit 1
fi
if ! id -un >/dev/null 2>&1; then
    echo "user:x:$(id -u):$(id -g)::/data:/bin/sh" >> /etc/passwd
fi
exec "$@"
