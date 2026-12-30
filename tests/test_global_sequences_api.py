#!/usr/bin/env python3
"""
Integration test for global multi-device sequences (/api/sequences, device deletion 409,
backup section, and /api/button-press sequenceId dispatch).
"""

import json
import os
import shutil
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness

PORT = 8987
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def main():
    devices = {
        "devices": [
            {
                "id": "tv",
                "name": "Living TV",
                "commands": [
                    {"id": "c_mute", "name": "Mute", "raw": "0000 006d 0022 0002"},
                    {
                        "id": "c_mac",
                        "name": "TvMacro",
                        "transport": "macro",
                        "macroSteps": [{"type": "command", "command": "Mute"}],
                    },
                ],
            },
            {
                "id": "amp",
                "name": "AVR",
                "commands": [
                    {"id": "a_vol", "name": "VolDown", "raw": "0000 006d 0022 0003"},
                ],
            },
        ]
    }
    remote_map = {
        "activities": {
            "1": {
                "Red": {"action": "sequence", "type": "sequence", "sequenceId": "seq_movie"},
                "screen_buttons": [
                    {"label": "Movie", "action": "sequence", "type": "sequence", "sequenceId": "seq_movie"}
                ],
            }
        }
    }

    print("[-] Testing Global Sequences API")
    seed_dir = tempfile.mkdtemp(prefix="hng_seq_seed_")
    try:
        with open(os.path.join(seed_dir, "devices.json"), "w") as f:
            json.dump(devices, f)
        with open(os.path.join(seed_dir, "remote_slot1_map.json"), "w") as f:
            json.dump(remote_map, f)
        with HubHarness(port=PORT, config_dir=seed_dir) as h:
            # Reject nested macro
            st, resp = h.http_post(
                "/api/sequences",
                {
                    "name": "BadMacro",
                    "steps": [{"type": "command", "deviceId": "tv", "command": "TvMacro"}],
                },
            )
            check(st == 400, "reject nested macro", f"got {st} {resp}")

            # Reject missing device
            st, resp = h.http_post(
                "/api/sequences",
                {
                    "name": "BadDev",
                    "steps": [{"type": "command", "deviceId": "missing", "command": "Mute"}],
                },
            )
            check(st == 400, "reject missing device", f"got {st} {resp}")

            # Reject > 32 steps
            st, resp = h.http_post(
                "/api/sequences",
                {
                    "name": "TooLong",
                    "steps": [{"type": "delay", "delay": 10} for _ in range(33)],
                },
            )
            check(st == 400, "reject > 32 steps", f"got {st} {resp}")

            # Create valid multi-device sequence
            st, resp = h.http_post(
                "/api/sequences",
                {
                    "id": "seq_movie",
                    "name": "Movie Night",
                    "steps": [
                        {"type": "command", "deviceId": "tv", "command": "Mute", "holdMs": 0},
                        {"type": "delay", "delay": 50},
                        {"type": "command", "deviceId": "amp", "command": "VolDown", "holdMs": 0},
                    ],
                },
            )
            check(st == 200 and resp.get("id") == "seq_movie", "POST /api/sequences create", f"got {st} {resp}")

            # List sequences
            st, resp = h.http_get("/api/sequences")
            check(st == 200 and len(resp.get("sequences", [])) == 1, "GET /api/sequences lists 1", f"got {st} {resp}")

            # Deleting a referenced device returns 409 naming the sequence in users
            st, resp = h.http_post("/api/device-delete", {"id": "tv"})
            users = resp.get("users", []) if isinstance(resp, dict) else []
            check(
                st == 409 and any(u.get("type") == "sequence" and u.get("name") == "Movie Night" for u in users),
                "DELETE referenced device returns 409 naming sequence",
                f"got {st} {resp}",
            )

            # Run sequence directly
            st, resp = h.http_post("/api/sequences/run", {"id": "seq_movie"})
            check(st == 200 and resp.get("ok") is True, "POST /api/sequences/run succeeds", f"got {st} {resp}")

            # Run sequence via /api/button-press sequenceId
            st, resp = h.http_post("/api/button-press", {"button": "Red", "action": "press", "sequenceId": "seq_movie"})
            check(st == 200 and resp.get("sequenceId") == "seq_movie", "POST /api/button-press runs sequenceId", f"got {st} {resp}")

            st, resp = h.http_post("/api/button-press", {"button": "Red", "action": "press", "sequenceId": "no_such_seq"})
            check(st == 404, "POST /api/button-press unknown sequenceId -> 404", f"got {st} {resp}")

            # Delete sequence cleans dangling map bindings
            st, resp = h.http_post("/api/sequences/delete", {"id": "seq_movie"})
            check(
                st == 200 and resp.get("ok") is True and resp.get("removedBindings") == 2,
                "POST /api/sequences/delete removes 2 bindings",
                f"got {st} {resp}",
            )
            with open(os.path.join(h.data_dir, "remote_slot1_map.json")) as f:
                left = json.load(f)["activities"]["1"]
            check("Red" not in left, "the key goes: its Off and idle bindings work again", str(left))

            st, resp = h.http_get("/api/sequences")
            check(st == 200 and resp.get("sequences") == [], "GET /api/sequences empty after delete", f"got {st} {resp}")

            # A file that cannot be read is no "sequence not found"
            store = os.path.join(h.data_dir, "sequences.json")
            os.remove(store)
            os.mkdir(store)
            for name, (st, resp) in (
                ("run", h.http_post("/api/sequences/run", {"id": "seq_movie"})),
                ("get", h.http_get("/api/sequences?id=seq_movie")),
                ("button-press", h.http_post("/api/button-press", {"button": "Red", "action": "press", "sequenceId": "seq_movie"})),
            ):
                check(st == 500 and "could not be read" in str(resp), "unreadable file: %s answers 500" % name, f"got {st} {resp}")
    finally:
        shutil.rmtree(seed_dir, ignore_errors=True)

    if failed:
        print("[-] FAILED %d check(s)" % failed)
        sys.exit(1)
    print("[+] test_global_sequences_api passed")


if __name__ == "__main__":
    main()
