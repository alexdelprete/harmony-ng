#!/usr/bin/env python3
"""
End-to-end test for Now Playing v2 PR 1 (docs/NOW_PLAYING_DESIGN.md sections 2-5),
compiled with -DHARMONY_NOW_PLAYING_V2=1 in an isolated hub_daemon_test binary.

Covers review blockers 1-11 across REST, WebSocket, and MQTT to both a media_source plugin
and a Home Assistant device (plus a plain non-media_source device for press/hold/release):
  1. HA catalog "control" field is preserved in GET /api/devices and included in "changed".
  2. WebSocket and MQTT media_control read press action from "cmdAction" (not "action").
  3. Unbound activity_key routes to media device (kind: "media_control"); kind "none" sends nothing.
  4. GET /api/activity-keys?detail=1 lists unbound media keys; POST /api/button-press with
     "unbound": true routes VolumeMute to Mute; FastForward sends SeekTo +10 s.
  5. GET /api/media/now-playing returns {"ok", "activity", "device", "position", "state"}
     with the full device_state entry (available, power, volume, muted, elapsedAt, ...).
  6. HA security gates (12.1): MQTT without broker login answers 403 and sends nothing.
  7. HA result waiting (12.4): 200 on ok, 502 on error, 504 on timeout, immediate 200 with live.
  8. HA SeekTo with duration=0 returns 404; with duration=200 sends value = pos / 200.0.
  9. Non-holdable control (PlayPause) with press then release sends ONE datagram (tap).
 10. Holdable control (VolumeUp) on plain device preserves press, hold, release.
 11. Numeric "device" id targets that device; invalid non-string/non-int returns 400.
"""

import base64
import http.server
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import test_ha_transport as T  # noqa: E402
from hub_harness import BUILD_DIR, PLUGIN_RUN_DIR, HubHarness, build_hub_daemon_test, build_hub_fetch_test  # noqa: E402
from mock_mqtt import MockBroker, MockClient  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 9663
LEGACY_PORT = 18095
RF_PORT = 9664
HA_TIMEOUT_MS = 2000
HOST = "127.0.0.2"
BASE = "harmony/npv2"
PID_MEDIA = "np-media-src"
PID_PLAIN = "np-plain-dev"
NP_BIN = os.path.join(BUILD_DIR, "hub_daemon_test_np_v2")
NP_COVER_BIN = os.path.join(BUILD_DIR, "hub_cover_test")
SMALL_JPEG = base64.b64decode(
    "/9j/4AAQSkZJRgABAQAASABIAAD/4QBMRXhpZgAATU0AKgAAAAgAAYdpAAQAAAABAAAAGgAAAAAAA6ABAAMAAAABAAEAAKAC"
    "AAQAAAABAAAAEKADAAQAAAABAAAAEAAAAAD/7QA4UGhvdG9zaG9wIDMuMAA4QklNBAQAAAAAAAA4QklNBCUAAAAAABDUHYzZ"
    "jwCyBOmACZjs+EJ+/8AAEQgAEAAQAwEiAAIRAQMRAf/EAB8AAAEFAQEBAQEBAAAAAAAAAAABAgMEBQYHCAkKC//EALUQAAIB"
    "AwMCBAMFBQQEAAABfQECAwAEEQUSITFBBhNRYQcicRQygZGhCCNCscEVUtHwJDNicoIJChYXGBkaJSYnKCkqNDU2Nzg5OkNE"
    "RUZHSElKU1RVVldYWVpjZGVmZ2hpanN0dXZ3eHl6g4SFhoeIiYqSk5SVlpeYmZqio6Slpqeoqaqys7S1tre4ubrCw8TFxsfI"
    "ycrS09TV1tfY2drh4uPk5ebn6Onq8fLz9PX29/j5+v/EAB8BAAMBAQEBAQEBAQEAAAAAAAABAgMEBQYHCAkKC//EALURAAIB"
    "AgQEAwQHBQQEAAECdwABAgMRBAUhMQYSQVEHYXETIjKBCBRCkaGxwQkjM1LwFWJy0QoWJDThJfEXGBkaJicoKSo1Njc4OTpD"
    "REVGR0hJSlNUVVZXWFlaY2RlZmdoaWpzdHV2d3h5eoKDhIWGh4iJipKTlJWWl5iZmqKjpKWmp6ipqrKztLW2t7i5usLDxMXG"
    "x8jJytLT1NXW19jZ2uLj5OXm5+jp6vLz9PX29/j5+v/bAEMABgYGBgYGCgYGCg4KCgoOEg4ODg4SFxISEhISFxwXFxcXFxcc"
    "HBwcHBwcHCIiIiIiIicnJycnLCwsLCwsLCwsLP/bAEMBBwcHCwoLEwoKEy4fGh8uLi4uLi4uLi4uLi4uLi4uLi4uLi4uLi4u"
    "Li4uLi4uLi4uLi4uLi4uLi4uLi4uLv/dAAQAAf/aAAwDAQACEQMRAD8AwKKKK+8Piz//2Q=="
)
BIG_JPEG = (
    b"\xff\xd8\xff\xe0\x00\x10JFIF\x00\x01\x01\x00\x00\x01\x00\x01\x00\x00"
    b"\xff\xc0\x00\x0b\x08" + struct.pack(">HH", 1025, 1025) + b"\x01\x01\x11\x00\xff\xd9"
)


def make_cover_server():
    hits = []
    lock = threading.Lock()

    class Handler(http.server.BaseHTTPRequestHandler):
        def do_GET(self):
            with lock:
                hits.append(self.path)
            if self.path == "/ok.jpg":
                body = SMALL_JPEG
            elif self.path == "/big.jpg":
                body = BIG_JPEG
            else:
                self.send_response(404)
                self.end_headers()
                return
            self.send_response(200)
            self.send_header("Content-Type", "image/jpeg")
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass

    srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    return srv, hits, lock


def build_hub_cover_test():
    src = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "payload", "source")
    cmd = ["cc", "-Wall", "-Wextra", "-O1", "-DNDEBUG", "-I" + src, "-o", NP_COVER_BIN,
           os.path.join(src, "hub_cover.c"), os.path.join(src, "cover_png.c"), os.path.join(src, "sha256.c")]
    subprocess.run(cmd, check=True)
    return NP_COVER_BIN


def raw_get(path, tok=None):
    req = urllib.request.Request("http://%s:%d%s" % (HOST, PORT, path))
    if tok:
        req.add_header("Authorization", "Bearer " + tok)
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            return r.status, r.headers.get("Content-Type", ""), r.read()
    except urllib.error.HTTPError as e:
        return e.code, e.headers.get("Content-Type", ""), e.read()

T.PORT = PORT
T.LEGACY_PORT = LEGACY_PORT
T.HOST = HOST

HA_PLAYER = {
    "key": "media_player.np_ha",
    "name": "HA Media Player",
    "group": "media_player",
    "area": "Living room",
    "state": True,
    "commands": [
        T.cmd("play", "Play", "button", "action", control="Play"),
        T.cmd("pause", "Pause", "button", "action", control="Pause"),
        T.cmd("playpause", "PlayPause", "button", "toggle", control="PlayPause"),
        T.cmd("fail", "Stop", "button", "action", control="Stop"),          # FakeBridge returns error -> 502
        T.cmd("slow1", "Next", "button", "action", control="Next"),         # FakeBridge never answers -> 504
        T.cmd("seek", "SeekTo", "slider", "action", control="SeekTo"),
        T.cmd("vol", "SetVolume", "slider", "action", control="SetVolume"),
        T.cmd("mute", "Mute", "switch", "toggle", control="Mute"),
        T.cmd("shuf", "Shuffle", "select", "action", options=["off", "on"], control="Shuffle"),
        T.cmd("rep", "Repeat", "select", "action", options=["off", "one", "all"], control="Repeat"),
    ],
}

failed = 0
call = T.call


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


class FakePluginSocket:
    """Listens on <PLUGIN_RUN_DIR>/<pid>.sock and records received JSON datagrams."""

    def __init__(self, pid):
        self.pid = pid
        os.makedirs(PLUGIN_RUN_DIR, exist_ok=True)
        self.path = os.path.join(PLUGIN_RUN_DIR, pid + ".sock")
        self.hub_sock = os.path.join(PLUGIN_RUN_DIR, "hub.sock")
        self.cmds = []
        self.watch = []
        self.lock = threading.Lock()
        self.stop = threading.Event()
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
        try:
            os.unlink(self.path)
        except OSError:
            pass
        self.sock.bind(self.path)
        self.sock.settimeout(0.05)
        self.thread = threading.Thread(target=self._run, daemon=True)
        self.thread.start()

    def _run(self):
        while not self.stop.is_set():
            try:
                data = self.sock.recv(8192)
            except socket.timeout:
                continue
            except OSError:
                return
            try:
                msg = json.loads(data.decode("utf-8"))
            except ValueError:
                continue
            with self.lock:
                if msg.get("type") == "media_watch":
                    self.watch.append(msg)
                else:
                    self.cmds.append(msg)

    def send_state(self, seq, state):
        pkt = json.dumps({"reporter": self.pid, "session": 1000, "seq": seq, "states": [state]})
        self.sock.sendto(pkt.encode("utf-8"), self.hub_sock)

    def mark(self):
        with self.lock:
            return len(self.cmds)

    def wait_cmds(self, mark, count, timeout=8.0):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if len(self.cmds) >= mark + count:
                    return list(self.cmds[mark:])
            time.sleep(0.02)
        with self.lock:
            return list(self.cmds[mark:])

    def since(self, mark):
        with self.lock:
            return list(self.cmds[mark:])

    def close(self):
        self.stop.set()
        self.thread.join(2)
        self.sock.close()
        try:
            os.unlink(self.path)
        except OSError:
            pass


def install_plugin(hub, pid, capabilities=None):
    d = os.path.join(hub.data_dir, "plugins", pid)
    os.makedirs(os.path.join(d, "bin"), exist_ok=True)
    manifest = {
        "id": pid,
        "version": "1.0.0",
        "entrypoint": "bin/drv",
        "device_definition": {
            "device_type": "media_player",
            "display_name": pid,
            "config_fields": [{"key": "host", "label": "Host", "type": "string"}],
            "default_commands": [
                {"name": "VolumeUp", "keyCode": "PLUGIN:%s:VolumeUp" % pid, "commandClass": "repeatable"},
                {"name": "VolumeDown", "keyCode": "PLUGIN:%s:VolumeDown" % pid, "commandClass": "repeatable"},
                {"name": "Mute", "keyCode": "PLUGIN:%s:Mute" % pid},
            ],
        },
    }
    if capabilities is not None:
        manifest["capabilities"] = capabilities
    with open(os.path.join(d, "manifest.json"), "w") as f:
        json.dump(manifest, f)
    drv = os.path.join(d, "bin", "drv")
    with open(drv, "w") as f:
        f.write("#!/bin/sh\nexec sleep 300\n")
    os.chmod(drv, 0o755)


def make_rf_server():
    class Handler(http.server.BaseHTTPRequestHandler):
        def do_POST(self):
            n = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(n).decode("utf-8")) if n else {}
            if self.path == "/api/rf/key-run":
                btn = body.get("button", "")
                act = body.get("action", "tap")
                if btn == "Guide" or act in ("hold", "release"):
                    out = {"ok": True, "kind": "none"}
                else:
                    out = {"ok": False, "reason": "unbound"}
            elif self.path == "/api/rf/key-list":
                out = {"ok": True, "activity": body.get("activity", "1"), "layer": None, "keys": ["Number1"]}
                if body.get("detail"):
                    out["bindings"] = {"Number1": {"kind": "command", "deviceId": "1", "command": "1"}}
            else:
                out = {"ok": True}
            data = json.dumps(out).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def do_GET(self):
            data = json.dumps({"ok": True, "slots": []}).encode("utf-8")
            self.send_response(200)
            self.send_header("Content-Type", "application/json")
            self.send_header("Content-Length", str(len(data)))
            self.end_headers()
            self.wfile.write(data)

        def log_message(self, *args):
            pass

    return http.server.ThreadingHTTPServer(("127.0.0.1", RF_PORT), Handler)


def wait_state(tok, dev_id, **want):
    """Waits until GET /api/device-state shows these fields for the device, and 0.35 s more: the Hub drops
    a report that comes sooner after the last one (HARMONY_TEST_REPORT_GAP_MS), and its media loop
    has to see the state"""
    def shown():
        st, r = call("GET", "/api/device-state", tok=tok)
        dev = next((d for d in (r or {}).get("devices", []) if str(d.get("device")) == dev_id), {}) if st == 200 else {}
        return dev and all(dev.get(k) == v for k, v in want.items())
    if not wait_for(shown, 5, 0.05):
        print("  (the Hub does not show %s for device %s)" % (want, dev_id))
    time.sleep(0.35)


def send_ha_state(br, tok, dev_id, seq, **fields):
    st = {"device": dev_id, "available": True, "power": "on", "playing": "playing"}
    st.update(fields)
    br.out.put({"action": "device_state", "reporter": "ha", "session": 500, "seq": seq, "states": [st]})
    wait_state(tok, dev_id, **fields)


def main():
    print("[-] Building hub_daemon_test with -DHARMONY_NOW_PLAYING_V2=1...")
    build_hub_daemon_test(
        extra_cflags=["-DHARMONY_NOW_PLAYING_V2=1", "-DNP_WATCH_KEY_MS=600LL", "-DNP_WATCH_TAIL_MS=600LL"],
        out=NP_BIN,
    )
    fetch_bin = build_hub_fetch_test()
    cover_bin = build_hub_cover_test()

    tmp = tempfile.mkdtemp(prefix="np_v2_")
    cover_dir = os.path.join(tmp, "covers")
    os.makedirs(cover_dir, exist_ok=True)
    log = os.path.join(tmp, "hub.log")
    broker = MockBroker()  # start with NO login to verify point 6 (403)
    mqtt_nologin = {"enabled": True, "host": "127.0.0.1", "port": broker.port, "baseTopic": BASE,
                    "clientId": "npv2", "haDiscovery": False, "username": "", "password": ""}
    rf = make_rf_server()
    threading.Thread(target=rf.serve_forever, daemon=True).start()
    cov_srv, cov_hits, cov_lock = make_cover_server()
    cov_port = cov_srv.server_address[1]
    threading.Thread(target=cov_srv.serve_forever, daemon=True).start()

    try:
        with HubHarness(port=PORT, host=HOST, hub_bin=NP_BIN, log_path=log, dry_run=False,
                        env={"HARMONY_MQTT_LIVE": "1",
                             "HARMONY_TEST_HA_TIMEOUT_MS": str(HA_TIMEOUT_MS),
                             "HARMONY_TEST_REPORT_GAP_MS": "150",
                             "HARMONY_TEST_RF_PORT": str(RF_PORT),
                             "HARMONY_HUB_FETCH": fetch_bin,
                             "HARMONY_HUB_COVER": cover_bin,
                             "HARMONY_TEST_MEDIA_COVER_DIR": cover_dir,
                             "HARMONY_TEST_MEDIA_COVER_LOOPBACK_PORTS": str(cov_port)},
                        args=["--legacy-port", str(LEGACY_PORT), "--ssdp-port", "0"],
                        extra_config_files={"users.json": T.USERS, "settings.json": T.settings_legacy()},
                        extra_data_files={"mqtt.json": mqtt_nologin},
                        extra_root_files={"luaworks/provision/preferences": {"remoteId": T.REMOTE_ID, "accountId": 42}}) as hub:
            install_plugin(hub, PID_MEDIA, capabilities=["media_source"])
            install_plugin(hub, PID_PLAIN, capabilities=None)

            # Admin auth
            st, r = call("POST", "/api/auth/token", {"username": "admin", "password": "secret123"})
            session = r.get("access_token") if isinstance(r, dict) else None
            st, r = call("POST", "/api/auth/tokens", {"name": "ha-bridge", "role": "admin"}, session)
            admin_tok = r.get("token") if isinstance(r, dict) else None
            check(bool(session and admin_tok), "session and admin token", str(r))

            # Trigger meta_load() for plugins installed after boot, then stop them so the
            # 10 s watchdog never removes the fake Unix sockets.
            for pid in (PID_MEDIA, PID_PLAIN):
                call("POST", "/api/plugins/action", {"id": pid, "action": "enable"}, session)
                st_sp, r_sp = call("POST", "/api/plugins/action", {"id": pid, "action": "stop"}, session)
                check(st_sp == 200, "loaded and stopped plugin %s" % pid, "%s %s" % (st_sp, r_sp))

            # Capability check
            st, status = call("GET", "/api/status", tok=session)
            caps = (status or {}).get("capabilities", [])
            check(st == 200 and "now_playing" in caps, "GET /api/status announces now_playing", str(caps))

            # Create media_source plugin device and plain non-media_source device
            st, r = call("POST", "/ir/new-device", {
                "name": "NP Media Plugin",
                "type": "plugin:" + PID_MEDIA,
                "plugin": PID_MEDIA,
                "stateSource": "plugin",
                "config": json.dumps({"host": "127.0.0.1"}),
                "commands": json.dumps([
                    {"name": "VolumeUp", "keyCode": "PLUGIN:%s:VolumeUp" % PID_MEDIA, "commandClass": "repeatable"},
                    {"name": "Mute", "keyCode": "PLUGIN:%s:Mute" % PID_MEDIA},
                ]),
            }, session)
            media_id = str((r or {}).get("id") or "")
            check(st == 200 and media_id, "created media_source plugin device", "%s %s" % (st, r))

            st, r = call("POST", "/ir/new-device", {
                "name": "NP Plain Device",
                "type": "plugin:" + PID_PLAIN,
                "plugin": PID_PLAIN,
                "stateSource": "plugin",
                "interDeviceDelay": 2000,
                "config": json.dumps({"host": "127.0.0.1"}),
                "commands": json.dumps([
                    {"name": "VolumeUp", "keyCode": "PLUGIN:%s:VolumeUp" % PID_PLAIN, "commandClass": "repeatable"},
                    {"name": "Stop", "keyCode": "PLUGIN:%s:Stop" % PID_PLAIN},
                ]),
            }, session)
            plain_id = str((r or {}).get("id") or "")
            check(st == 200 and plain_id, "created plain plugin device", "%s %s" % (st, r))

            p_media = FakePluginSocket(PID_MEDIA)
            p_plain = FakePluginSocket(PID_PLAIN)

            # ---- Point 1: HA catalog preserves "control" and reports changed=false on repeat
            br = T.FakeBridge(admin_tok)
            ack1 = br.catalog([HA_PLAYER])
            ha_id = str((((ack1 or {}).get("devices") or [{}])[0]).get("deviceId") or "")
            check(ack1 and ack1.get("ok") is True and ha_id, "HA catalog accepted", str(ack1))
            ack2 = br.catalog([HA_PLAYER])
            check(ack2 and ack2.get("ok") is True and ack2.get("changed") is False,
                  "Point 1: identical HA catalog with control reports changed=false", str(ack2))
            st, devs = call("GET", "/api/devices", tok=session)
            ha_obj = next((d for d in (devs or {}).get("devices", []) if str(d.get("id")) == ha_id), {})
            ctl_map = {c.get("name"): c.get("control") for c in ha_obj.get("commands", [])}
            check(ctl_map.get("Play") == "Play" and ctl_map.get("SeekTo") == "SeekTo" and ctl_map.get("Mute") == "Mute",
                  "Point 1: HA commands retain control field in GET /api/devices", str(ctl_map))
            br.start()

            # Save and start an activity containing all three devices, selecting media_id explicitly
            st, r = call("POST", "/api/activity-save", {
                "name": "NP Test",
                "deviceIds": [media_id, plain_id, ha_id],
                "mediaDevice": media_id,
                "startSequence": [],
                "stopSequence": [],
            }, session)
            check(st == 200, "saved NP Test activity", "%s %s" % (st, r))
            st, acts = call("GET", "/api/activities", tok=session)
            act_id = str(next((a.get("id") for a in (acts or {}).get("activities", [])
                               if a.get("name") == "NP Test"), ""))
            check(bool(act_id), "found saved NP Test activity id", str(acts)[:300])
            st, r = call("POST", "/api/activity-start", {"id": act_id}, session)
            check(st == 200, "started NP Test activity", "%s %s" % (st, r))
            # Wait for the FSM thread to publish the running activity.
            end_act = time.time() + 5.0
            while time.time() < end_act:
                st_w, np_w = call("GET", "/api/media/now-playing", tok=session)
                if st_w == 200 and (np_w or {}).get("activity") == act_id:
                    break
                time.sleep(0.1)

            # Report media_source plugin state and wait for device_state to ingest it.
            p_media.send_state(1, {
                "device": media_id, "available": True, "power": "on",
                "volume": 0.4, "muted": False,
                "playing": "playing", "app": "Spotify",
                "title": "Song One", "artist": "Artist A", "album": "Album X",
                "elapsed": 15, "duration": 200,
                "controls": ["Play", "Pause", "PlayPause", "Stop", "Next", "SeekTo",
                             "VolumeUp", "VolumeDown", "Mute"],
            })
            npj = None
            end_np = time.time() + 3.0
            while time.time() < end_np:
                st, npj = call("GET", "/api/media/now-playing", tok=session)
                if st == 200 and (npj or {}).get("device") == media_id:
                    break
                time.sleep(0.1)

            # ---- Point 5: GET /api/media/now-playing full contract format
            state_obj = (npj or {}).get("state") or {}
            check(st == 200 and npj.get("ok") is True and npj.get("activity") == act_id
                  and npj.get("device") == media_id and isinstance(npj.get("position"), int)
                  and "session" not in npj and state_obj.get("available") is True
                  and state_obj.get("power") == "on" and state_obj.get("volume") == 0.4
                  and state_obj.get("muted") is False and state_obj.get("elapsedAt") is not None,
                  "Point 5: GET /api/media/now-playing returns activity/device/position/full state",
                  str(npj)[:350])

            # ---- Plugin REST, WS (cmdAction), MQTT (cmdAction)
            mk = p_media.mark()
            st, r = call("POST", "/api/media/control", {"control": "PlayPause"}, session)
            got = p_media.wait_cmds(mk, 1)
            check(st == 200 and got and got[0].get("control") == "PlayPause" and got[0].get("action") == "tap",
                  "REST media_control reaches media_source plugin", "%s %s %s" % (st, r, got))

            # ---- Point 9: PlayPause press + release sends ONLY ONE datagram (tap)
            mk = p_media.mark()
            st1, _ = call("POST", "/api/media/control", {"control": "PlayPause", "action": "press"}, session)
            st2, _ = call("POST", "/api/media/control", {"control": "PlayPause", "action": "release"}, session)
            p_media.wait_cmds(mk, 1)
            time.sleep(0.3)
            got = p_media.since(mk)
            check(st1 == 200 and st2 == 200 and len(got) == 1 and got[0].get("action") == "tap",
                  "Point 9: PlayPause press+release sends 1 tap datagram, not 2", str(got))

            # ---- Point 2: WebSocket media_control uses cmdAction (not action)
            ws = T.WsCaller(admin_tok)
            mk = p_media.mark()
            a, _ = ws.ask({"action": "media_control", "control": "VolumeUp", "cmdAction": "hold"})
            got = p_media.wait_cmds(mk, 1)
            check(a and a.get("ok") is True and got and got[0].get("action") == "repeat",
                  "Point 2: WS media_control reads cmdAction", "%s %s" % (a, got))

            # ---- Point 10: Holdable VolumeUp on plain device keeps press/hold/release
            mk = p_plain.mark()
            for act_name in ("press", "hold", "release"):
                st_p, _ = call("POST", "/api/media/control",
                               {"device": plain_id, "control": "VolumeUp", "action": act_name}, session)
                check(st_p == 200, "Point 10: plain VolumeUp %s returns 200" % act_name, str(st_p))
            got = p_plain.wait_cmds(mk, 3)
            check([c.get("action") for c in got] == ["press", "repeat", "release"],
                  "Point 10: plain VolumeUp sends press/repeat/release (not 3 taps)", str(got))

            # ---- Point 11: Numeric device id targets that device; bool rejected 400
            mk_m = p_media.mark()
            mk_p = p_plain.mark()
            st_num, r_num = call("POST", "/api/media/control", {"device": int(plain_id), "control": "Stop"}, session)
            got_p = p_plain.wait_cmds(mk_p, 1)
            time.sleep(0.2)
            got_m = p_media.since(mk_m)
            check(st_num == 200 and len(got_p) == 1 and len(got_m) == 0,
                  "Point 11: numeric device id targets plain device, not selected media device",
                  "%s %s p=%s m=%s" % (st_num, r_num, got_p, got_m))
            st_bad, _ = call("POST", "/api/media/control", {"device": True, "control": "Stop"}, session)
            check(st_bad == 400, "Point 11: non-string/non-int device id returns 400", str(st_bad))

            # ---- Point 6 (security): MQTT without broker login -> 403, nothing sent to HA
            cmdc = MockClient("127.0.0.1", broker.port, "np-mqtt")
            cmdc.subscribe(BASE + "/cmd/response")
            check(broker.wait_hub_ready(0), "the Hub is on the broker")
            mk_ha = br.mark()
            cmdc.publish(BASE + "/cmd", json.dumps({
                "action": "media_control", "device": ha_id, "control": "Play", "id": "np-nologin"
            }), qos=1)
            mm = cmdc.wait_for(BASE + "/cmd/response", 5, lambda p: b'"np-nologin"' in p)
            resp = json.loads(mm[1]) if mm else {}
            check(resp.get("ok") is False and resp.get("code") == 403 and not br.since(mk_ha),
                  "Point 6: MQTT media_control to HA without broker login returns 403 and sends nothing",
                  "%s %s" % (resp, br.since(mk_ha)))

            # Enable broker login and reconnect MQTT client
            ev = broker.event_mark()
            st, r = call("POST", "/api/mqtt-save", dict(mqtt_nologin, username="u", password="p"), session)
            check(st == 200 and broker.wait_hub_ready(ev), "enabled MQTT broker login", "%s %s" % (st, r))

            # MQTT media_control to plugin with cmdAction
            mk = p_media.mark()
            cmdc.publish(BASE + "/cmd", json.dumps({
                "action": "media_control", "device": media_id, "control": "VolumeDown",
                "cmdAction": "press", "id": "np-plug-mqtt"
            }), qos=1)
            mm = cmdc.wait_for(BASE + "/cmd/response", 5, lambda p: b'"np-plug-mqtt"' in p)
            resp = json.loads(mm[1]) if mm else {}
            got = p_media.wait_cmds(mk, 1)
            check(resp.get("ok") is True and got and got[0].get("action") == "press",
                  "Point 2: MQTT media_control reads cmdAction for plugin", "%s %s" % (resp, got))

            # ---- Point 7 & 8: HA REST / WS / MQTT waiting (200 / 502 / 504 / live) + SeekTo duration=0
            send_ha_state(br, session, ha_id, 1, duration=0)
            mk_ha = br.mark()
            st_s0, _ = call("POST", "/api/media/control", {"device": ha_id, "control": "SeekTo", "value": 10}, session)
            check(st_s0 == 404 and not br.since(mk_ha),
                  "Point 8: HA SeekTo with duration=0 returns 404 and sends nothing",
                  "%s %s" % (st_s0, br.since(mk_ha)))

            send_ha_state(br, session, ha_id, 2, duration=200)
            mk_ha = br.mark()
            st_ok, r_ok = call("POST", "/api/media/control", {"device": ha_id, "control": "SeekTo", "value": 50}, session)
            got_ha = br.wait_cmds(mk_ha, 1)
            check(st_ok == 200 and got_ha and abs((got_ha[0].get("value") or 0) - 0.25) < 0.001,
                  "Point 8: HA SeekTo with duration=200 sends value 0.25", "%s %s %s" % (st_ok, r_ok, got_ha))

            st_502, r_502 = call("POST", "/api/media/control", {"device": ha_id, "control": "Stop"}, session)
            check(st_502 == 502, "Point 7: REST HA error returns 502", "%s %s" % (st_502, r_502))

            st_504, r_504 = call("POST", "/api/media/control", {"device": ha_id, "control": "Next"}, session)
            check(st_504 == 504, "Point 7: REST HA timeout returns 504", "%s %s" % (st_504, r_504))

            t0 = time.monotonic()
            st_live, r_live = call("POST", "/api/media/control",
                                   {"device": ha_id, "control": "Next", "live": True}, session)
            elapsed_live = time.monotonic() - t0
            check(st_live == 200 and elapsed_live < 0.75 * HA_TIMEOUT_MS / 1000,
                  "Point 7: REST HA live=true returns 200 immediately",
                  "%s %.2fs %s" % (st_live, elapsed_live, r_live))

            a_ws_ok, _ = ws.ask({"action": "media_control", "device": ha_id, "control": "Play"})
            check(a_ws_ok and a_ws_ok.get("ok") is True, "Point 7: WS HA ok returns 200", str(a_ws_ok))
            a_ws_502, _ = ws.ask({"action": "media_control", "device": ha_id, "control": "Stop"})
            check(a_ws_502 and a_ws_502.get("ok") is False and a_ws_502.get("code") == 502,
                  "Point 7: WS HA error returns 502", str(a_ws_502))
            a_ws_504, _ = ws.ask({"action": "media_control", "device": ha_id, "control": "Next"})
            check(a_ws_504 and a_ws_504.get("ok") is False and a_ws_504.get("code") == 504,
                  "Point 7: WS HA timeout returns 504", str(a_ws_504))

            cmdc.publish(BASE + "/cmd", json.dumps({
                "action": "media_control", "device": ha_id, "control": "Stop", "id": "np-ha-502"
            }), qos=1)
            mm = cmdc.wait_for(BASE + "/cmd/response", 5, lambda p: b'"np-ha-502"' in p)
            resp = json.loads(mm[1]) if mm else {}
            check(resp.get("ok") is False and resp.get("code") == 502,
                  "Point 7: MQTT HA error returns 502", str(resp))

            cmdc.publish(BASE + "/cmd", json.dumps({
                "action": "media_control", "device": ha_id, "control": "Play", "id": "np-ha-200"
            }), qos=1)
            mm = cmdc.wait_for(BASE + "/cmd/response", 5, lambda p: b'"np-ha-200"' in p)
            resp = json.loads(mm[1]) if mm else {}
            check(resp.get("ok") is True, "Point 7: MQTT HA ok with broker login returns 200", str(resp))

            # ---- Point 3 & 4: activity_key unbound / kind=none / activity-keys / button-press
            mk = p_media.mark()
            st_ak, r_ak = call("POST", "/api/activity-key", {"button": "Play"}, session)
            got = p_media.wait_cmds(mk, 1)
            check(st_ak == 200 and (r_ak or {}).get("kind") == "media_control"
                  and r_ak.get("deviceId") == media_id and got and got[0].get("control") == "Play",
                  "Point 3: unbound activity_key Play routes to media device",
                  "%s %s %s" % (st_ak, r_ak, got))

            mk = p_media.mark()
            st_ff, r_ff = call("POST", "/api/activity-key", {"button": "FastForward"}, session)
            got = p_media.wait_cmds(mk, 1)
            check(st_ff == 200 and (r_ff or {}).get("kind") == "media_control"
                  and got and got[0].get("control") == "SeekTo" and got[0].get("value", 0) >= 25,
                  "Point 4: unbound FastForward sends SeekTo +10 s", "%s %s %s" % (st_ff, r_ff, got))

            mk = p_media.mark()
            st_none, r_none = call("POST", "/api/activity-key", {"button": "Guide"}, session)
            time.sleep(0.25)
            got = p_media.since(mk)
            check(st_none == 200 and (r_none or {}).get("kind") == "none" and not got,
                  "Point 3: hub_rf kind=none does NOT fire a media control",
                  "%s %s %s" % (st_none, r_none, got))

            st_kl, r_kl = call("GET", "/api/activity-keys?slot=1&detail=1", tok=session)
            bmap = (r_kl or {}).get("bindings") or {}
            check(st_kl == 200 and "VolumeMute" in (r_kl or {}).get("keys", [])
                  and (bmap.get("VolumeMute") or {}).get("kind") == "media_control"
                  and (bmap.get("VolumeMute") or {}).get("command") == "Mute",
                  "Point 4: GET /api/activity-keys?detail=1 lists VolumeMute as media_control/Mute",
                  str(r_kl)[:350])

            mk = p_media.mark()
            st_bp, _ = call("POST", "/api/button-press",
                            {"button": "VolumeMute", "action": "press", "source": "bt_remote", "unbound": True},
                            session)
            got = p_media.wait_cmds(mk, 1)
            check(st_bp == 200 and got and got[0].get("control") == "Mute",
                  "Point 4: POST /api/button-press with unbound=true routes VolumeMute to Mute",
                  "%s %s" % (st_bp, got))

            # ---- Second review Point 1: held VolumeUp via activity_key gets press/hold/hold/release
            mk = p_media.mark()
            ak_results = []
            for act_name in ("press", "hold", "hold", "release"):
                st_v, r_v = call("POST", "/api/activity-key",
                                 {"slot": 1, "button": "VolumeUp", "action": act_name}, session)
                ak_results.append((st_v, (r_v or {}).get("kind"), (r_v or {}).get("command")))
            got = p_media.wait_cmds(mk, 4)
            check(all(x == (200, "media_control", "VolumeUp") for x in ak_results)
                  and [c.get("action") for c in got] == ["press", "repeat", "repeat", "release"],
                  "Review2 Point 1: held activity_key VolumeUp delivers press/repeat/repeat/release",
                  "res=%s cmds=%s" % (ak_results, got))

            # Helper to enter held-session quiet time (unwatched + null playing report)
            media_seq = [10]
            def enter_held_quiet():
                # 600 ms key + 600 ms tail: then the plugin is told that nobody watches
                time.sleep(0.5)
                wait_for(lambda: p_media.watch and p_media.watch[-1].get("active") is False, 8)
                media_seq[0] += 1
                p_media.send_state(media_seq[0], {
                    "device": media_id, "available": True, "power": "on",
                    "volume": 0.4, "muted": False,
                    "playing": "playing", "app": "Spotify",
                    "title": "Held Song", "artist": "Artist A", "album": "Album X",
                    "elapsed": 20, "duration": 200,
                    "controls": ["Play", "Pause", "PlayPause", "Stop", "Next", "SeekTo",
                                 "VolumeUp", "VolumeDown", "Mute"],
                })
                wait_state(session, media_id, playing="playing", title="Held Song")
                media_seq[0] += 1
                p_media.send_state(media_seq[0], {
                    "device": media_id, "available": True, "power": "on",
                    "playing": None,
                })
                wait_state(session, media_id, playing=None)

            # ---- Second review Point 3: WS waiting key answers AFTER report arrives (not 409 unbound)
            enter_held_quiet()
            mk = p_media.mark()
            ws_box = {}
            def run_ws_pause():
                ws_box["ans"], _ = ws.ask({"action": "activity_key", "button": "Pause"})
            th = threading.Thread(target=run_ws_pause, daemon=True)
            th.start()
            time.sleep(1.0)  # the key waits by now (3 s at most, NP_KEY_WAIT_MS)
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Held Song",
                "controls": ["Play", "Pause", "VolumeUp"],
            })
            th.join(5)
            got = p_media.wait_cmds(mk, 1)
            ans3 = ws_box.get("ans") or {}
            check(ans3.get("ok") is True and ans3.get("kind") == "media_control"
                  and ans3.get("command") == "Pause" and got and got[0].get("control") == "Pause",
                  "Review2 Point 3: WS waiting key answers ok/media_control after report arrives",
                  "ans=%s cmds=%s" % (ans3, got))

            # ---- Second review Point 4: waiting VolumeUp press goes out as tap (not press)
            enter_held_quiet()
            mk = p_media.mark()
            rest_box = {}
            def run_rest_vol():
                rest_box["res"] = call("POST", "/api/activity-key",
                                       {"slot": 1, "button": "VolumeUp", "action": "press"}, session)
            th = threading.Thread(target=run_rest_vol, daemon=True)
            th.start()
            time.sleep(1.0)  # the key waits by now (3 s at most, NP_KEY_WAIT_MS)
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Held Song",
                "controls": ["Play", "Pause", "VolumeUp"],
            })
            th.join(5)
            got = p_media.wait_cmds(mk, 1)
            st4, r4 = rest_box.get("res", (0, {}))
            check(st4 == 200 and (r4 or {}).get("kind") == "media_control"
                  and got and got[0].get("control") == "VolumeUp" and got[0].get("action") == "tap",
                  "Review2 Point 4: waiting VolumeUp press is dispatched as tap",
                  "st=%s r=%s cmds=%s" % (st4, r4, got))

            # ---- Second review Point 5: waiting Play when device reports idle -> 409 unbound, nothing sent
            enter_held_quiet()
            mk = p_media.mark()
            idle_box = {}
            def run_rest_play():
                idle_box["res"] = call("POST", "/api/activity-key", {"slot": 1, "button": "Play"}, session)
            th = threading.Thread(target=run_rest_play, daemon=True)
            th.start()
            time.sleep(1.0)  # the key waits by now (3 s at most, NP_KEY_WAIT_MS)
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "idle",
                "controls": ["Play", "Pause", "VolumeUp"],
            })
            th.join(5)
            time.sleep(0.35)
            got = p_media.since(mk)
            st5, r5 = idle_box.get("res", (0, {}))
            check(st5 == 409 and not got,
                  "Review2 Point 5: waiting Play on idle report returns 409 unbound and sends nothing",
                  "st=%s r=%s cmds=%s" % (st5, r5, got))

            # ---- Third review Point 2: release still fires after controls change to [] / idle mid-hold
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Hold Drop Song",
                "controls": ["Play", "Pause", "VolumeUp"],
            })
            wait_state(session, media_id, title="Hold Drop Song")
            mk = p_media.mark()
            st_p2, r_p2 = call("POST", "/api/activity-key",
                               {"slot": 1, "button": "VolumeUp", "action": "press"}, session)
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "idle", "controls": [],
            })
            wait_state(session, media_id, playing="idle")
            st_r2, r_r2 = call("POST", "/api/activity-key",
                               {"slot": 1, "button": "VolumeUp", "action": "release"}, session)
            got = p_media.wait_cmds(mk, 2)
            check(st_p2 == 200 and st_r2 == 200
                  and (r_p2 or {}).get("kind") == "media_control"
                  and (r_r2 or {}).get("kind") == "media_control"
                  and [c.get("action") for c in got] == ["press", "release"],
                  "Review3 Point 2: release of held VolumeUp succeeds even after controls become []/idle",
                  "p=(%s,%s) r=(%s,%s) cmds=%s" % (st_p2, r_p2, st_r2, r_r2, got))

            # ---- Third review Point 3: waiting WS activity_key does not block another WS client's send_command
            enter_held_quiet()
            ws2 = T.WsCaller(admin_tok)
            mk = p_media.mark()
            ws_wait_box = {}
            def run_ws_wait_pause():
                ws_wait_box["ans"], _ = ws.ask({"action": "activity_key", "button": "Pause"})
            th_w = threading.Thread(target=run_ws_wait_pause, daemon=True)
            th_w.start()
            time.sleep(0.6)
            t0 = time.monotonic()
            other_ans, _ = ws2.ask({"action": "send_command", "device": media_id, "command": "Mute"})
            other_dt = time.monotonic() - t0
            ws2.close()
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Held Song",
                "controls": ["Play", "Pause", "VolumeUp"],
            })
            th_w.join(5)
            got = p_media.wait_cmds(mk, 2)
            ans_w = ws_wait_box.get("ans") or {}
            check(other_ans and other_ans.get("ok") is True and other_dt < 1.8
                  and ans_w.get("ok") is True and ans_w.get("kind") == "media_control"
                  and ans_w.get("command") == "Pause"
                  and any(c.get("control") == "Pause" for c in got),
                  "Review3 Point 3: waiting WS activity_key does not block another client's send_command",
                  "other_dt=%.2fs other=%s wait_ans=%s cmds=%s" % (other_dt, other_ans, ans_w, got))

            # ---- Third review Point 1: release arriving while press waits on interDeviceDelay
            # Point activity mediaDevice at plain_id (non-media_source plugin with stateSource=plugin
            # and interDeviceDelay=2000 ms), send a command to another device right before, then
            # press and release VolumeUp 500 ms apart.
            st_sw, r_sw = call("POST", "/api/activity-save", {
                "id": act_id,
                "name": "NP Test",
                "deviceIds": [media_id, plain_id, ha_id],
                "mediaDevice": plain_id,
                "startSequence": [],
                "stopSequence": [],
            }, session)
            check(st_sw == 200, "Review3 Point 1: switched mediaDevice to plain_id", "%s %s" % (st_sw, r_sw))
            p_plain.send_state(1, {
                "device": plain_id, "available": True, "power": "on",
                "playing": "playing", "title": "Gap Song",
                "controls": ["VolumeUp"],
            })
            wait_state(session, plain_id, title="Gap Song")
            # Send a command to media_id via send_command so hw_action records media_id as last device.
            ws.ask({"action": "send_command", "device": media_id, "command": "Mute"})
            mk = p_plain.mark()
            gap_press = {}
            gap_rel = {}
            def run_gap_press():
                gap_press["res"] = call("POST", "/api/activity-key",
                                        {"slot": 1, "button": "VolumeUp", "action": "press"}, session)
            def run_gap_release():
                gap_rel["res"] = call("POST", "/api/activity-key",
                                      {"slot": 1, "button": "VolumeUp", "action": "release"}, session)
            th_p = threading.Thread(target=run_gap_press, daemon=True)
            th_p.start()
            time.sleep(0.5)
            th_r = threading.Thread(target=run_gap_release, daemon=True)
            th_r.start()
            th_p.join(5)
            th_r.join(5)
            got = p_plain.wait_cmds(mk, 2)
            st_gp, r_gp = gap_press.get("res", (0, {}))
            st_gr, r_gr = gap_rel.get("res", (0, {}))
            check(st_gp == 200 and st_gr == 200
                  and (r_gp or {}).get("kind") == "media_control"
                  and (r_gr or {}).get("kind") == "media_control"
                  and [c.get("action") for c in got] == ["press", "release"],
                  "Review3 Point 1: release arriving during interDeviceDelay still reaches plugin after press",
                  "p=(%s,%s) r=(%s,%s) cmds=%s" % (st_gp, r_gp, st_gr, r_gr, got))

            # ---- PR 2 cover pipeline end-to-end: URL -> hub_fetch -> hub_cover -> RAM cache -> HTTP PNG
            st_cv, r_cv = call("POST", "/api/activity-save", {
                "id": act_id,
                "name": "NP Test",
                "deviceIds": [media_id, plain_id, ha_id],
                "mediaDevice": media_id,
                "startSequence": [],
                "stopSequence": [],
            }, session)
            check(st_cv == 200, "PR2 cover E2E: restored mediaDevice to media_id", "%s %s" % (st_cv, r_cv))
            ok_url = "http://127.0.0.1:%d/ok.jpg" % cov_port
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Cover Song",
                "cover": ok_url,
                "controls": ["Play", "Pause"],
            })
            ans_mw, _ = ws.ask({"action": "media_watch", "device": media_id, "active": True})
            check(ans_mw and ans_mw.get("ok") is True, "PR2 cover E2E: media_watch accepted", ans_mw)
            chash = None
            deadline = time.time() + 10.0
            while time.time() < deadline:
                st_np, r_np = call("GET", "/api/media/now-playing", tok=session)
                cand = ((r_np or {}).get("state") or {}).get("coverHash") if st_np == 200 else None
                if isinstance(cand, str) and re.fullmatch(r"[0-9a-f]{16}", cand):
                    chash = cand
                    break
                time.sleep(0.15)
            check(bool(chash), "PR2 cover E2E: coverHash appears for valid JPEG", "chash=%s" % chash)
            if chash:
                cst, ctype, cbody = raw_get("/api/media/cover/" + chash, session)
                check(cst == 200 and "image/png" in ctype and cbody.startswith(b"\x89PNG\r\n\x1a\n")
                      and 0 < len(cbody) <= 8192,
                      "PR2 cover E2E: GET /api/media/cover/<hash> returns cached palette PNG",
                      "st=%s ctype=%s len=%d" % (cst, ctype, len(cbody)))
            ust, _, _ = raw_get("/api/media/cover/0123456789abcdef", session)
            check(ust == 404, "PR2 cover E2E: unknown 16-hex hash returns 404", "st=%s" % ust)
            bst, _, _ = raw_get("/api/media/cover/not-a-hash", session)
            check(bst in (400, 404), "PR2 cover E2E: invalid hash returns 400/404", "st=%s" % bst)

            big_url = "http://127.0.0.1:%d/big.jpg" % cov_port
            media_seq[0] += 1
            p_media.send_state(media_seq[0], {
                "device": media_id, "available": True, "power": "on",
                "playing": "playing", "title": "Big Cover Song",
                "cover": big_url,
                "controls": ["Play", "Pause"],
            })
            big_seen = False
            deadline = time.time() + 10.0
            while time.time() < deadline:
                with cov_lock:
                    if "/big.jpg" in cov_hits:
                        big_seen = True
                        break
                time.sleep(0.15)
            time.sleep(0.6)
            st_np2, r_np2 = call("GET", "/api/media/now-playing", tok=session)
            big_hash = ((r_np2 or {}).get("state") or {}).get("coverHash") if st_np2 == 200 else "err"
            check(big_seen and not big_hash,
                  "PR2 cover E2E: oversized 1025x1025 JPEG is fetched and refused (no coverHash)",
                  "big_seen=%s big_hash=%s" % (big_seen, big_hash))

            cmdc.close()
            ws.close()
            br.close()
            p_media.close()
            p_plain.close()
    finally:
        cov_srv.shutdown()
        rf.shutdown()
        broker.close()
        if failed:
            print("[-] hub log tail:\n" + T.log_text(log)[-3000:])
        shutil.rmtree(tmp, ignore_errors=True)

    if failed:
        print("[!] test_now_playing_v2: %d check(s) failed" % failed)
        sys.exit(1)
    print("[+] test_now_playing_v2: all checks passed")


if __name__ == "__main__":
    main()
