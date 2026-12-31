# Test groups

All firmware tests live in this folder: `tests/run_mock_suite.sh` builds the mock hardware
library and then sources every `*.sh` file here, in name order. A file here runs in the suite's
shell, so it can use `build_test`, `SCRIPT_DIR`, `REPO_ROOT` and `BUILD_DIR`, and a failing
command stops the suite as usual (`set -e`).

Every file name starts with two digits; the suite stops on one that does not. The digits set the
order the full suite runs the files in.

CI runs the files in three groups on separate machines at the same time (`SUITE_GROUP=<g>` with
`SUITE_GROUPS=3`), and in each group four files at a time (`SUITE_JOBS=4`, see below). `tests/suite_groups.sh` deals the files into the groups by the seconds each
takes on a CI machine, listed in `times.txt` here: longest first, each to the group with the least
so far, so the groups end about the same length. A file not in `times.txt` counts as 60 s, so a
new file needs no line there; add one (or update one) when a file takes much longer than that.
Within a group the files run in name order, or with `SUITE_JOBS` the longest first. A file must not need anything another file builds or
writes: which files share a machine changes whenever a time does.

To refresh `times.txt` (when one group gets much longer than the others): take a green CI run on
main that ran the firmware tests (a push that only changes documents skips them), `gh run view <run id> --log >
ci.log`, and take the seconds of the `[-] Test group <name> took <n> s` lines of the "Firmware
Tests" jobs. Write the commit and the run id in the comment at the top.

`SUITE_JOBS=<n>` runs n files at the same time (`tests/suite_parallel.sh`; Linux with sudo, meant
for CI). Each file gets its own `/tmp`, its own copy of the checkout, its own network (loopback, and
a LAN interface that leads nowhere) and its own processes, so fixed ports and names do not collide.
The files still share the CPUs: a test must not depend on being alone on the machine. The internet
cannot be reached. The log of a file is printed when the file ends; one that takes longer than
`SUITE_FILE_SECONDS` (1200) is stopped and fails. `/tmp` is then a folder on the disk
(`$RUNNER_TEMP`, else `/var/tmp`): on ZFS some tests of `test_update_apply.py` fail there, because
they measure sizes on the disk. Set `RUNNER_TEMP` to a folder on another file system.

Files named `*host-tools*.sh` test the tools that run on the user's computer: `tests/run_host_tools.sh`
sources them instead, and `tests/run_mock_suite.sh` skips them. There they can use `SCRIPT_DIR`,
`REPO_ROOT` and `BUILD_DIR` (not `build_test`).

## Sanitizers and static analysis

CI also checks the C code for memory errors and undefined behaviour (`.github/workflows/c-checks.yml`,
when C code or the C tests change). To run the same checks locally, on Linux with gcc:

```bash
SUITE_SANITIZE=1 bash tests/run_mock_suite.sh   # the C tests under ASan and UBSan
tests/run_cppcheck.sh                           # static analysis (apt-get install cppcheck)
```

- **Sanitizers.** `tests/sanitize.sh` replaces `build_test`, so a new C test is covered without
  another line: build it with `build_test`, not with `gcc`. The Python, Node and shell tests are
  skipped. The first error (a bad access, a leak, an overflow) ends the run with its stack.
  `SUITE_GROUP` and `SUITE_GROUPS` work here too. If the tests stop with "AddressSanitizer: ...
  Shadow memory" or "personality" errors in a container, start them with `setarch -R`.
- **cppcheck.** Any finding fails. When one is wrong, change the code if that also makes it clearer,
  else put `// cppcheck-suppress <id> ; <why it is wrong>` on the line above. Use the version of
  Ubuntu 24.04 (2.13), as CI does: another one can report other things.

## The Hub's MIPS programs

The tests above build the code for the computer they run on. A few of them also run on the
programs that go on a Hub, under user-mode QEMU: the job "Compile Hub MIPS Binaries" of `ci.yml`
does it right after it built them. That shows what a build for a PC cannot: big-endian byte order,
32-bit sizes, alignment (QEMU stops a program that reads a number from an address not aligned for it), the C
library uClibc-ng with its 64-bit time, and the link of the programs themselves.

`tests/mips.sh` has the list, with the reason of each test, and what cannot run there. To add one,
write its name in that list: its line in this folder is used as it is. To run them, on x86-64 Linux
and not as root, with the Hub's toolchain in `build/toolchains`
([docs/FIRST_INSTALL_HUB.md](../../docs/FIRST_INSTALL_HUB.md)):

```bash
sudo apt-get install qemu-user-static
build/compile_all.sh hub
SUITE_MIPS=1 bash tests/run_mock_suite.sh
SUITE_MIPS=1 SUITE_MIPS_TESTS="test_icon_pack test_config_unreadable.py" bash tests/run_mock_suite.sh   # only these
```

The first failure ends the run and says which test failed, and whether it ran on the programs of
`payload/bin` or is a C test built for MIPS.
