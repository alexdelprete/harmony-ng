#!/usr/bin/env python3
"""payload/scripts/bt_reconnect.sh must kill only an earlier bt_reconnect.sh, never a stranger.

The script runs with sh in a sandbox (/tmp and /data moved under a temporary root, no
Bluetooth target configured, so it ends right after its single-instance check). Its pid
file is left holding the pid of another process, as after an instance was killed with -9
and the pid was reused: that process must survive. A pid file of a running earlier
bt_reconnect.sh must still end that instance.
"""

from __future__ import annotations

import os
import pathlib
import re
import subprocess
import tempfile
import time
import unittest

REPO_DIR = pathlib.Path(__file__).resolve().parent.parent
SCRIPT = REPO_DIR / "payload" / "scripts" / "bt_reconnect.sh"


def alive(proc: subprocess.Popen) -> bool:
    return proc.poll() is None


class BtReconnectPidFile(unittest.TestCase):
    def setUp(self):
        self.tmpdir = tempfile.TemporaryDirectory()
        base = pathlib.Path(self.tmpdir.name)
        self.root = base / "root"
        (self.root / "tmp").mkdir(parents=True)
        (self.root / "data" / "harmony" / "config").mkdir(parents=True)
        text = re.sub(r"(?<![\w./$-])/(tmp|data)/", lambda m: f"{self.root}/{m.group(1)}/", SCRIPT.read_text())
        self.script = base / "bt_reconnect.sh"
        self.script.write_text(text)
        self.pid_file = self.root / "tmp" / "hub_bt_reconnect.pid"
        self.procs: list[subprocess.Popen] = []

    def tearDown(self):
        for p in self.procs:
            if alive(p):
                p.kill()
            p.wait()
        self.tmpdir.cleanup()

    def spawn(self, cmd: list[str]) -> subprocess.Popen:
        p = subprocess.Popen(cmd)
        self.procs.append(p)
        time.sleep(0.2)
        return p

    def run_script(self) -> None:
        subprocess.run(["sh", str(self.script)], capture_output=True, text=True, timeout=30)

    def test_unrelated_process_survives(self):
        other = self.spawn(["sleep", "30"])
        self.pid_file.write_text(f"{other.pid}\n")
        self.run_script()
        time.sleep(0.2)
        self.assertTrue(alive(other), "bt_reconnect.sh killed an unrelated process whose pid was left in its pid file")

    def test_earlier_instance_is_stopped(self):
        earlier_script = self.script.parent / "earlier" / "bt_reconnect.sh"
        earlier_script.parent.mkdir()
        earlier_script.write_text("#!/bin/sh\nsleep 30\n")
        earlier = self.spawn(["sh", str(earlier_script)])
        self.pid_file.write_text(f"{earlier.pid}\n")
        self.run_script()
        earlier.wait(timeout=5)
        self.assertFalse(alive(earlier))

    def test_seconds_reach_hub_btstack(self):
        """connect_host gets the seconds given, 0 (no limit) without them, and "once" of an activity start"""
        bin_dir = self.script.parent / "bin"
        bin_dir.mkdir()
        for name, body in (("pidof", "exit 0"), ("sleep", "exit 0")):
            (bin_dir / name).write_text(f"#!/bin/sh\n{body}\n")
            (bin_dir / name).chmod(0o755)
        env = dict(os.environ, PATH=f"{bin_dir}:{os.environ['PATH']}")
        for args, line in ((["45", "0"], "45"), (["0", "0"], "0"), ([], "0"),
                           (["120", "0", "default", "once"], "120 once")):
            subprocess.run(["sh", str(self.script), "00:11:22:33:44:55", *args], env=env, capture_output=True, timeout=30)
            self.assertEqual((self.root / "tmp" / "hub_btstack_cmd").read_text(), f"connect_host 00:11:22:33:44:55 {line}\n")

    def delayed(self, before: dict[str, str], after: dict[str, str]) -> bool:
        """Runs it with a delay in which /tmp/activity_target and current_activity go from before to after;
        True when it connects"""
        tmp = self.root / "tmp"

        def commands(files: dict[str, str]) -> str:
            return "".join(f"echo {files[n]} > {tmp}/{n}\n" if n in files else f"rm -f {tmp}/{n}\n"
                           for n in ("activity_target", "current_activity"))

        bin_dir = self.script.parent / "bin"
        bin_dir.mkdir(exist_ok=True)
        for name, body in (("pidof", "exit 0"), ("sleep", f'[ "$1" = 5 ] || exit 0\n{commands(after)}')):
            (bin_dir / name).write_text(f"#!/bin/sh\n{body}\n")
            (bin_dir / name).chmod(0o755)
        subprocess.run(["sh", "-c", commands(before)], check=True)
        cmd_file = tmp / "hub_btstack_cmd"
        cmd_file.unlink(missing_ok=True)
        subprocess.run(["sh", str(self.script), "00:11:22:33:44:55", "120", "5", "default", "once"],
                       env=dict(os.environ, PATH=f"{bin_dir}:{os.environ['PATH']}"), capture_output=True, timeout=30)
        return cmd_file.exists()

    def test_power_off_ends_the_wait(self):
        off = {"current_activity": "-1"}
        starting = {"activity_target": "20", "current_activity": "-1"}
        running = {"current_activity": "20"}
        stopping = {"activity_target": "-1", "current_activity": "20"}
        for name, before, after, connects in (
                ("a start from off", starting, running, True),
                ("a start from off that still goes on", starting, starting, True),
                ("a start from off, then a power off", starting, off, False),
                ("a power off that still goes on", running, stopping, False),
                ("a running activity, then a power off", running, off, False),
                ("another activity meanwhile", running, {"current_activity": "21"}, True),
                ("off all the time: asked for by itself", off, off, True),
                ("asked for while off, then a start", off, running, True)):
            with self.subTest(name):
                self.assertEqual(self.delayed(before, after), connects)


if __name__ == "__main__":
    unittest.main(verbosity=2)
