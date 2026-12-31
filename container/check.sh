#!/usr/bin/env bash
# Checks the image (container/Dockerfile) without a Hub: container/check.sh <image>
# Run by .github/workflows/container.yml.
set -euo pipefail

IMAGE=$1
FOLDER=$(mktemp -d)
trap 'rm -rf "$FOLDER"' EXIT
failed=0

# check <what> <exit status> <text of the output> <docker run arguments...>
check() {
    local what=$1 status=$2 text=$3 out rc=0
    shift 3
    out=$(timeout 120 docker run --rm --network none "$@" 2>&1 </dev/null) || rc=$?
    if [ "$rc" -eq "$status" ] && grep -qF -- "$text" <<< "$out"; then
        echo "  PASS $what"
    else
        printf '  FAIL %s (exit status %s, not %s with "%s")\n%s\n' "$what" "$rc" "$status" "$text" "$out"
        failed=1
    fi
}

# a user id the image has no name for, as docker run --user "$(id -u):$(id -g)" gives on a NAS
me=(--user "$(id -u):$(id -g)" -v "$FOLDER:/data" "$IMAGE")

check "without a folder on /data nothing runs" 1 "No folder is mounted on /data" "$IMAGE"
check "a folder the user cannot write to is named" 1 "cannot write to the folder" --user 4321:4321 -v /usr:/data:ro "$IMAGE"
check "not root by default" 0 "uid=1000(hub)" --tmpfs /data:mode=1777 "$IMAGE" id
check "a key is made for a user without a name" 0 "SHA256:" "${me[@]}" ssh-keygen -t ed25519 -N '' -f /data/.ssh/harmony_owner_ed25519
check "the key stays in the folder" 0 "harmony_owner_ed25519.pub" "${me[@]}" ls /data/.ssh
check "ssh, scp and 7-Zip are there" 0 "/usr/bin/7z" "${me[@]}" which ssh scp 7z
for tool in install_hub install_kernel6 root_hub_lan rollback_kernel6 backup_hub; do
    check "$tool.py starts" 0 "usage: $tool.py" "${me[@]}" python "tools/$tool.py" --help
done
check "a Hub that does not answer is said so" 1 "is reachable on 192.0.2.1" \
    "${me[@]}" python tools/install_hub.py --method lan --hub-ip 192.0.2.1
exit "$failed"
