#!/usr/bin/env python3
"""
hub_fetch (payload/source/hub_fetch.c, http_client.c, tls_client.c) on the host against local servers:

- HTTPS with a certificate from a test CA: accepted with that CA as bundle (CRLF line ends
  too, as a bundle copied from a Windows checkout has), refused with another bundle, refused
  when the certificate names another host; --insecure accepts any;
- Content-Length, chunked and read-until-close bodies; --max refuses a larger answer;
- --status-file says how long the server wants to be left alone (Retry-After);
- redirects are followed; Authorization is dropped on a redirect to another host, and a
  redirect from https to http is refused;
- --tunnel carries a socket's bytes over TLS both ways, says why a handshake failed, and checks
  an IPv4 address against the certificate's names (under ASan and UBSan);
- a TLS session is resumed by the next run for one hour, never for another check, and the parsed CA
  bundle is kept (under ASan and UBSan);
- a header with CR or LF is refused; an HTTP error status exits 1 and removes the output.
"""

import atexit
import os
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import quote, unquote

TESTS_DIR = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(TESTS_DIR)
SRC = os.path.join(REPO, "payload", "source")
BUILD = os.path.join(REPO, "build", "tmp", "test_host")
sys.path.insert(0, TESTS_DIR)
from hub_harness import BIN_DIR, build_hub_fetch_test  # noqa: E402

CACHE = tempfile.mkdtemp(prefix="tls_fetch_cache_")
atexit.register(shutil.rmtree, CACHE, ignore_errors=True)
os.environ["HUB_TLS_CACHE_DIR"] = CACHE  # not the /tmp/hub_tls of a run before

SEEN = []


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def do_GET(self):
        SEEN.append((self.headers.get("Host"), self.path, self.headers.get("Authorization")))
        p = self.path
        if p == "/plain":
            self._send(b"hello", length=True)
        elif p == "/chunked":
            self.send_response(200)
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"abc", b"defgh", b"i"):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n")
        elif p == "/close":
            self.send_response(200)
            self.send_header("Connection", "close")
            self.end_headers()
            self.wfile.write(b"until-close")
            self.close_connection = True
        elif p == "/big":
            self._send(b"x" * 5000, length=True)
        elif p.startswith("/redir-other"):
            self.send_response(302)
            self.send_header("Location", "http://localhost:%d/plain" % self.server.server_address[1])
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif p == "/redir-long":
            self.send_response(302)
            self.send_header("Location", "/plain?" + "a" * 5000)
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif p == "/redir-same":
            self.send_response(301)
            self.send_header("Location", "/plain")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif p.startswith("/busy?"):
            self._send(b"busy", length=True, code=429, retry_after=unquote(p[6:]))
        elif p == "/redir-busy":
            self.send_response(302)
            self.send_header("Location", "/plain")
            self.send_header("Retry-After", "7")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif p == "/missing":
            self._send(b"no", length=True, code=404)
        else:
            self._send(b"?", length=True)

    def _send(self, body, length, code=200, retry_after=None):
        self.send_response(code)
        if retry_after is not None:
            self.send_header("Retry-After", retry_after)
        if length:
            self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def log_message(self, *a):
        pass


def serve(cert=None):
    srv = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    if cert:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(*cert)
        srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
    threading.Thread(target=srv.serve_forever, daemon=True).start()
    return srv


def openssl(*args, cwd):
    subprocess.run(["openssl"] + list(args), cwd=cwd, check=True, capture_output=True)


def make_ca(d, name):
    openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", name + ".key", "-out", name + ".pem",
            "-days", "3", "-subj", "/CN=" + name, cwd=d)


def make_leaf(d, ca, name, dns, san=None, dates=()):
    """A server certificate for dns; san: its subjectAltName instead of DNS:<dns>; dates: its first
    and last day as YYMMDD"""
    with open(os.path.join(d, name + ".ext"), "w") as f:
        f.write("subjectAltName=%s\nbasicConstraints=CA:FALSE\nkeyUsage=digitalSignature,keyEncipherment\n"
                "extendedKeyUsage=serverAuth\n" % (san or "DNS:" + dns))
    openssl("req", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256", "-nodes", "-keyout", name + ".key",
            "-out", name + ".csr", "-subj", "/CN=" + dns, cwd=d)
    if dates:
        open(os.path.join(d, name + ".idx"), "w").close()
        with open(os.path.join(d, name + ".cnf"), "w") as f:
            f.write("[ca]\ndefault_ca=c\n[c]\ndatabase=%s.idx\nnew_certs_dir=.\nrand_serial=yes\n"
                    "default_md=sha256\npolicy=p\n[p]\ncommonName=supplied\n" % name)
        openssl("ca", "-batch", "-config", name + ".cnf", "-in", name + ".csr", "-cert", ca + ".pem",
                "-keyfile", ca + ".key", "-out", name + ".crt", "-notext", "-startdate", dates[0] + "000000Z",
                "-enddate", dates[1] + "000000Z", "-extfile", name + ".ext", cwd=d)
    else:
        openssl("x509", "-req", "-in", name + ".csr", "-CA", ca + ".pem", "-CAkey", ca + ".key", "-CAcreateserial",
                "-out", name + ".crt", "-days", "2", "-extfile", name + ".ext", cwd=d)
    return os.path.join(d, name + ".crt"), os.path.join(d, name + ".key")


class Fetch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.hub_fetch = build_hub_fetch_test(force=True)
        cls.d = tempfile.mkdtemp(prefix="tls_fetch_")
        make_ca(cls.d, "ca")
        make_ca(cls.d, "other_ca")
        cls.ca = os.path.join(cls.d, "ca.pem")
        cls.other_ca = os.path.join(cls.d, "other_ca.pem")
        cls.ca_crlf = os.path.join(cls.d, "ca_crlf.pem")
        with open(cls.ca, "rb") as f, open(cls.ca_crlf, "wb") as g:
            g.write(f.read().replace(b"\n", b"\r\n"))
        cls.good = serve(make_leaf(cls.d, "ca", "good", "localhost"))
        cls.wrong = serve(make_leaf(cls.d, "ca", "wrong", "example.invalid"))
        cls.plain = serve()

    @classmethod
    def tearDownClass(cls):
        for s in (cls.good, cls.wrong, cls.plain):
            s.shutdown()
            s.server_close()
        shutil.rmtree(cls.d, ignore_errors=True)

    def fetch(self, url, *args):
        out = os.path.join(self.d, "out")
        if os.path.exists(out):
            os.unlink(out)
        r = subprocess.run([self.hub_fetch, "-T", "5", "-o", out] + list(args) + [url],
                           capture_output=True, text=True, timeout=30)
        body = None
        if os.path.exists(out):
            with open(out, "rb") as f:
                body = f.read()
        return r.returncode, body, r.stderr

    def test_ca_verify(self):
        url = "https://localhost:%d/plain" % self.good.server_address[1]
        self.assertEqual(self.fetch(url, "--ca", self.ca)[:2], (0, b"hello"))
        self.assertEqual(self.fetch(url, "--ca", self.ca_crlf)[:2], (0, b"hello"))
        rc, body, err = self.fetch(url, "--ca", self.other_ca)
        self.assertEqual((rc, body), (1, None))
        self.assertIn("not trusted", err)
        self.assertEqual(self.fetch(url, "--insecure")[:2], (0, b"hello"))

    def test_wrong_host_name(self):
        url = "https://localhost:%d/plain" % self.wrong.server_address[1]
        rc, _, err = self.fetch(url, "--ca", self.ca)
        self.assertEqual(rc, 1)
        self.assertIn("host name", err)

    def test_bodies(self):
        p = self.plain.server_address[1]
        self.assertEqual(self.fetch("http://127.0.0.1:%d/chunked" % p)[:2], (0, b"abcdefghi"))
        self.assertEqual(self.fetch("http://127.0.0.1:%d/close" % p)[:2], (0, b"until-close"))
        self.assertEqual(self.fetch("https://localhost:%d/chunked" % self.good.server_address[1], "--ca", self.ca)[:2],
                         (0, b"abcdefghi"))
        rc, body, err = self.fetch("http://127.0.0.1:%d/big" % p, "--max", "1000")
        self.assertEqual((rc, body), (1, None))
        self.assertIn("larger", err)
        rc, body, _ = self.fetch("http://127.0.0.1:%d/missing" % p)
        self.assertEqual((rc, body), (1, None))

    def test_redirects(self):
        p = self.plain.server_address[1]
        self.assertEqual(self.fetch("http://127.0.0.1:%d/redir-same" % p)[:2], (0, b"hello"))
        SEEN.clear()
        rc, body, _ = self.fetch("http://127.0.0.1:%d/redir-other" % p, "-H", "Authorization: token s3cret")
        self.assertEqual((rc, body), (0, b"hello"))
        self.assertEqual(SEEN[0][2], "token s3cret")
        self.assertIsNone(SEEN[-1][2], "no credentials for another host")
        self.assertTrue(SEEN[-1][0].startswith("localhost"))
        # a redirect target longer than the client takes is an error, never cut
        rc, body, err = self.fetch("http://127.0.0.1:%d/redir-long" % p)
        self.assertEqual((rc, body), (1, None))
        self.assertIn("redirect too long", err)
        # from https down to http: refused
        rc, body, err = self.fetch("https://127.0.0.1:%d/redir-other" % self.good.server_address[1], "--insecure")
        self.assertEqual((rc, body), (1, None))
        self.assertIn("https to http", err)

    def test_connect_to(self):
        """--connect-to: the caller's checked address, no lookup of the name; the name still
        goes in Host and is checked against the certificate"""
        p = self.plain.server_address[1]
        rc, _, err = self.fetch("http://name.invalid:%d/plain" % p)
        self.assertEqual(rc, 1)
        SEEN.clear()
        self.assertEqual(self.fetch("http://name.invalid:%d/plain" % p, "--connect-to", "192.0.2.1,127.0.0.1",
                                    "-T", "1")[:2], (0, b"hello"))
        self.assertEqual(SEEN[-1][0], "name.invalid:%d" % p)
        url = "https://example.invalid:%d/plain" % self.wrong.server_address[1]
        self.assertEqual(self.fetch(url, "--ca", self.ca, "--connect-to", "127.0.0.1")[:2], (0, b"hello"))
        rc, _, err = self.fetch("https://localhost:%d/plain" % self.wrong.server_address[1], "--ca", self.ca,
                                "--connect-to", "127.0.0.1")
        self.assertEqual(rc, 1)
        self.assertIn("host name", err)
        rc, _, err = self.fetch("http://127.0.0.1:%d/plain" % p, "--connect-to", "localhost")
        self.assertEqual(rc, 1)
        self.assertIn("bad address", err)

    def test_bad_header(self):
        rc, _, err = self.fetch("http://127.0.0.1:%d/plain" % self.plain.server_address[1], "-H", "X-A: a\r\nB: c")
        self.assertEqual(rc, 1)
        self.assertIn("bad header", err)

    def test_usage(self):
        self.assertEqual(subprocess.run([self.hub_fetch], capture_output=True).returncode, 2)
        self.assertEqual(subprocess.run([self.hub_fetch, "--probe"], capture_output=True).returncode, 0)

    def test_seal_and_open(self):
        """--seal / --open (backup_seal.c): the file opens with its passphrase, mode 600; a wrong
        passphrase exits 3, a plain file 1, a short passphrase is refused"""
        pw, wrong, short = (os.path.join(self.d, n) for n in ("pw", "wrong", "short"))
        for path, text in ((pw, "a long passphrase\n"), (wrong, "another passphrase\n"), (short, "short\n")):
            with open(path, "w") as f:
                f.write(text)
        plain, sealed, back = (os.path.join(self.d, n) for n in ("plain", "sealed", "back"))
        with open(plain, "wb") as f:
            f.write(b'{"version": 1, "devices": []}')
        run = lambda *a: subprocess.run([self.hub_fetch, *a], capture_output=True, timeout=60)
        self.assertEqual(run("--seal", pw, "--iterations", "1000", plain, sealed).returncode, 0)
        self.assertEqual(os.stat(sealed).st_mode & 0o777, 0o600)
        with open(sealed, "rb") as f:
            self.assertEqual(f.read(12), b"HNGBAK1\0\0\0\x03\xe8")
        self.assertEqual(run("--open", pw, sealed, back).returncode, 0)
        with open(back, "rb") as f:
            self.assertEqual(f.read(), b'{"version": 1, "devices": []}')
        r = run("--open", wrong, sealed, os.path.join(self.d, "nope"))
        self.assertEqual(r.returncode, 3)
        self.assertFalse(os.path.exists(os.path.join(self.d, "nope")))
        self.assertEqual(run("--open", pw, plain, os.path.join(self.d, "nope")).returncode, 1)
        self.assertEqual(run("--seal", short, plain, os.path.join(self.d, "nope")).returncode, 1)
        self.assertEqual(run("--seal", pw, plain).returncode, 2)

    def test_tcp_tls_and_status_file(self):
        """--tcp --tls with --pin-any reports the key; --pin with another key is refused"""
        status = os.path.join(self.d, "status")
        port = str(self.good.server_address[1])
        r = subprocess.run([self.hub_fetch, "--tcp", "--tls", "--pin-any", "--status-file", status,
                            "-o", os.path.join(self.d, "tcpout"), "127.0.0.1", port], capture_output=True, timeout=30)
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(status) as f:
            fields = dict(line.rstrip("\n").split("=", 1) for line in f if "=" in line)
        self.assertEqual(len(fields["fingerprint"]), 64)
        r = subprocess.run([self.hub_fetch, "--tcp", "--tls", "--pin", "00" * 32, "--status-file", status,
                            "-o", os.path.join(self.d, "tcpout"), "127.0.0.1", port], capture_output=True, timeout=30)
        self.assertEqual(r.returncode, 1)
        with open(status) as f:
            text = f.read()
        self.assertIn("pinned", text)
        self.assertIn("sent=0\n", text)

    def test_status_file_says_what_was_sent(self):
        """sent=1 once a request or TCP bytes went out, also when no good answer came; 0 without a connection"""
        status, data = os.path.join(self.d, "status"), os.path.join(self.d, "data")
        with open(data, "w") as f:
            f.write("x")
        with socket.socket() as s:
            s.bind(("127.0.0.1", 0))   # not listening: refused
            closed = str(s.getsockname()[1])
            port = str(self.plain.server_address[1])
            for args, sent in ((["http://127.0.0.1:%s/plain" % port], "1"), (["http://127.0.0.1:%s/none" % port], "1"),
                               (["http://127.0.0.1:%s/plain" % closed], "0"),
                               (["--tcp", "--data-file", data, "127.0.0.1", port], "1"),
                               (["--tcp", "127.0.0.1", port], "0"),
                               (["--tcp", "--data-file", data, "127.0.0.1", closed], "0")):
                subprocess.run([self.hub_fetch, "--status-file", status, "-o", os.path.join(self.d, "out")] + args,
                               capture_output=True, timeout=30)
                with open(status) as f:
                    self.assertIn("sent=%s\n" % sent, f.read(), args)

    def test_status_file_says_how_long_to_wait(self):
        """retry_after= has the seconds of the answer's Retry-After; no line without one, for a date or for no number"""
        status = os.path.join(self.d, "status")
        for path, want in (("/busy?0", "0"), ("/busy?30", "30"), ("/busy?73132", "73132"), ("/busy?" + quote("30 "), "30"),
                           ("/busy?99999999999999999999", "999999999"), ("/plain", None), ("/missing", None),
                           ("/redir-busy", None), ("/busy?-5", None), ("/busy?", None), ("/busy?30s", None),
                           ("/busy?" + quote("Fri, 01 Jan 2027 10:00:00 GMT"), None)):
            with self.subTest(path):
                self.fetch("http://127.0.0.1:%d%s" % (self.plain.server_address[1], path), "--status-file", status)
                with open(status) as f:
                    lines = f.read().splitlines()
                self.assertEqual([x for x in lines if x.startswith("retry_after=")],
                                 [] if want is None else ["retry_after=" + want])
                self.assertEqual([x.split("=")[0] for x in lines if not x.startswith("retry_after=")],
                                 ["status", "fingerprint", "sent", "error"])


class SessionServer:
    """A TLS 1.2 server that ends each connection properly, so OpenSSL keeps its session. resumed: for each
    request, whether it came on a resumed session; drop: hang up on the next connection's hello"""

    def __init__(self, cert, port=0):
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(*cert)
        self.listener = socket.create_server(("127.0.0.1", port))
        self.port = self.listener.getsockname()[1]
        self.resumed, self.drop, self.hellos = [], False, 0
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while True:
            try:
                conn, _ = self.listener.accept()
            except OSError:
                return
            self.hellos += 1
            if self.drop:
                self.drop = False
                conn.recv(4096)
                conn.close()
                continue
            conn.settimeout(10)
            try:
                with self.ctx.wrap_socket(conn, server_side=True) as s:
                    s.recv(4096)
                    self.resumed.append(s.session_reused)
                    s.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 2\r\n\r\nok")
                    s.unwrap()
            except OSError:
                pass

    def close(self):
        self.listener.shutdown(socket.SHUT_RDWR)
        self.listener.close()
        self.thread.join(15)


class Cache(unittest.TestCase):
    """What hub_fetch keeps for its next run: TLS sessions and the parsed CA bundle"""

    @classmethod
    def setUpClass(cls):
        cls.hub_fetch = build_hub_fetch_test() if BIN_DIR else build_hub_fetch_test(
            force=True, extra_cflags=SANITIZE, out=os.path.join(BUILD, "hub_fetch_asan_cache"))
        cls.d = tempfile.mkdtemp(prefix="tls_cache_")
        make_ca(cls.d, "ca")
        make_ca(cls.d, "other_ca")
        cls.cert = make_leaf(cls.d, "ca", "good", "localhost")
        cls.cert2 = make_leaf(cls.d, "ca", "second", "localhost")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.d, ignore_errors=True)

    def setUp(self):
        self.cache = tempfile.mkdtemp(dir=self.d)
        self.server = SessionServer(self.cert)
        self.addCleanup(lambda: self.server.close())
        self.ca = ("--ca", os.path.join(self.d, "ca.pem"))

    def fetch(self, *args):
        """(exit status, the server key's fingerprint, stderr)"""
        status = os.path.join(self.d, "status")
        r = subprocess.run([self.hub_fetch, "-T", "5", "--connect-to", "127.0.0.1", "--status-file", status, "-o",
                            os.path.join(self.d, "out"), *args, "https://localhost:%d/" % self.server.port],
                           capture_output=True, text=True, timeout=60, env={**os.environ, "HUB_TLS_CACHE_DIR": self.cache})
        self.assertNotIn("Sanitizer", r.stderr)
        self.assertNotIn("runtime error", r.stderr)
        with open(status) as f:
            return r.returncode, dict(x.rstrip("\n").split("=", 1) for x in f)["fingerprint"], r.stderr

    def ok(self, *args):
        rc, pin, err = self.fetch(*args)
        self.assertEqual(rc, 0, err)
        self.assertEqual(len(pin), 64)
        return pin

    def sessions(self):
        return [os.path.join(self.cache, n) for n in os.listdir(self.cache) if n.startswith("s")]

    def test_resumes_in_each_mode(self):
        pin = self.ok("--pin-any")
        # The pinned key first, with the session of --pin-any: the three modes have a session each, and by the
        # hash of the port the ones of the other two may take its place (SESSION_SLOTS in tls_client.c)
        for args in (("--pin", pin), self.ca, ("--insecure",)):
            self.server.resumed.clear()
            self.assertEqual([self.ok(*args), self.ok(*args)], [pin, pin])
            self.assertEqual(self.server.resumed, [args[0] == "--pin", True], args)
            if args[0] == "--pin":
                # a key to report for the first time: never from a kept session
                self.server.resumed.clear()
                self.ok("--pin-any")
                self.assertEqual(self.server.resumed, [False])
        for path in self.sessions():
            self.assertEqual(os.stat(path).st_mode & 0o777, 0o600)

    def test_not_for_another_check(self):
        """A session made without a check, with another key or with another bundle is no way round one"""
        self.ok("--insecure")
        self.ok("--pin-any")
        self.ok(*self.ca)
        for args, why in ((("--ca", os.path.join(self.d, "other_ca.pem")), "not trusted"), (("--pin", "00" * 32), "pinned")):
            rc, _, err = self.fetch(*args)
            self.assertEqual(rc, 1)
            self.assertIn(why, err)

    def test_an_old_session_is_not_used(self):
        self.ok(*self.ca)
        path, = self.sessions()
        with open(path, "r+b") as f:
            data = f.read()
            now = time.monotonic()
            # the byte order of the program (the Hub's is big-endian): the one that gives a time near now
            order = min(("little", "big"), key=lambda o: abs(int.from_bytes(data[8:16], o, signed=True) - now))
            f.seek(8)
            f.write((int.from_bytes(data[8:16], order, signed=True) - 3601).to_bytes(8, order, signed=True))
        self.ok(*self.ca)
        self.ok(*self.ca)
        self.assertEqual(self.server.resumed, [False, False, True])

    def test_server_that_forgot_or_chokes(self):
        self.ok(*self.ca)
        self.server.drop = True
        self.ok(*self.ca)
        self.assertEqual((self.server.hellos, self.server.resumed), (3, [False, False]))
        # another server on the same port, with another key
        port = self.server.port
        self.server.close()
        self.server = SessionServer(self.cert2, port)
        self.ok(*self.ca)
        self.ok(*self.ca)
        self.assertEqual(self.server.resumed, [False, True])

    def test_ca_file(self):
        """The parsed bundle: used, made again for another PEM file, and ignored when damaged"""
        path = os.path.join(self.cache, "ca")

        def again():
            for s in self.sessions():
                os.unlink(s)
            return self.fetch(*self.ca)[0]
        self.assertEqual(again(), 0)
        with open(path, "rb") as f:
            good = f.read()
        made = os.stat(path).st_ino, os.stat(path).st_mtime_ns
        self.assertEqual(again(), 0)
        self.assertEqual((os.stat(path).st_ino, os.stat(path).st_mtime_ns), made, "used, not written again")
        for bad in (b"", good[:20], good[:-1], good + b"x", good[:40] + b"\xff" * (len(good) - 40)):
            with open(path, "wb") as f:
                f.write(bad)
            self.assertEqual(again(), 0)
            with open(path, "rb") as f:
                self.assertEqual(f.read(), good)
        # other certificates: the old list must not be taken for them
        rc, _, err = self.fetch("--ca", os.path.join(self.d, "other_ca.pem"))
        self.assertEqual(rc, 1)
        self.assertIn("not trusted", err)
        self.assertEqual(again(), 0)

    def test_folder_of_others(self):
        """A folder that others can open keeps nothing; the request works all the same"""
        os.chmod(self.cache, 0o755)
        self.ok(*self.ca)
        self.ok(*self.ca)
        self.assertEqual(self.server.resumed, [False, False])
        self.assertEqual(os.listdir(self.cache), [])


SANITIZE = ["-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-DHUB_BUILD_DATE_UTC=20260101"]


@unittest.skipIf(BIN_DIR, "needs builds of its own (sanitizers, another build date), not the Hub's program")
class Tunnel(unittest.TestCase):
    """hub_fetch --tunnel: fd 0 is the TCP connection to the server, fd 1 the caller's socket"""

    @classmethod
    def setUpClass(cls):
        cls.hub_fetch = build_hub_fetch_test(force=True, extra_cflags=SANITIZE,
                                             out=os.path.join(BUILD, "hub_fetch_asan"))
        cls.d = tempfile.mkdtemp(prefix="tls_tunnel_")
        make_ca(cls.d, "ca")
        make_ca(cls.d, "other_ca")

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.d, ignore_errors=True)

    def path(self, name):
        return os.path.join(self.d, name)

    def tunnel(self, host, *args, cert=None, serve=None, hub_fetch=None):
        """Starts a one-connection server (TLS with cert, else serve(conn) on the plain socket) and
        the tunnel to it: (the first line, the caller's socket, the server's TLS socket or None)"""
        listener = socket.create_server(("127.0.0.1", 0))
        got = []

        def accept():
            conn, _ = listener.accept()
            if not cert:
                serve(conn)
                conn.close()
                return
            ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            ctx.load_cert_chain(*cert)
            try:
                got.append(ctx.wrap_socket(conn, server_side=True))
            except OSError:
                pass

        t = threading.Thread(target=accept, daemon=True)
        t.start()
        tcp = socket.create_connection(listener.getsockname())
        ours, theirs = socket.socketpair()
        self.proc = subprocess.Popen([hub_fetch or self.hub_fetch, "--tunnel", *args, host], stdin=tcp, stdout=theirs,
                                     stderr=subprocess.PIPE)
        tcp.close()
        theirs.close()
        ours.settimeout(30)
        line = b""
        while not line.endswith(b"\n"):
            c = ours.recv(1)
            if not c:
                break
            line += c
        t.join(10)
        listener.close()
        self.addCleanup(self.finish, self.proc)
        self.addCleanup(ours.close)
        for s in got:
            s.settimeout(30)
            self.addCleanup(s.close)
        return line.decode().rstrip("\n"), ours, got[0] if got else None

    def finish(self, proc):
        err = proc.communicate(timeout=20)[1].decode()
        self.assertNotIn("Sanitizer", err)
        self.assertNotIn("runtime error", err)

    def refused(self, code, host, *args, **kw):
        line, ours, _ = self.tunnel(host, *args, **kw)
        self.assertEqual(line.split(" ")[0], code, line)
        self.assertEqual(ours.recv(1), b"")
        self.assertEqual(self.proc.wait(20), 1)

    def test_both_ways(self):
        """More than the socket buffers hold, in both directions at once"""
        line, ours, server = self.tunnel("localhost", "--ca", self.path("ca.pem"),
                                         cert=make_leaf(self.d, "ca", "both", "localhost"))
        self.assertEqual(line, "ok")
        up, down = os.urandom(3000000), os.urandom(2000000)

        def read(s, n):
            data = b""
            while len(data) < n:
                chunk = s.recv(65536)
                if not chunk:
                    break
                data += chunk
            return data

        result = {}
        jobs = [threading.Thread(target=ours.sendall, args=(up,)),
                threading.Thread(target=server.sendall, args=(down,)),
                threading.Thread(target=lambda: result.update(down=read(ours, len(down))))]
        # one thread per TLS socket direction is not safe in Python: the server writes, then reads
        jobs[1].start()
        jobs[2].start()
        jobs[1].join(60)
        jobs[2].join(60)
        jobs[0].start()
        result["up"] = read(server, len(up))
        jobs[0].join(60)
        self.assertTrue(result["up"] == up and result["down"] == down)

    def test_last_bytes_go_out(self):
        """What the caller wrote before it closed reaches the server, unread bytes for it or not"""
        cert = make_leaf(self.d, "ca", "last", "localhost")
        for unread in (False, True):
            line, ours, server = self.tunnel("localhost", "--ca", self.path("ca.pem"), cert=cert)
            self.assertEqual(line, "ok")
            if unread:
                server.sendall(b"nobody reads this")
                ours.recv(1)
            ours.sendall(b"offline")
            ours.close()
            data = b""
            while True:
                chunk = server.recv(100)
                if not chunk:
                    break
                data += chunk
            self.assertEqual(data, b"offline")
            self.assertEqual(self.proc.wait(20), 0)

    def test_server_ends(self):
        for abrupt in (False, True):
            line, ours, server = self.tunnel("localhost", "--insecure", cert=make_leaf(self.d, "ca", "ends", "localhost"))
            self.assertEqual(line, "ok")
            if abrupt:
                server.shutdown(socket.SHUT_RDWR)
            else:
                server.close()
            self.assertEqual(ours.recv(1), b"")
            self.assertEqual(self.proc.wait(20), 0)

    def test_ipv4_address(self):
        """An address is found among the names of the certificate, or in its common name"""
        ca = ("--ca", self.path("ca.pem"))
        for name, cn, san in (("ip", "broker", "DNS:broker,IP:10.0.0.1,IP:127.0.0.1"), ("ipcn", "127.0.0.1", "DNS:broker"),
                              ("iptext", "broker", "DNS:127.0.0.1")):
            line, ours, _ = self.tunnel("127.0.0.1", *ca, cert=make_leaf(self.d, "ca", name, cn, san))
            self.assertEqual(line, "ok", name)
        for name, cn, san in (("ipno", "broker", "DNS:broker,IP:127.0.0.2"), ("ip6", "broker", "IP:::1"),
                              ("iplong", "127.0.0.10", "DNS:127.0.0.10")):
            self.refused("cert_name", "127.0.0.1", *ca, cert=make_leaf(self.d, "ca", name, cn, san))
        # the address alone is not enough
        self.refused("cert_untrusted", "127.0.0.1", "--ca", self.path("other_ca.pem"),
                     cert=(self.path("ip.crt"), self.path("ip.key")))

    def test_own_certificate(self):
        """The server's own certificate as the CA file, made as a CA or not"""
        for name, ca in (("self", "TRUE"), ("selfleaf", "FALSE")):
            openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-keyout", name + ".key", "-out", name + ".crt", "-days",
                    "2", "-subj", "/CN=" + name, "-addext", "subjectAltName=DNS:localhost",
                    "-addext", "basicConstraints=critical,CA:" + ca, cwd=self.d)
            cert = (self.path(name + ".crt"), self.path(name + ".key"))
            line, ours, _ = self.tunnel("localhost", "--ca", cert[0], cert=cert)
            self.assertEqual(line, "ok", name)
            self.refused("cert_name", "other.lan", "--ca", cert[0], cert=cert)

    def test_why_it_failed(self):
        ca = ("--ca", self.path("ca.pem"))
        good = make_leaf(self.d, "ca", "good", "localhost")
        self.refused("cert_untrusted", "localhost", "--ca", self.path("other_ca.pem"), cert=good)
        self.refused("cert_name", "other.lan", *ca, cert=good)
        self.refused("cert_expired", "localhost", *ca,
                     cert=make_leaf(self.d, "ca", "old", "localhost", dates=("200101", "200201")))
        with open(self.path("empty.pem"), "w") as f:
            f.write("no certificate\n")
        self.refused("ca_file", "localhost", "--ca", self.path("empty.pem"), serve=lambda c: None)
        self.refused("not_tls", "localhost", *ca, serve=lambda c: c.recv(100))
        self.refused("not_tls", "localhost", *ca, serve=lambda c: c.sendall(b"HTTP/1.1 400 Bad Request\r\n\r\n"))
        # a build date in the future: a clock that is not set yet
        early = build_hub_fetch_test(force=True, extra_cflags=["-DHUB_BUILD_DATE_UTC=20990101"],
                                     out=os.path.join(BUILD, "hub_fetch_early"))
        self.refused("clock", "localhost", *ca, cert=good, hub_fetch=early)


if __name__ == "__main__":
    unittest.main()
