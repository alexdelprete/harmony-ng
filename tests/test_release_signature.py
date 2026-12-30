#!/usr/bin/env python3
"""
hub_util ota-verify, the check update.sh runs before it installs anything, on a real release: the
manifest of 4.1.3 and its signature as published (tests/fixtures/ota), checked with the release key
built into hub_util, and one file of that release against its SHA-256. A changed manifest,
signature or file is refused with the reason.

Only the Hub's own hub_util has the platform of that release, so this runs in
tests/mips.sh. test_ota_verify.c has the rules, with a test key.
"""

import os
import shutil
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import BIN_DIR, TESTS_DIR  # noqa: E402

FIXTURES = os.path.join(TESTS_DIR, "fixtures", "ota")
FILE_KEY = "kernel6/kbuild-id"
failed = 0


def check(name, args, code, text):
    global failed
    r = subprocess.run([os.path.join(BIN_DIR, "hub_util"), "ota-verify"] + args,
                       capture_output=True, text=True, timeout=60)
    ok = r.returncode == code and text in (r.stdout if code == 0 else r.stderr)
    print("  %s %s" % ("PASS" if ok else "FAIL", name))
    if not ok:
        failed += 1
        print("       exit %d, stdout %r, stderr %r" % (r.returncode, r.stdout, r.stderr))


def flip_byte(src, dst, offset):
    with open(src, "rb") as f:
        data = bytearray(f.read())
    data[offset] ^= 1
    with open(dst, "wb") as f:
        f.write(data)
    return dst


def main():
    if not BIN_DIR:
        sys.exit("this runs with SUITE_MIPS=1 only (tests/mips.sh)")
    manifest, sig, file = (os.path.join(FIXTURES, n) for n in ("manifest.json", "manifest.json.sig", "kbuild-id"))
    tmp = tempfile.mkdtemp(prefix="release_sig_")
    try:
        bad = os.path.join(tmp, "changed")
        check("the release and its file are accepted", ["--class", manifest, sig, FILE_KEY + "=" + file],
              0, "4.1.3 release\n")
        # the version's last digit: still valid JSON, a changed release
        with open(manifest, "rb") as f:
            digit = f.read().index(b"4.1.3") + 4
        check("a changed manifest is refused", [flip_byte(manifest, bad, digit), sig], 1, "signature")
        check("a changed signature is refused", [manifest, flip_byte(sig, bad, 0)], 1, "signature")
        check("a changed file is refused", [manifest, sig, FILE_KEY + "=" + flip_byte(file, bad, 0)], 1, FILE_KEY)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    if failed:
        sys.exit("%d release signature checks failed" % failed)
    print("all release signature checks passed")


if __name__ == "__main__":
    main()
