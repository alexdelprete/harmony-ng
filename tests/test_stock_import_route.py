#!/usr/bin/env python3
"""
POST /api/backup/import-stock (docs/API.md 9.4) on the daemon: the Hub runs the imported setup at
once and its next save keeps it, a replace keeps the Home Assistant devices and removes the maps and
global sequences of the old setup, a merge keeps the Hub's own, and a refused import changes nothing.
"""

import json
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, build_hub_daemon_test, build_mock_lib  # noqa: E402

failed = 0
OLD_MAP = {"remote": {"name": "Old"}, "activities": {"1": {"Play": {"deviceId": "1", "command": "PowerOn"}}}, "devices": {}}
MAPS = ["remote_slot%d_map.json" % n for n in range(1, 7)] + ["bt_remote_map.json", "web_remote_layouts.json"]


def check(cond, name, detail=""):
    global failed
    failed += not cond
    print("  %s %s %s" % ("PASS" if cond else "FAIL", name, "" if cond else detail))


def stock_device(did, name, commands=3, code="0x1234"):
    return {"Device": {"Id-": did, "Name": name, "Transport": 1},
            "Commands": [{"Name": n, "KeyCode": code, "TransportType": 1}
                         for n in ["PowerOn", "PowerOff", "Mute"] + ["C%d" % i for i in range(commands - 3)]]}


def stock(*devices, **more):
    return {"device_list": {"DevicesWithFeatures": list(devices)}, **more}


SEQUENCES = {"version": 1, "sequences": [{"id": "s1", "name": "Old sequence", "steps": [
    {"type": "command", "deviceId": "1", "command": "PowerOn"}]}]}
ACTIVITIES = {"Activities": [{"Id-": 50000001, "Name": "Stock radio", "Roles": [{"DeviceId-": 10000002}],
                              "EnterActions": [{"DeviceId-": 10000002, "CommandName": "Mute"}]}]}
IMPORT = stock(stock_device(10000001, "Stock TV"), stock_device(10000002, "Stock amp"), activity_list=ACTIVITIES,
               context={"Locale": {"TimeZone": "europe/rome"}})


def names(hub):
    return sorted(d["name"] for d in hub.http_get("/api/devices")[1]["devices"])


def seed(hub):
    """A Hub with a TV, a Home Assistant lamp, an activity and maps of every remote"""
    def write(name, data):
        with open(os.path.join(hub.data_dir, name), "w") as f:
            json.dump(data, f)

    def old_setup():
        write("config/devices.json", {"devices": [
            {"id": "1", "name": "Old TV", "type": "IR", "commands": [{"name": "PowerOn", "id": 1, "keyCode": "0x1"}]},
            {"id": "2", "name": "Lamp", "type": "HomeAssistant", "source": "ha", "ha": {"key": "light.lamp", "exported": True},
             "commands": [{"name": "Toggle", "id": 1, "transport": "ha", "ha": {"key": "toggle", "exported": True}}]}]})
        write("config/activities.json", {"activities": [{"id": "1", "name": "Old watch", "deviceIds": ["1"],
                                                         "startSequence": [], "stopSequence": []}]})
        for name in MAPS:
            write(name, OLD_MAP)
        write("sequences.json", SEQUENCES)
    hub.restart(while_down=old_setup)


def sequences(hub):
    return [s["name"] for s in hub.http_get("/api/sequences")[1]["sequences"]]


def files(hub):
    out = {}
    for name in MAPS + ["sequences.json", "config/devices.json", "config/activities.json", "config/settings.json"]:
        try:
            with open(os.path.join(hub.data_dir, name)) as f:
                out[name] = f.read()
        except FileNotFoundError:
            out[name] = None
    return out


def send(hub, **body):
    return hub.http_post("/api/backup/import-stock", body, timeout=20)


build_mock_lib()
with HubHarness(port=8967, hub_bin=build_hub_daemon_test()) as hub:
    seed(hub)
    before = files(hub)
    many = [stock_device(20000000 + i, "D%d" % i, 40, "F" * 400) for i in range(40)]
    big_map = {"ButtonMaps": [{"ButtonMapIdentifier": "16417Activity%d" % (50000000 + a), "Buttons": [
        {"__type": "HardRemoteButton", "ButtonKey": k,
         "ButtonAction": {"__type": "ButtonCommandAction", "DeviceId-": 10000001, "CommandName": "X" * 1500}}
        for k in ("Play", "Pause", "Stop", "Menu", "Exit", "Info", "Guide")]} for a in range(30)]}
    big_dev = stock_device(10000001, "Big")
    big_dev["Commands"].append({"Name": "X" * 1500, "KeyCode": "0x1", "TransportType": 1})
    for what, code, body in (
            ("no device list", 400, {}),
            ("a wrong mode", 400, dict(IMPORT, mode="x")),
            ("no devices", 400, stock()),
            ("a map list of the wrong type", 400, dict(IMPORT, map_list=[])),
            ("devices over 1 MB", 413, stock(*many)),
            ("a map over 256 KB", 413, stock(big_dev, map_list=big_map, activity_list={"Activities": [
                {"Id-": 50000000 + a, "Name": "A%d" % a} for a in range(30)]}))):
        st, resp = send(hub, **body)
        check(st == code and resp.get("error"), "%s: %d" % (what, code), (st, str(resp)[:200]))
    check(files(hub) == before, "a refused import changes nothing")

    st, resp = send(hub, **dict(IMPORT, mode="merge"))
    check(st == 200 and (resp["added_devices"], resp["added_activities"], resp["devices"]) == (2, 1, 3), "merge", (st, resp))
    check(names(hub) == ["Lamp", "Old TV", "Stock TV", "Stock amp"], "the merged devices are there at once", names(hub))
    slot1 = json.loads(files(hub)["remote_slot1_map.json"])
    check(slot1["activities"]["1"] == OLD_MAP["activities"]["1"] and "2" in slot1["activities"],
          "a merge adds to the Hub's map", slot1)
    check(files(hub)["bt_remote_map.json"] == before["bt_remote_map.json"], "a merge keeps the other maps")
    check(sequences(hub) == ["Old sequence"], "a merge keeps the global sequences", sequences(hub))

    seed(hub)
    st, resp = send(hub, **IMPORT)
    check(st == 200 and resp["ok"] and resp["timezone"] == "Europe/Rome", "replace", (st, resp))
    check(names(hub) == ["Lamp", "Stock TV", "Stock amp"], "new devices at once, the Home Assistant lamp kept", names(hub))
    acts = hub.http_get("/api/activities")[1]["activities"]
    check([a["name"] for a in acts if a["id"] != "-1"] == ["Stock radio"], "new activities at once", acts)
    now = files(hub)
    check([n for n in MAPS if now[n]] == MAPS[:2] and "Old" not in now[MAPS[0]], "no map of the old setup is left",
          [n for n in MAPS if now[n]])
    check(now["sequences.json"] is None and sequences(hub) == [], "no global sequence of the old setup is left", sequences(hub))
    st, resp = hub.http_post("/api/activity-start", {"activity": "1", "dry_run": True})
    check(st == 200, "the imported activity starts", (st, resp))
    st, resp = hub.http_post("/api/device-save", {"id": "9", "name": "Added", "type": "IR", "commands": []})
    check(st == 200 and names(hub) == ["Added", "Lamp", "Stock TV", "Stock amp"], "the next save keeps the import",
          (st, resp, names(hub)))
    lamp = [d for d in json.loads(files(hub)["config/devices.json"])["devices"] if d["name"] == "Lamp"]
    check(len(lamp) == 1 and lamp[0]["id"] == "2", "the lamp keeps its id", lamp)

    st, resp = send(hub, **{"device_list": IMPORT["device_list"]})
    acts = [a for a in hub.http_get("/api/activities")[1]["activities"] if a["id"] != "-1"]
    check(st == 200 and acts == [] and not any(files(hub)[n] for n in MAPS),
          "without ActivityList.json no old activity or map stays", (st, acts))

print("FAILED: %d" % failed if failed else "stock import route: all passed")
sys.exit(1 if failed else 0)
