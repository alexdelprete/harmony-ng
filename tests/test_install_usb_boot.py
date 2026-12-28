"""tools/install_usb_boot.py against a fake Hub: which usb_boot.sh commands it runs (install,
--update, --replace), the name rule it shares with usb_boot.sh and the daemon, and where it finds
usb_boot.sh and the images (a checkout, or kernel6/ of a release bundle)."""
import contextlib
import io
import pathlib
import sys
import tempfile
import unittest
from unittest import mock

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / "tools"))
import install_usb_boot as iub  # noqa: E402

UBOOTNG_MTD = 'dev:    size   erasesize  name\nmtd0: 00040000 00010000 "u-boot-ng"\n'


class FakeHub:
    def __init__(self, host, key):
        self.commands: list[str] = []
        self.pushed: list[str] = []
        FakeHub.last = self

    def run(self, cmd, check=True, timeout=600):
        self.commands.append(cmd)
        if cmd == "cat /proc/mtd":
            return UBOOTNG_MTD
        if cmd == "cat /proc/cmdline":
            return "console=ttyS0,115200\n"
        return "rc=0\n"

    def push(self, data, path):
        self.pushed.append(path)


class InstallUsbBoot(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.files = pathlib.Path(tmp.name)
        for name in ("harmony-hub-usb.uImage", "harmony-hub-rootfs.sqfs"):
            (self.files / name).write_bytes(b"x")

    def run_tool(self, *args) -> list[str]:
        with mock.patch.object(iub.ik, "Hub", FakeHub), mock.patch.object(iub.ik, "find_key", lambda k: None), \
                contextlib.redirect_stdout(io.StringIO()):
            iub.main(["10.0.0.1", "--files", str(self.files), *args])
        return [c for c in FakeHub.last.commands if c.startswith(f"sh {iub.REMOTE_SCRIPT}")]

    def test_install(self):
        cmds = self.run_tool("--copy-data")
        self.assertIn("install main /tmp/usbboot-uImage /tmp/usbboot-rootfs.sqfs --copy-data 2>&1", cmds[0])
        self.assertNotIn("--replace", cmds[0])

    def test_packages_go_on_the_system(self):
        (self.files / "kpkg").mkdir()
        for name in ("usb-wifi", "usb-bt"):
            (self.files / "kpkg" / f"{name}.tar.gz").write_bytes(b"p")
        (self.files / "kpkg" / "index").write_text("usb-wifi x.ko\n")
        cmds = self.run_tool("--system", "test")
        pk = [c for c in cmds if " packages " in c]
        self.assertEqual(len(pk), 2, cmds)
        self.assertTrue(all("packages test /tmp/usbboot-pkg.tar.gz" in c for c in pk))
        self.assertLess(cmds.index(next(c for c in cmds if " install " in c)), cmds.index(pk[0]))
        self.assertEqual(FakeHub.last.pushed.count("/tmp/usbboot-pkg.tar.gz"), 2)
        # each package is removed from the Hub's RAM after its install
        rms = [i for i, c in enumerate(FakeHub.last.commands) if c == "rm -f /tmp/usbboot-pkg.tar.gz"]
        self.assertEqual(len(rms), 2, FakeHub.last.commands)
        self.assertGreater(rms[-1], max(i for i, c in enumerate(FakeHub.last.commands) if " packages " in c))

    def test_update_pushes_the_packages_of_the_new_build(self):
        # a new kernel build needs its own packages: the old build's are not loaded by it
        (self.files / "kpkg").mkdir()
        (self.files / "kpkg" / "usb-wifi.tar.gz").write_bytes(b"p")
        cmds = self.run_tool("--update")
        self.assertEqual([c for c in cmds if " packages " in c],
                         [f"sh {iub.REMOTE_SCRIPT} packages main /tmp/usbboot-pkg.tar.gz 2>&1; echo rc=$?"])
        self.assertLess(cmds.index(next(c for c in cmds if " update " in c)),
                        cmds.index(next(c for c in cmds if " packages " in c)))

    def test_no_packages_no_command(self):
        self.assertFalse([c for c in self.run_tool() if " packages " in c])

    def test_replace(self):
        cmds = self.run_tool("--system", "test", "--replace")
        self.assertIn("install test /tmp/usbboot-uImage /tmp/usbboot-rootfs.sqfs --replace 2>&1", cmds[0])

    def test_update_keeps_the_data(self):
        cmds = self.run_tool("--update")
        self.assertIn("update main /tmp/usbboot-rootfs.sqfs /tmp/usbboot-uImage 2>&1", cmds[0])
        self.assertFalse(any(" install " in c for c in cmds))

    def test_update_is_not_with_format_or_replace(self):
        for extra in (("--format", "/dev/sda"), ("--copy-data",), ("--replace",)):
            with self.subTest(extra=extra), self.assertRaises(SystemExit), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.run_tool("--update", *extra)

    def test_bad_names(self):
        for name in (".", "..", ".x", "a/b", "a" * 33, ""):
            with self.subTest(name=name), self.assertRaises(SystemExit), \
                    contextlib.redirect_stderr(io.StringIO()):
                self.run_tool("--system", name)
        self.run_tool("--system", "a" * 32)
        self.run_tool("--system", "v4.1_test-2")

    def test_bundle_layout(self):
        """in a release bundle there is no build/kernel6: usb_boot.sh comes from kernel6/"""
        bundle = self.files / "bundle"
        (bundle / "kernel6").mkdir(parents=True)
        (bundle / "kernel6" / "usb_boot.sh").write_text("#")
        with mock.patch.object(iub, "REPO", bundle):
            self.assertEqual(iub.default_files(), bundle / "kernel6")
            self.assertEqual(iub.script_path(bundle / "kernel6"), bundle / "kernel6" / "usb_boot.sh")
        self.assertEqual(iub.script_path(self.files), REPO / "build" / "kernel6" / "usb_boot.sh")

    def test_release_ships_the_tool_and_the_usb_kernel(self):
        text = (REPO / ".github" / "workflows" / "release.yml").read_text(encoding="utf-8")
        tools = next(ln for ln in text.splitlines() if ln.rstrip().endswith("staging_hub/tools/") and "cp -f" in ln)
        self.assertIn("tools/install_usb_boot.py", tools)
        asset = next(ln for ln in text.splitlines() if "harmony-hub-flash.uImage" in ln and "kernel6_asset/" in ln)
        self.assertIn("build/output/kernel6/harmony-hub-usb.uImage", asset)
        self.assertRegex(text, r"for s in [^;]*\busb_boot\.sh;")


if __name__ == "__main__":
    unittest.main()
