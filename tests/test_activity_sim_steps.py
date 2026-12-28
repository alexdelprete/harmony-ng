#!/usr/bin/env python3
"""
What the steps of an activity do when the devices do not follow, end to end against simulated devices
(tests/sim_devices.py, roadmap 3.12; docs/API.md 4.3a, 4.6 and 4.6c). The rules one by one are in
tests/test_orch_contract.c and tests/test_orch_if.c; here the checks look at what the devices became, and at
what a client sees meanwhile:

- on_fail ask: the start waits, with its question, while a device missed its command; each answer, and a power
  off in place of one
- on_fail retry: a lost power on goes out again, a power toggle that worked does not, though its device still
  shows off; one failed step does not stop the other device
- a macro whose last command is lost goes out again as a whole
- a switch, a power off (the devices' states unknown by then) and a cancel while a verified step in a branch
  waits
- If steps whose condition is true, false and unknown, with a state that comes late and a source that stops
  during the wait
- an If step after Switched, and one in the stop sequence of a power off
"""

import os
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sim_devices import NEVER, SimDevice, SimRoom, done  # noqa: E402
from test_activity_sim_devices import OFF, Requests, check, failures, step, verified  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 9710
ASK, POWER, MACRO, BRANCH, LISTEN, CHOOSE, NIGHT = "30", "31", "32", "33", "34", "35", "36"
LONG_MS = 60000   # a wait that only a request can end in time
LOST = [("PowerToggle", "done"), ("InputHdmi2", "ignored")]   # what the TV got when it missed its input


def if_step(when, then, other, on_unknown="else"):
    return {"type": "If", "when": when, "on_unknown": on_unknown, "then": then, "else": other}


class Client:
    """A WebSocket client: the frames since it connected"""

    def __init__(self, room):
        self.ws = room.hub.ws()
        self.frames = []

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.ws.close()

    def until(self, where, timeout=20.0):
        """The next activity_progress frame that where() takes, None when none came"""
        frame, seen = self.ws.wait_for("activity_progress", timeout, where)
        self.frames += seen
        return frame

    def ended(self):
        """(how the transition ended, its failed steps)"""
        frame = self.until(lambda m: m.get("desc") in ("Transition completed", "Transition failed")) or {}
        return frame.get("desc"), frame.get("failedSteps")

    def results(self, command):
        """What the frames of the command's step said, in their order"""
        return [f["result"] for f in self.frames if f.get("type") == "activity_progress" and f.get("result") and
                f.get("desc", "").endswith(command)]

    def events(self, command):
        return [(f.get("result"), f.get("reason")) for f in self.frames
                if f.get("type") == "device_command" and f.get("command") == command]

    def decided(self):
        return [(f.get("condition"), f.get("branch")) for f in self.frames if f.get("result") == "decided"]


class Room(Requests):
    def __init__(self, log_path):
        self.tv = tv = SimDevice("1", "TV", "ir", ["PowerToggle"], {"HDMI 1": "InputHdmi1", "HDMI 2": "InputHdmi2"},
                                 "ha", warm_up_s=0.6, powerOnDelay=600)
        self.amp = amp = SimDevice("2", "Amp", "plugin", ["PowerOn", "PowerOff"], {"CD": "InputCd", "TV": "InputTv"},
                                   "plugin", warm_up_s=0.6, powerOnDelay=600)
        self.player = player = SimDevice("3", "Player", "http", ["PowerOn", "PowerOff", "Play", "Pause"],
                                         state_source="probe", powerOnDelay=0)
        self.beamer = beamer = SimDevice("4", "Beamer", "plugin", ["PowerOn", "PowerOff", "Menu"],
                                         {"DVD": "InputDvd", "PC": "InputPc"}, "plugin", warm_up_s=0.6, powerOnDelay=600)
        beamer.config["commands"].append({"name": "Computer", "transport": "macro", "macroSteps": [
            {"command": "Menu"}, {"type": "delay", "delay": 100}, {"command": "InputPc"}]})
        beamer.config["inputs"][1]["command"] = "Computer"   # its PC input takes both keys

        def activity(i, name, devices, start, stop=()):
            return {"id": i, "name": name, "type": "Custom", "deviceIds": [d.id for d in devices],
                    "startSequence": start, "stopSequence": list(stop)}

        amp_on_cd = {"deviceId": "2", "is": "input", "value": "CD", "wait_ms": 6000}
        SimRoom.__init__(self, PORT, [tv, amp, player, beamer], [
            activity(ASK, "Ask", [tv, amp], [verified(tv, "InputHdmi2", "input=HDMI 2", 2500, on_fail="ask"),
                                             step(amp, "InputTv")]),
            activity(POWER, "Power", [tv, amp], [verified(tv, "PowerToggle", "on", 1500, on_fail="retry"),
                                                 verified(amp, "PowerOn", "on", 3000, on_fail="retry")]),
            activity(MACRO, "Macro", [beamer], [verified(beamer, "Computer", "input=PC", 3000, on_fail="retry")]),
            activity(BRANCH, "Branch", [tv, amp], [if_step({"deviceId": "1", "is": "on", "wait_ms": 20000}, [
                verified(tv, "InputHdmi2", "input=HDMI 2", LONG_MS), step(amp, "InputTv")], [])]),
            activity(LISTEN, "Listen", [amp, player], [step(amp, "InputCd"), step(player, "Play")]),
            activity(CHOOSE, "Choose", [tv, amp, player], [
                if_step({"deviceId": "1", "is": "on", "at": "start"}, [], [step(tv, "InputHdmi2")]),
                if_step(amp_on_cd, [step(amp, "InputTv")], [step(player, "Play")])]),
            activity(NIGHT, "Night", [amp, player], [
                step(player, "Play"), {"type": "Switched"}, if_step(amp_on_cd, [step(amp, "InputTv")], [])],
                [if_step({"deviceId": "2", "is": "input", "value": "TV"}, [step(player, "Pause")], [])]),
        ], log_path)

    def state(self):
        return self.hub.http_get("/api/activity")[1]

    def prepare(self):
        """The TV and the Amp off, each on the input that the activities change"""
        self.tv.by_hand("HDMI 1")
        self.amp.by_hand("CD")
        self.forget()

    def check_on(self, expected, name):
        """The names of the devices that are on: `expected`, once the Hub is done"""
        def on():
            return [d.name for d in self.devices if d.power == "on"]
        check(wait_for(lambda: on() == expected, 10), name, on())

    def off(self):
        self.go(OFF)
        self.check_on([], "a power off leaves every device off")


def ask(room, client):
    """Starts Ask, whose TV misses its input command. Returns the question"""
    room.prepare()
    room.tv.fail("InputHdmi2")
    room.request(ASK)
    frame = client.until(lambda m: m.get("askMs")) or {}
    question = {"activity": ASK, "step": frame.get("step"), "device": room.tv.id, "command": "InputHdmi2",
                "reason": "the device state says HDMI 1"}
    state = room.state()
    check(state.get("ask") == question and state.get("busy"), "the start asks about the TV's input", state)
    room.check_arrived({"TV": LOST, "Amp": done("PowerOn")}, "and waits: the Amp has not got its input")
    return question


def answer(room, question, what):
    st, _ = room.hub.http_post("/api/activity/step-answer",
                               {"answer": what, "activity": question["activity"], "step": question["step"]})
    return st


def test_ask(room):
    tv, amp = room.tv, room.amp
    print("[-] a lost command, on_fail ask: skip")
    with Client(room) as client:
        question = ask(room, client)
        check(answer(room, question, "skip") == 200, "the answer is taken")
        ended = client.ended()
    check(ended == ("Transition completed", 1) and room.wait_activity(ASK), "the start goes on, one step failed", ended)
    room.check_arrived({"TV": LOST, "Amp": done("PowerOn", "InputTv")}, "the Amp gets its input, the TV nothing more")
    check(room.needed(tv) == {"power": False, "input": True}, "the repair list has the TV's input", room.needed(tv))
    check(answer(room, question, "retry") == 409, "a second answer is refused")
    room.off()

    print("[-] retry")
    with Client(room) as client:
        question = ask(room, client)
        check(answer(room, question, "retry") == 200, "the answer is taken")
        ended = client.ended()
    check(ended == ("Transition completed", 0) and room.wait_activity(ASK), "the start goes on, no step failed", ended)
    room.check_arrived({"TV": LOST + done("InputHdmi2"), "Amp": done("PowerOn", "InputTv")},
                       "the TV gets its input again, then the Amp")
    check((tv.input, amp.input) == ("HDMI 2", "TV"), "both are on their input", (tv.input, amp.input))
    got = client.results("InputHdmi2")
    check(got[:2] == ["waiting", "waiting"] and got[-1] == "verified", "the frames: it waits, asks, and is verified", got)
    room.off()

    print("[-] abort")
    with Client(room) as client:
        question = ask(room, client)
        check(answer(room, question, "abort") == 200, "the answer is taken")
        ended = client.ended()
    state = room.state()
    check(ended == ("Transition failed", 1) and state.get("failed") == question and
          (state.get("activity"), state.get("busy")) == (OFF, False), "the start ends, and the state says at which step", (ended, state))
    room.check_arrived({"TV": LOST, "Amp": done("PowerOn")}, "nothing more is sent")
    room.check_on(["TV", "Amp"], "what the start switched on stays on")
    room.off()
    check("failed" not in room.state(), "and the failure is gone", room.state())

    print("[-] a power off in place of an answer")
    with Client(room) as client:
        question = ask(room, client)
    room.request(OFF)
    room.check_arrived({"TV": LOST + done("PowerToggle"), "Amp": done("PowerOn", "PowerOff")},
                       "both go off, and the start sends nothing more")
    check(room.wait_activity(OFF) and "ask" not in room.state(), "the question is gone", room.state())
    check(answer(room, question, "retry") == 409, "a late answer is refused")


def test_retry(room):
    print("[-] two devices, on_fail retry: a power on that is lost, a toggle that worked but does not show")
    tv, amp = room.tv, room.amp
    room.prepare()
    tv.show_delay_s = NEVER   # its reports go on, and say off
    amp.fail("PowerOn")
    with Client(room) as client:
        room.request(POWER)
        ended = client.ended()
    room.check_arrived({"TV": done("PowerToggle"), "Amp": [("PowerOn", "ignored"), ("PowerOn", "done")]},
                       "the Amp gets its power on again, the TV no second toggle")
    room.check_on(["TV", "Amp"], "both are on")
    check(ended == ("Transition completed", 1) and room.wait_activity(POWER), "one step failed, and the start went on", ended)
    check(client.events("PowerToggle") == [("failed", "the device state says off")] and
          client.events("PowerOn") == [("failed", "the device state says off"), ("verified", None)], "the events say which",
          (client.events("PowerToggle"), client.events("PowerOn")))
    tv.show_delay_s = 0.0
    tv.show_state()
    check(room.wait_state(tv, "on", "HDMI 1"), "the TV shows that it is on", room.hub_state(tv))
    room.off()


def test_macro(room):
    print("[-] a macro whose last command is lost")
    beamer = room.beamer
    beamer.by_hand("DVD")
    beamer.fail("InputPc")
    room.forget()
    with Client(room) as client:
        room.request(MACRO)
        ended = client.ended()
    room.check_arrived({"Beamer": done("PowerOn", "Menu") + [("InputPc", "ignored")] + done("Menu", "InputPc")},
                       "it goes out again as a whole")
    check(ended == ("Transition completed", 0) and beamer.input == "PC", "and the Beamer is on its input", (ended, beamer.input))
    room.off()


def test_takeover(room):
    tv, amp = room.tv, room.amp
    for how in ("a switch", "a power off", "a cancel"):
        print("[-] %s while a verified step in a branch waits" % how)
        room.prepare()
        tv.fail("InputHdmi2")
        with Client(room) as client:
            room.request(BRANCH)
            waits = client.until(lambda m: m.get("result") == "waiting" and m.get("complete") == "verified")
            check(waits and room.state().get("busy") and client.decided() == [("true", "then")],
                  "the TV is on, so the branch runs, and its first step waits", (waits, client.decided()))
        asked = time.monotonic()
        if how == "a switch":
            room.request(LISTEN)
            check(room.wait_activity(LISTEN), "the Hub goes to Listen", room.state())
            room.check_arrived({"TV": LOST + done("PowerToggle"), "Amp": done("PowerOn", "InputCd"), "Player": done("PowerOn", "Play")},
                               "the TV goes off, the Amp that both use stays on, and the branch's next step is not sent")
            room.check_on(["Amp", "Player"], "the devices of Listen are on")
        elif how == "a power off":
            tv.silent = amp.silent = True
            check(room.wait_state(tv, "unknown") and room.wait_state(amp, "unknown") and room.state().get("busy"),
                  "both sources stop to see their device, and the step still waits", (room.hub_state(tv), room.hub_state(amp)))
            room.request(OFF)
            check(room.wait_activity(OFF), "the Hub goes off", room.state())
            room.check_arrived({"TV": LOST + done("PowerToggle"), "Amp": done("PowerOn", "PowerOff")},
                               "what the Hub itself switched on goes off, and the branch's next step is not sent")
            tv.silent = amp.silent = False
        else:
            room.hub.http_post("/api/activity-cancel", {})
            check(room.wait_activity(OFF), "the Hub stays where it was", room.state())
            room.check_arrived({"TV": LOST, "Amp": done("PowerOn")}, "nothing more is sent")
            room.check_on(["TV", "Amp"], "what the start switched on stays on")
        check(time.monotonic() - asked < LONG_MS / 2000, "at once, not at the end of the wait", time.monotonic() - asked)
        if how == "a cancel":
            room.go(BRANCH)
            check([c for c, _ in tv.received] == ["InputHdmi2"], "started again, the TV gets its input, and no toggle", tv.received)
            check((tv.input, amp.input) == ("HDMI 2", "TV"), "both are on their input", (tv.input, amp.input))
        room.off()


def choose(room, name, decided, received, meanwhile=None):
    """Starts Choose: how its two If steps decide, and what the TV, the Amp and the Player get.
    meanwhile() is called once the second one waits."""
    with Client(room) as client:
        room.request(CHOOSE)
        if meanwhile:
            waits = client.until(lambda m: m.get("result") == "waiting")
            check(waits, "the If step waits for the Amp's state")
            meanwhile()
        ended = client.ended()
    check(ended == ("Transition completed", 0) and client.decided() == decided, name, (ended, client.decided()))
    room.check_arrived({d: done(*commands) for d, commands in received.items()}, "and the devices get the steps of those branches")


def test_if(room):
    tv, amp = room.tv, room.amp
    print("[-] If steps: the TV was on")
    room.prepare()
    tv.by_hand("on")
    check(room.wait_state(tv, "on", "HDMI 1"), "the TV is on", room.hub_state(tv))
    choose(room, "true: the TV is left alone", [("true", "then"), ("true", "then")],
           {"Amp": ["PowerOn", "InputTv"], "Player": ["PowerOn"]})
    check((tv.input, amp.input) == ("HDMI 1", "TV"), "it is on the input it had", (tv.input, amp.input))
    room.off()

    print("[-] the TV was off, the Amp's state comes late")
    room.prepare()
    amp.show_delay_s = NEVER

    def shows():
        check(wait_for(lambda: amp.power == "on"), "the Amp is on", amp.power)
        amp.show_delay_s = 0.0
        amp.show_state()

    choose(room, "false: the TV gets its input; the second one waits for the state", [("false", "else"), ("true", "then")],
           {"TV": ["PowerToggle", "InputHdmi2"], "Amp": ["PowerOn", "InputTv"], "Player": ["PowerOn"]}, shows)
    check((tv.input, amp.input) == ("HDMI 2", "TV"), "both are on their input", (tv.input, amp.input))
    room.off()

    print("[-] nobody knows how the TV was, and the Amp's source stops during the wait")
    room.prepare()
    reporter = room.plugin.reporter
    tv.silent = True
    check(room.wait_state(tv, "unknown"), "the TV is unknown", room.hub_state(tv))
    amp.show_delay_s = NEVER
    choose(room, "unknown: the branch of on_unknown, twice", [("unknown", "else"), ("unknown", "else")],
           {"TV": ["PowerToggle", "InputHdmi2"], "Amp": ["PowerOn"], "Player": ["PowerOn", "Play"]},
           lambda: setattr(reporter, "quiet", True))
    tv.silent = reporter.quiet = False
    amp.show_delay_s = 0.0
    amp.show_state()
    check(room.wait_state(tv, "on", "HDMI 2") and room.wait_state(amp, "on", "CD"), "both sources are back",
          (room.hub_state(tv), room.hub_state(amp)))
    room.off()


def test_if_around(room):
    print("[-] an If step after Switched, and one in the stop sequence")
    amp, player = room.amp, room.player
    for by_hand, stop in ((None, ["Pause", "PowerOff"]), ("CD", ["PowerOff"])):
        room.prepare()
        room.go(NIGHT)
        room.check_arrived({"Amp": done("PowerOn", "InputTv"), "Player": done("PowerOn", "Play")},
                           "the one after Switched reads the Amp's input, and selects the other")
        if by_hand:
            amp.by_hand(by_hand)
        check(room.wait_state(amp, "on", by_hand or "TV"), "the Amp is on %s" % (by_hand or "TV"), room.hub_state(amp))
        room.go(OFF)
        room.check_arrived({"Amp": done("PowerOff"), "Player": done(*stop)},
                           "a power off reads it again: the Player gets %s" % " and ".join(stop))
        room.check_on([], "every device is off")


def main():
    with tempfile.TemporaryDirectory(prefix="act_steps_") as tmp:
        log = os.path.join(tmp, "hub.log")
        with Room(log) as room:
            for test in (test_ask, test_retry, test_macro, test_takeover, test_if, test_if_around):
                test(room)
        if failures:
            with open(log, errors="replace") as f:
                print(f.read()[-6000:])
    if failures:
        print("[-] test_activity_sim_steps: %d check(s) failed" % len(failures))
        return 1
    print("[+] test_activity_sim_steps: all checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
