#!/usr/bin/env python3
"""
A key the user presses does not wait for an infrared code when it needs no transmitter.

hub_daemon sends one command at a time, and an infrared one takes as long as its code is on air:
half a second and more. A key for a network device (a TV's volume through its plugin) or a
Bluetooth host waited for the end of it. A press came late, and a release too: the device took the
key for held and went on, several volume steps too far. Such a key passes now (hw_action.c,
s_ir_on_air). Everything else still waits its turn.

The daemon sends for real through the mock transmitter in real time (tests/test_ir_hold.py). The
infrared TV here sends about 0.6 s for each press (pressMinRepeats 5). The test is the plugin of
the network TV (its socket) and reads hub_btstack's key pipe.

Checks:
1. While an infrared command of a client is on air: press and release of a key of the remote reach
   the plugin at once and in order, and so do the ones of an app (POST /api/ir-send with "live")
   and a key for a Bluetooth host. The infrared code goes out whole.
2. So do live commands for an HTTP, a TCP, an MQTT and a Home Assistant device, a Bluetooth
   broadcast and the start of a macro.
3. An infrared key of the remote still waits: no two codes overlap, and a client's command sent
   while the second code is on air waits for the end of that one.
4. A client's command for the plugin (not live) still waits for the code and then for its gap.
5. The infrared alternative of a plugin's command (irKeyCode) is infrared: a key passes it, and it
   waits itself.
6. A client's command and an infrared key that wait for the same code both go out.
7. The next command of a client keeps its gap after the code, whatever passed meanwhile.
8. An infrared command sent twice within 90 ms goes out once, also when a key passes it.
"""

import json
import os
import socket
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, PLUGIN_RUN_DIR, SAMPLE_CONFIG  # noqa: E402
import test_ha_transport as HA  # noqa: E402
from key_pipe_reader import KeyPipeReader  # noqa: E402
from mock_mqtt import MockBroker  # noqa: E402
from test_ir_hold import Tx, overlaps  # noqa: E402
from wait_helpers import timed  # noqa: E402

PORT = 8988
PID = "net-tv"
IR_TV, NET_TV, BOX, ALT_TV = "1", "70", "71", "72"
LAMP = {"key": "light.passes", "name": "Lamp", "group": "light", "state": True,
        "commands": [HA.cmd("on", "PowerOn", cls="power_on")]}
AT_ONCE_MS = 300   # a key that waits for the code comes 550 ms late or more
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def now_ms():
    return time.monotonic() * 1000


def devices(net_port):
    with open(os.path.join(SAMPLE_CONFIG, "devices.json")) as f:
        d = json.load(f)
    for dev in d["devices"]:
        if dev["id"] == IR_TV:
            dev["pressMinRepeats"] = 5
            # on an infrared device, so that nothing but the command says it needs no transmitter
            dev["commands"] += [
                {"name": "Wake", "keyCode": "BLEADV:02011A19054E6F720E0438064C2E561510D42DEB8C15D3B51804030201"},
                {"name": "Lower", "transport": "macro", "macroSteps": [{"command": "VolumeDown"}]}]
    d["devices"].append({
        "id": NET_TV, "name": "Net TV", "type": "plugin:" + PID, "plugin": PID, "manufacturer": "Example",
        "config": {"host": "192.0.2.7"},
        "commands": [{"name": n, "keyCode": "PLUGIN:%s:%s" % (PID, n)} for n in ("VolumeUp", "VolumeDown")],
    })
    d["devices"].append({
        "id": BOX, "name": "Stream Box", "type": "BT", "manufacturer": "Example", "bdaddr": "00:11:22:33:44:07",
        "btAutoReconnect": 0, "commands": [{"name": "Select", "keyCode": "HID:07:28"}],
    })
    # a plugin's device whose HDMI command goes out as infrared, with the infrared TV's own code. Its
    # maker's name makes hw_action.c take it for an MQTT device too: the command is still infrared
    tv = next(dev for dev in d["devices"] if dev["id"] == IR_TV)
    code = next(c.get("keyCode") or c["raw"] for c in tv["commands"] if c["name"] == "VolumeDown")
    d["devices"].append({
        "id": ALT_TV, "name": "Alt TV", "type": "plugin:" + PID, "plugin": PID, "manufacturer": "Example MQTT",
        "pressMinRepeats": 5, "config": {"host": "192.0.2.8", "via_ir": True},
        "commands": [{"name": "Hdmi", "keyCode": "PLUGIN:%s:Hdmi" % PID, "irKeyCode": code, "irWhen": "via_ir"}],
    })
    net = {"netHost": "127.0.0.1", "netPort": net_port, "isPowerAlwaysOn": True}
    d["devices"] += [
        dict(net, id="73", name="Web Amp", type="HTTP", commands=[{"name": "Ok", "httpPath": "/ok"}]),
        dict(net, id="74", name="Wire Amp", type="TCP", commands=[{"name": "Ok", "tcpPayload": "OK\\r"}]),
        {"id": "75", "name": "Plug", "type": "MQTT", "mqttEnabled": True, "mqttTopic": "home/plug",
         "commands": [{"name": "PowerToggle"}]},
    ]
    return d


class Plugin:
    """The plugin's socket: every command with the time it came"""

    def __init__(self):
        os.makedirs(PLUGIN_RUN_DIR, exist_ok=True)
        self.path = os.path.join(PLUGIN_RUN_DIR, PID + ".sock")
        if os.path.exists(self.path):
            os.unlink(self.path)
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        self.sock.bind(self.path)
        self.got = []
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        while True:
            try:
                msg = json.loads(self.sock.recv(8192))
            except OSError:
                return
            self.got.append((now_ms(), msg.get("command"), msg.get("action")))

    def wait(self, count, timeout=3.0):
        end = time.monotonic() + timeout
        while len(self.got) < count and time.monotonic() < end:
            time.sleep(0.005)
        return list(self.got)

    def close(self):
        self.sock.close()
        if os.path.exists(self.path):
            os.unlink(self.path)


class Bench:
    def __init__(self, hub, plugin, pipe, tx, keys):
        self.hub, self.plugin, self.pipe, self.tx, self.keys, self.seq = hub, plugin, pipe, tx, keys, 0
        self.posted = 0   # when on_air() sent its command

    def key(self, device, command, action):
        """A key of the remote, as hub_rf sends it; returns when"""
        self.seq += 1
        t = now_ms()
        s = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            s.sendto(json.dumps({"seq": self.seq, "ts": int(t), "slot": 1, "button": command, "action": action,
                                 "deviceId": device, "command": command}).encode(), self.keys)
        finally:
            s.close()
        return t

    def post(self, device, command, **fields):
        """POST /api/ir-send on a thread of its own: it answers when the command went out"""
        def run():
            st, res = self.hub.http_post("/api/ir-send", dict({"deviceId": device, "command": command}, **fields), timeout=15)
            t.answered = now_ms()
            if st != 200:
                check(False, "POST /api/ir-send %s %s" % (device, command), str((st, res)))
        t = threading.Thread(target=run)
        t.start()
        return t

    def on_air(self, device=IR_TV, command="VolumeUp"):
        """An infrared command of a client whose code has just begun"""
        self.tx.wait_quiet(quiet=0.8)
        self.tx.mark()
        self.plugin.got.clear()
        self.pipe.clear()
        self.posted = now_ms()
        t = self.post(device, command)
        self.frame(1)
        return t

    def frame(self, n, timeout=3.0):
        """Returns when the n-th frame since the mark is out"""
        end = time.monotonic() + timeout
        while len(self.tx.frames()) < n and time.monotonic() < end:
            time.sleep(0.002)

    def after_code(self, name):
        """The plugin's last command came its gap (500 ms, another device) after the last frame"""
        fr, got = self.tx.wait_quiet(quiet=0.8), self.plugin.wait(1)
        gap = got[-1][0] - fr[-1].end / 1000 if got and fr else 0
        check(gap >= 480, name, "%.0f ms after the code" % gap)


def late(sent, came):
    return [round(c - s) for s, c in zip(sent, came)]


def run(b, lamp):
    """Each section measures real time (timed(): again when this machine stood still)"""
    print("[*] 1. keys that need no transmitter, while a client's infrared code is on air")

    def section_1(check):
        ir = b.on_air()
        sent = [b.key(NET_TV, "VolumeUp", "press")]
        time.sleep(0.1)
        sent.append(b.key(NET_TV, "VolumeUp", "release"))
        got = b.plugin.wait(2)
        check([g[1:] for g in got] == [("VolumeUp", "press"), ("VolumeUp", "release")],
              "press and release of the remote reach the plugin in order", str(got))
        ms = late(sent, [g[0] for g in got])
        check(len(ms) == 2 and max(ms) < AT_ONCE_MS, "at once", "%s ms" % ms)
        ir.join()
        fr = b.tx.wait_quiet()
        alone_ms = (fr[-1].end - fr[0].start) / 1000 if fr else 0
        check(len(fr) == 6 and not overlaps(fr) and got and got[-1][0] * 1000 < fr[-1].start,
              "the code goes out whole, after them", "%d frames, %.0f ms" % (len(fr), alone_ms))

        ir = b.on_air()
        sent = [now_ms()]
        press = b.post(NET_TV, "VolumeDown", action="press", live=True)
        press.join()
        sent.append(now_ms())
        release = b.post(NET_TV, "VolumeDown", action="release", live=True)
        got = b.plugin.wait(2)
        ms = late(sent, [g[0] for g in got])
        check([g[2] for g in got] == ["press", "release"] and max(ms) < AT_ONCE_MS, "an app's live press and release too", str((got, ms)))
        release.join()
        ir.join()

        ir = b.on_air()
        sent = [b.key(BOX, "Select", "press"), b.key(BOX, "Select", "release")]
        cmds = b.pipe.wait(2)
        ms = late(sent, [c["ms"] for c in cmds])
        check([c["command"] for c in cmds] == ["KBD_DOWN 28", "RELEASE"] and max(ms) < AT_ONCE_MS,
              "a key for a Bluetooth host too", str(([c["command"] for c in cmds], ms)))
        ir.join()
    timed(section_1, check)

    print("[*] 2. the other transports")

    def section_2(check):
        ir = b.on_air()
        came = {}
        for name, device, command in (("HTTP", "73", "Ok"), ("TCP", "74", "Ok"), ("MQTT", "75", "PowerToggle"),
                                      ("Home Assistant", lamp, "PowerOn"), ("Bluetooth broadcast", IR_TV, "Wake"),
                                      ("macro", IR_TV, "Lower")):
            t = now_ms()
            b.post(device, command, live=True).join()
            came[name] = (now_ms() - t, now_ms())   # it answers when the command is handed on
        ir.join()
        fr = b.tx.wait_quiet()
        for name, (ms, at) in came.items():
            check(ms < AT_ONCE_MS and len(fr) == 12 and at * 1000 < fr[5].start, "%s: at once" % name,
                  "%.0f ms, %d frames" % (ms, len(fr)))
        gap = (fr[6].start - fr[5].end) / 1000 if len(fr) == 12 else 0
        check(not overlaps(fr) and gap >= 90, "the macro's own infrared step waits for the code and its gap (100 ms)",
              "%d frames, gap %.0f ms, overlaps %s" % (len(fr), gap, overlaps(fr)))
    timed(section_2, check)

    print("[*] 3. an infrared key of the remote")

    def section_3(check):
        ir = b.on_air()
        b.key(IR_TV, "VolumeDown", "tap")
        b.frame(8)
        tap = b.post(NET_TV, "VolumeUp")   # the remote's code is on air now
        ir.join()
        tap.join()
        fr = b.tx.wait_quiet()
        codes = [f.code() for f in fr if f.code()]
        check(len(fr) == 12 and len(set(codes)) == 2 and not overlaps(fr), "goes out after the code on air, both whole",
              "%d frames, codes %s, overlaps %s" % (len(fr), codes, overlaps(fr)))
        b.after_code("a client's command waits for the key's code too, and for its gap")
    timed(section_3, check)

    print("[*] 4. a client's command for the plugin")

    def section_4(check):
        ir = b.on_air()
        tap = b.post(NET_TV, "VolumeUp")
        time.sleep(0.05)
        b.key(NET_TV, "VolumeDown", "press")
        b.key(NET_TV, "VolumeDown", "release")
        ir.join()
        tap.join()
        fr = b.tx.wait_quiet()
        got = b.plugin.wait(3)
        check([g[1:] for g in got] == [("VolumeDown", "press"), ("VolumeDown", "release"), ("VolumeUp", "tap")],
              "is passed by a key of the remote", str(got))
        b.after_code("and goes out after the code and its gap")
    timed(section_4, check)

    print("[*] 5. a plugin's command that goes out as infrared")

    def section_5(check):
        alt = b.on_air(ALT_TV, "Hdmi")
        sent = b.key(NET_TV, "VolumeUp", "press")
        b.key(NET_TV, "VolumeUp", "release")
        got = b.plugin.wait(2)
        alt.join()
        fr = b.tx.wait_quiet()
        check(len(fr) == 6 and len(got) == 2 and got[0][0] - sent < AT_ONCE_MS, "is passed by a key of the remote",
              "%d frames, %s" % (len(fr), late([sent], [g[0] for g in got])))
        ir = b.on_air()
        b.key(ALT_TV, "Hdmi", "tap")
        b.frame(8)
        tap = b.post(NET_TV, "VolumeDown")
        ir.join()
        tap.join()
        fr = b.tx.wait_quiet()
        check(len(fr) == 12 and not overlaps(fr), "goes out itself after the code on air", "%d frames, overlaps %s" % (len(fr), overlaps(fr)))
        b.after_code("a client's command waits for its code, and for its gap")
    timed(section_5, check)

    print("[*] 6. two that wait for the same code")

    def section_6(check):
        ir = b.on_air()
        tap = b.post(NET_TV, "VolumeDown")
        time.sleep(0.05)
        b.key(IR_TV, "VolumeDown", "press")
        b.key(IR_TV, "VolumeDown", "release")
        ir.join()
        tap.join()
        fr = b.tx.wait_quiet(quiet=1.2)
        got = b.plugin.wait(1)
        check(len(fr) == 12 and [g[1:] for g in got] == [("VolumeDown", "tap")], "both go out",
              "%d frames, %s" % (len(fr), got))
    timed(section_6, check)

    print("[*] 7. the next infrared command of a client")

    def section_7(check):
        ir = b.on_air()
        nxt = b.post(IR_TV, "VolumeDown")
        time.sleep(0.2)
        b.key(NET_TV, "VolumeUp", "press")
        b.key(NET_TV, "VolumeUp", "release")
        ir.join()
        nxt.join()
        fr = b.tx.wait_quiet()
        gap = (fr[6].start - fr[5].end) / 1000 if len(fr) == 12 else 0
        check(gap >= 90, "keeps its gap after the code (interKeyDelay, 100 ms)", "%d frames, gap %.0f ms" % (len(fr), gap))
        check(len(b.plugin.got) == 2 and b.plugin.got[-1][0] * 1000 < fr[5].end, "the key passed both", str(b.plugin.got))
    timed(section_7, check)

    print("[*] 8. an infrared command twice within 90 ms")
    for _ in range(5):
        ir = b.on_air()
        twice = b.post(IR_TV, "VolumeUp")
        time.sleep(0.12)
        b.key(NET_TV, "VolumeUp", "press")
        b.key(NET_TV, "VolumeUp", "release")
        ir.join()
        twice.join()
        apart = twice.answered - b.posted   # a duplicate is answered at once
        fr = b.tx.wait_quiet(quiet=0.8)
        if apart < 60:
            break   # else this machine stalled, and the second one may count as a new press
    check(apart < 60 and len(fr) == 6, "goes out once, also when a key passes it", "%d frames, %.0f ms apart" % (len(fr), apart))


def pair_lamp():
    """Home Assistant's side of the bridge with one lamp: the bridge and the lamp's device id"""
    HA.PORT = PORT   # its host is no trusted loopback address: the bridge needs its token
    _, r = HA.call("POST", "/api/auth/token", {"username": "admin", "password": "secret123"})
    _, r = HA.call("POST", "/api/auth/tokens", {"name": "ha-bridge", "role": "admin"}, r["access_token"])
    bridge = HA.FakeBridge(r["token"])
    ack = bridge.catalog([LAMP])
    bridge.start()
    return bridge, ack["devices"][0]["deviceId"]


def main():
    broker = MockBroker()
    net = socket.create_server(("127.0.0.1", 0))   # takes the connections of the HTTP and TCP devices
    net_port = net.getsockname()[1]
    mqtt = {"enabled": True, "host": "127.0.0.1", "port": broker.port, "baseTopic": "harmony/passes", "clientId": "passes",
            "haDiscovery": False}
    with tempfile.TemporaryDirectory(prefix="passir_", dir="/tmp" if os.path.isdir("/tmp") else None) as tmp:
        keys = os.path.join(tmp, "keys.sock")
        with HubHarness(port=PORT, log_path=os.path.join(tmp, "daemon.log"), dry_run=False, args=["--key-socket", keys],
                        env={"HARMONY_MQTT_LIVE": "1", "HARMONY_TEST_NET_LOOPBACK_PORTS": str(net_port)},
                        extra_config_files={"devices.json": devices(net_port), "users.json": HA.USERS},
                        extra_data_files={"mqtt.json": mqtt}) as hub, KeyPipeReader(hub.mock_dir) as pipe:
            with open(os.path.join(hub.mock_dir, "i2s_tx_realtime"), "w") as f:
                f.write("1")
            check(pipe.settle(), "the daemon's release-all after start reaches the pipe")
            plugin = Plugin()
            bridge, lamp = pair_lamp()
            try:
                run(Bench(hub, plugin, pipe, Tx(hub), keys), lamp)
            finally:
                bridge.close()
                plugin.close()
    net.close()
    broker.close()
    if failed:
        print("[-] test_live_key_passes_ir: %d check(s) failed" % failed)
        sys.exit(1)
    print("[+] test_live_key_passes_ir passed")


if __name__ == "__main__":
    main()
