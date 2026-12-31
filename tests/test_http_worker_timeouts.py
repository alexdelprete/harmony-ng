#!/usr/bin/env python3
"""
HTTP worker time limits: clients that send their request one byte a second must not
keep the 8 worker slots. Four connections trickle their headers and four trickle a body;
while they hold every slot the Hub answers 503, but the header ones are closed after the
header deadline (10 s) and the body ones after the body deadline (20 s), so /health answers
again although the clients keep sending.
"""

import os
import socket
import sys
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from hub_harness import HubHarness  # noqa: E402
from wait_helpers import wait_for  # noqa: E402

PORT = 8901
failed = 0


def check(cond, name, detail=""):
    global failed
    if cond:
        print("  PASS %s" % name)
    else:
        failed += 1
        print("  FAIL %s %s" % (name, detail))


def health_status(port):
    """Status code of GET /health on a fresh connection (0 when no answer)"""
    try:
        s = socket.create_connection(("127.0.0.1", port), timeout=3)
        s.sendall(b"GET /health HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n")
        data = s.recv(64)
        s.close()
        parts = data.split(b" ", 2)
        return int(parts[1]) if len(parts) > 1 else 0
    except (OSError, ValueError):
        return 0


class Trickler:
    """One connection that sends `first` at once, then one byte of `rest` every second (the Hub
    closes one that sends nothing for 5 s)"""

    def __init__(self, port, first, rest):
        self.opened_at = time.monotonic()
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=3)
        self.sock.sendall(first)
        self.sock.settimeout(0)
        self.rest = rest
        self.pos = 0
        self.next_byte = self.opened_at + 1.0
        self.held_s = None   # from its start until the Hub closed it

    def step(self):
        """Looks whether the Hub closed it, and sends the next byte when it is time"""
        if self.held_s is not None:
            return
        try:
            try:
                self.sock.recv(4096)
                # closed, or answered (what arrived by the deadline) and then closed
                self.held_s = time.monotonic() - self.opened_at
                return
            except BlockingIOError:
                pass
            if time.monotonic() >= self.next_byte:
                self.next_byte = time.monotonic() + 1.0
                self.sock.send(self.rest[self.pos % len(self.rest):self.pos % len(self.rest) + 1])
                self.pos += 1
        except OSError:
            self.held_s = time.monotonic() - self.opened_at


def slow_header():
    return Trickler(PORT, b"G", b"ET /health HTTP/1.1\r\nX-Slow: " + b"a" * 200)


def slow_body():
    return Trickler(PORT, b"POST /no-such-route HTTP/1.1\r\nHost: x\r\nContent-Length: 4000\r\n\r\n", b"b" * 4000)


def hold_every_worker():
    """4 connections that trickle their headers and 4 that trickle a body, once each has a worker and
    the Hub answers 503. The worker of an earlier request can still be ending when they come, and the
    Hub then refuses one of them: another takes its place."""
    kinds = [slow_header] * 4 + [slow_body] * 4
    clients = [k() for k in kinds]
    for _ in range(40):
        time.sleep(0.2)
        busy = health_status(PORT) == 503
        for c in clients:
            c.step()   # one that was refused has its answer: it came before the /health above
        refused = [i for i, c in enumerate(clients) if c.held_s is not None]
        if busy and not refused:
            return clients[:4], clients[4:]
        for i in refused[:1]:
            clients[i].sock.close()
            clients[i] = kinds[i]()
    for c in clients:
        c.sock.close()
    return None


def main():
    print("[-] HTTP worker time limits (headers 10 s, body 20 s)")
    with HubHarness(port=PORT):
        check(wait_for(lambda: health_status(PORT) == 200), "/health answers before the slow clients")
        held = hold_every_worker()
        check(held, "the 8 slow clients hold every worker (503)")
        if held:
            hdr, body = held
            stop = threading.Event()

            def pump():
                while not stop.wait(0.05):
                    for c in hdr + body:
                        c.step()

            th = threading.Thread(target=pump, daemon=True)
            th.start()
            try:
                wait_for(lambda: all(c.held_s for c in hdr), 25)
                waiting = [c for c in body if c.held_s is None]
                check(all(c.held_s and 10.0 <= c.held_s < 18.0 for c in hdr),
                      "the header tricklers were closed after the header deadline", str([c.held_s for c in hdr]))
                check(len(waiting) == 4, "the body tricklers were not", str([c.held_s for c in body]))
                check(wait_for(lambda: health_status(PORT) == 200), "/health answers again after the header deadline")
                wait_for(lambda: all(c.held_s for c in body), 30)
                check(all(c.held_s and c.held_s >= 20.0 for c in body), "the body tricklers were closed after theirs",
                      str([c.held_s for c in body]))
                check(wait_for(lambda: health_status(PORT) == 200), "/health answers at the end")
            finally:
                stop.set()
                th.join(3)
                for c in hdr + body:
                    c.sock.close()

    if failed:
        print("[!] test_http_worker_timeouts: %d check(s) failed" % failed)
        sys.exit(1)
    print("[+] test_http_worker_timeouts: all checks passed")


if __name__ == "__main__":
    main()
