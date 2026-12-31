#!/bin/sh
# tests/suite_groups.sh: every firmware test file runs in exactly one CI group, the groups follow
# the times in tests/suite.d/times.txt, and the CI matrix runs every group.
set -u
unset SUITE_GROUP SUITE_GROUPS SUITE_JOBS SUITE_PART SUITE_SANITIZE SUITE_MIPS SUITE_FILE_SECONDS # of the run this test is part of
TESTS="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$TESTS/.." && pwd)"
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
fail=0
ok() { echo "  ok   $1"; }
bad() { echo "  FAIL $1"; fail=1; }
echo "CI suite groups"

# 1. The real files: each group count splits them without a gap or a double
all=$(for f in "$TESTS"/suite.d/*.sh; do n=$(basename "$f" .sh); case "$n" in *host-tools*) ;; *) echo "$n" ;; esac; done | LC_ALL=C sort)
for n in 1 2 3 4 5 6 7 8; do
    got=$(g=1; while [ "$g" -le "$n" ]; do sh "$TESTS/suite_groups.sh" "$n" "$g" || echo "ERROR group $g"; g=$((g + 1)); done | LC_ALL=C sort)
    if [ "$got" = "$all" ]; then ok "$n groups run every file once"; else bad "$n groups: the groups do not add up to the files"; fi
done

# 2. times.txt names existing files of the suite, once each, with whole seconds
listed=$(grep -v '^#' "$TESTS/suite.d/times.txt" | grep -v '^[[:space:]]*$')
if printf '%s\n' "$listed" | awk 'NF != 2 || $2 !~ /^[0-9]+$/ { bad = 1 } END { exit bad }'; then ok "times.txt: a name and whole seconds per line"; else bad "times.txt: a line is not <name> <seconds>"; fi
dups=$(printf '%s\n' "$listed" | awk '{ print $1 }' | LC_ALL=C sort | uniq -d)
if [ -z "$dups" ]; then ok "times.txt: no file twice"; else bad "times.txt: twice: $dups"; fi
stale=$(printf '%s\n' "$listed" | awk '{ print $1 }' | while read -r name; do
    case "$name" in *host-tools*) echo "$name"; continue ;; esac
    [ -f "$TESTS/suite.d/$name.sh" ] || echo "$name"
done)
if [ -z "$stale" ]; then ok "times.txt: every name is a firmware test file"; else bad "times.txt: no such firmware test file: $stale"; fi

# 3. ci.yml runs groups 1 to SUITE_GROUPS, and SUITE_GROUPS is the count of the matrix
ci="$ROOT/.github/workflows/ci.yml"
matrix=$(sed -n 's/^ *group: *\[\(.*\)\] *$/\1/p' "$ci" | tr -d ' ')
count=$(sed -n 's/^ *SUITE_GROUPS: *\([0-9][0-9]*\) *$/\1/p' "$ci")
want=$(i=1; while [ "$i" -le "${count:-0}" ]; do printf '%s' "$i"; [ "$i" -lt "$count" ] && printf ','; i=$((i + 1)); done)
if [ -n "$count" ] && [ "$matrix" = "$want" ]; then ok "ci.yml: matrix $matrix and SUITE_GROUPS $count agree"; else bad "ci.yml: matrix '$matrix' and SUITE_GROUPS '$count' do not agree"; fi
# each machine runs its own group: SUITE_GROUP is the matrix value, once
# shellcheck disable=SC2016 # the ${{ }} is GitHub's, matched as text
own=$(grep -c '^ *SUITE_GROUP: *\${{ *matrix\.group *}} *$' "$ci"); any=$(grep -c '^ *SUITE_GROUP:' "$ci")
if [ "$own" -eq 1 ] && [ "$any" -eq 1 ]; then ok "ci.yml: SUITE_GROUP is the group of the matrix"; else bad "ci.yml: SUITE_GROUP is not \${{ matrix.group }} ($own of $any lines)"; fi

# 4. The dealing itself, in a scratch tree: longest first to the emptiest group, 60 s without a
# time, host-tools files left out, names in order within a group
mkdir -p "$work/tests/suite.d"
cp "$TESTS/suite_groups.sh" "$work/tests/"
for n in 10-a 20-b 30-c 40-d 50-e 60-f-host-tools; do : > "$work/tests/suite.d/$n.sh"; done
printf '%s\n' "# comment" "10-a 100" "20-b 70" "30-c 50" "40-d 50" "" > "$work/tests/suite.d/times.txt"
# order 10-a 100, 20-b 70, 50-e 60 (no time), 30-c 50, 40-d 50; two groups:
# 10-a -> 1 (100), 20-b -> 2 (70), 50-e -> 2 (130), 30-c -> 1 (150), 40-d -> 2 (180)
g1=$(sh "$work/tests/suite_groups.sh" 2 1 | tr '\n' ' ')
g2=$(sh "$work/tests/suite_groups.sh" 2 2 | tr '\n' ' ')
if [ "$g1" = "10-a 30-c " ] && [ "$g2" = "20-b 40-d 50-e " ]; then ok "longest first, to the group with the least"; else bad "dealt '$g1' / '$g2'"; fi
g3=$(sh "$work/tests/suite_groups.sh" 6 6 | tr '\n' ' ')
if [ -z "$g3" ]; then ok "more groups than files: the last ones are empty"; else bad "group 6 of 6 got '$g3'"; fi
for args in "" "2" "0 1" "2 0" "2 3" "x 1" "2 01"; do
    # shellcheck disable=SC2086
    if sh "$work/tests/suite_groups.sh" $args >/dev/null 2>&1; then bad "suite_groups.sh $args accepted"; else ok "suite_groups.sh '$args' refused"; fi
done

# 5. tests/run_mock_suite.sh runs the files of its group and no other, refuses SUITE_GROUP without
# SUITE_GROUPS, a group without files, and a failing suite_groups.sh (scratch tree, stand-in files)
mkdir -p "$work/run/tests/suite.d" "$work/run/tests/mock_hardware" "$work/bin"
cp "$TESTS/run_mock_suite.sh" "$TESTS/suite_groups.sh" "$work/run/tests/"
echo 'int mock_hardware_stand_in;' > "$work/run/tests/mock_hardware/mock_hardware.c"
for n in 10-a 10-ab 20-b 30-c 40-host-tools; do echo "echo $n >> \"\$BUILD_DIR/ran.txt\"" > "$work/run/tests/suite.d/$n.sh"; done
printf '%s\n' "10-a 30" "10-ab 20" "20-b 10" "30-c 5" > "$work/run/tests/suite.d/times.txt"
ran="$work/run/build/tmp/test_host/ran.txt"
# 10-a -> 1 (30), 10-ab -> 2 (20), 20-b -> 2 (30), 30-c -> 1 (35)
rm -f "$ran"; SUITE_GROUP=1 SUITE_GROUPS=2 bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; rc1=$?; r1=$(tr '\n' ' ' < "$ran" 2>/dev/null)
rm -f "$ran"; SUITE_GROUP=2 SUITE_GROUPS=2 bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; rc2=$?; r2=$(tr '\n' ' ' < "$ran" 2>/dev/null)
if [ "$rc1" -eq 0 ] && [ "$rc2" -eq 0 ] && [ "$r1" = "10-a 30-c " ] && [ "$r2" = "10-ab 20-b " ]; then ok "run_mock_suite.sh runs the files of its group"; else bad "run_mock_suite.sh ran '$r1' ($rc1) / '$r2' ($rc2)"; fi
rm -f "$ran"; env -u SUITE_GROUP -u SUITE_GROUPS bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; rc=$?; r=$(tr '\n' ' ' < "$ran" 2>/dev/null)
if [ "$rc" -eq 0 ] && [ "$r" = "10-a 10-ab 20-b 30-c " ]; then ok "run_mock_suite.sh without a group runs every file"; else bad "run_mock_suite.sh without a group ran '$r' ($rc)"; fi
for pair in "1:" ":2" "3:2" "0:2" "1:x"; do
    if SUITE_GROUP=${pair%%:*} SUITE_GROUPS=${pair##*:} bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; then bad "run_mock_suite.sh SUITE_GROUP='${pair%%:*}' SUITE_GROUPS='${pair##*:}' accepted"; else ok "run_mock_suite.sh SUITE_GROUP='${pair%%:*}' SUITE_GROUPS='${pair##*:}' refused"; fi
done
if SUITE_GROUP=5 SUITE_GROUPS=5 bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; then bad "run_mock_suite.sh passed a group without files"; else ok "run_mock_suite.sh refuses a group without files"; fi
# SUITE_JOBS: every file once, two at a time (10-a and 10-ab each wait for the other), a failed file
# fails the run. A stand-in for sudo runs the file without the namespaces, which need root
mkdir "$work/sudo"
cp "$TESTS/suite_parallel.sh" "$work/run/tests/"
printf 'def build_hub_daemon_test(): pass\ndef build_hub_fetch_test(): pass\n' > "$work/run/tests/hub_harness.py"
cat > "$work/sudo/sudo" <<'S'
#!/bin/bash
while [ $# -gt 0 ] && [ "$1" != --inside ]; do case "$1" in rm|pkill) exec "$@" ;; esac; case "$1" in */suite_parallel.sh) script=$1 ;; esac; shift; done
# the last arguments are for the pkill of an interrupted run, which looks for --inside <work>
exec bash "$script" --run "$2" "$3" --inside "$2" -
S
chmod +x "$work/sudo/sudo"
for n in 10-a:10-ab 10-ab:10-a; do
    echo "touch \"\$BUILD_DIR/${n%:*}.up\"; for i in \$(seq 100); do [ -e \"\$BUILD_DIR/${n#*:}.up\" ] && break; sleep 0.1; done; [ -e \"\$BUILD_DIR/${n#*:}.up\" ]; echo ${n%:*} >> \"\$BUILD_DIR/ran.txt\"" > "$work/run/tests/suite.d/${n%:*}.sh"
done
rm -f "$ran"; PATH="$work/sudo:$PATH" RUNNER_TEMP="$work" SUITE_JOBS=2 bash "$work/run/tests/run_mock_suite.sh" >"$work/jobs.log" 2>&1; rc=$?; r=$(LC_ALL=C sort "$ran" 2>/dev/null | tr '\n' ' ')
if [ "$rc" -eq 0 ] && [ "$r" = "10-a 10-ab 20-b 30-c " ]; then ok "SUITE_JOBS=2 runs every file once, two at a time"; else bad "SUITE_JOBS=2 ran '$r' ($rc)"; cat "$work/jobs.log"; fi
echo "false" > "$work/run/tests/suite.d/20-b.sh"
if PATH="$work/sudo:$PATH" RUNNER_TEMP="$work" SUITE_JOBS=2 bash "$work/run/tests/run_mock_suite.sh" >"$work/jobs.log" 2>&1; then bad "SUITE_JOBS=2 passed although a file failed"; elif grep -q 'FAILED test groups: 20-b$' "$work/jobs.log"; then ok "SUITE_JOBS=2 fails with the file that failed"; else bad "SUITE_JOBS=2 does not name the failed file"; cat "$work/jobs.log"; fi
jobs2() { rm -f "$ran"; PATH="$work/sudo:$PATH" RUNNER_TEMP="$work/rt" SUITE_JOBS=2 "$@" bash "$work/run/tests/run_mock_suite.sh" >"$work/jobs.log" 2>&1; }
mkdir "$work/rt"
for n in 10-a 10-ab 20-b 30-c; do echo "echo out-$n; sleep 0.3" > "$work/run/tests/suite.d/$n.sh"; done
printf '%s\n' "10-a 5" "10-ab 20" "20-b 10" "30-c 40" > "$work/run/tests/suite.d/times.txt"
jobs2 env; rc=$?
started=$(sed -n 's/^\[-\] Starting test group //p' "$work/jobs.log" | tr '\n' ' ')
most=$(awk '/^\[-\] Starting/ { if (++n > m) m = n } /^\[-\] Test group .* took/ { n-- } END { print m + 0 }' "$work/jobs.log")
if [ "$rc" -eq 0 ] && [ "$started" = "30-c 10-ab 20-b 10-a " ]; then ok "SUITE_JOBS: the longest file first"; else bad "SUITE_JOBS started '$started' ($rc)"; fi
if [ "$most" -eq 2 ]; then ok "SUITE_JOBS=2: never more than two"; else bad "SUITE_JOBS=2 had $most at a time"; fi
if [ "$(grep -c '^out-' "$work/jobs.log")" -eq 4 ]; then ok "SUITE_JOBS prints the log of every file"; else bad "SUITE_JOBS lost a log"; fi
if [ -z "$(ls "$work/rt")" ]; then ok "SUITE_JOBS leaves no work folder"; else bad "SUITE_JOBS left $(ls "$work/rt")"; fi
echo "echo out-30-c; false" > "$work/run/tests/suite.d/30-c.sh"
if jobs2 env; then bad "a failed file passed"; elif grep -q '^out-30-c' "$work/jobs.log" && ! grep -q 'out-10-a$' "$work/jobs.log"; then ok "after a failure no other file starts, and its log is there"; else bad "after a failure other files start, or its log is lost"; fi
if jobs2 env SUITE_MIPS=1; then bad "SUITE_MIPS=1 with SUITE_JOBS accepted"; elif grep -q 'runs without SUITE_JOBS' "$work/jobs.log"; then ok "SUITE_MIPS=1 with SUITE_JOBS refused"; else bad "SUITE_MIPS=1 with SUITE_JOBS: another error"; fi
if jobs2 env SUITE_PART=20-b; then bad "SUITE_PART with SUITE_JOBS accepted"; elif grep -q 'SUITE_PART runs one file' "$work/jobs.log"; then ok "SUITE_PART with SUITE_JOBS refused"; else bad "SUITE_PART with SUITE_JOBS: another error"; fi
# a file that hangs: stopped at its time limit, and when the run is interrupted; its log is there
echo "echo out-30-c; sleep 8" > "$work/run/tests/suite.d/30-c.sh"
if jobs2 env SUITE_FILE_SECONDS=1; then bad "a file that hangs passed"; elif grep -q '^out-30-c' "$work/jobs.log" && grep -q 'FAILED: test group 30-c, exit status 124' "$work/jobs.log"; then ok "a file that hangs fails at its time limit, with its log"; else bad "a file that hangs: no log or no time limit"; cat "$work/jobs.log"; fi
begin=$(date +%s)
if jobs2 timeout 2; then bad "an interrupted run passed"; elif grep -q '^out-30-c' "$work/jobs.log" && [ $(($(date +%s) - begin)) -lt 6 ] && [ -z "$(ls "$work/rt")" ]; then ok "an interrupted run prints the log of the open file, and ends it"; else bad "an interrupted run: no log, a wait or a folder left"; cat "$work/jobs.log"; fi
if SUITE_JOBS=0 bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; then bad "SUITE_JOBS=0 accepted"; else ok "SUITE_JOBS=0 refused"; fi
printf '#!/bin/sh\nexit 1\n' > "$work/bin/awk"; chmod +x "$work/bin/awk"
if PATH="$work/bin:$PATH" SUITE_GROUP=1 SUITE_GROUPS=2 bash "$work/run/tests/run_mock_suite.sh" >/dev/null 2>&1; then bad "run_mock_suite.sh passed although suite_groups.sh failed"; else ok "run_mock_suite.sh stops when suite_groups.sh fails"; fi

[ "$fail" -eq 0 ] && echo "test_suite_groups: all checks passed"
exit "$fail"
