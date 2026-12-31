#!/usr/bin/env python3
"""
Settings saved over HTTP while the main loop runs the MQTT client and the mDNS and SSDP
responders, and clients send commands: ThreadSanitizer must find no data race in the files of WATCHED.

The HTTP worker that saved the settings used to disconnect and set up the MQTT client, and close,
reopen and rebuild the mDNS and SSDP responders, while the main loop read the same sockets and
records. The settings now wait for the main loop, and the MQTT client keeps its connection state
under one lock (the connect worker installs its socket only if nothing replaced it meanwhile).

Commands of WebSocket and MQTT clients (single ones, jobs, holds, a cancel) run on a thread of their
own (cmd_worker.h) at the same time.

Builds hub_daemon_test with -fsanitize=thread (run with ASLR off: setarch -R), a mock broker on
9105, daemon 9108, mDNS 9106, SSDP 9107, shim 9109. Skipped when the compiler has no TSan.
"""

import glob
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, BUILD_DIR, SAMPLE_CONFIG, build_hub_daemon_test  # noqa: E402
from mock_mqtt import MockBroker, MockClient  # noqa: E402
from test_live_key_gaps import devices_with_bt  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 9108
BROKER_PORT = 9105
MDNS_PORT = 9106
SSDP_PORT = 9107
LEGACY_PORT = 9109
WATCHED = ("mqtt_client.c", "hub_mqtt.c", "hub_mdns.c", "hub_ssdp.c", "cmd_worker.c", "hub_cmd.c")


def clients(hub, stop, acks):
    """A WebSocket and an MQTT client that send until stop: commands, jobs, a hold and cancels"""
    ws = hub.ws()
    mq = MockClient("127.0.0.1", BROKER_PORT, "tsan-client")
    n = 0
    while not stop.is_set():
        n += 1
        one = {"deviceId": "7", "command": "DirectionUp"} if n % 2 else {"deviceId": "8", "command": "Home"}
        ws.send_json(dict(one, action="send_command", msgId=n))
        if n % 5 == 1:
            ws.send_json({"action": "send_command", "deviceId": "7", "msgId": 1000 + n, "delay": 0.1,
                          "command": ["DirectionUp", "DirectionDown"], "repeats": 3})
            ws.send_json(dict(one, action="send_command", msgId=2000 + n, hold_secs=0.3))
        if n % 7 == 6:
            ws.send_json({"action": "cancel_commands", "msgId": 3000 + n})
        for base in ("harmony/hub0", "harmony/hub1"):
            mq.publish(base + "/cmd", json.dumps(dict(one, action="send_command", id="t%d" % n)))
            mq.publish(base + "/send_command", json.dumps(dict(one, repeats=2)))
        while True:
            m = ws.recv_json(timeout=0.02)
            if m is None:
                break
            acks.append(m.get("msgId"))
        stop.wait(0.1)
    mq.close()
    ws.close()


def answered(acks):
    """Single commands, a job and a cancel were answered"""
    n = [a for a in list(acks) if a]
    return len([a for a in n if a < 1000]) >= 5 and any(1000 < a < 2000 for a in n) and any(a > 3000 for a in n)


def main():
    if not shutil.which("setarch"):
        print("[*] SKIP: setarch not found (TSan needs ASLR off)")
        return
    out = os.path.join(BUILD_DIR, "hub_daemon_test_tsan")
    try:
        build_hub_daemon_test(extra_cflags=["-fsanitize=thread", "-O1"], out=out)
    except RuntimeError:
        print("[*] SKIP: no ThreadSanitizer build here")
        return
    logdir = tempfile.mkdtemp(prefix="tsan_settings_")
    wrapper = os.path.join(logdir, "run.sh")
    with open(wrapper, "w") as f:
        f.write('#!/bin/sh\nexec setarch "$(uname -m)" -R "%s" "$@"\n' % out)
    os.chmod(wrapper, 0o755)
    with open(os.path.join(SAMPLE_CONFIG, "settings.json")) as f:
        settings = json.load(f)
    settings["legacy_enabled"] = True
    settings["mdns_enabled"] = True
    broker = MockBroker(port=BROKER_PORT)
    mqtt_cfg = {"enabled": True, "host": "127.0.0.1", "port": BROKER_PORT, "baseTopic": "harmony/hub",
                "clientId": "harmony-tsan", "haDiscovery": False}
    env = {"HARMONY_MQTT_LIVE": "1",
           "TSAN_OPTIONS": "log_path=%s/tsan report_signal_unsafe=0 history_size=4" % logdir}
    args = ["--mdns-port", str(MDNS_PORT), "--ssdp-port", str(SSDP_PORT), "--legacy-port", str(LEGACY_PORT)]
    print("[-] settings saved while the main loop runs MQTT, mDNS and SSDP, and clients send (ThreadSanitizer)")
    acks, stop = [], threading.Event()
    try:
        with HubHarness(port=PORT, hub_bin=wrapper, env=env, args=args,
                        extra_config_files={"settings.json": settings, "devices.json": devices_with_bt()},
                        extra_data_files={"mqtt.json": mqtt_cfg}) as hub:
            time.sleep(1.0)
            sender = threading.Thread(target=clients, args=(hub, stop, acks))
            sender.start()
            for i in range(12):
                hub.http_post("/api/mqtt-save", {"baseTopic": "harmony/hub%d" % (i % 2), "haDiscovery": False})
                hub.http_post("/api/settings", {"hub_name": "Hub %d" % i, "mdns_enabled": i % 3 != 0,
                                                "legacy_enabled": i % 2 == 0})
                time.sleep(0.15)
            time.sleep(1.0)
            wait_for(lambda: answered(acks), 30)
            stop.set()
            sender.join(15)
            online = wait_for(lambda: [t for t, v in list(broker.retained.items())
                                       if t.endswith("/status") and v == b"online"], 15)
    finally:
        broker.close()
    acks = [a for a in acks if a]
    if not answered(acks):
        print("  FAIL the client's commands were not answered: %s" % acks)
        sys.exit(1)
    if not online:
        print("  FAIL the Hub never connected to the mock broker")
        sys.exit(1)
    reports = []
    for path in glob.glob(os.path.join(logdir, "tsan*")):
        with open(path, errors="replace") as f:
            text = f.read()
        for block in text.split("==================")[1:]:
            # cJSON keeps the position of its last parse error in one global for every thread
            # (global_error): not a race of the code under test
            if "data race" in block and any(w in block for w in WATCHED) and "'global_error'" not in block:
                reports.append([ln for ln in block.strip().splitlines()
                                if "#0 " in ln or "#1 " in ln or "Location" in ln or "WARNING" in ln][:8])
    if os.environ.get("KEEP_TSAN_LOGS"):
        print("[*] TSan logs kept in %s" % logdir)
    else:
        shutil.rmtree(logdir, ignore_errors=True)
    if reports:
        print("  FAIL %d data race report(s) in %s" % (len(reports), ", ".join(WATCHED)))
        for r in reports[:6]:
            print("    " + "\n    ".join(r))
        sys.exit(1)
    print("  PASS no data race in %s" % ", ".join(WATCHED))
    print("[+] Settings across threads: all checks passed")


if __name__ == "__main__":
    main()
