#!/usr/bin/env python3
"""GET /api/limits, the storage tiers, and a restore over a limit: a Hub restores its own backup
in full, whatever number it has, and says what it does not use. POST /import?dry_run=1 answers
as the real import would, and writes nothing."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402

PORT = 8917
DELAY = {"type": "Delay", "delay": 1}


def activities(count, steps=1):
    return {"activities": [{"id": str(i), "name": f"Activity {i}", "type": "Generic", "order": i, "deviceIds": [],
                            "startSequence": [DELAY] * steps, "stopSequence": []} for i in range(1, count + 1)]}


def devices(count, **more):
    return {"devices": [dict({"id": str(i), "name": f"Device {i}", "commands": []}, **more) for i in range(1, count + 1)]}


def post(hub, target, payload, dry=False):
    return hub.http_post("/import" + ("?dry_run=1" if dry else ""), {"target": target, "payload": payload})


def both(hub, target, payload, status):
    """The dry run and the real import agree; returns the answer of the real one."""
    st, dry = post(hub, target, payload, dry=True)
    assert st == 200 and dry["dry_run"] is True, (st, dry)
    st, body = post(hub, target, payload)
    assert st == status, (st, body)
    assert dry["fit"] is (status == 200), (dry, body)
    if status == 200:
        assert dry["warnings"] == body.get("warnings", []), (dry, body)
    else:
        assert dry["error"] == body["error"], (dry, body)
    return body


def main():
    # flash (1 GiB or less)
    with HubHarness(port=PORT, env={"HARMONY_STORAGE_TOTAL_BYTES": str(10 * 1024 * 1024)}) as hub:
        st, body = hub.http_get("/api/limits")
        assert st == 200 and body["ok"] and body["storage_large"] is False, (st, body)
        eff = body["effective"]
        assert (eff["max_activities"], eff["rf_max_activities"]) == (32, 32), eff
        assert eff["custom_icon_max_bytes"] == 16384 and eff["config_file_max_bytes"] == 1000000, eff
        for name, value in (("custom_icon_max_bytes", 32768), ("custom_icon_max_count", 512)):
            st, body = hub.http_post("/api/settings", {name: value})
            assert st == 400, (name, st, body)

        # a dry run writes nothing
        st, body = post(hub, "bundle", {"activities": activities(3)}, dry=True)
        assert st == 200 and body["fit"] is True, (st, body)
        assert len(hub.http_get("/api/activities")[1]["activities"]) != 3

        # over the limits: everything is kept, and the answer says what is not used
        big = {"activities": activities(40), "devices": devices(100),
               "settings": {"custom_icon_max_bytes": 65536, "custom_icon_max_count": 512}}
        body = both(hub, "bundle", big, 200)
        text = "\n".join(body["warnings"])
        for part in ("40 activities: the Hub runs the steps of the first 32", "a remote lists at most 32",
                     "100 devices", "custom_icon_max_bytes is 65536: this Hub uses 16384",
                     "custom_icon_max_count is 512: this Hub uses 128"):
            assert part in text, (part, text)
        st, export = hub.http_get("/export/bundle")
        assert len(export["activities"]["activities"]) == 40 and len(export["devices"]["devices"]) == 100
        both(hub, "bundle", export, 200)  # its own backup
        both(hub, "activities", activities(40), 200)

        # a plain sequence of more than 64 steps: restored and started with the first 64, refused when saved
        body = both(hub, "activities", activities(1, steps=70), 200)
        assert body["warnings"] == ["Activity 1: startSequence has 70 steps, the first 64 are sent"], body
        st, export = hub.http_get("/export/bundle")
        assert len(export["activities"]["activities"][0]["startSequence"]) == 70
        both(hub, "bundle", export, 200)
        st, body = hub.http_post("/api/activity-start", {"id": "1"})
        assert st == 200, (st, body)
        act = dict(activities(1, steps=65)["activities"][0])
        st, body = hub.http_post("/api/activity-save", act)
        assert st == 400 and "more than 64 steps" in str(body), (st, body)
        act["startSequence"] = act["startSequence"][:64]
        st, body = hub.http_post("/api/activity-save", act)
        assert st == 200, (st, body)

        # what an import refuses, a dry run refuses: found under the lock (inputs), and a size
        body = both(hub, "bundle", {"devices": devices(1, inputs=[{"name": ""}])}, 400)
        assert "inputs" in body["error"], body
        body = both(hub, "bundle", {"settings": {"x": "y" * 70000}}, 413)
        assert "would take 64 KB or more" in body["error"], body
        body = both(hub, "remote_slot1_map", {"activities": {"1": {"x": "y" * 300000}}}, 413)
        assert "would take 256 KB or more" in body["error"], body

    # over 1 GiB: more, but not what no reader takes: the maps and the icon size stay
    with HubHarness(port=PORT, env={"HARMONY_STORAGE_TOTAL_BYTES": str(16 * 1024 ** 3)}) as hub:
        st, body = hub.http_get("/api/limits")
        eff = body["effective"]
        assert st == 200 and body["storage_large"] is True, (st, body)
        assert (eff["custom_icon_max_count"], eff["custom_icon_max_bytes"]) == (2048, 16384), eff
        assert eff["config_file_max_bytes"] == 4000000 and eff["remote_map_file_max"] == 262144, eff
        both(hub, "remote_slot1_map", {"activities": {"1": {"x": "y" * 300000}}}, 413)
        both(hub, "remote_slot1_map", {"activities": {"1": {"x": "y" * 250000}}}, 200)
        st, _ = hub.http_get("/api/rf-mapping?slot=1")
        assert st == 200, st
        assert hub.http_post("/api/settings", {"custom_icon_max_bytes": 32768})[0] == 400
        st, body = hub.http_post("/api/settings", {"custom_icon_max_count": 512})
        assert st == 200 and body["custom_icon_max_count"] == 512, (st, body)

    print("[+] test_migration_limits.py: all checks passed")


if __name__ == "__main__":
    main()
