#!/usr/bin/env python3
"""POST /api/update-apply and /api/update-check on the test daemon (private mock root, port 9145).

- a second update-apply while one runs gets 409 "busy", and so does one while the services restart
  after an update; a run older than 30 minutes on the uptime clock (since= of the state file) does
  not block, and a clock step (SNTP) does not end a running one. Without since= (an older
  update.sh) the flag's date counts: older than 30 minutes or in the future does not block. The
  test build points the flag, state, log and uptime at temporary files (HARMONY_TEST_*) and never
  runs the updater;
- GET /api/update-status reports update_state from the state file update.sh writes (running,
  restarting with update_target while the old daemon still runs (also when the target is the
  running version: a repair; an older target is idle), failed with the first "[-]" line of the
  apply log as update_error; failed wins over a flag a killed run left behind), and
  /api/status "updating" agrees; a daemon start ends "restarting" and keeps "failed";
- each apply writes its own run id (run=, update_run) with state=running and passes it to update.sh
  (HARMONY_UPDATE_RUN); two applies at the same uptime get two ids, also without the kernel's
  random UUID;
- update-check with remote_version writes latest_version and update_available.flag only when
  they change: repeating the same check leaves both files untouched (flash writes);
- another major version is not installable online, its page is the project's release (never a
  URL from update_state.conf), and next_major= of the conf (VERSION_V4) is reported;
- needs_uboot_ng= of the conf keeps a release from an online install only while the Hub has no
  U-Boot-NG;
- POST /api/update-channel writes or removes the channel file, clears the stored latest version,
  and refuses any value but stable and beta.
"""

import os
import re
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, build_mock_lib  # noqa: E402

PORT = 9145


def state_run(path):
    """The run= id of the state file, or "" """
    try:
        with open(path) as f:
            for line in f:
                if line.startswith("run="):
                    return line[4:].strip()
    except OSError:
        pass
    return ""


def main():
    failures = []

    def check(cond, name, detail=""):
        print("  %s %s%s" % ("PASS" if cond else "FAIL", name, "" if cond or not detail else ": " + str(detail)))
        if not cond:
            failures.append(name)

    build_mock_lib()
    flag_dir = tempfile.mkdtemp(prefix="hub_updating_")
    flag = os.path.join(flag_dir, "hub_updating.flag")
    state = os.path.join(flag_dir, "hub_update.state")
    log = os.path.join(flag_dir, "update_apply.log")
    remote_ota = os.path.join(flag_dir, "remote_ota_active")
    uptime = os.path.join(flag_dir, "uptime")
    channel = os.path.join(flag_dir, "update_channel")
    conf = os.path.join(flag_dir, "update_state.conf")
    mtd = os.path.join(flag_dir, "mtd")
    env = {"HARMONY_TEST_UPDATING_FLAG": flag, "HARMONY_TEST_UPDATE_STATE": state, "HARMONY_TEST_UPDATE_LOG": log,
           "HARMONY_TEST_UPTIME_FILE": uptime, "HARMONY_TEST_UPDATE_CHANNEL": channel,
           "HARMONY_TEST_UPDATE_CONF": conf, "HARMONY_TEST_REMOTE_OTA_FLAG": remote_ota,
            "HARMONY_TEST_PROC_MTD": mtd}

    def write(path, text):
        with open(path, "w") as f:
            f.write(text)

    def age(path, secs):
        t = time.time() + secs
        os.utime(path, (t, t))

    try:
        write(uptime, "1000.50 0.0\n")
        with HubHarness(port=PORT, env=env) as hub:
            st, r = hub.http_get("/api/update-status")
            check(st == 200 and r.get("update_state") == "idle" and r.get("updating") is False,
                  "status before any update: idle", (st, r))
            write(remote_ota, "%d\n" % os.getpid())  # hub_rf updates a remote
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 409 and r.get("status") == "remote_updating" and not os.path.exists(flag),
                  "no apply while a remote is updated", (st, r))
            write(remote_ota, "99999999\n")  # above any pid: left by an hub_rf that is gone
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 200 and r.get("status") == "applying", "first apply starts, a left remote mark does not block", (st, r))
            check(not os.path.exists(remote_ota), "the left remote mark is removed")
            check(os.path.exists(flag), "the updating flag is set")
            with open(state) as f:
                text = f.read()
            check(re.match(r"^state=running\nrun=[0-9A-Za-z-]{1,40}\nsince=1000\n$", text) is not None,
                  "the apply records running with a run id on the uptime clock", text)
            run1 = state_run(state)
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_run") == run1, "update-status: update_run is the id in the state file", r)
            write(log, "[*] Starting software update from x...\n[*] Checking for unified Hub package\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "running" and r.get("updating") is True
                  and r.get("update_step") == "[*] Checking for unified Hub package",
                  "status while it runs: running, with the last log line", r)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 409 and r.get("status") == "busy", "a second apply while one runs: 409", (st, r))
            st, r = hub.http_get("/api/status")
            check(r.get("updating") is True, "/api/status says updating too", r)
            st, r = hub.http_post("/api/system-action", {"action": "reboot"})
            check(st == 409, "no reboot while an update runs", (st, r))
            # SNTP set the clock after the flag was written: the flag looks an hour old
            age(flag, -3600)
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "running", "a clock step does not end a running update", r)
            # 30 minutes on the uptime clock: a run that never ended
            write(uptime, "2801.00 0.0\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "idle" and r.get("updating") is False,
                  "running for more than 30 minutes of uptime: idle", r)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 200 and r.get("status") == "applying", "a run that never ended does not block", (st, r))
            run2 = state_run(state)
            check(run2 and run2 != run1, "each apply writes its own run id", (run1, run2))

            # an update.sh older than the state file: state=running without since, the flag's date
            write(state, "state=running\n")
            age(flag, -3600)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 200 and r.get("status") == "applying", "a flag older than 30 minutes does not block", (st, r))
            write(state, "state=running\n")
            age(flag, 3600)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 200 and r.get("status") == "applying",
                  "a flag dated in the future (clock set back) does not block", (st, r))
            os.unlink(flag)
            write(state, "state=running\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "idle" and r.get("updating") is False,
                  "running state without the flag: idle", r)

            # update.sh ended with an error: the first "[-]" line is the cause
            write(state, "state=failed\nsince=2801\n")
            write(log, "[*] Starting\n[-] Update refused: no valid release signature from x. Nothing was changed.\n"
                       "[-] The software update ended with exit code 1.\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "failed" and r.get("updating") is False
                  and r.get("update_error", "").startswith("[-] Update refused"), "failed with the first error line", r)
            # killed without its EXIT trap: a fresh flag stays, failed still wins
            write(flag, "")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "failed" and r.get("updating") is False, "failed wins over a left flag", r)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 200 and r.get("status") == "applying", "an apply after a failed one starts", (st, r))
            os.unlink(flag)

            # installed, services restarting: the flag is gone but the update is not over
            write(state, "state=restarting\nversion=99.0.0\nsince=2900\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "restarting" and r.get("updating") is True
                  and r.get("update_target") == "99.0.0", "restarting with the target version", r)
            st, r = hub.http_post("/api/update-apply", {})
            check(st == 409 and r.get("status") == "busy", "no apply while the services restart", (st, r))
            st, r = hub.http_post("/api/system-action", {"action": "reboot"})
            check(st == 409, "no reboot while the services restart", (st, r))
            # no daemon started for 10 minutes of uptime: the restart is over
            write(uptime, "3501.00 0.0\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "idle" and r.get("updating") is False,
                  "restarting older than 10 minutes: idle", r)
            write(uptime, "2950.00 0.0\n")
            st, r = hub.http_get("/api/status")
            check(r.get("updating") is True, "/api/status: updating while restarting", r)
            # whatever the target, a daemon that reads "restarting" is the old one (the new one
            # deletes the state at its start): an older target (back from a development build)
            # and the running version (a repair) are restarting too, until the 10-minute limit
            cur = hub.http_get("/api/update-status")[1].get("current_version")
            write(state, "state=restarting\nversion=0.0.1\n")
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "restarting" and r.get("update_target") == "0.0.1",
                  "an older target than the running version: still restarting", r)
            write(state, "state=restarting\nversion=%s\n" % cur)
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "restarting" and r.get("updating") is True and r.get("update_target") == cur,
                  "the running version as target (a repair): restarting", r)
            os.unlink(state)  # the restart is over: the checks below need an idle Hub
            for pth in (flag, log):
                if os.path.exists(pth):
                    os.unlink(pth)

            latest = os.path.join(hub.data_dir, "latest_version")
            avail = os.path.join(hub.data_dir, "update_available.flag")
            st, r = hub.http_post("/api/update-check", {"remote_version": "v99.0.0"})
            check(st == 200 and r.get("update_available") is True, "check with a newer version", (st, r))
            before = (os.stat(latest).st_mtime_ns, os.stat(avail).st_mtime_ns)
            time.sleep(0.05)
            hub.http_post("/api/update-check", {"remote_version": "v99.0.0"})
            after = (os.stat(latest).st_mtime_ns, os.stat(avail).st_mtime_ns)
            check(after == before, "the same check again writes nothing", (before, after))
            st, r = hub.http_post("/api/update-check", {"remote_version": "v0.0.1"})
            check(st == 200 and r.get("update_available") is False and not os.path.exists(avail),
                  "an older version clears the flag", (st, r))

            # the notice: another major version, the page built from the version, VERSION_V4
            write(conf, "remote_version=99.0.0\nota_installable=1\nrelease_url=https://example.org/x.zip\n")
            st, r = hub.http_post("/api/update-check", {"remote_version": "v99.0.0"})
            check(r.get("ota_installable") is False
                  and r.get("release_url") == "https://github.com/Harmony-NG/harmony-ng/releases/tag/v99.0.0"
                  and "release bundle" in r.get("message", ""), "another major version: release bundle only", r)
            write(conf, "remote_version=0.0.1\nota_installable=1\nnext_major=99.0.0\n")
            st, r = hub.http_post("/api/update-check", {"remote_version": "v0.0.1"})
            check(r.get("next_major_version") == "99.0.0" and "release bundle" in r.get("message", ""),
                  "next major version from VERSION_V4", r)
            st, r = hub.http_get("/api/update-status")
            check(r.get("next_major_version") == "99.0.0" and r.get("channel") == "stable", "status: next major", r)

            # a new Linux system on a Hub without U-Boot-NG; once it has it, the release installs
            check(r.get("uboot_ng") is None and r.get("needs_uboot_ng") is False, "no Hub on 6.18: uboot_ng null", r)
            ver = "%s.99.0" % cur.split(".")[0]
            write(conf, "remote_version=%s\nota_installable=0\nneeds_uboot_ng=1\n" % ver)
            write(mtd, 'mtd0: 000f0000 00010000 "kernel"\n')
            st, r = hub.http_post("/api/update-check", {"remote_version": ver})
            check(r.get("uboot_ng") is False and r.get("needs_uboot_ng") is True and r.get("ota_installable") is False
                  and "U-Boot-NG" in r.get("message", ""), "a new system waits for U-Boot-NG", r)
            write(mtd, 'mtd0: 00050000 00010000 "u-boot-ng"\n')
            st, r = hub.http_get("/api/update-status")
            check(r.get("uboot_ng") is True and r.get("needs_uboot_ng") is False and r.get("ota_installable") is True,
                  "U-Boot-NG installed since the check: the release installs", r)
            hub.http_post("/api/update-check", {"remote_version": "v0.0.1"})

            # the update channel
            st, r = hub.http_post("/api/update-channel", {"channel": "beta"})
            check(st == 200 and r.get("channel") == "beta" and os.path.exists(channel)
                  and not os.path.exists(latest), "beta: channel file written, latest version cleared", (st, r))
            st, r = hub.http_get("/api/update-status")
            check(r.get("channel") == "beta", "status: beta", r)
            st, r = hub.http_post("/api/update-channel", {"channel": "../x"})
            check(st == 400 and os.path.exists(channel), "another value: 400, nothing changed", (st, r))
            st, r = hub.http_post("/api/update-channel", {"channel": "stable"})
            check(st == 200 and r.get("channel") == "stable" and not os.path.exists(channel),
                  "stable: channel file removed", (st, r))

        # The daemon that starts is the restart: "restarting" ends even when the version installed
        # is not the one it runs (a deploy of an older build, a manifest above the binary)
        write(state, "state=restarting\nversion=99.0.0\n")
        with HubHarness(port=PORT, env=env) as hub:
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "idle" and r.get("updating") is False and not os.path.exists(state),
                  "a daemon start ends restarting", r)
        write(state, "state=failed\n")
        with HubHarness(port=PORT, env=env) as hub:
            st, r = hub.http_get("/api/update-status")
            check(r.get("update_state") == "failed", "a daemon start keeps failed", r)

        # The run id goes to update.sh with the command (HARMONY_UPDATE_RUN), and two applies at
        # the same uptime differ, also without the kernel's random UUID (the fallback)
        daemon_log = os.path.join(flag_dir, "daemon.log")
        for source, how in (("", "kernel UUID"), (os.path.join(flag_dir, "no_uuid"), "fallback")):
            runs = []
            write(uptime, "1500.25 0.0\n")
            with HubHarness(port=PORT, env=dict(env, HARMONY_TEST_UPDATE_RUN_SOURCE=source), log_path=daemon_log) as hub:
                for _ in range(2):
                    write(state, "state=failed\nsince=1500\n")
                    if os.path.exists(flag):
                        os.unlink(flag)
                    st, r = hub.http_post("/api/update-apply", {})
                    runs.append(state_run(state))
                time.sleep(0.2)
            with open(daemon_log) as f:
                cmds = [ln for ln in f if "update-apply (test build, not run)" in ln]
            check(all(runs) and runs[0] != runs[1], "%s: two applies at the same uptime get two ids" % how, runs)
            check(all(x.count("-") == (2 if source else 4) for x in runs), "%s: the id has its form" % how, runs)
            check(len(cmds) == 2 and all("HARMONY_UPDATE_RUN=%s /data/harmony/update.sh apply" % rid in c
                                         for rid, c in zip(runs, cmds)),
                  "%s: the command passes the id to update.sh" % how, cmds)
    finally:
        for pth in (flag, state, log, uptime, channel, conf, remote_ota, mtd, os.path.join(flag_dir, "daemon.log")):
            if os.path.exists(pth):
                os.unlink(pth)
        os.rmdir(flag_dir)

    if failures:
        print("update API: %d FAILED" % len(failures))
        return 1
    print("all update API checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
