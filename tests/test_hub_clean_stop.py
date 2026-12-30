#!/usr/bin/env python3
"""
hub_daemon on SIGTERM (a restart, an update, a reboot): it ends with exit status 0, closes its
WebSocket clients and frees its port, and a device saved before the stop is there at the next start.
The other daemon tests end with SIGKILL and never run this path. The daemon runs with --dry-run.
"""

import json
import os
import signal
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402

PORT = 9140
STOP_S = 30  # a limit against a hang, not a measure
NAME = "Télé du salon"  # not only ASCII: written and read back by the C library
failed = 0


def check(cond, name, detail=""):
    global failed
    print("  %s %s%s" % ("PASS" if cond else "FAIL", name, "" if cond else ": " + str(detail)))
    failed += 0 if cond else 1


def names(hub):
    st, r = hub.http_get("/api/devices")
    return [d.get("name") for d in r.get("devices", [])] if st == 200 and isinstance(r, dict) else (st, r)


def closed(ws):
    try:
        while ws.recv_frame(STOP_S) is not None:
            pass
    except OSError:
        return True
    return False


def main():
    with HubHarness(port=PORT) as hub:
        st, r = hub.http_post("/api/device-save", {"id": "clean_stop_tv", "name": NAME, "type": "TV",
                                                   "transport": "ir", "commands": []})
        check(st == 200, "a device is saved", (st, r))
        before = names(hub)
        check(NAME in before, "the device is listed", before)
        ws = hub.ws()
        ws.drain()
        hub.proc.send_signal(signal.SIGTERM)
        try:
            rc = hub.proc.wait(STOP_S)
        except subprocess.TimeoutExpired:
            rc = "still running after %d s" % STOP_S
        check(rc == 0, "SIGTERM ends the daemon with exit status 0", rc)
        check(closed(ws), "its WebSocket client is closed")
        with open(os.path.join(hub.data_dir, "config", "devices.json"), encoding="utf-8") as f:
            check(NAME in [d["name"] for d in json.load(f)["devices"]], "devices.json is whole after the stop")
        hub.restart()
        check(names(hub) == before, "the next start on the same port has the same devices", names(hub))
    if failed:
        sys.exit("%d clean stop checks failed" % failed)
    print("all clean stop checks passed")


if __name__ == "__main__":
    main()
