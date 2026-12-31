#!/bin/bash
# Runs test group files side by side on one machine: sourced by tests/run_mock_suite.sh when
# SUITE_JOBS is more than 1 (CI). Linux with sudo only; without SUITE_JOBS nothing here is used.
#
# The tests share fixed ports, fixed names in /tmp and the build folder, so each file runs in its
# own namespaces:
# - mounts: an empty /tmp, and the checkout as an overlay (what a test writes there stays its own);
# - network: a loopback of its own, and a LAN interface with a default route that leads nowhere;
# - processes: what a test leaves behind ends with its file.
# The tests run as the calling user, as without SUITE_JOBS. No test may need the internet.
set -euo pipefail

if [ "${1:-}" = --inside ]; then # as root, in the new namespaces: --inside <work> <file> <uid> <gid>
    own="$2/$3"
    repo="$(cd "$(dirname "$0")/.." && pwd)"
    mkdir -p "$own/upper" "$own/overlay" "$own/tmp"
    chown "$4:$5" "$own/upper"
    chmod 1777 "$own/tmp"
    mount -t overlay overlay -o "lowerdir=$repo,upperdir=$own/upper,workdir=$own/overlay" "$repo"
    mount --bind "$own/tmp" /tmp
    ip link set lo up
    ip link add lan0 type veth peer name lan1
    ip addr add 10.213.0.2/24 dev lan0
    ip link set lan1 up
    ip link set lan0 up
    ip route add default via 10.213.0.1
    # a gateway that never answers: a packet to an outside address is lost, not refused
    ip neigh add 10.213.0.1 lladdr 02:00:00:00:00:01 dev lan0 nud permanent
    cd "$repo"
    # keep: the change of the user would clear the signal that ends this with unshare (--kill-child)
    exec setpriv --pdeathsig keep --reuid "$4" --regid "$5" --init-groups bash "$repo/tests/suite_parallel.sh" --run "$2" "$3"
fi

if [ "${1:-}" = --run ]; then # as the user again: --run <work> <file>
    # sudo drops variables (PATH, LD_LIBRARY_PATH): the caller's, as they were
    . "$2/env"
    unset SUITE_GROUP SUITE_GROUPS SUITE_JOBS
    # a file that hangs fails with its log, before the time limit of the CI job ends everything.
    # No exec: this bash is process 1 of the namespace and reaps what the tests leave behind
    rc=0
    SUITE_PART="$3" timeout -k 10 "${SUITE_FILE_SECONDS:-1200}" bash "$(dirname "$0")/run_mock_suite.sh" || rc=$?
    [ "$rc" -ne 124 ] || echo "[-] Test group $3 stopped after ${SUITE_FILE_SECONDS:-1200} s"
    exit "$rc"
fi

declare -A suite_part_of=() # the files that run now, by process id

# At the end, also of an interrupted run: the logs of the files that did not finish, and no process
# or folder left behind
suite_parallel_end() {
    local pid
    for pid in "${!suite_part_of[@]}"; do
        echo "[-] Test group ${suite_part_of[$pid]} did not finish. Its log:"
        cat "$suite_work/${suite_part_of[$pid]}.log" || true
    done
    if [ "${#suite_part_of[@]}" -gt 0 ]; then
        # the brackets keep pkill from matching its own command line
        sudo pkill -KILL -f -- "[-]-inside $suite_work " || true
        wait || true
    fi
    sudo rm -rf "$suite_work"
}

# suite_parallel <jobs> <file>...: every file, the longest first; the log of a file is printed when
# it ends. After a failure the files that run still end, and no other starts.
suite_parallel() {
    local jobs=$1 order part done_part pid rc failed="" running=0
    local -A started=()
    shift
    # not in /tmp (each file gets its own) and not in the checkout (the overlay's lower folder)
    suite_work=$(mktemp -d "${RUNNER_TEMP:-/var/tmp}/suite.XXXXXX")
    trap suite_parallel_end EXIT
    mkdir "$suite_work/sanitize_obj"
    export SUITE_SANITIZE_OBJ="$suite_work/sanitize_obj"
    export -p > "$suite_work/env"
    order=$(printf '%s\n' "$@" | awk -v times="$SCRIPT_DIR/suite.d/times.txt" '
        BEGIN { while ((getline line < times) > 0) if (line !~ /^#/ && split(line, f, " ") == 2) secs[f[1]] = f[2] }
        { print (($0 in secs) ? secs[$0] : 60), $0 }' | LC_ALL=C sort -k1,1nr -k2 | cut -d' ' -f2)
    while read -r part || [ "$running" -gt 0 ]; do
        while [ "$running" -ge "$jobs" ] || { [ -z "$part" ] && [ "$running" -gt 0 ]; }; do
            rc=0
            wait -n -p pid || rc=$?
            running=$((running - 1))
            done_part=${suite_part_of[$pid]}
            unset "suite_part_of[$pid]"
            cat "$suite_work/$done_part.log"
            echo "[-] Test group $done_part took $((SECONDS - started[$pid])) s"
            [ "$rc" -eq 0 ] || { failed="$failed $done_part"; echo "[-] FAILED: test group $done_part, exit status $rc"; }
        done
        if [ -z "$part" ] || [ -n "$failed" ]; then continue; fi
        echo "[-] Starting test group $part"
        sudo unshare --net --mount --ipc --pid --fork --kill-child --mount-proc \
            bash "$SCRIPT_DIR/suite_parallel.sh" --inside "$suite_work" "$part" "$(id -u)" "$(id -g)" \
            > "$suite_work/$part.log" 2>&1 < /dev/null &
        suite_part_of[$!]=$part
        started[$!]=$SECONDS
        running=$((running + 1))
    done <<< "$order"
    [ -z "$failed" ] || { echo "[-] FAILED test groups:$failed"; exit 1; }
}
