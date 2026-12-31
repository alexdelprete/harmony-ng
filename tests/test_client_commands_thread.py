#!/usr/bin/env python3
"""
What clients ask the Hub to send runs on a thread of its own (cmd_worker.h), not on the main loop.

A command waits for the gap after the one before it (interDeviceDelay, when that went to another
device: 500 ms by default, 1.5 s here, so that a busy machine does not look like a wait). For the
commands of WebSocket, MQTT and Logitech clients the main loop did that waiting, and every other
client waited with it: the event of a remote's key came up to a second
late, as did acks and new HTTP requests.

The daemon runs in dry-run with two Bluetooth devices; commands go to one and the other in turn, so
each one waits that gap. Checks:
1. WebSocket: while one client's commands wait, another client's ping, an HTTP request, the event of
   a remote's key and the client's own ping are answered at once. The commands go out, and are acked,
   in the order they were sent, with their gaps; an activity start sent behind them waits for them.
2. What else a client asks behind its commands keeps its place, and the other commands that send run
   on the thread too.
3. cancel_commands is answered at once and counts what it took out; those are acked 409 "cancelled",
   and a release that waits still goes out. cancel_activity also takes out a waiting start and power
   off. A macro whose command was waiting its gap does not run; a job's held key is released.
4. More commands than may wait (CMD_LANE_MAX, 16) are all sent and acked, in order, over WebSocket
   and MQTT.
5. The commands of a client that disconnects still go out.
6. MQTT: requests on <base>/cmd and the topics without a reply, in one order; a ping between them is
   answered at once. A cancel while a macro holds a key and a command to an MQTT device waits:
   the main loop waited for the key's release with the MQTT client's lock, and for ever.
7. Logitech clients (port 8088): holdAction, and an activity start behind it.
"""

import json
import os
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, SAMPLE_CONFIG, WsClient  # noqa: E402
from key_pipe_reader import KeyPipeReader  # noqa: E402
from mock_mqtt import MockBroker, MockClient  # noqa: E402
from test_live_key_gaps import devices_with_bt, send_key  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 8956
LEGACY_PORT = 18956
BASE = "harmony/hub"
GAP_MS = 1500  # interDeviceDelay of every device
SOON_MS = GAP_MS / 2  # "at once": half of one gap; the main loop's own tick is 40 ms
WAIT = 30.0
UP, DOWN, HOME = "KBD 52", "KBD 51", "CONSUMER 223"  # a tap on the pipe
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def devices():
    """The box (7), the console (8) and a lamp on MQTT (3); the box has macros"""
    d = devices_with_bt()
    box = next(x for x in d["devices"] if x["id"] == "7")
    box["commands"] = [dict(c, id="70%d" % i) for i, c in enumerate(box["commands"])] + [
        {"id": "708", "name": "HoldUp", "transport": "macro",
         "macroSteps": [{"commandId": "700", "command": "DirectionUp", "hold": 6000}]},
        {"id": "709", "name": "UpDown", "transport": "macro",
         "macroSteps": [{"commandId": "700", "command": "DirectionUp"}, {"type": "delay", "delay": 200},
                        {"commandId": "701", "command": "DirectionDown"}]}]
    d["devices"].append({"id": "3", "name": "Lamp", "type": "MQTT", "mqttEnabled": True, "mqttTopic": "home/lamp",
                         "commands": [{"name": "PowerToggle"}]})
    for x in d["devices"]:
        x["interDeviceDelay"] = GAP_MS
    return d


def ms():
    return time.monotonic() * 1000


class Reader:
    """Every frame of a WebSocket client, with the time it came"""

    def __init__(self, ws):
        self.ws, self.frames, self.stop = ws, [], False
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.stop:
            try:
                m = self.ws.recv_json(timeout=0.2)
            except (OSError, ConnectionError):
                return
            if m is not None:
                self.frames.append((ms(), m))

    def wait(self, where, timeout=WAIT):
        """(time, frame) of the first one that matches, (None, None) on a timeout"""
        end = time.monotonic() + timeout
        while True:
            for t, m in list(self.frames):
                if where(m):
                    return t, m
            if time.monotonic() > end:
                return None, None
            time.sleep(0.002)

    def wait_since(self, t0, where):
        """Time of the first one after t0 that matches"""
        end = t0 + WAIT * 1000
        while ms() < end:
            for t, m in list(self.frames):
                if t >= t0 and where(m):
                    return t
            time.sleep(0.002)
        return None

    def ids(self):
        return [m["msgId"] for _, m in list(self.frames) if m.get("msgId") is not None]


def command(i, **fields):
    """The i-th command (from 1: a msgId 0 is not sent back): odd ones for the box, even ones for the
    console"""
    dev, cmd = (("8", "Home"), ("7", "DirectionUp"))[i % 2]
    return dict({"action": "send_command", "deviceId": dev, "command": cmd, "msgId": i}, **fields)


def taps(pipe, n, timeout=WAIT):
    """The taps that reached the pipe, once there are n"""
    end = time.monotonic() + timeout
    while True:
        got = [c for c in pipe.wait(0) if c["command"] in (UP, DOWN, HOME)]
        if len(got) >= n or time.monotonic() > end:
            return got
        time.sleep(0.02)


def fresh(pipe):
    """Nothing is on its way and the next command has no gap to wait for"""
    time.sleep(GAP_MS / 1000 + 0.2)
    pipe.clear()


def last_is_release(pipe):
    """The commands on the pipe, once the last one is a release (or 3 s passed: before a key's own time is over)"""
    wait_for(lambda: [c["command"] for c in pipe.wait(0)][-1:] == ["RELEASE"], 3)
    return [c["command"] for c in pipe.wait(0)]


def soon(t0, t, name):
    check(t is not None and t - t0 < SOON_MS, name, "after %s ms" % (None if t is None else round(t - t0)))


def test_websocket(hub, pipe, keys):
    print("[*] WebSocket: a client whose commands wait")
    a_ws, b_ws = hub.ws(), hub.ws()
    a, b = Reader(a_ws), Reader(b_ws)
    fresh(pipe)
    asked = ms()
    for i in range(1, 7):
        a_ws.send_json(command(i))
    a_ws.send_json({"action": "start_activity", "activity": "10", "msgId": 7})
    late = {}
    for n in range(4):  # spread over the gaps
        time.sleep(0.35)
        t0 = ms()
        b_ws.send_json({"action": "ping", "msgId": 100 + n})
        t, _ = b.wait(lambda m: m.get("msgId") == 100 + n)
        late.setdefault("another client's ping", []).append((t0, t))
        t0 = ms()
        status, _ = hub.http_get("/api/status")
        late.setdefault("an HTTP request", []).append((t0, ms() if status == 200 else None))
        t0 = ms()
        send_key(keys, 10 + n, "7", "Select", "press" if n % 2 == 0 else "release")
        t = b.wait_since(t0, lambda m: m.get("type") == "button" and m.get("source") == "remote_rf")
        late.setdefault("the event of a remote's key", []).append((t0, t))
    t0 = ms()
    a_ws.send_json({"action": "ping", "msgId": 200})
    t, _ = a.wait(lambda m: m.get("msgId") == 200)
    check(7 not in a.ids(), "(the commands still wait then)", str(a.ids()))
    late["the client's own ping"] = [(t0, t)]
    for name, times in late.items():
        worst = max(((t - t0) if t else 1e9, t0, t) for t0, t in times)
        soon(worst[1], worst[2], "%s is answered at once" % name)
    a.wait(lambda m: m.get("msgId") == 7)
    acks = [i for i in a.ids() if i < 100]
    check(acks == list(range(1, 8)), "the commands and the activity start behind them are acked in order", str(acks))
    bad = [m for _, m in a.frames if m.get("msgId") in range(1, 8) and not m.get("ok")]
    check(not bad, "each with ok", str(bad))
    got = taps(pipe, 6)
    check([c["command"] for c in got[:6]] == [UP, HOME] * 3, "they go out in order", str([c["command"] for c in got]))
    # from the request: a time read late only makes a command look later
    came = [round(c["ms"] - asked) for c in got[:6]]
    check(len(came) == 6 and all(t >= i * (GAP_MS - 50) for i, t in enumerate(came)), "each waits its gap", str(came))
    b_ws.send_json({"action": "stop_activity", "msgId": 300})
    b.wait(lambda m: m.get("msgId") == 300)
    b.wait(lambda m: m.get("type") == "activity_state" and str(m.get("activity")) == "-1" and not m.get("busy"))

    print("[*] what else waits its turn")
    time.sleep(0.5)
    behind = [{"action": "ir_raw", "pronto": "0000 006d 0002 0000 0157 00ac 0016 0689"},
              {"action": "activity_key", "slot": 1, "button": "Menu"}, {"action": "favorite", "slot": 1, "label": "x"},
              {"action": "stop_activity"}, {"action": "restart_activity"}, {"action": "sleep_timer", "minutes": 0},
              {"action": "device_power", "deviceId": "1", "power": "off"},
              {"action": "device_state", "deviceId": "7", "power": True},
              {"action": "bt_key", "key": "HID:07:28", "target": "00:11:22:33:44:07"},
              {"action": "activity_help"}, {"action": "sync"}]
    fresh(pipe)
    a.frames.clear()
    for i in range(1, 4):
        a_ws.send_json(command(i))
    for i, r in enumerate(behind, 4):
        a_ws.send_json(dict(r, msgId=i))
    t0 = ms()
    b_ws.send_json({"action": "ping", "msgId": 310})
    t, _ = b.wait(lambda m: m.get("msgId") == 310)
    last = 3 + len(behind)
    a.wait(lambda m: m.get("msgId") == last)
    soon(t0, t, "another client's ping is answered at once")
    check(a.ids() == list(range(1, last + 1)), "each is answered behind the commands, in order", str(a.ids()))
    time.sleep(1.0)
    b_ws.send_json({"action": "cancel_activity", "msgId": 311})
    b.wait(lambda m: m.get("msgId") == 311)

    print("[*] cancel_activity")
    time.sleep(0.5)
    fresh(pipe)
    a.frames.clear()
    b.frames.clear()
    for i in range(1, 4):
        a_ws.send_json(command(i))
    a_ws.send_json({"action": "start_activity", "activity": "10", "msgId": 4})
    a_ws.send_json({"action": "power_off", "msgId": 5})
    a_ws.send_json({"action": "device_power", "deviceId": "1", "power": "on", "msgId": 6})
    time.sleep(0.1)
    a_ws.send_json({"action": "cancel_activity", "msgId": 7})
    _, r = a.wait(lambda m: m.get("msgId") == 7)
    a.wait(lambda m: m.get("msgId") == 6)
    gone = sorted(m["msgId"] for _, m in a.frames if m.get("code") == 409 and m.get("error") == "cancelled")
    check(gone[-3:] == [4, 5, 6] and (r or {}).get("commandsCancelled") == len(gone),
          "a waiting start, power off and device power go too", "%s %s" % (gone, r))
    time.sleep(1.0)
    check(not [m for _, m in b.frames if m.get("type") == "activity_state" and m.get("busy")], "and nothing starts")

    print("[*] a cancel while a macro's command waits its gap, and while a job holds a key")
    fresh(pipe)
    a.frames.clear()
    a_ws.send_json({"action": "send_command", "deviceId": "8", "command": "Home", "msgId": 1})
    a_ws.send_json({"action": "send_command", "deviceId": "7", "command": "UpDown", "msgId": 2})
    taps(pipe, 1)
    a_ws.send_json({"action": "cancel_commands", "msgId": 3})
    a.wait(lambda m: m.get("msgId") == 2)
    time.sleep(GAP_MS / 1000 + 0.3)
    sent = [c["command"] for c in pipe.wait(0)]
    check(sent == [HOME], "the macro does not run", str(sent))
    fresh(pipe)
    a_ws.send_json({"action": "send_command", "deviceId": "7", "command": "DirectionUp", "hold_secs": 5, "msgId": 4})
    a.wait(lambda m: m.get("msgId") == 4)
    time.sleep(0.4)
    a_ws.send_json({"action": "cancel_commands", "msgId": 5})
    _, r = a.wait(lambda m: m.get("msgId") == 5)
    sent = last_is_release(pipe)
    check(sent[:1] == ["KBD_DOWN 52"] and sent[-1] == "RELEASE" and (r or {}).get("commandsCancelled") == 1,
          "the job's key is released", "%s %s" % (sent, r))

    print("[*] cancel_commands")
    time.sleep(0.5)
    fresh(pipe)
    a.frames.clear()
    for i in range(1, 7):
        a_ws.send_json(command(i, status="release") if i == 6 else command(i))
    taps(pipe, 1)
    a_ws.send_json({"action": "ping", "msgId": 302})   # its answer: the Hub has read them all, a cancel cannot overtake them
    a.wait(lambda m: m.get("msgId") == 302)
    t0 = ms()
    b_ws.send_json({"action": "cancel_commands", "msgId": 301})
    t, r = b.wait(lambda m: m.get("msgId") == 301)
    soon(t0, t, "it is answered at once")
    n = (r or {}).get("commandsCancelled")
    a.wait(lambda m: m.get("msgId") == 6)
    codes = {m["msgId"]: (m.get("ok"), m.get("code"), m.get("error")) for _, m in a.frames if m.get("msgId") in range(1, 7)}
    gone = [i for i, c in sorted(codes.items()) if c == (False, 409, "cancelled")]
    check(gone and gone == list(range(6 - len(gone), 6)) and n == len(gone),
          "the waiting ones are acked 409 cancelled, and counted", "%s, count %s" % (codes, n))
    check(codes.get(6, (0,))[0] is True, "a release that waited still runs", str(codes.get(6)))
    time.sleep(GAP_MS / 1000 + 0.3)
    sent = [c["command"] for c in pipe.wait(0)]
    check(sent == [UP, HOME, UP, HOME, UP][:5 - len(gone)] + ["CONSUMER_UP"],
          "and nothing else goes out", str(sent))

    print("[*] more commands than may wait")
    fresh(pipe)
    a.frames.clear()
    want = [["DirectionUp", "DirectionDown"][i % 2] for i in range(40)]
    for i, c in enumerate(want, 1):
        a_ws.send_json({"action": "send_command", "deviceId": "7", "command": c, "msgId": i})
    a.wait(lambda m: m.get("msgId") == 40)
    check(a.ids() == list(range(1, 41)), "40 commands: each one acked, in order", str(a.ids()))
    got = [c["command"] for c in taps(pipe, 40)]
    check(got == [UP, DOWN] * 20, "and sent, in order", "%d: %s" % (len(got), got))

    print("[*] a client that disconnects")
    fresh(pipe)
    c_ws = hub.ws()
    for i in range(1, 5):
        c_ws.send_json(command(i))
    time.sleep(0.1)
    c_ws.close()
    got = [c["command"] for c in taps(pipe, 4)]
    check(got == [UP, HOME] * 2, "its commands still go out", str(got))
    a.stop = b.stop = True


def test_mqtt(hub, broker, pipe):
    print("[*] MQTT")
    c = MockClient("127.0.0.1", broker.port, "client")
    c.subscribe(BASE + "/cmd/response")
    fresh(pipe)
    for i in range(1, 4):
        r = command(i)
        c.publish(BASE + "/cmd", json.dumps(dict(r, id="m%d" % r.pop("msgId"))))
    c.publish(BASE + "/command/8/Home", "")
    c.publish(BASE + "/send_command", json.dumps({"deviceId": "7", "command": "DirectionDown"}))
    r = command(6)
    c.publish(BASE + "/cmd", json.dumps(dict(r, id="m6")))
    t0 = ms()
    c.publish(BASE + "/cmd", json.dumps({"action": "ping", "id": "p"}))
    c.wait_for(BASE + "/cmd/response", WAIT, lambda p: json.loads(p).get("id") == "p")
    t_ping = ms()
    c.wait_for(BASE + "/cmd/response", WAIT, lambda p: json.loads(p).get("id") == "m6")
    with c.lock:
        order = [json.loads(m[1]).get("id") for m in c.inbox if m[0] == BASE + "/cmd/response"]
    soon(t0, t_ping, "a ping sent behind the commands is answered at once")
    check(order == ["p", "m1", "m2", "m3", "m6"] or order == ["m1", "p", "m2", "m3", "m6"], "the commands are answered in order", str(order))
    got = [x["command"] for x in taps(pipe, 6)]
    check(got == [UP, HOME, UP, HOME, DOWN, HOME], "both kinds of topics go out in one order", str(got))

    def answer(i, timeout=WAIT):
        m = c.wait_for(BASE + "/cmd/response", timeout, lambda p: json.loads(p).get("id") == i)
        return json.loads(m[1]) if m else None

    print("[*] MQTT: an activity behind the commands, and a burst")
    c.subscribe(BASE + "/activity_state")
    fresh(pipe)
    c.publish(BASE + "/command/7/DirectionUp", "")
    c.publish(BASE + "/command/8/Home", "")
    c.publish(BASE + "/command/7/DirectionUp", "")
    c.drain()
    c.publish(BASE + "/activity/set", "10")
    m = c.wait_for(BASE + "/activity_state", WAIT, lambda p: json.loads(p).get("busy") is True)
    # sent by then (the reader may run a little late): without the wait two gaps are still to come
    check(m is not None and len(pipe.wait(3, GAP_MS / 1000)) == 3, "activity/set waits for them", "%s %s" % (m, pipe.wait(0)))
    c.publish(BASE + "/cmd", json.dumps({"action": "cancel_activity", "id": "x"}))
    answer("x")
    time.sleep(1.0)
    fresh(pipe)
    c.drain()
    for i in range(40):
        c.publish(BASE + "/cmd", json.dumps({"action": "send_command", "deviceId": "7", "id": "b%d" % i,
                                             "command": ["DirectionUp", "DirectionDown"][i % 2]}))
    c.publish(BASE + "/cmd", json.dumps({"action": "send_command", "deviceId": "7", "command": "Select",
                                         "status": "release", "id": "last"}))
    r = answer("last")
    with c.lock:
        got = [json.loads(m[1]) for m in c.inbox if m[0] == BASE + "/cmd/response"]
    check([m.get("id") for m in got if m.get("ok")] == ["b%d" % i for i in range(40)] + ["last"],
          "41 commands: each one answered ok, in order", str(got[-3:]))
    got = [x["command"] for x in pipe.wait(41, WAIT)]
    check(got == [UP, DOWN] * 20 + ["RELEASE"], "and sent, in order", "%d: %s" % (len(got), got[-3:]))

    print("[*] MQTT: a cancel while a macro holds a key and a command to an MQTT device waits")
    fresh(pipe)
    c.publish(BASE + "/cmd", json.dumps({"action": "send_command", "deviceId": "7", "command": "HoldUp", "id": "h"}))
    time.sleep(0.6)
    c.publish(BASE + "/cmd", json.dumps({"action": "send_command", "deviceId": "3", "command": "PowerToggle", "id": "l"}))
    time.sleep(0.1)
    c.publish(BASE + "/cmd", json.dumps({"action": "cancel_commands", "id": "y"}))
    check(answer("y") is not None, "it is answered")
    status, _ = hub.http_get("/health")
    check(status == 200, "and the Hub still runs", str(status))
    sent = last_is_release(pipe)
    check(sent[:1] == ["KBD_DOWN 52"] and sent[-1:] == ["RELEASE"], "the macro's key is released", str(sent))
    c.close()


def test_legacy(hub, pipe):
    print("[*] Logitech client")
    b_ws = hub.ws()
    b = Reader(b_ws)
    lws = WsClient("127.0.0.1", LEGACY_PORT, "/?domain=svcs.myharmony.com&hubId=%s" % hub_id(hub))
    fresh(pipe)
    for i in range(1, 5):
        dev, cmd = (("8", "Home"), ("7", "DirectionUp"))[i % 2]
        lws.send_json({"hubId": "1", "timeout": 30, "hbus": {
            "cmd": "vnd.logitech.harmony/vnd.logitech.harmony.engine?holdAction", "id": str(i),
            "params": {"status": "press", "timestamp": "0", "verb": "render",
                       "action": json.dumps({"command": cmd, "type": "IRCommand", "deviceId": dev})}}})
    lws.send_json({"hubId": "1", "timeout": 30, "hbus": {
        "cmd": "harmony.activityengine?runactivity", "id": "9",
        "params": {"async": "true", "timestamp": 0, "activityId": "10"}}})
    time.sleep(0.15)
    worst = 0
    for n in range(1, 5):
        t0 = ms()
        b_ws.send_json({"action": "ping", "msgId": n})
        t, _ = b.wait(lambda m: m.get("msgId") == n)
        worst = max(worst, (t or ms()) - t0)
        time.sleep(0.2)
    check(worst < SOON_MS, "another client is answered at once while its commands wait", "after %d ms" % worst)
    got = [c["command"] for c in pipe.wait(4, WAIT)]  # presses, as holdAction sends them
    check(got == ["KBD_DOWN 52", "CONSUMER_DOWN 223"] * 2, "its commands go out in order", str(got))
    t, _ = b.wait(lambda m: m.get("type") == "activity_state" and m.get("busy"))
    pressed = pipe.wait(0)
    # a gap or more before the last command without the wait; the pipe may be read a little late
    check(t is not None and len(pressed) >= 4 and t > pressed[3]["ms"] - GAP_MS / 2, "the activity it asks for behind them waits",
          "%s %s" % (t, [c["ms"] for c in pressed]))
    b.stop = True
    lws.close()


def hub_id(hub):
    from test_hbus import provision
    import test_hbus
    test_hbus.LEGACY_PORT = LEGACY_PORT
    _, _, r = provision(hub)
    return (r.get("data") or {}).get("activeRemoteId", "1")


def main():
    with open(os.path.join(SAMPLE_CONFIG, "settings.json")) as f:
        settings = dict(json.load(f), legacy_enabled=True)
    broker = MockBroker()
    # a short directory: a UNIX socket path is limited to 107 bytes
    with tempfile.TemporaryDirectory(prefix="ccmd_", dir="/tmp" if os.path.isdir("/tmp") else None) as tmp:
        keys = os.path.join(tmp, "keys.sock")
        mark = broker.event_mark()
        mqtt = {"enabled": True, "host": "127.0.0.1", "port": broker.port, "baseTopic": BASE,
                "clientId": "harmony-ccmd", "haDiscovery": False}
        with HubHarness(port=PORT, log_path=os.path.join(tmp, "daemon.log"),
                        args=["--key-socket", keys, "--legacy-port", str(LEGACY_PORT)],
                        env={"HARMONY_MQTT_LIVE": "1"},
                        extra_config_files={"devices.json": devices(), "settings.json": settings},
                        extra_data_files={"mqtt.json": mqtt}) as hub, KeyPipeReader(hub.mock_dir) as pipe:
            check(pipe.settle(), "the daemon's release-all after start reaches the pipe")
            broker.wait_hub_ready(mark)
            test_websocket(hub, pipe, keys)
            test_mqtt(hub, broker, pipe)
            test_legacy(hub, pipe)
    broker.close()
    if failed:
        print("[!] %d check(s) failed" % failed)
        sys.exit(1)
    print("[+] Commands of clients on their own thread: all checks passed")


if __name__ == "__main__":
    main()
