#!/usr/bin/env python3
"""
Hub-wide Classic Bluetooth settings API (docs/API.md 6.11):
- GET /api/bt/settings without bt_settings.json returns {"ok": true, "disable_sniff": false}
- POST /api/bt/settings validates JSON object and boolean disable_sniff (400 otherwise)
- POST /api/bt/settings persists bt_settings.json atomically and GET returns the saved value
- POST tells each running hub_btstack, and answers "applied": false when one does not take it
- a full backup holds bt_settings; a restore checks it as POST does and tells hub_btstack
- GET /api/bt/settings and POST /api/bt/settings are admin only (403 for a user account)
"""

import base64
import json
import os
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402

PORT = 9293
PORT_AUTH = 9294
LOG = os.path.join(tempfile.mkdtemp(prefix="bt_settings_"), "hub.log")
RELOAD = "BTstack command simulated: reload_settings"
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def reloads():
    with open(LOG, errors="replace") as f:
        return f.read().count(RELOAD)


def restore(hub, section):
    return hub.http_post("/import", {"target": "bundle", "payload": {"bt_settings": section}})


def main():
    try:
        with HubHarness(port=PORT, log_path=LOG) as hub:
            path = os.path.join(hub.data_dir, "bt_settings.json")

            st, r = hub.http_get("/api/bt/settings")
            check(st == 200 and r == {"ok": True, "disable_sniff": False},
                  "GET defaults to disable_sniff=false", (st, r))

            bad_bodies = [
                ({}, "missing disable_sniff"),
                ({"disable_sniff": "true"}, "string disable_sniff"),
                ({"disable_sniff": 1}, "integer disable_sniff"),
                ({"disable_sniff": None}, "null disable_sniff"),
            ]
            for body, label in bad_bodies:
                st, r = hub.http_post("/api/bt/settings", body)
                check(st == 400 and isinstance(r, dict) and r.get("ok") is False,
                      "%s returns 400" % label, (st, r))
            st, r = hub.http_post("/api/bt/settings", None, raw=b"[true]")
            check(st == 400, "array body returns 400", (st, r))
            check(not os.path.exists(path), "invalid requests do not create bt_settings.json")

            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": True})
            check(st == 200 and r == {"ok": True, "disable_sniff": True, "applied": True},
                  "POST disable_sniff=true returns 200", (st, r))
            check(reloads() == 1, "POST tells hub_btstack to reload its settings", reloads())
            saved = json.load(open(path)) if os.path.exists(path) else None
            check(saved == {"disable_sniff": True}, "bt_settings.json saved with true", saved)

            st, r = hub.http_get("/api/bt/settings")
            check(st == 200 and r == {"ok": True, "disable_sniff": True},
                  "GET returns saved disable_sniff=true", (st, r))

            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": False})
            check(st == 200 and r == {"ok": True, "disable_sniff": False, "applied": True},
                  "POST disable_sniff=false returns 200", (st, r))
            saved = json.load(open(path)) if os.path.exists(path) else None
            check(saved == {"disable_sniff": False}, "bt_settings.json saved with false", saved)

            st, bundle = hub.http_get("/export/bundle")
            check(st == 200 and bundle.get("bt_settings") == {"disable_sniff": False},
                  "a full backup holds bt_settings", (st, bundle.get("bt_settings")))
            before = reloads()
            st, r = restore(hub, {"disable_sniff": True})
            saved = json.load(open(path))
            check(st == 200 and saved == {"disable_sniff": True}, "a restore writes it", (st, r, saved))
            check(reloads() == before + 1, "a restore tells hub_btstack", (before, reloads()))
            for section, label in (({"disable_sniff": "true"}, "a string"), ({"disable_sniff": 1}, "a number"),
                                   ('{"disable_sniff": "true"}', "a string in a section sent as text")):
                st, r = restore(hub, section)
                check(st == 400 and "disable_sniff" in json.dumps(r), "a restore refuses %s" % label, (st, r))
            check(json.load(open(path)) == {"disable_sniff": True}, "a refused restore changes nothing")
            # over the readers' limit as sent, stored in the Hub's own form
            st, r = restore(hub, {"disable_sniff": True, "note": "x" * 5000})
            st2, r2 = hub.http_get("/api/bt/settings")
            check(st == 200 and r2.get("disable_sniff") is True, "a 5 KB section still reads as sent", (st, r, r2))

        with HubHarness(port=PORT, env={"HARMONY_TEST_BTSTACK_GONE": "1"}) as hub:
            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": True})
            check(st == 200 and r == {"ok": True, "disable_sniff": True, "applied": False},
                  "saved, and hub_btstack did not take it: applied is false", (st, r))
            open(os.path.join(hub.data_dir, "bt_disabled.conf"), "w").close()
            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": True})
            check(st == 200 and r.get("applied") is True, "with Bluetooth off nothing is pending", (st, r))

        users = {
            "auth_enabled": True,
            "users": [
                {"username": "admin", "password": "adminpw1", "role": "admin"},
                {"username": "viewer", "password": "viewerpw", "role": "user"},
            ],
        }
        # not 127.0.0.1: a request from loopback may pass without an account
        with HubHarness(port=PORT_AUTH, host="127.0.0.2", extra_config_files={"users.json": users}) as hub:
            def auth(user, pw):
                return {"Authorization": "Basic " + base64.b64encode(("%s:%s" % (user, pw)).encode()).decode()}

            st, r = hub.http_get("/api/bt/settings", headers=auth("viewer", "viewerpw"))
            check(st == 403, "user role forbidden from GET /api/bt/settings", (st, r))

            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": True}, headers=auth("viewer", "viewerpw"))
            check(st == 403, "user role forbidden from POST /api/bt/settings", (st, r))

            st, r = hub.http_get("/api/bt/settings", headers=auth("admin", "adminpw1"))
            check(st == 200 and r.get("disable_sniff") is False,
                  "admin role may GET /api/bt/settings", (st, r))

            st, r = hub.http_post("/api/bt/settings", {"disable_sniff": True}, headers=auth("admin", "adminpw1"))
            check(st == 200 and r.get("disable_sniff") is True,
                  "admin role may POST /api/bt/settings", (st, r))
    except Exception as exc:
        print("  FAIL exception:", exc)
        return 1

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
