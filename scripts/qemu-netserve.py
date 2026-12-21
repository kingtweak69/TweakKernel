#!/usr/bin/env python3
"""The QEMU guest's internet, for net's acceptance steps.

QEMU's user network maps the guest's 10.0.2.2 to this machine's loopback,
so the guest reaches these servers there:

- HTTP on 127.0.0.1:HTTP_PORT, serving WWW_DIR, plus /redirect (302 to
  /tweakos.txt) and /chunked (a chunked-encoding reply);
- HTTPS on 127.0.0.1:HTTPS_PORT, the same pages, with a certificate for
  `tweakos.test` signed by a throwaway test CA made here (WWW_DIR gets the
  CA as test-ca.pem, for the guest's `--ca`), also valid for 10.0.2.2;
- DNS on 127.0.0.1:53 (UDP): `tweakos.test` is 10.0.2.2, every other name
  does not exist. Binding port 53 needs root, or
  net.ipv4.ip_unprivileged_port_start <= 53; without it there is no DNS.

usage: qemu-netserve.py WWW_DIR HTTP_PORT HTTPS_PORT
Runs until killed. Prints "ready dns" (or "ready nodns") once everything
listens.
"""

import http.server
import os
import socket
import ssl
import struct
import subprocess
import sys
import tempfile
import threading

WWW, HTTP_PORT, HTTPS_PORT = sys.argv[1], int(sys.argv[2]), int(sys.argv[3])
NAME = "tweakos.test"
ADDR = bytes([10, 0, 2, 2])


class Handler(http.server.SimpleHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def __init__(self, *a, **k):
        super().__init__(*a, directory=WWW, **k)

    def log_message(self, *a):
        pass

    def do_GET(self):
        if self.path == "/redirect":
            self.send_response(302)
            self.send_header("Location", "/tweakos.txt")
            self.send_header("Content-Length", "0")
            self.end_headers()
        elif self.path == "/chunked":
            self.send_response(200)
            self.send_header("Content-Type", "text/plain")
            self.send_header("Transfer-Encoding", "chunked")
            self.end_headers()
            for part in (b"chunked ", b"hello ", b"from the QEMU host\n"):
                self.wfile.write(b"%x\r\n%s\r\n" % (len(part), part))
            self.wfile.write(b"0\r\n\r\n")
        elif self.path == "/repos/test/remote/contents/cmd/next.txt":
            # The remote link's command file (net remote's acceptance step).
            body = open(os.path.join(WWW, "remote-cmd.txt"), "rb").read()
            self.send_response(200)
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
        else:
            super().do_GET()

    def do_PUT(self):
        # The remote link's output upload, in GitHub's contents API shape.
        import base64
        import json
        prefix = "/repos/test/remote/contents/out/"
        n = int(self.headers.get("Content-Length", "0"))
        data = self.rfile.read(n)
        if not self.path.startswith(prefix):
            self.send_response(404)
            self.send_header("Content-Length", "0")
            self.end_headers()
            return
        name = os.path.basename(self.path[len(prefix):])
        content = base64.b64decode(json.loads(data)["content"])
        with open(os.path.join(WWW, "remote-out-" + name), "wb") as f:
            f.write(content)
        self.send_response(201)
        self.send_header("Content-Length", "2")
        self.end_headers()
        self.wfile.write(b"{}")


def make_certs(d):
    def run(*args):
        subprocess.run(args, check=True, cwd=d, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    ec = ["-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes"]
    run("openssl", "req", "-x509", *ec, "-keyout", "ca.key", "-out", "ca.pem", "-days", "2",
        "-subj", "/CN=TweakOS QEMU test CA",
        "-addext", "basicConstraints=critical,CA:TRUE", "-addext", "keyUsage=critical,keyCertSign,cRLSign")
    run("openssl", "req", *ec, "-keyout", "srv.key", "-out", "srv.csr", "-subj", f"/CN={NAME}")
    with open(os.path.join(d, "ext.cnf"), "w") as f:
        f.write(f"subjectAltName=DNS:{NAME},IP:10.0.2.2\nextendedKeyUsage=serverAuth\nbasicConstraints=CA:FALSE\n")
    run("openssl", "x509", "-req", "-in", "srv.csr", "-CA", "ca.pem", "-CAkey", "ca.key",
        "-CAcreateserial", "-out", "srv.pem", "-days", "2", "-extfile", "ext.cnf")


def dns_answer(q):
    """A reply to one query: A for NAME, NXDOMAIN otherwise."""
    if len(q) < 12:
        return None
    qid, flags = struct.unpack(">HH", q[:4])
    i, labels = 12, []
    while i < len(q) and q[i]:
        labels.append(q[i + 1:i + 1 + q[i]].decode("ascii", "replace"))
        i += 1 + q[i]
    question = q[12:i + 5]
    qtype = struct.unpack(">H", q[i + 1:i + 3])[0] if i + 3 <= len(q) else 0
    found = ".".join(labels).lower() == NAME
    rd = flags & 0x0100
    if found and qtype == 1:
        header = struct.pack(">HHHHHH", qid, 0x8480 | rd, 1, 1, 0, 0)
        answer = b"\xc0\x0c" + struct.pack(">HHIH", 1, 1, 60, 4) + ADDR
        return header + question + answer
    rcode = 0 if found else 3
    return struct.pack(">HHHHHH", qid, 0x8480 | rd | rcode, 1, 0, 0, 0) + question


def dns_socket():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(("127.0.0.1", 53))
    except OSError:
        return None
    return s


def dns_server(s):
    while True:
        q, peer = s.recvfrom(512)
        r = dns_answer(q)
        if r:
            s.sendto(r, peer)


def udp_echo():
    """Answers each datagram with "echo " and the datagram (nc -u's test)."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", HTTP_PORT + 1))
    while True:
        q, peer = s.recvfrom(2048)
        s.sendto(b"echo " + q, peer)


def main():
    certs = tempfile.mkdtemp(prefix="tweakos-tls-")
    make_certs(certs)
    with open(os.path.join(certs, "ca.pem"), "rb") as f, open(os.path.join(WWW, "test-ca.pem"), "wb") as g:
        g.write(f.read())

    http.server.ThreadingHTTPServer.allow_reuse_address = True
    plain = http.server.ThreadingHTTPServer(("127.0.0.1", HTTP_PORT), Handler)
    tls = http.server.ThreadingHTTPServer(("127.0.0.1", HTTPS_PORT), Handler)
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(os.path.join(certs, "srv.pem"), os.path.join(certs, "srv.key"))
    tls.socket = ctx.wrap_socket(tls.socket, server_side=True)
    for target in (plain.serve_forever, tls.serve_forever):
        threading.Thread(target=target, daemon=True).start()
    threading.Thread(target=udp_echo, daemon=True).start()
    dns = dns_socket()
    if dns:
        threading.Thread(target=dns_server, args=(dns,), daemon=True).start()
    print("ready dns" if dns else "ready nodns", flush=True)
    threading.Event().wait()


if __name__ == "__main__":
    main()
