#!/usr/bin/env python3
"""update.sh stick-convert: the old data-on-stick mode (build/kernel6/usb_storage.sh) made a system
on that stick that U-Boot-NG boots, in the sandbox of tests/test_kernel_packages.py:
- the USB kernel and the root file system of the release this Hub runs are fetched to the stick,
  checked against its manifest, and handed to usb_boot.sh convert (a fake that notes its arguments);
  the flash flag stays until the stick system has started;
- refused, with nothing changed, without the old mode, without U-Boot-NG, and when the release has
  no USB kernel or a file does not match the manifest.
"""

import hashlib
import json
import os
import pathlib
import re
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_kernel_packages as tkp  # noqa: E402

KERNEL = b"U" * 2048
ROOT = b"R" * 4096


class StickConvert(unittest.TestCase):
    def setUp(self):
        # the sandbox of the package commands (not its tests: composed, not inherited)
        self.k = tkp.KpkgCommands("test_install")
        self.k.setUp()
        self.addCleanup(self.k.tearDown)
        r = self.root = self.k.root
        self.harness = self.k.harness
        text = tkp.function_text(tkp.SCRIPT.read_text(), "do_stick_convert")
        text = re.sub(r"(?<![\w/.-])/(proc|cache|usr/lib/kernel6|usb)/", lambda m: f"{r}{m.group(0)}", text)
        h = self.harness.read_text()
        i = h.rindex('"$@"')
        self.harness.write_text(h[:i] + text + h[i:])
        # the old mode: the flag, the stick on /usb, U-Boot-NG in the flash
        (r / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (r / "cache/kernel6/usb-missing").write_text("")
        (r / "usb/data/upper").mkdir(parents=True)
        (r / "proc/mounts").write_text("/dev/sda1 /usb ext4 rw,noatime 0 0\n")
        (r / "proc/cmdline").write_text("console=ttyS0,115200\n")
        (r / "proc/mtd").write_text('dev:    size   erasesize  name\nmtd1: 00050000 00010000 "u-boot-ng"\n')
        self.calls = r / "convert_calls"
        fake = r / "usr/lib/kernel6/usb_boot.sh"
        fake.write_text(f'echo "$*" >> "{self.calls}"\n'
                        f'cmp -s "$3" "{r}/serve/ota4/harmony-hub-usb.uImage" && '
                        f'cmp -s "$4" "{r}/serve/ota4/harmony-hub-rootfs.sqfs"\n')
        self.serve_usb()

    def serve_usb(self, kernel=KERNEL, listed=True):
        serve = self.root / "serve/ota4"
        self.k.serve(tkp.BUILD, root=ROOT)
        man = json.loads((serve / "manifest.json").read_text())
        (serve / "harmony-hub-rootfs.sqfs").write_bytes(ROOT)
        (serve / "harmony-hub-usb.uImage").write_bytes(kernel)
        if listed:
            man["files"]["kernel6/harmony-hub-usb.uImage"] = {"size": len(KERNEL), "md5": "0",
                                                              "sha256": hashlib.sha256(KERNEL).hexdigest()}
        (serve / "manifest.json").write_text(json.dumps(man, indent=2))

    def test_convert(self):
        res = self.k.run_it("do_stick_convert")
        self.assertEqual(res.returncode, 0, res.stdout + res.stderr)
        stick = self.root / "usb/.hng-convert"
        self.assertEqual(self.calls.read_text(),
                         f"convert main {stick}/harmony-hub-usb.uImage {stick}/harmony-hub-rootfs.sqfs\n")
        # the old mode stays until the stick system has started (usb_storage.sh boot ends it)
        self.assertTrue((self.root / "cache/kernel6/usb-storage").exists())
        self.assertFalse(stick.exists(), "the downloads on the stick go")
        self.assertFalse((self.root / "tmp/ota_update.lock").exists())

    def assert_unchanged(self, res, why):
        self.assertNotEqual(res.returncode, 0)
        self.assertIn(why, res.stdout)
        self.assertTrue((self.root / "cache/kernel6/usb-storage").exists())
        self.assertFalse((self.root / "usb/.hng-convert").exists())
        self.assertFalse((self.root / "tmp/ota_update.lock").exists())

    def test_refusals(self):
        (self.root / "proc/mtd").write_text('mtd2: 00050000 00010000 "kernel"\n')
        self.assert_unchanged(self.k.run_it("do_stick_convert"), "need U-Boot-NG")
        (self.root / "proc/mtd").write_text('mtd1: 00050000 00010000 "u-boot-ng"\n')
        (self.root / "proc/cmdline").write_text("console=ttyS0,115200 harmony.usb=main\n")
        self.assert_unchanged(self.k.run_it("do_stick_convert"), "nothing to convert")
        (self.root / "proc/cmdline").write_text("console=ttyS0,115200\n")
        (self.root / "proc/mounts").write_text("rootfs / rootfs rw 0 0\n")
        self.assert_unchanged(self.k.run_it("do_stick_convert"), "nothing to convert")
        self.assertFalse(self.calls.exists())

    def test_release_without_the_usb_kernel(self):
        self.serve_usb(listed=False)
        self.assert_unchanged(self.k.run_it("do_stick_convert"), "could not be fetched or checked")
        self.assertFalse(self.calls.exists())

    def test_kernel_not_matching_the_manifest(self):
        self.serve_usb(kernel=b"X" * 2048)
        self.assert_unchanged(self.k.run_it("do_stick_convert"), "could not be fetched or checked")
        self.assertFalse(self.calls.exists())


class RcBlock(unittest.TestCase):
    """rc.sh's block for the old mode: converts and restarts, says when U-Boot-NG is missing or the
    stick system did not start (no second convert then), and is held off while a tool works"""

    def setUp(self):
        import tempfile
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        r = self.root = pathlib.Path(self.tmp.name)
        for d in ("cache/kernel6", "proc", "tmp", "usb/harmony", "stub", "dev"):
            (r / d).mkdir(parents=True)
        (r / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (r / "proc/mounts").write_text("/dev/sda1 /usb ext4 rw 0 0\n")
        (r / "proc/cmdline").write_text("console=ttyS0\n")
        (r / "proc/mtd").write_text('mtd1: 00050000 00010000 "u-boot-ng"\n')
        self.calls = r / "calls"
        for name, body in (("ip", "echo 'default via 10.0.0.1'"), ("sleep", ":"),
                           ("convert", f'echo convert >> "{self.calls}"; exit ${{CONVERT_RC:-0}}'),
                           ("reboot", f'echo reboot >> "{self.calls}"')):
            f = r / "stub" / name
            f.write_text(f"#!/bin/sh\n{body}\n")
            f.chmod(0o755)
        text = (pathlib.Path(__file__).resolve().parent.parent / "build/kernel6/rc.sh").read_text()
        start = text.index("# The old data-on-stick mode (usb_storage.sh) is kept")
        block = text[start:text.index('up "done (rcS.local returned)"', start)]
        block = re.sub(r"(?<![\w/.-])/(proc|tmp|usb|dev)/", lambda m: f"{r}{m.group(0)}", block)
        block = block.replace("HARMONY_HUB_UTIL=$T/hub_util sh $K/update.sh stick-convert", f"{r}/stub/convert")
        block = block.replace("/data/harmony/safe_reboot.sh", f"{r}/stub/reboot")
        block = block.replace(") &\n", ")\n")   # wait for it here
        self.script = "ROOTFS=1\nRESCUE=0\nF=" + str(r / "cache/kernel6") + "\n" + block

    def run_block(self, **env):
        import subprocess
        e = dict(os.environ, PATH=f"{self.root}/stub:/usr/bin:/bin", **env)
        subprocess.run(["sh", "-c", self.script], env=e, capture_output=True, text=True, timeout=30)
        calls = self.calls.read_text().split() if self.calls.exists() else []
        state = (self.root / "tmp/harmony_stick_convert").read_text().strip()
        return calls, state

    def test_converts_and_restarts(self):
        self.assertEqual(self.run_block(), (["convert", "reboot"], "pending"))

    def test_failed_convert_does_not_restart(self):
        self.assertEqual(self.run_block(CONVERT_RC="1"), (["convert"], "failed"))

    def test_without_uboot_ng(self):
        (self.root / "proc/mtd").write_text('mtd1: 00050000 00010000 "kernel"\n')
        self.assertEqual(self.run_block(), ([], "uboot-ng"))

    def test_stick_system_that_did_not_start(self):
        (self.root / "usb/harmony/main/.convert").mkdir(parents=True)
        (self.root / "usb/harmony/boot.env").write_text("hng_system=main\n")
        self.assertEqual(self.run_block(), ([], "not-started"))

    def test_cut_before_boot_env_is_finished(self):
        (self.root / "usb/harmony/main/.convert").mkdir(parents=True)
        self.assertEqual(self.run_block(), (["convert", "reboot"], "pending"))

    def test_held_while_a_tool_works(self):
        for mark in ("harmony_stop", "harmony_hold_stick_convert", "ota_update.lock"):
            with self.subTest(mark):
                self.calls.unlink(missing_ok=True)
                (self.root / "tmp" / mark).write_text("")
                self.assertEqual(self.run_block(), ([], "held"))
                (self.root / "tmp" / mark).unlink()

    def test_not_on_a_stick_system(self):
        (self.root / "proc/cmdline").write_text("console=ttyS0 harmony.usb=main\n")
        import subprocess
        subprocess.run(["sh", "-c", self.script], env=dict(os.environ, PATH=f"{self.root}/stub:/usr/bin:/bin"),
                       capture_output=True, timeout=30)
        self.assertFalse((self.root / "tmp/harmony_stick_convert").exists())


if __name__ == "__main__":
    unittest.main(verbosity=2)
