#!/usr/bin/env python3
"""What the update check found, for clients that do not poll, and the setting of the Hub's own
check (port 9158).

- the setting auto_update_check: true by default in GET /api/settings, stored by POST
  /api/settings (settings.json), read back;
- GET /api/update-status and the hub object (WebSocket snapshot "hub") carry update_available,
  remote_version and last_check (null until a check got an answer since the Hub started);
- a check records its time in RAM (the last-check file, never the flash): last_check in
  GET /api/update-status, pushed in an update_state event;
- a new latest version found by a check pushes an update_state event with update_available and
  remote_version, as an install state does;
- a channel change forgets last_check (null), keeping the time of the last try;
- a channel change while a check runs answers at once; the check drops what it found for the old
  channel and answers for the new one;
- a check whose source was not read answers 502, ok false, status "source_unread" and update.sh's
  error, over the WebSocket too; last_check stays, and the next good check answers 200 again;
- a check while the last install failed (issue #917) leaves it failed: it starts no install,
  writes no updating flag and no apply log.

The test build never runs the updater: a script of this test stands in for update.sh check, and the
check reads the stored result (latest_version).
The scheduling itself is tests/test_ota_autocheck.c.
"""

import json
import os
import shutil
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, WsClient, build_mock_lib  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 9158
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, str(detail)[:400]))


def write(path, text):
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        f.write(text)
    os.replace(tmp, path)


def ws_until(ws, pred, seconds):
    deadline = time.time() + seconds
    while time.time() < deadline:
        try:
            m = ws.recv_json(timeout=max(0.1, deadline - time.time()))
        except Exception:
            continue
        if m and pred(m):
            return m
    return None


def main():
    build_mock_lib()
    tmp = tempfile.mkdtemp(prefix="hub_autocheck_")
    last_check = os.path.join(tmp, "update_last_check")
    state = os.path.join(tmp, "hub_update.state")
    flag = os.path.join(tmp, "hub_updating.flag")
    log = os.path.join(tmp, "update_apply.log")
    check_sh = os.path.join(tmp, "check.sh")
    write(check_sh, "exit 0\n")
    env = {"HARMONY_TEST_LAST_CHECK": last_check, "HARMONY_TEST_UPDATE_STATE": state,
           "HARMONY_TEST_UPDATING_FLAG": flag, "HARMONY_TEST_UPDATE_LOG": log,
           "HARMONY_TEST_UPDATE_CHECK_LOG": os.path.join(tmp, "update_check.log"),
           "HARMONY_TEST_UPDATE_CHECK_CMD": "sh " + check_sh,
           "HARMONY_TEST_UPTIME_FILE": os.path.join(tmp, "uptime"),
           "HARMONY_TEST_UPDATE_CHANNEL": os.path.join(tmp, "update_channel"),
           "HARMONY_TEST_UPDATE_CONF": os.path.join(tmp, "update_state.conf")}
    write(env["HARMONY_TEST_UPTIME_FILE"], "1000.50 0.0\n")
    try:
        with HubHarness(port=PORT, env=env) as hub:
            print("[1] The setting")
            st, s = hub.http_get("/api/settings")
            check(st == 200 and s.get("auto_update_check") is True, "auto_update_check is on by default", s)
            st, s = hub.http_post("/api/settings", {"auto_update_check": False})
            check(st == 200 and s.get("auto_update_check") is False, "turned off: the reply says so", s)
            with open(os.path.join(hub.data_dir, "config", "settings.json")) as f:
                check(json.load(f).get("auto_update_check") is False, "stored in settings.json")
            st, s = hub.http_get("/api/settings")
            check(s.get("auto_update_check") is False, "read back off", s)
            st, s = hub.http_post("/api/settings", {"hub_name": "Kitchen"})
            check(s.get("auto_update_check") is False, "another setting leaves it as it is", s)
            hub.http_post("/api/settings", {"auto_update_check": True})

            print("[2] Before any check")
            st, u = hub.http_get("/api/update-status")
            check(st == 200 and u.get("last_check", 0) is None and u.get("update_available") is False,
                  "update-status: last_check null, nothing offered", u)
            ws = WsClient("127.0.0.1", PORT)
            snap = ws_until(ws, lambda m: m.get("type") == "snapshot", 5) or {}
            h = snap.get("hub", {})
            check(h.get("update_available") is False and "remote_version" in h and h.get("last_check", 0) is None,
                  "snapshot hub: update_available, remote_version, last_check null", h)

            print("[3] A check records its time in RAM and pushes it")
            before = int(time.time())
            st, c = hub.http_post("/api/update-check", {})
            check(st == 200 and c.get("ok") is True, "the check answers", c)
            st, u = hub.http_get("/api/update-status")
            lc = u.get("last_check")
            check(isinstance(lc, (int, float)) and before - 1 <= lc <= time.time() + 1, "update-status: last_check now", u)
            with open(last_check) as f:
                rec = f.read()
            check("try_up=1000\n" in rec and ("ok_at=%d\n" % lc) in rec, "the record: uptime and time of the check", rec)
            ev = ws_until(ws, lambda m: m.get("type") == "update_state" and m.get("last_check") == lc, 5)
            check(ev is not None and ev.get("update_state") == "idle", "pushed: update_state event with last_check", ev)
            check(not os.path.exists(os.path.join(hub.data_dir, "update_last_check")), "nothing on the flash for it")

            # state_watch reads the record every second: a reader that opened it before a check still
            # reads it whole, because a check replaces the file and never cuts it
            with open(last_check) as held:
                write(env["HARMONY_TEST_UPTIME_FILE"], "2000.50 0.0\n")
                hub.http_post("/api/update-check", {})
                check(held.read() == rec, "a check replaces the record, never rewrites it in place")
            with open(last_check) as f:
                check("try_up=2000\n" in f.read(), "the new record is in place")
            check(sorted(n for n in os.listdir(tmp) if n.startswith("update_last_check")) == ["update_last_check"],
                  "no temporary file left", os.listdir(tmp))
            write(env["HARMONY_TEST_UPTIME_FILE"], "1000.50 0.0\n")
            hub.http_post("/api/update-check", {})

            print("[4] A new release found is pushed")
            write(os.path.join(hub.data_dir, "latest_version"), "99.0.0\n")
            ev = ws_until(ws, lambda m: m.get("type") == "update_state" and m.get("update_available") is True, 5)
            check(ev is not None and ev.get("remote_version") == "99.0.0", "pushed: update_available and remote_version", ev)
            st, u = hub.http_get("/api/update-status")
            check(u.get("update_available") is True and u.get("remote_version") == "99.0.0", "update-status agrees", u)

            print("[4b] A source that was not read is no answer")
            last = u.get("last_check")
            why = "Could not fetch remote version from https://example.invalid/ota"
            write(check_sh, "echo 'hub_fetch: https://example.invalid/ota/VERSION: timeout' >&2\n"
                            "echo '%s'\nexit 1\n" % json.dumps({"ok": False, "error": why}))
            time.sleep(1.1)  # last_check counts seconds
            st, c = hub.http_post("/api/update-check", {})
            check(st == 502 and c.get("ok") is False and c.get("status") == "source_unread" and c.get("error") == why
                  and c.get("message") == why, "502 with update.sh's error, never up to date", (st, c))
            check(c.get("remote_version") == "99.0.0" and c.get("update_available") is True,
                  "it still carries what the last good check found", c)
            st, u = hub.http_get("/api/update-status")
            check(u.get("last_check") == last, "last_check stays", u)
            ws.send_json({"action": "update_check", "msgId": 7})
            a = ws_until(ws, lambda m: m.get("type") == "ack" and m.get("msgId") == 7, 5) or {}
            check(a.get("ok") is False and a.get("code") == 502 and a.get("error") == why
                  and a.get("status") == "source_unread", "the WebSocket ack says so too", a)
            write(check_sh, "".join("echo '%s'\n" % json.dumps({"ok": False, "error": e}) for e in ("first", "second"))
                            + "exit 1\n")
            st, c = hub.http_post("/api/update-check", {})
            check(st == 502 and c.get("error") == "second", "two errors: the last one", (st, c))
            write(check_sh, "echo '%s'\nexit 1\n" % json.dumps({"ok": True, "error": "no error line"}))
            st, c = hub.http_post("/api/update-check", {})
            check(st == 502 and c.get("error") == "The update source could not be read", "a line with ok true is no error", (st, c))
            write(check_sh, "echo 'update.sh: killed'\nexit 137\n")
            st, c = hub.http_post("/api/update-check", {})
            check(st == 502 and c.get("ok") is False and c.get("error") == "The update source could not be read",
                  "a script that ended without a reason: 502 with a general one", (st, c))
            write(check_sh, "echo 'hub_fetch: https://example.invalid/ota/v2/VERSION: HTTP 404' >&2\n"
                            "echo '%s'\n" % json.dumps({"ok": True, "remote_version": "99.0.0"}))
            st, c = hub.http_post("/api/update-check", {})
            check(st == 200 and c.get("ok") is True and "status" not in c and "error" not in c, "a good check: 200 again", (st, c))
            st, u = hub.http_get("/api/update-status")
            check(u.get("last_check", 0) > last, "last_check moves again", u)

            print("[5] A channel change forgets the last check")
            st, r = hub.http_post("/api/update-channel", {"channel": "beta"})
            check(st == 200, "channel set to beta", r)
            st, u = hub.http_get("/api/update-status")
            check(u.get("last_check", 0) is None and u.get("update_available") is False,
                  "update-status: last_check null, nothing offered", u)
            with open(last_check) as f:
                check("try_up=1000\n" in f.read(), "the hour since the last check still counts")

            print("[5b] A channel change while a check runs")
            # stands in for update.sh check: reads the channel, waits until the change was answered (8 s
            # at most: then it leaves "held"), writes what it found
            channel_file, conf, runs = env["HARMONY_TEST_UPDATE_CHANNEL"], env["HARMONY_TEST_UPDATE_CONF"], os.path.join(tmp, "runs")
            go, held = os.path.join(tmp, "go"), os.path.join(tmp, "held")
            latest = os.path.join(hub.data_dir, "latest_version")
            write(check_sh, 'ch=$(cat "%s" 2>/dev/null || echo stable)\necho $ch >> "%s"\nn=0\n'
                            'while [ ! -e "%s" ]; do sleep 0.1; n=$((n+1)); [ $n -lt 80 ] || { : > "%s"; break; }; done\n'
                            '[ $ch = beta ] && v=99.0.0 || v=98.0.0\necho $v > "%s"\n'
                            'printf "remote_version=%%s\\nsource=%%s\\n" $v $ch > "%s"\n' % (channel_file, runs, go, held, latest, conf))
            got = {}
            t = threading.Thread(target=lambda: got.update(zip(("st", "c"), hub.http_post("/api/update-check", {}))))
            t.start()
            check(wait_for(lambda: os.path.exists(runs), 10), "the check runs")
            st, r = hub.http_post("/api/update-channel", {"channel": "stable"}, timeout=20)
            check(st == 200 and not os.path.exists(held), "the change does not wait for the check", (st, r))
            write(go, "")
            t.join(20)
            c = got.get("c", {})
            check(got.get("st") == 200 and (c.get("remote_version"), c.get("channel")) == ("98.0.0", "stable"),
                  "the check answers for the new channel", got)
            with open(runs) as f:
                check(f.read().split() == ["beta", "stable"], "checked again, once")
            with open(conf) as f:
                check("source=stable" in f.read(), "the source kept is the new channel's")
            st, u = hub.http_get("/api/update-status")
            check(u.get("remote_version") == "98.0.0" and u.get("last_check"), "update-status: the new channel's release", u)
            # changed during every try: given up, and nothing of any channel stays
            write(check_sh, 'ch=$(cat "%s" 2>/dev/null || echo stable)\necho $ch >> "%s"\necho 97.0.0 > "%s"\n'
                            '[ $ch = beta ] && rm "%s" || echo beta > "%s"\n' % (channel_file, runs, latest, channel_file, channel_file))
            st, c = hub.http_post("/api/update-check", {})
            check(st == 502 and c.get("status") == "source_unread" and "channel was changed" in c.get("error", ""),
                  "changed again and again: 502", (st, c))
            with open(runs) as f:
                check(len(f.read().split()) == 5, "three tries, no more")
            check(not os.path.exists(latest), "no version kept")
            st, u = hub.http_get("/api/update-status")
            check(u.get("last_check", 0) is None and u.get("update_available") is False, "nothing offered, last_check null", u)
            write(check_sh, "exit 0\n")
            st, c = hub.http_post("/api/update-check", {})
            check(st == 200, "the next check works", (st, c))

            print("[6] A check after a failed install starts nothing")
            write(state, "state=failed\nrun=run-917\nsince=900\n")
            write(log, "[-] Not enough room on /data\n")
            ws_until(ws, lambda m: m.get("type") == "update_state" and m.get("update_state") == "failed", 5)
            st, c = hub.http_post("/api/update-check", {})
            time.sleep(1.5)
            st, u = hub.http_get("/api/update-status")
            check(u.get("update_state") == "failed" and u.get("update_run") == "run-917" and u.get("updating") is False,
                  "still failed, same run, not updating", u)
            check(not os.path.exists(flag), "no updating flag written")
            with open(log) as f:
                check(f.read() == "[-] Not enough room on /data\n", "the apply log untouched")
            ws.close()
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("[+] all passed" if not failed else "[-] %d failed" % failed)
    sys.exit(1 if failed else 0)


if __name__ == "__main__":
    main()
