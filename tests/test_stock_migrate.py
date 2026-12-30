#!/usr/bin/env python3
"""
The stock import on the Hub (payload/source/stock_migrate.c, docs/API.md 9.4) against the tool
that does the same on a computer (tools/migrate_hub_configs.py): both convert the same stock files
and must give the same devices, activities, remote maps, time zone and warnings.

The files are every stock setup of the tool's own tests (their cases run here with the tool's
migrate_directory() watched), and one with all steps, inputs and keys together (FULL). The merge
with what is on the Hub, which the tool does not have, is checked at the end.

Usage: test_stock_migrate.py <binary of test_stock_migrate.c>
"""

import copy
import importlib
import json
import os
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path[:0] = [str(HERE), str(HERE.parent / "tools")]
BINARY = sys.argv.pop(1) if len(sys.argv) > 1 else ""

import migrate_hub_configs as mig  # noqa: E402
from test_migrate_stock_config import DEVICE_LIST, MAP_LIST, hard, ir, press, soft  # noqa: E402

STOCK_FILES = {"device_list": "DeviceList.json", "activity_list": "ActivityList.json", "map_list": "MapList.json",
               "context": "Context.json"}
TOOL_TESTS = ("test_migrate_stock_config", "test_migrate_input_shapes", "test_migrate_multi_transport",
              "test_migrate_companion_maps", "test_migrate_stock_timezone")
compared = 0


def on_hub(**given):
    with tempfile.NamedTemporaryFile("w", suffix=".json") as f:
        json.dump(given, f)
        f.flush()
        return json.loads(subprocess.run([BINARY, f.name], capture_output=True, text=True, check=True).stdout)


def tool_warning(text):
    """A warning of the tool as the Hub says it: the Hub writes no report file"""
    text = text.replace(f"; listed in {mig.DROPPED_COMMANDS_FILE}", "")
    return re.sub(r"^ActivityList.json not found.*", "ActivityList.json not given: no activities and no remote maps migrated", text)


def compare(res, dest, stats, what=""):
    global compared
    given = {}
    for key, name in STOCK_FILES.items():
        try:
            given[key] = json.loads((Path(res) / name).read_text())
        except FileNotFoundError:
            pass
        except ValueError:
            return  # the app refuses a file that is not JSON
    if any(not isinstance(v, dict) for v in given.values()):
        return
    hub = on_hub(**given)
    if not given["device_list"].get("DevicesWithFeatures"):
        assert hub["rc"] == -1, hub
        return
    assert hub["rc"] == 0, hub["error"]
    compared += 1
    t = unittest.TestCase()
    t.maxDiff = None

    def load(name, default=None):
        path = Path(dest) / name
        return json.loads(path.read_text()) if path.is_file() else default

    t.assertEqual(hub["devices"], load("config/devices.json"), what)
    t.assertEqual(hub["activities"], load("config/activities.json", {"activities": []}), what)
    if "activity_list" in given:
        maps = [m for m in (load(n) for n in mig.SLOT_MAP_FILES) if m]
        t.assertEqual(hub["maps"], maps, what)
    t.assertEqual(hub["timezone"], stats.get("timezone", ""), what)
    t.assertEqual(sorted(hub["warnings"]), sorted(tool_warning(w) for w in stats["warnings"]), what)
    t.assertEqual(hub["dropped_commands"], stats.get("dropped_commands", 0), what)


AMP, MENU_TV, BOX = 10000001, 10000002, 10000003


def cmd_step(dev, name, order, **more):
    return {"__type": "CommandActivityAction", "DeviceId-": dev, "CommandName": name, "ActionOrder": order, **more}


FULL = {
    "device_list": {"DevicesWithFeatures": [
        {"Device": {"Id-": AMP, "Name": "Amp", "Transport": 1, "InterKeyDelay": 0, "InterDeviceDelay": "250"},
         "Commands": [ir(n) for n in ("PowerOn", "PowerOff", "InputTuner", "InputFM", "InputHdmi1", "VolumeUp", "VolumeDown",
                                      "Mute")]
         + [{"Name": "Learned", "KeyCode": "F" * 5000, "Raw": "", "TransportType": 1}],
         "DeviceFeatures": [
             {"__type": "PowerFeature", "PowerTypeId": 1, "PowerOnActions": press("PowerOn", "Missing"),
              "PowerOffActions": press("PowerOff")},
             {"__type": "InputFeature", "InputType": 1, "InputDelay": 400, "Inputs": [
                 {"InputName": "FM", "Actions": [
                     {"__type": "IRPressAction", "IRCommandName": "InputFM", "Order": 3},
                     {"__type": "IRPressAction", "IRCommandName": "InputTuner", "Order": 1},
                     {"__type": "IRDelayAction", "Delay": 2000, "Order": 2}]},
                 {"InputName": "HDMI 1", "Actions": press("InputHdmi1")}]}]},
        {"Device": {"Id-": MENU_TV, "Name": "TV", "Transport": 65, "Manufacturer": "Roku", "Model": "TV"},
         "Commands": [ir(n) for n in ("Source", "DirectionDown", "Select", "0", "1", "Enter", "ChannelUp", "Home")]
         + [ir("Home", 64), ir("Netflix", 64), ir("Classic", 8), ir("Dongle", 2)],
         "DeviceFeatures": [
             {"__type": "InputFeature", "InputType": 1, "Inputs": [
                 {"InputName": "Menu", "Actions": press("Source", "DirectionDown", "Select")},
                 {"InputName": "A", "Actions": press("Source")},
                 {"InputName": "B", "Actions": press("Source", "Source")}]}]},
        {"Device": {"Id-": BOX, "Name": "Box", "Transport": 32, "BTAddress": "00:11:22:33:44:55"},
         "Commands": [{"Name": "Lock", "KeyCode": "G:HID 16 Bit:()(0708000F)():1", "TransportType": 32},
                      {"Name": "Win", "KeyCode": "G:HID 16 Bit:()(07080000)():1", "TransportType": 32}]},
    ]},
    "activity_list": {"Activities": [
        {"Id-": -1, "Name": "PowerOff"},
        {"Id-": 20000001, "Name": "Radio", "ActivityOrder": 2, "StartScreen": "Favorites",
         "Roles": [
             {"__type": "VolumeActivityRole", "DeviceId-": AMP, "SelectedInput": {"Name": "FM"}, "PowerOnOrder": 2},
             {"__type": "PlayMusicActivityRole", "DeviceId-": AMP, "SelectedInput": {"Name": "FM"}, "PowerOnOrder": 3},
             {"__type": "ChannelChangingActivityRole", "DeviceId-": MENU_TV, "SelectedInput": {"Name": "Menu"},
              "PowerOnOrder": 1}],
         "EnterActions": [cmd_step(BOX, "Lock", 9), {"__type": "DelayActivityAction", "Duration": 5, "ActionOrder": 4},
                          cmd_step(MENU_TV, "Home", 2), cmd_step(MENU_TV, "Nothing", 3)],
         "LeaveActions": [cmd_step(AMP, "Mute", 2), cmd_step(MENU_TV, "Home", 1)]},
        {"Id-": 20000002, "Name": "Watch TV", "ActivityOrder": 1,
         "Roles": [{"__type": "ChannelChangingActivityRole", "DeviceId-": MENU_TV},
                   {"__type": "VolumeActivityRole", "DeviceId-": AMP, "SelectedInput": {"Name": "HDMI 1"}}]},
    ]},
    "map_list": {"ButtonMaps": [
        {"ButtonMapIdentifier": "16422Activity20000001", "Buttons": [
            hard("Play", AMP, "Mute"),
            {"__type": "HardRemoteButton", "ButtonKey": "WatchTVActivity",
             "ButtonAction": {"__type": "ButtonActivityAction", "ActivityId-": 20000002}}]},
        {"ButtonMapIdentifier": "16422Root", "Buttons": [
            hard("VolumeUp", AMP, "VolumeUp"),
            {"__type": "HardRemoteButton", "ButtonKey": "MusicActivity",
             "ButtonAction": {"__type": "ButtonActivityAction", "ActivityId-": 20000001}}]},
        {"ButtonMapIdentifier": "16417Activity20000001", "Buttons": [
            hard("Menu", MENU_TV, "Home", long_cmd="Netflix"), hard("Back", AMP, "Nothing"),
            soft(5, MENU_TV, "0", group=2), soft(3, MENU_TV, "Source", group=1),
            {**soft(1, MENU_TV, "Select", group=1), "TextOnRemote": "Source HDMIé"},
            {**soft(2, MENU_TV, "Home", group=1), "TextOnRemote": "ééééééééééééééé"}]
         + [soft(i, AMP, "Mute", group=3) for i in range(150)]},
        {"ButtonMapIdentifier": "16417Activity20000002", "Buttons": [soft(i, AMP, "Mute") for i in range(130)]},
        {"ButtonMapIdentifier": f"16417Device{BOX}", "Buttons": [hard("Select", BOX, "Lock")]},
        {"ButtonMapIdentifier": "16417Device99", "Buttons": []},
    ]},
    "context": {"Locale": {"UserTimeZone": "america/rio_de_janeiro", "TimeZone": "utc"}},
}


class SameAsTheTool(unittest.TestCase):
    def test_setups_of_the_tools_tests(self):
        run = mig.migrate_directory

        def watched(source_root, dest):
            stats = run(source_root, dest)
            for res in (Path(source_root) / "data" / "resources", Path(source_root) / "resources", Path(source_root)):
                if (res / "DeviceList.json").is_file():
                    if not list(Path(source_root).rglob("devices.json")):
                        compare(res, dest, stats, str(source_root))
                    break
            return stats

        mig.migrate_directory = watched
        try:
            suite = unittest.TestSuite(unittest.defaultTestLoader.loadTestsFromModule(importlib.import_module(m))
                                       for m in TOOL_TESTS)
            with open(os.devnull, "w") as null:
                result = unittest.TextTestRunner(stream=null).run(suite)
        finally:
            mig.migrate_directory = run
        self.assertEqual("\n".join(text for _, text in result.failures + result.errors), "")
        self.assertGreater(compared, 10)

    def test_full(self):
        for given in (FULL, {**FULL, "map_list": MAP_LIST}, {k: v for k, v in FULL.items() if k == "device_list"},
                      {k: v for k, v in FULL.items() if k != "map_list"}):
            with tempfile.TemporaryDirectory() as tmp:
                src = Path(tmp) / "src"
                src.mkdir()
                for key, data in given.items():
                    (src / STOCK_FILES[key]).write_text(json.dumps(data))
                dest = Path(tmp) / "dest"
                stats = mig.migrate_directory(str(src), str(dest))
                compare(src, dest, stats)
        hub = on_hub(**FULL)
        self.assertEqual(hub["timezone"], "America/Rio_de_Janeiro")
        amp, tv, _ = hub["devices"]["devices"]
        self.assertEqual(len(next(c for c in amp["commands"] if c["name"] == "Learned")["keyCode"]), 5000)
        self.assertEqual([i["name"] for i in amp["inputs"]], ["FM", "HDMI 1"])
        self.assertNotIn("inputs", tv)
        start = hub["activities"]["activities"][1]["startSequence"]
        self.assertEqual([(s["command"], s["delay"]) for s in start][-5:],
                         [("Input FM", 400), ("Home", 0), ("Nothing", 0), ("", 5000), ("Lock", 0)])
        labels = [b["label"] for b in hub["maps"][0]["activities"]["1"]["screen_buttons"]]
        self.assertEqual(labels[:2], ["Source HDMIé", "é" * 12])


def device(did, name, *commands, **more):
    return {"id": did, "name": name, "type": "IR", "commands": [{"name": c, "id": i} for i, c in enumerate(commands)], **more}


class Merge(unittest.TestCase):
    """Differences the tool cannot show: ids and names next to what the Hub has"""

    def setUp(self):
        self.lamp = device("1", "Lamp", type="HomeAssistant")

    def names(self, hub):
        return [(d["id"], d["name"]) for d in hub["devices"]["devices"]]

    def test_two_devices_and_activities_of_one_name(self):
        given = copy.deepcopy(FULL)
        for d in given["device_list"]["DevicesWithFeatures"][:2]:
            d["Device"]["Name"] = "TV"
        for a in given["activity_list"]["Activities"][1:]:
            a["Name"] = "Watch"
        first = on_hub(**given, merge=True)
        self.assertEqual(self.names(first), [("1", "TV"), ("2", "TV"), ("3", "Box")])
        self.assertEqual([a["id"] for a in first["activities"]["activities"]], ["-1", "1", "2"])
        again = on_hub(**given, merge=True, hub_devices=first["devices"], hub_activities=first["activities"])
        self.assertEqual((again["added_devices"], again["added_activities"]), (0, 0))
        self.assertEqual((again["skipped_devices"], again["skipped_activities"]), (3, 3))
        self.assertEqual((again["devices"], again["activities"]), (first["devices"], first["activities"]))
        # the maps still name the existing activity and devices
        self.assertEqual(again["maps"][0]["activities"]["1"], first["maps"][0]["activities"]["1"])

    def test_new_items_beside_the_hubs(self):
        own = {"activities": [{"id": "4", "name": "Own", "deviceIds": ["7"],
                               "startSequence": [{"type": "Command", "deviceId": "7", "command": "Go"}]}]}
        given = copy.deepcopy(FULL)
        given["device_list"]["DevicesWithFeatures"][0]["Device"]["Id-"] = 7  # an id the Hub uses
        given = json.loads(json.dumps(given).replace(str(AMP), "7"))
        hub = on_hub(**given, merge=True, hub_devices={"devices": [device("7", "tv", "Home")]}, hub_activities=own)
        self.assertEqual(self.names(hub), [("7", "tv"), ("8", "Amp"), ("9", "Box")])
        acts = hub["activities"]["activities"]
        self.assertEqual(acts[0], own["activities"][0])
        self.assertEqual([(a["id"], a["name"]) for a in acts[1:]], [("-1", "PowerOff"), ("5", "Radio"), ("6", "Watch TV")])
        self.assertEqual(acts[2]["deviceIds"], ["7", "8"])
        # the Hub's TV lacks a command the new activity and its keys name
        self.assertIn("activity 'Radio' start: step 'Source' not found on device 'tv'", hub["warnings"])
        self.assertIn("activity 5: command 'Netflix' not found on device 7, skipped", hub["warnings"])
        self.assertNotIn("4", hub["maps"][0]["activities"])

    def test_home_assistant_keeps_names_and_ids(self):
        given = copy.deepcopy(FULL)
        given["device_list"]["DevicesWithFeatures"][2]["Device"]["Name"] = "lamp"
        for merge in (False, True):
            hub = on_hub(**given, merge=merge, hub_devices={"devices": [self.lamp]}, retired_ids=[2, "4"])
            new = [n for n in self.names(hub) if n[1] != "Lamp"]
            self.assertEqual(new, [("3", "Amp"), ("5", "TV"), ("6", "lamp 2")])
            self.assertTrue(any("a Home Assistant device has its name" in w for w in hub["warnings"]))

    def test_unknown_device_is_not_another_one(self):
        given = {"device_list": DEVICE_LIST, "activity_list": {"Activities": [
            {"Id-": 5, "Name": "X", "Roles": [{"DeviceId-": 1}], "EnterActions": [cmd_step(1, "Go", 0)]}]}}
        act = on_hub(**given)["activities"]["activities"][0]
        self.assertEqual((act["deviceIds"], act["startSequence"][0]["deviceId"]), ([], "0"))

    def test_maps(self):
        own = {"remote": "Mine", "activities": {"3": {"Play": {"deviceId": "5"}}}}
        new = {"remote": "Stock", "activities": {"3": {"Stop": {}}, "4": {"Home": {}}}, "devices": {"6": {"Play": {}}}}
        self.assertEqual(on_hub(map=new, into=own),
                         {"remote": "Mine", "activities": {"3": own["activities"]["3"], "4": {"Home": {}}},
                          "devices": {"6": {"Play": {}}}})

    def test_not_valid(self):
        for given in ({}, {"device_list": {"foo": 1}}, {"device_list": {"DevicesWithFeatures": []}},
                      {**FULL, "activity_list": "x"}, {**FULL, "map_list": []}, {**FULL, "context": 1}):
            hub = on_hub(**given)
            self.assertEqual(hub["rc"], -1)
            self.assertTrue(hub["error"])

    def test_long_input_name(self):
        given = copy.deepcopy(FULL)
        amp = given["device_list"]["DevicesWithFeatures"][0]
        amp["DeviceFeatures"][1]["Inputs"][0]["InputName"] = "FM" + "é" * 200 + "."
        on_hub(**given)  # reads the answer as UTF-8

    def test_odd_numbers(self):
        given = copy.deepcopy(FULL)
        given["device_list"]["DevicesWithFeatures"][0]["Device"].update(InterKeyDelay="nan", InterDeviceDelay="inf",
                                                                       HoldInterKeyDelay="12abc", PowerOnDelay="2.5")
        dev = on_hub(**given)["devices"]["devices"][0]
        self.assertEqual([dev[k] for k in ("interKeyDelay", "interDeviceDelay", "holdInterKeyDelay", "powerOnDelay")],
                         [100, 500, 200, 2])


if __name__ == "__main__":
    unittest.main(verbosity=1)
