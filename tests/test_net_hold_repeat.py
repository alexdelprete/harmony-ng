#!/usr/bin/env python3
"""
Paced repeat of held HTTP/TCP commands (holdRepeatMs, holdMaxSteps; net_action.c, harmony-ng#1219).
Test daemon with dry run off, keys over the key channel, a local HTTP server that counts requests.
"""

import json
import os
import shutil
import socket
import sys
import tempfile
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402
from wait_helpers import timed, wait_for  # noqa: E402

PORT = 9715
SRV_PORT = 9716
GOT = []  # (time, path)
REPLY = {"delay": 0.0, "fail_from": 0}  # fail_from: this request and those after it get a 500
OPEN = {"now": 0, "max": 0}
LOCK = threading.Lock()


class Device(BaseHTTPRequestHandler):
    def do_GET(self):
        with LOCK:
            GOT.append((time.monotonic(), self.path))
            OPEN["now"] += 1
            OPEN["max"] = max(OPEN["max"], OPEN["now"])
            fail = 0 < REPLY["fail_from"] <= len(GOT)
        time.sleep(REPLY["delay"])
        with LOCK:
            OPEN["now"] -= 1
        self.send_response(500 if fail else 200)
        self.send_header("Content-Length", "0")
        self.end_headers()

    def log_message(self, *a):
        pass


def main():
    failures = []

    def check(cond, name, detail=""):
        print("  %s %s%s" % ("PASS" if cond else "FAIL", name, "" if cond else ": %s" % (detail,)))
        if not cond:
            failures.append(name)

    srv = ThreadingHTTPServer(("127.0.0.1", SRV_PORT), Device)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    tmp = tempfile.mkdtemp(prefix="net_hold_")
    sock = os.path.join(tmp, "keys.sock")
    seq = [0]

    def key(command, action):
        seq[0] += 1
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        s.sendto(json.dumps({"seq": seq[0], "ts": int(time.monotonic() * 1000), "slot": 1, "button": command,
                             "action": action, "deviceId": "63", "command": command}).encode(), sock)
        s.close()

    def hold(command, secs, beat=0.3, release=True, delay=0.0, fail_from=0):
        """Holds the key; returns the times of the requests, 0 = the end of the hold"""
        REPLY.update(delay=delay, fail_from=fail_from)
        with LOCK:
            del GOT[:]
            OPEN["max"] = 0
        end = time.monotonic() + secs
        key(command, "press")
        at = time.monotonic() + beat
        while at < end:
            time.sleep(max(0.0, at - time.monotonic()))
            key(command, "hold")
            at += beat
        time.sleep(max(0.0, end - time.monotonic()))
        if release:
            key(command, "release")
        time.sleep(1.5)
        with LOCK:
            return [round(t - end, 2) for t, _ in GOT]

    long_name = "Volume Up " + "x" * 70  # stored names have up to 127 bytes
    cmds = [{"name": n, "httpPath": "/", "commandClass": "repeatable", **f} for n, f in (
        ("Plain", {}), ("Fast", {"holdRepeatMs": 100}), ("Slow", {"holdRepeatMs": 500}),
        ("Capped", {"holdRepeatMs": 100, "holdMaxSteps": 3}), (long_name, {"holdRepeatMs": 500}))]
    values = [0, -5, 0.5, 99, 250.7, 5001, 1e300, "200", True]
    try:
        with HubHarness(port=PORT, env={"HARMONY_TEST_NET_LOOPBACK_PORTS": str(SRV_PORT)},
                        args=["--key-socket", sock]) as hub:
            check(hub.http_post("/api/settings", {"dry_run": False})[0] == 200, "dry run off")
            dev = {"type": "HTTP", "netHost": "127.0.0.1", "netPort": SRV_PORT, "isPowerAlwaysOn": True}
            st, r = hub.http_post("/api/device-save", {**dev, "id": "63", "name": "Amp", "commands": cmds})
            check(st == 200, "device saved", (st, r))
            hub.http_post("/api/device-save", {**dev, "id": "64", "name": "Clamp", "commands": [
                {"name": "c%d" % i, "httpPath": "/", "holdRepeatMs": v, "holdMaxSteps": v} for i, v in enumerate(values)]})
            stored = [d for d in hub.http_get("/api/devices")[1]["devices"] if str(d["id"]) == "64"][0]["commands"]
            check([(c.get("holdRepeatMs"), c.get("holdMaxSteps")) for c in stored] ==
                  [(None, None), (None, None), (100, 1), (100, 99), (250, 250), (5000, 1000), (5000, 1000),
                   (None, None), (None, None)], "holdRepeatMs and holdMaxSteps clamped, others left out", stored)
            check(wait_for(lambda: os.path.exists(sock), timeout=10), "key socket bound")

            def held(good, name, *args, **kw):
                """One hold and its check; the steps are paced in real time"""
                def once(check):
                    got = hold(*args, **kw)
                    check(good(got), name, got)
                timed(once, check)

            held(lambda got: len(got) == 1, "a tap is one request", "Fast", 0.1)
            held(lambda got: len(got) == 7, "without holdRepeatMs one request per press and beat", "Plain", 2.0)
            for beat in (0.3, 0.14):
                def fast(check):
                    got = hold("Fast", 2.0, beat)
                    check(15 <= len(got) <= 21, "100 ms: about 10 steps a second, beats of %.2f s" % beat, got)
                    check(max(got, default=9) <= 0.1, "no step after the release", got)
                timed(fast, check)
                held(lambda got: 4 <= len(got) <= 6, "500 ms: 2 steps a second, beats of %.2f s" % beat, "Slow", 2.0, beat)
            held(lambda got: len(got) == 3, "holdMaxSteps ends the hold until the next press", "Capped", 2.0)
            held(lambda got: 0.2 <= max(got, default=0) <= 0.65, "without a release it stops 600 ms after the last beat",
                 "Fast", 1.0, release=False)
            for first in (1, 4):
                held(lambda got: len(got) == first, "an error at step %d ends the hold until the next press" % first,
                     "Fast", 2.0, fail_from=first)
            held(lambda got: OPEN["max"] == 1 and 5 <= len(got) <= 7, "a slow device: one request at a time",
                 "Fast", 2.0, delay=0.4)
            held(lambda got: 4 <= len(got) <= 6, "a long command name is paced as well", long_name, 2.0)
    finally:
        srv.shutdown()
        srv.server_close()
        shutil.rmtree(tmp, ignore_errors=True)

    if failures:
        print("net hold repeat: %d FAILED" % len(failures))
        return 1
    print("all net hold repeat checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
