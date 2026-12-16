#!/usr/bin/env python3
"""A stand-in for a web server in front of `gyt http-backend`, for tests.

    http_gateway.py PORT PROJECT_ROOT GYT [--tls CERT KEY] [--auth USER:PASSWORD]

Runs `gyt http-backend` as a CGI program for every request, the way nginx
(with fcgiwrap) or Apache would: request bodies are de-chunked, the
response comes from the CGI's "Status:" line and headers. With --auth, a
request carrying those Basic credentials gets REMOTE_USER set (and wrong
credentials get a 401); requests without credentials pass through without
REMOTE_USER, so reading is open and pushing needs a login, as with git.
"""
import base64, os, ssl, subprocess, sys, threading, urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PORT, ROOT, GYT = int(sys.argv[1]), sys.argv[2], sys.argv[3]
args = sys.argv[4:]
TLS = AUTH = None
while args:
    if args[0] == "--tls": TLS = (args[1], args[2]); args = args[3:]
    elif args[0] == "--auth": AUTH = args[1]; args = args[2:]
    else: sys.exit("unknown option " + args[0])


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def body_chunks(self):
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            while True:
                size = int(self.rfile.readline().split(b";")[0].strip(), 16)
                if size == 0:
                    while self.rfile.readline().strip():
                        pass
                    return
                yield self.rfile.read(size)
                self.rfile.readline()
        else:
            left = int(self.headers.get("Content-Length") or 0)
            while left:
                b = self.rfile.read(min(left, 1 << 16))
                if not b:
                    return
                left -= len(b)
                yield b

    def handle_any(self):
        user = ""
        got = self.headers.get("Authorization", "")
        if AUTH and got:
            if got != "Basic " + base64.b64encode(AUTH.encode()).decode():
                self.send_response(401)
                self.send_header("WWW-Authenticate", 'Basic realm="gyt"')
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            user = AUTH.split(":")[0]
        path, _, query = self.path.partition("?")
        env = dict(os.environ, REQUEST_METHOD=self.command, PATH_INFO=urllib.parse.unquote(path),
                   QUERY_STRING=query, GYT_PROJECT_ROOT=ROOT, GYT_HTTP_EXPORT_ALL="1", REMOTE_USER=user)
        # like a real server, the CGI gets a length only when the client sent one
        if self.headers.get("Content-Length"):
            env["CONTENT_LENGTH"] = self.headers["Content-Length"]
        p = subprocess.Popen([GYT, "http-backend"], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE)

        def feed():
            try:
                for chunk in self.body_chunks():
                    p.stdin.write(chunk)
            except (BrokenPipeError, ValueError):
                pass
            finally:
                try:
                    p.stdin.close()
                except BrokenPipeError:
                    pass
        t = threading.Thread(target=feed)
        t.start()
        status, headers = "200 OK", []
        while True:
            line = p.stdout.readline().decode().rstrip("\r\n")
            if not line:
                break
            k, _, v = line.partition(":")
            if k.lower() == "status":
                status = v.strip()
            else:
                headers.append((k, v.strip()))
        code, _, reason = status.partition(" ")
        self.send_response(int(code), reason)
        for k, v in headers:
            self.send_header(k, v)
        self.send_header("Transfer-Encoding", "chunked")    # exercise the client's chunked decoding
        self.end_headers()
        while True:
            b = p.stdout.read1(1 << 16)
            if not b:
                break
            self.wfile.write(b"%x\r\n%s\r\n" % (len(b), b))
        self.wfile.write(b"0\r\n\r\n")
        t.join()
        p.wait()
        self.close_connection = True

    do_GET = do_POST = handle_any


srv = ThreadingHTTPServer(("127.0.0.1", PORT), Handler)
if TLS:
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(*TLS)
    srv.socket = ctx.wrap_socket(srv.socket, server_side=True)
print("ready", flush=True)
srv.serve_forever()
