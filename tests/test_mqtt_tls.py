#!/usr/bin/env python3
"""
MQTT over TLS (payload/source/mqtt_tls.c, hub_fetch --tunnel) with hub_daemon_test and the mock
broker behind Python's TLS:

- POST /api/mqtt-save takes tls, tlsVerify and tlsCa, and refuses what cannot work;
- the Hub connects to a broker whose certificate comes from the user's own CA, commands and large
  retained topics pass, "offline" goes out when MQTT is turned off;
- a certificate that is not trusted, names another host, or a port without TLS: the code is in
  GET /api/mqtt-status and in the mqtt_status event, and the broker never gets a CONNECT;
- with TLS on, nothing readable leaves the Hub: not the user name, not the password;
- a broker that accepts and stays silent does not hold up the Hub, which does not try faster;
- no tunnel process is left behind, and the password is in no answer and no log.
"""

import json
import os
import shutil
import socket
import ssl
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness, WsClient  # noqa: E402
from mock_mqtt import MockBroker  # noqa: E402
from test_tls_fetch import make_ca, make_leaf  # noqa: E402

PORT = 9761
BASE = "harmony/hub"
USER, PASSWORD = "hub-user", "s3cret-broker-pass"
failed = 0


def check(cond, name, detail=""):
    global failed
    print("  %s %s%s" % ("PASS" if cond else "FAIL", name, "" if cond else " %s" % (detail,)))
    if not cond:
        failed += 1


def wait_for(fn, timeout=30.0):
    deadline = time.monotonic() + timeout
    while True:
        value = fn()
        if value or time.monotonic() > deadline:
            return value
        time.sleep(0.05)


class Recorder:
    """A port without TLS: keeps the bytes of every connection, closes it (or stays silent)"""

    def __init__(self, silent=False):
        self.got, self.silent, self.open = [], silent, []
        self.sock = socket.create_server(("127.0.0.1", 0))
        self.port = self.sock.getsockname()[1]
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        while True:
            try:
                c, _ = self.sock.accept()
                c.settimeout(3)
                self.got.append(c.recv(4096))
            except OSError:
                return
            if self.silent:
                self.open.append(c)
            else:
                c.close()


def tls_context(cert):
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(*cert)
    return ctx


def tunnels(hub):
    """The hub_fetch --tunnel processes of this daemon (its mock root is in their environment)"""
    out = []
    for pid in filter(str.isdigit, os.listdir("/proc")):
        try:
            with open("/proc/%s/cmdline" % pid, "rb") as f, open("/proc/%s/environ" % pid, "rb") as e:
                if b"--tunnel" in f.read() and hub.mock_dir.encode() in e.read():
                    out.append(int(pid))
        except OSError:
            pass
    return out


def main():
    d = tempfile.mkdtemp(prefix="mqtt_tls_")
    log = os.path.join(d, "hub.log")
    make_ca(d, "ca")
    make_ca(d, "other_ca")
    with open(os.path.join(d, "ca.pem")) as f:
        ca = f.read()
    with open(os.path.join(d, "other_ca.pem")) as f:
        other_ca = f.read()
    good = make_leaf(d, "ca", "good", "broker", "IP:127.0.0.1")
    wrong = make_leaf(d, "ca", "wrong", "other.lan")
    broker = MockBroker(tls=tls_context(good))
    misnamed = MockBroker(tls=tls_context(wrong))
    plain, silent = Recorder(), Recorder(silent=True)
    start = {"enabled": True, "host": "127.0.0.1", "port": broker.port, "username": USER, "password": PASSWORD,
             "baseTopic": BASE, "clientId": "tls-test", "tls": True, "tlsVerify": "ca", "tlsCa": ca}
    try:
        with HubHarness(port=PORT, env={"HARMONY_MQTT_LIVE": "1"}, extra_data_files={"mqtt.json": start, "cacert.pem": other_ca},
                        log_path=log) as hub:
            def save(**kw):
                return hub.http_post("/api/mqtt-save", kw)

            def status():
                return hub.http_get("/api/mqtt-status")[1]

            def error_is(code):
                return wait_for(lambda: status().get("error") == code)

            print("[-] A broker with a certificate from the user's own CA")
            check(broker.wait_hub_ready(0), "connected, subscribed, online")
            st = wait_for(lambda: status() if status()["connected"] else None) or status()
            check(st["tls"] is True and "error" not in st, "mqtt-status says tls and no error", st)
            check(st["config"].get("tlsCa") == ca and "password" not in st["config"], "the CA is shown, the password is not")
            check(wait_for(lambda: BASE + "/inventory/index" in broker.retained), "the inventory is published")
            m = broker.event_mark()
            broker.deliver(BASE + "/cmd", json.dumps({"action": "get_snapshot", "id": "big"}).encode(), False, 0)

            def reply():
                return [e for e in broker.since_events(m) if e[1] == "publish" and e[3] == BASE + "/cmd/response"]
            check(wait_for(reply), "a command is answered")
            check(len(tunnels(hub)) == 1, "one tunnel process", tunnels(hub))

            print("[-] Turned off: offline goes out, the process ends")
            save(enabled=False)
            check(wait_for(lambda: broker.retained.get(BASE + "/status") == b"offline"), "offline is published")
            check(wait_for(lambda: not tunnels(hub)), "no tunnel process", tunnels(hub))
            check(status()["tls"] is False, "tls is false while MQTT is off")

            print("[-] Refused certificates")
            ws = WsClient("127.0.0.1", PORT)
            connects = len(broker.connects)
            save(enabled=True, tlsCa=other_ca)
            check(error_is("cert_untrusted"), "another CA: cert_untrusted", status())

            def pushed():
                f = ws.recv_json(timeout=2)
                return f and f.get("type") == "mqtt_status" and f.get("error") == "cert_untrusted" and f
            f = wait_for(pushed)
            check(f and f["connected"] is False and f["tls"] is True and f.get("errorMessage"), "pushed as mqtt_status", f)
            ws.close()
            save(tlsVerify="verify")
            check(error_is("cert_untrusted"), "not from the Hub's CA bundle: cert_untrusted", status())
            check(len(broker.connects) == connects, "the broker got no CONNECT")
            save(tlsVerify="ca", tlsCa=ca, port=misnamed.port)
            check(error_is("cert_name"), "a certificate for another host: cert_name", status())
            check(not misnamed.connects, "that broker got no CONNECT")

            print("[-] A port without TLS: nothing readable is sent")
            save(port=plain.port)
            check(error_is("not_tls"), "not_tls", status())
            check(plain.got and all(b[:1] == b"\x16" and b"MQTT" not in b and USER.encode() not in b and
                                    PASSWORD.encode() not in b for b in plain.got), "only a TLS hello went out", plain.got)
            with socket.socket() as s:
                s.bind(("127.0.0.1", 0))
                save(port=s.getsockname()[1])
                check(error_is("refused"), "a closed port: refused", status())

            print("[-] A broker that accepts and stays silent")
            save(port=silent.port)
            check(wait_for(lambda: silent.got), "the Hub connects")
            slow = 0.0
            for _ in range(20):
                t = time.monotonic()
                hub.http_get("/health")
                slow = max(slow, time.monotonic() - t)
                time.sleep(0.05)
            check(slow < 3.0, "the Hub answers meanwhile", slow)
            check(error_is("not_tls"), "it gives up: not_tls", status())
            check(len(silent.got) <= 2, "one attempt at a time", len(silent.got))

            print("[-] No check, then the certificate in the Hub's bundle")
            save(port=misnamed.port, tlsVerify="insecure")
            check(misnamed.wait_hub_ready(0), "insecure connects to any certificate")
            check(tunnels(hub), "over TLS")

            print("[-] What a save refuses")
            before = status()["config"]
            with open(good[1]) as k:
                key = k.read()
            for name, body in (("an unknown check", {"tlsVerify": "maybe"}), ("no PEM", {"tlsCa": "hello"}),
                               ("a private key", {"tlsCa": ca + key}), ("ca without a certificate", {"tlsVerify": "ca", "tlsCa": ""}),
                               ("too long", {"tlsCa": ca + "\n" * 16384})):
                code, r = save(**body)
                check(code == 400, name + ": 400", (code, r))
            check(status()["config"] == before, "nothing of it is stored")

            print("[-] The daemon killed: its tunnel ends")
            hub.restart(while_down=lambda: check(wait_for(lambda: not tunnels(hub)), "no tunnel process", tunnels(hub)))
            code, st = save(tls=False)
            check(code == 200 and wait_for(lambda: status()["tls"] is False), "TLS off again", st)
        with open(log, errors="replace") as f:
            check(PASSWORD not in f.read(), "the password is in no log")
    finally:
        shutil.rmtree(d, ignore_errors=True)
    print("mqtt tls: %s" % ("PASS" if not failed else "%d FAILED" % failed))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
