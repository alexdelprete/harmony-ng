#!/usr/bin/env python3
"""USB stick helpers and the old data-on-stick mode's boot (Linux 6.18 system).

build/kernel6/usb_storage.sh in a host sandbox (its /cache, /proc and /sys paths moved into a
temporary root, df stubbed):
- status: flash without the flag; usb with the flag and the stick on /usb (device and space),
  and on a stick system (harmony.usb=); usb-missing with the flag and no stick;
- devices: the sd* disks of /sys/block with their size in KB;
- setup and disable are gone: stick storage is a U-Boot-NG stick system (usb_boot.sh);
- the usb-storage kernel module package (docs/KERNEL_PACKAGES.md): status reports it builtin (no
  package in this root file system), missing or installed; boot without it fails before USB host
  mode and names the build in usb-pkg-missing; scan refuses without it.

GET /api/usb-storage on the host test daemon (HARMONY_USB_STORAGE_SH: a fake script):
- the mode, the stick and its space, and the package state from status are reported;
- POST is gone (no route: the old setup and disable cannot be started).
"""

import os
import pathlib
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, build_hub_daemon_test  # noqa: E402

REPO_DIR = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_DIR / "build" / "kernel6" / "usb_storage.sh"
PORT = 8936


class UsbStorageScript(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        r = self.root = pathlib.Path(self.tmp.name)
        for d in ("cache/kernel6", "proc", "sys/block", "stub", "usr/lib/kernel6"):
            (r / d).mkdir(parents=True)
        (r / "proc" / "mounts").write_text("rootfs / rootfs rw 0 0\n")
        (r / "proc" / "cmdline").write_text("console=ttyS0,115200\n")
        df = r / "stub" / "df"
        df.write_text('#!/bin/sh\necho "Filesystem 1K-blocks Used Available"\necho "/dev/sda1 7800000 1000 7799000"\n')
        df.chmod(0o755)
        text = SCRIPT.read_text()
        self.loaded = r / "modprobe_calls"
        modprobe = r / "stub" / "modprobe"
        modprobe.write_text(f'#!/bin/sh\necho "modprobe $*" >> "{self.loaded}"\n')
        modprobe.chmod(0o755)
        for path in ("/cache/", "/proc/", "/sys/block/", "/usr/lib/kernel6/"):
            text = text.replace(path, f"{r}{path}")
        self.script = r / "usb_storage.sh"
        self.script.write_text(text)

    def tearDown(self):
        self.tmp.cleanup()

    def run_it(self, *args):
        env = dict(os.environ, PATH=f"{self.root}/stub:/usr/bin:/bin")
        return subprocess.run(["sh", str(self.script), *args], env=env, capture_output=True, text=True, timeout=30)

    def status(self):
        return dict(line.split("=", 1) for line in self.run_it("status").stdout.split())

    def test_status(self):
        self.assertEqual(self.status(), {"mode": "flash", "package": "builtin"})
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        self.assertEqual(self.status(), {"mode": "usb-missing", "uuid": "1234-abcd", "package": "builtin",
                                         "legacy": "1"})
        (self.root / "proc/mounts").write_text("/dev/sda1 /usb ext4 rw,noatime 0 0\n")
        st = self.status()
        self.assertEqual((st["mode"], st["device"], st["total_kb"], st["free_kb"]),
                         ("usb", "/dev/sda1", "7800000", "7799000"))
        self.assertEqual(st["legacy"], "1", "the old mode, which rc.sh converts")
        # a stick system U-Boot-NG booted: no flag, the data on the stick too
        (self.root / "cache/kernel6/usb-storage").unlink()
        self.assertEqual(self.status()["mode"], "flash")
        (self.root / "proc/cmdline").write_text("console=ttyS0,115200 harmony.usb=main\n")
        st = self.status()
        self.assertEqual((st["mode"], st["device"]), ("usb", "/dev/sda1"))
        self.assertNotIn("uuid", st)
        self.assertNotIn("legacy", st)

    def test_devices(self):
        for name, sectors in (("sda", 15600000), ("sdb", 2048)):
            (self.root / "sys/block" / name).mkdir()
            (self.root / "sys/block" / name / "size").write_text(f"{sectors}\n")
        (self.root / "sys/block/mtdblock3").mkdir()
        self.assertEqual(self.run_it("devices").stdout.split("\n")[:2], ["/dev/sda 7800000", "/dev/sdb 1024"])

    def packaged_system(self, build="0123456789abcdef"):
        """a root file system whose USB storage drivers are the usb-storage package"""
        (self.root / "usr/lib/kernel6/kpkg.build").write_text(build + "\n")
        (self.root / "usr/lib/kernel6/kpkg.index").write_text(
            "usb-storage kernel/drivers/usb/storage/usb-storage.ko\nusb-wifi kernel/x/mt76x0u.ko\n")
        return self.root / "cache/kernel6/pkg" / build / "usb-storage"

    def test_package_state(self):
        pkg = self.packaged_system()
        self.assertEqual(self.status()["package"], "missing")
        pkg.mkdir(parents=True)
        (pkg / "PACKAGE").write_text("name=usb-storage\n")
        self.assertEqual(self.status()["package"], "installed")

    def test_boot_without_the_package(self):
        # init: the stick cannot mount without the drivers; the cause is noted for rc.sh (rescue)
        self.packaged_system()
        res = self.run_it("boot", "1234-abcd")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("package is not installed", res.stderr)
        self.assertEqual((self.root / "cache/kernel6/usb-pkg-missing").read_text().strip(), "0123456789abcdef")
        self.assertFalse(self.loaded.exists(), "nothing loaded without the package")

    def test_scan_needs_the_package(self):
        self.packaged_system()
        res = self.run_it("scan")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("kpkg-install usb-storage", res.stderr)
        self.assertFalse(self.loaded.exists())

    def fake_update(self, body: str) -> None:
        u = self.root / "update.sh"
        u.write_text(f"#!/bin/sh\n# kpkg-install\necho \"$*\" >> '{self.root}/update_calls'\n{body}\n")

    def test_scan_installs_the_package_first(self):
        pkg = self.packaged_system()
        self.fake_update(f"mkdir -p '{pkg}' && echo name=usb-storage > '{pkg}/PACKAGE'")
        env = dict(os.environ, PATH=f"{self.root}/stub:/usr/bin:/bin", USB_STORAGE_UPDATE_SH=str(self.root / "update.sh"))
        res = subprocess.run(["sh", str(self.script), "scan"], env=env, capture_output=True, text=True, timeout=30)
        self.assertEqual((self.root / "update_calls").read_text(), "kpkg-install usb-storage\n")
        self.assertIn("installing the USB storage package", res.stdout)
        self.assertNotIn("package is not installed", res.stderr)

    def test_scan_says_when_an_update_brings_the_package(self):
        self.packaged_system()
        self.fake_update("exit 4")
        env = dict(os.environ, PATH=f"{self.root}/stub:/usr/bin:/bin", USB_STORAGE_UPDATE_SH=str(self.root / "update.sh"))
        res = subprocess.run(["sh", str(self.script), "scan"], env=env, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("update_required", res.stderr)
        self.assertFalse(self.loaded.exists())

    def host_mode_stubs(self, ready_s=None):
        """Host mode in the sandbox. Time is what the script sleeps; rmmod of the controller starts
        the stick again from zero, which is ready (findfs) after ready_s seconds in host mode."""
        r = self.root
        role = r / "sys/bus/platform/devices/1b000000.usb/ci_hdrc.0/role"
        role.parent.mkdir(parents=True)
        role.write_text("host\n")
        (r / "sys/bus/usb/devices").mkdir(parents=True)
        (r / "tmp").mkdir()
        for d in ("mnt/data/upper", "mnt/data/work", "mnt/cache"):
            (r / d).mkdir(parents=True)
        text = self.script.read_text()
        for path in ("/sys/bus/", "/mnt", "/tmp/harmony_"):
            text = text.replace(path, f"{r}{path}")
        self.script.write_text(text)
        (r / "up").write_text("0")
        ready = 10 ** 6 if ready_s is None else ready_s
        for cmd, body in (("modprobe", ""), ("mount", ""), ("kill", ""),
                          ("rmmod", f'echo 0 > "{r}/up"'),
                          ("sleep", f'echo $(($(cat "{r}/up") + $1)) > "{r}/up"'),
                          ("findfs", f'[ "$(cat "{r}/up")" -ge {ready} ] && echo /dev/sda1')):
            p = r / "stub" / cmd
            p.write_text(f'#!/bin/sh\necho "{cmd} $*" >> "{r}/calls.log"\n{body}\n')
            p.chmod(0o755)

    def usb_device(self, name, cls):
        d = self.root / "sys/bus/usb/devices" / name
        d.mkdir()
        (d / "bInterfaceClass").write_text(cls + "\n")

    def calls(self):
        return (self.root / "calls.log").read_text().splitlines()

    def test_boot_stick_ready(self):
        self.host_mode_stubs(ready_s=3)
        res = self.run_it("boot", "1234-abcd")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertNotIn("rmmod ci_hdrc_usb2", self.calls())
        self.assertIn(f"mount -t ext4 -o noatime /dev/sda1 {self.root}/mnt", self.calls())

    def test_boot_looks_again_before_the_reset(self):
        """A stick that is there at the end of the 6 s is not reset"""
        self.host_mode_stubs(ready_s=6)
        self.assertEqual(self.run_it("boot", "1234-abcd").returncode, 0)
        self.assertNotIn("rmmod ci_hdrc_usb2", self.calls())

    def test_boot_reset_gives_the_full_time(self):
        """No stick seen after 6 s: the controller starts again, and the stick has 20 s once more"""
        self.host_mode_stubs(ready_s=18)
        self.usb_device("1-0:1.0", "09")
        res = self.run_it("boot", "1234-abcd")
        self.assertEqual(res.returncode, 0, res.stderr)
        calls = self.calls()
        self.assertEqual(calls.count("rmmod ci_hdrc_usb2"), 1)
        i = calls.index("rmmod ci_hdrc_usb2")
        self.assertEqual(calls[i + 1:i + 4], ["rmmod phy_ath79_usb", "sleep 2", "modprobe phy-ath79-usb"])

    def test_boot_slow_stick_is_not_reset(self):
        """A stick the kernel saw (storage interface, no disk yet; or a disk) keeps its 20 s"""
        for seen in ("interface", "disk"):
            with self.subTest(seen):
                self.tearDown()
                self.setUp()
                self.host_mode_stubs(ready_s=18)
                if seen == "disk":
                    (self.root / "sys/block/sda").mkdir()
                    (self.root / "sys/block/sda/size").write_text("2048\n")
                else:
                    self.usb_device("1-1:1.0", "08")
                res = self.run_it("boot", "1234-abcd")
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertNotIn("rmmod ci_hdrc_usb2", self.calls())

    def test_boot_on_a_converted_stick_ends_the_old_mode(self):
        """the stick is a U-Boot-NG system that has started (its data moved in): the flag goes and
        exit 3 tells init to boot the flash with its own data right away (not the rescue)"""
        self.host_mode_stubs(ready_s=0)
        import shutil
        shutil.rmtree(self.root / "mnt/data")
        (self.root / "mnt/harmony/main/data/upper").mkdir(parents=True)
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (self.root / "cache/kernel6/usb-missing").write_text("")
        res = self.run_it("boot", "1234-abcd")
        self.assertEqual(res.returncode, 3)
        self.assertIn("U-Boot-NG stick system now", res.stderr)
        self.assertEqual(list((self.root / "cache/kernel6").iterdir()), [])

    def test_boot_on_a_stick_not_started_keeps_the_old_mode(self):
        """made a system, not started yet: its data are still at the top, the old mode boots"""
        self.host_mode_stubs(ready_s=0)
        (self.root / "mnt/harmony/main/.convert").mkdir(parents=True)
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        self.assertEqual(self.run_it("boot", "1234-abcd").returncode, 0)
        self.assertTrue((self.root / "cache/kernel6/usb-storage").exists())

    def test_disable(self):
        """the way out of the rescue when the old mode's stick is dead or lost"""
        self.assertNotEqual(self.run_it("disable").returncode, 0)
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (self.root / "cache/kernel6/usb-missing").write_text("")
        (self.root / "cache/kernel6/usb-pkg-missing").write_text("0123456789abcdef\n")
        self.assertEqual(self.run_it("disable").returncode, 0)
        self.assertEqual(list((self.root / "cache/kernel6").iterdir()), [])

    def test_disable_removes_usb_storage_from_kpkg_wanted(self):
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (self.root / "cache/kernel6/kpkg-wanted").write_text("usb-storage\nusb-wifi\n")
        res = self.run_it("disable")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual((self.root / "cache/kernel6/kpkg-wanted").read_text(), "usb-wifi\n")
        (self.root / "cache/kernel6/usb-storage").write_text("1234-abcd\n")
        (self.root / "cache/kernel6/kpkg-wanted").write_text("usb-storage\n")
        self.assertEqual(self.run_it("disable").returncode, 0)
        self.assertFalse((self.root / "cache/kernel6/kpkg-wanted").exists())

    def test_boot_no_stick(self):
        self.host_mode_stubs()
        res = self.run_it("boot", "1234-abcd")
        self.assertNotEqual(res.returncode, 0)
        self.assertIn("no stick with file system 1234-abcd", res.stderr)
        self.assertEqual(self.calls().count("rmmod ci_hdrc_usb2"), 1)

    def test_scan(self):
        """The controller starts again only with nothing on the port: the Hub's network may run
        over a USB adapter"""
        for case, reset in (("nothing", True), ("hub", True), ("ethernet", False), ("wifi", False), ("stick", False)):
            with self.subTest(case):
                self.tearDown()
                self.setUp()
                self.host_mode_stubs()
                if case == "hub":
                    self.usb_device("1-1:1.0", "09")
                elif case == "ethernet":
                    self.usb_device("1-1:1.0", "09")
                    self.usb_device("1-1.2:1.0", "ff")
                elif case == "wifi":
                    (self.root / "tmp/harmony_wifi_adapter").write_text("mt76x2u\n")
                elif case == "stick":
                    (self.root / "sys/block/sda").mkdir()
                    (self.root / "sys/block/sda/size").write_text("2048\n")
                res = self.run_it("scan")
                self.assertEqual(res.returncode, 0, res.stderr)
                self.assertEqual("rmmod ci_hdrc_usb2" in self.calls(), reset)
                self.assertEqual(res.stdout, "/dev/sda 1024\n" if case == "stick" else "")


FAKE = """#!/bin/sh
case "$1" in
  status) cat "$FAKE_DIR/status" 2>/dev/null || echo mode=flash ;;
esac
"""


class UsbStorageApi(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_hub_daemon_test()

    def test_api(self):
        with tempfile.TemporaryDirectory() as tmp:
            fake = os.path.join(tmp, "usb_storage.sh")
            with open(fake, "w") as f:
                f.write(FAKE)
            env = {"HARMONY_TEST_TMP_DIR": tmp, "HARMONY_USB_STORAGE_SH": fake, "FAKE_DIR": tmp}
            with HubHarness(port=PORT, env=env) as hub:
                st, r = hub.http_get("/api/usb-storage")
                self.assertEqual(st, 200)
                # disks stays (always empty): apps from before the set-up was removed read it
                self.assertEqual(r, {"ok": True, "mode": "flash", "disks": []})

                with open(os.path.join(tmp, "status"), "w") as f:
                    f.write("mode=usb\nuuid=1234\ndevice=/dev/sda1\ntotal_kb=7800000\nfree_kb=7799000\npackage=installed\n")
                st, r = hub.http_get("/api/usb-storage")
                self.assertEqual((r["mode"], r["device"], r["total_kb"], r["free_kb"], r["package"]),
                                 ("usb", "/dev/sda1", 7800000, 7799000, "installed"))
                for key in ("busy", "message", "failed", "legacy", "convert"):
                    self.assertNotIn(key, r)

                # the old mode: what rc.sh does with it
                with open(os.path.join(tmp, "status"), "a") as f:
                    f.write("legacy=1\n")
                with open(os.path.join(tmp, "harmony_stick_convert"), "w") as f:
                    f.write("not-started\n")
                st, r = hub.http_get("/api/usb-storage")
                self.assertEqual((r["legacy"], r["convert"]), (True, "not-started"))

                for body in ({"action": "scan"}, {"action": "setup", "device": "/dev/sda", "confirm": True},
                             {"action": "disable"}):
                    st, r = hub.http_post("/api/usb-storage", body)
                    self.assertNotIn(st, (200, 202), body)
                self.assertFalse(os.path.exists(os.path.join(tmp, "usb_storage_running")))

if __name__ == "__main__":
    unittest.main(verbosity=2)
