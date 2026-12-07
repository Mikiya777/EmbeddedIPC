#!/usr/bin/env python3
"""One-camera preview gateway. Keep the MediaMTX HTTP ports private."""

import argparse
from base64 import b64encode
from dataclasses import dataclass
from hmac import compare_digest
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import logging
import os
from pathlib import Path
import re
import secrets
import signal
import ssl
from threading import Event, Lock, Thread
from time import monotonic
from urllib.error import HTTPError, URLError
from urllib.parse import parse_qsl, urlencode, urlsplit
from urllib.request import HTTPRedirectHandler, ProxyHandler, Request, build_opener


HOME = Path(__file__).resolve().parent
WHEP_HEADERS = ("Content-Type", "ETag", "Link", "Accept-Post", "Accept-Patch")
WHEP_ID = r"[0-9a-f-]{36}"
HLS_FILE = re.compile(r"[A-Za-z0-9_-]+\.(?:m3u8|mp4|mp|ts)")
HLS_BYTE_RANGE = re.compile(r"bytes=(?:[0-9]{1,12}-[0-9]{0,12}|-[0-9]{1,12})")


def hls_playlist_query(query):
    if len(query) > 512:
        return ""
    numeric_keys = {"_HLS_msn", "_HLS_part"}
    options = {}
    for name, value in parse_qsl(query):
        if name in numeric_keys and re.fullmatch(r"[0-9]{1,12}", value):
            options[name] = value
        elif name == "_HLS_skip" and value in ("YES", "v2"):
            options[name] = value
    return "?" + urlencode(options) if options else ""


@dataclass
class Viewer:
    expires: float
    session: str = ""
    offer: bool = False


class Viewers:
    def __init__(self, ttl=12, linger=3, clock=monotonic):
        self.ttl = ttl
        self.linger = linger
        self.clock = clock
        self.lock = Lock()
        self.active = {}
        self.retired = set()
        self.hold_until = 0

    def _expire(self):
        now = self.clock()
        expired = sorted((viewer.expires, key) for key, viewer in self.active.items()
                         if viewer.expires <= now)
        for expiry, key in expired:
            self._remove(key, expiry)

    def _remove(self, key, ended):
        viewer = self.active.pop(key, None)
        if viewer is not None:
            if viewer.session:
                self.retired.add(viewer.session)
            if not self.active:
                self.hold_until = ended + self.linger

    def create(self):
        with self.lock:
            self._expire()
            if len(self.active) >= 16:
                return None
            key = secrets.token_urlsafe(24)
            self.active[key] = Viewer(self.clock() + self.ttl)
            return key

    def renew(self, key):
        with self.lock:
            self._expire()
            viewer = self.active.get(key)
            if viewer is None:
                return False
            viewer.expires = self.clock() + self.ttl
            return True

    def contains(self, key):
        with self.lock:
            self._expire()
            return key in self.active

    def remove(self, key):
        with self.lock:
            self._expire()
            self._remove(key, self.clock())

    def wanted(self):
        with self.lock:
            self._expire()
            return bool(self.active) or self.clock() < self.hold_until

    def begin_offer(self, key):
        with self.lock:
            self._expire()
            viewer = self.active.get(key)
            if viewer is None or viewer.offer:
                return False
            viewer.offer = True
            return True

    def finish_offer(self, key, session):
        with self.lock:
            self._expire()
            viewer = self.active.get(key)
            if viewer:
                viewer.offer = False
                if session:
                    if viewer.session:
                        self.retired.add(viewer.session)
                    viewer.session = session
                return True
            if session:
                self.retired.add(session)
            return False

    def owns(self, key, session, retire=False):
        with self.lock:
            self._expire()
            viewer = self.active.get(key)
            if viewer is None or viewer.session != session:
                return False
            if retire:
                viewer.session = ""
                self.retired.add(session)
            return True

    def deletions(self):
        with self.lock:
            self._expire()
            return tuple(self.retired)

    def shutdown(self):
        with self.lock:
            for key in tuple(self.active):
                self._remove(key, self.clock())
            return tuple(self.retired)

    def deleted(self, session):
        with self.lock:
            self.retired.discard(session)


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


class Media:
    def __init__(self, http, api, stream, hls=None, hls_token=None,
                 compatibility_stream="public-h264"):
        self.http = http.rstrip("/")
        self.api = api.rstrip("/")
        self.stream = stream
        self.whep = "/" + stream + "/whep"
        self.compatibility_stream = compatibility_stream
        self.compatibility_whep = "/" + compatibility_stream + "/whep"
        self.hls = hls.rstrip("/") if hls else None
        self.hls_auth = "Bearer " + hls_token if hls_token else None
        self.opener = build_opener(NoRedirect(), ProxyHandler({}))

    def request(self, base, path, method="GET", body=None, headers=None, *,
                timeout=4, size_limit=256 * 1024):
        request = Request(base + path, data=body, headers=headers or {}, method=method)
        try:
            response = self.opener.open(request, timeout=timeout)
        except HTTPError as error:
            response = error
        with response:
            payload = response.read(size_limit + 1)
            if len(payload) > size_limit:
                raise ValueError("media response too large")
            return response.status, response.headers, payload

    def hls_file(self, filename, query="", *, hevc=False, byte_range=""):
        suffix = hls_playlist_query(query) if filename.endswith(".m3u8") else ""
        stream = self.stream if hevc else self.compatibility_stream
        headers = {"Authorization": self.hls_auth}
        if filename.endswith((".mp4", ".mp", ".ts")) and HLS_BYTE_RANGE.fullmatch(byte_range):
            headers["Range"] = byte_range
        return self.request(
            self.hls, f"/{stream}/{filename}{suffix}",
            headers=headers, timeout=12, size_limit=2 * 1024 * 1024)

    def online(self):
        code, _, body = self.request(self.api, "/v3/paths/get/" + self.stream)
        path = json.loads(body) if code == 200 else {}
        return path.get("availableTime") if path.get("online") else None

    def session(self, location, whep=None):
        match = re.fullmatch(re.escape(whep or self.whep) + "/(" + WHEP_ID + ")", location or "")
        return match[1] if match else None

    def reader_script(self):
        return self.request(self.http, "/reader.js")

    def whep_path(self, compatible, session=None):
        path = self.compatibility_whep if compatible else self.whep
        return path + "/" + session if session else path

    def request_whep(self, method, compatible, session, body, headers):
        path = self.whep_path(compatible)
        timeout = 12 if compatible and method == "POST" else 4
        code, incoming, answer = self.request(
            self.http, self.whep_path(compatible, session), method, body, headers,
            timeout=timeout)
        new_session = None
        if method == "POST" and code == 201:
            new_session = self.session(incoming.get("Location"), path)
            if new_session is None:
                code = 502
        return code, incoming, answer, new_session

    def close(self, resource):
        code, _, _ = self.request(self.http, resource, "DELETE")
        return code in (200, 204, 404)


class Viewing:
    """Own the handoff from a viewer lease to a MediaMTX resource."""

    def __init__(self, media, viewers):
        self.media = media
        self.viewers = viewers

    def request_whep(self, key, method, compatible, session, body, headers):
        resource = self.media.whep_path(compatible, session)
        if method == "DELETE":
            self.viewers.owns(key, resource, retire=True)
            return 204, b"", {}, None
        if method == "POST":
            if not self.media.online():
                return 404, b"", {}, None
            if not self.viewers.begin_offer(key):
                return 409, b"", {}, None
        elif method == "PATCH":
            if not self.viewers.owns(key, resource):
                return 404, b"", {}, None
        elif not self.viewers.contains(key):
            return 404, b"", {}, None

        new_resource = None
        live = True
        try:
            code, incoming, answer, new_session = self.media.request_whep(
                method, compatible, session, body, headers)
            if new_session:
                new_resource = self.media.whep_path(compatible, new_session)
        finally:
            if method == "POST":
                live = self.viewers.finish_offer(key, new_resource)
        if not live:
            return 404, b"", {}, None

        response_headers = {name: incoming[name] for name in WHEP_HEADERS if incoming.get(name)}
        links = incoming.get_all("Link", [])
        if links:
            response_headers["Link"] = ", ".join(links)
        return code, answer if code < 400 else b"", response_headers, new_session

    def reap(self, *, shutdown=False, stop=None):
        retired = self.viewers.shutdown() if shutdown else self.viewers.deletions()
        for resource in retired:
            if stop is not None and stop.is_set():
                return
            try:
                if self.media.close(resource):
                    self.viewers.deleted(resource)
            except (URLError, OSError):
                if shutdown:
                    return
                logging.warning("Media server unavailable during session cleanup")


class Gateway(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address, media, viewers, viewer_auth, board_auth):
        super().__init__(address, Handler)
        self.media = media
        self.viewers = viewers
        self.viewing = Viewing(media, viewers)
        self.viewer_auth = viewer_auth
        self.board_auth = board_auth


class Handler(BaseHTTPRequestHandler):
    def setup(self):
        self.request.settimeout(6)
        super().setup()

    def log_message(self, *_):
        pass

    def reply(self, code, body=b"", headers=None):
        self.send_response(code)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        self.send_header("X-Content-Type-Options", "nosniff")
        self.send_header("Content-Security-Policy",
                         "default-src 'self'; media-src 'self' blob:; worker-src 'self' blob:; frame-ancestors 'none'")
        for key, value in (headers or {}).items():
            self.send_header(key, value)
        self.end_headers()
        if body and self.command != "HEAD":
            self.wfile.write(body)

    def json(self, code, response):
        self.reply(code, json.dumps(response).encode(), {"Content-Type": "application/json"})

    def authorized(self, expected):
        return compare_digest(self.headers.get("Authorization", "").encode(), expected)

    def read_sdp(self, expected):
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            length = 0
        if not 0 < length <= 65536 or self.headers.get_content_type() != expected:
            self.reply(400)
            return None
        return self.rfile.read(length)

    def route(self):
        target = urlsplit(self.path)
        path = target.path
        method = self.command
        media = self.server.media
        viewers = self.server.viewers
        if path == "/api/device":
            if method == "GET" and self.authorized(self.server.board_auth):
                self.json(200, {"start": viewers.wanted()})
            else:
                self.reply(403)
            return
        if not self.authorized(self.server.viewer_auth):
            self.reply(401, headers={"WWW-Authenticate": 'Basic realm="EmbeddedIPC"'})
            return
        if method in ("POST", "PATCH", "DELETE"):
            origin = self.headers.get("Origin")
            if origin and urlsplit(origin).netloc != self.headers.get("Host"):
                self.reply(403)
                return
        if method == "GET":
            if path == "/":
                self.reply(200, (HOME / "index.html").read_bytes(), {"Content-Type": "text/html; charset=utf-8"})
                return
            if path == "/preview.js":
                self.reply(200, (HOME / "preview.js").read_bytes(), {"Content-Type": "application/javascript"})
                return
            if path == "/reader.js":
                code, _, body = media.reader_script()
                self.reply(code, body if code == 200 else b"", {"Content-Type": "application/javascript"})
                return
            if path == "/hls.min.js":
                if not media.hls:
                    self.reply(404)
                    return
                self.hls_file("hls.min.js")
                return
        if method in ("GET", "HEAD"):
            match = re.fullmatch(r"/api/viewers/([A-Za-z0-9_-]{32})/(hls|hls-hevc)/([^/]+)", path)
            if match:
                key, rendition, filename = match.groups()
                if not media.hls or not HLS_FILE.fullmatch(filename) or not viewers.contains(key):
                    self.reply(404)
                    return
                self.hls_file(filename, target.query, hevc=rendition == "hls-hevc")
                return
        if path == "/api/viewers" and method == "POST":
            key = viewers.create()
            if key:
                self.json(201, {"viewer": key})
            else:
                self.reply(503)
            return
        matched = re.fullmatch(r"/api/viewers/([A-Za-z0-9_-]{32})(?:/(whep|whep-h264)(?:/(" + WHEP_ID + r"))?)?", path)
        if not matched:
            self.reply(404)
            return
        key, endpoint, session = matched.groups()
        if endpoint == "whep-h264" and not media.hls:
            self.reply(404)
            return
        if not endpoint and method == "DELETE":
            viewers.remove(key)
            self.reply(204)
        elif not endpoint and method == "POST":
            if not viewers.renew(key):
                self.reply(404)
                return
            self.json(200, {"generation": media.online(), "compatibility": media.hls is not None})
        elif endpoint and session is None and method == "OPTIONS":
            self.proxy(path, key, endpoint, session)
        elif endpoint and session is None and method == "POST":
            self.proxy(path, key, endpoint, session)
        elif session and method in ("DELETE", "PATCH"):
            self.proxy(path, key, endpoint, session)
        else:
            self.reply(405)

    def hls_file(self, filename, query="", *, hevc=False):
        code, headers, body = self.server.media.hls_file(
            filename, query, hevc=hevc, byte_range=self.headers.get("Range", ""))
        response_headers = {name: headers[name] for name in ("Accept-Ranges", "Content-Range")
                            if name in headers}
        response_headers["Content-Type"] = headers.get("Content-Type", "application/octet-stream")
        self.reply(code, body if code in (200, 206) else b"", response_headers)

    def proxy(self, path, key, endpoint, session):
        method = self.command
        headers = {}
        body = None
        if method == "POST":
            content_type = "application/sdp"
            body = self.read_sdp(content_type)
            headers["Content-Type"] = content_type
        elif method == "PATCH":
            content_type = "application/trickle-ice-sdpfrag"
            body = self.read_sdp(content_type)
            headers = {"Content-Type": content_type, "If-Match": self.headers.get("If-Match", "*")}
        if method in ("POST", "PATCH") and body is None:
            return

        code, answer, headers, new_session = self.server.viewing.request_whep(
            key, method, endpoint == "whep-h264", session, body, headers)
        if new_session:
            headers["Location"] = path + "/" + new_session
        self.reply(code, answer, headers)

    def dispatch(self):
        try:
            self.route()
        except (BrokenPipeError, ConnectionResetError):
            pass
        except (URLError, TimeoutError, OSError, ValueError):
            self.reply(502)

    do_GET = do_HEAD = do_POST = do_PATCH = do_DELETE = do_OPTIONS = dispatch


def required_secret(name):
    secret = os.environ.get(name, "")
    if len(secret) < 20:
        raise SystemExit(f"Set {name} to a secret of at least 20 characters")
    return secret


def cleanup(viewing, stop):
    while not stop.wait(.5):
        viewing.reap(stop=stop)


def stop_server(*_):
    raise KeyboardInterrupt


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=1985)
    parser.add_argument("--media", default="http://127.0.0.1:8889")
    parser.add_argument("--control", default="http://127.0.0.1:9997")
    parser.add_argument("--stream", default="public")
    parser.add_argument("--compatibility-stream", default="public-h264")
    parser.add_argument("--hls", help="private MediaMTX HLS origin")
    parser.add_argument("--cert")
    parser.add_argument("--key")
    args = parser.parse_args()
    if not all(re.fullmatch(r"[A-Za-z0-9_-]+", stream)
               for stream in (args.stream, args.compatibility_stream)):
        parser.error("each stream must be a single path segment")
    if args.hls and args.stream == args.compatibility_stream:
        parser.error("source and compatibility streams must be different")
    if bool(args.cert) != bool(args.key) or not args.cert and args.bind not in ("127.0.0.1", "::1", "localhost"):
        parser.error("public bind requires --cert and --key")
    viewer = b"Basic " + b64encode(("viewer:" + required_secret("EIPC_VIEWER_PASSWORD")).encode())
    board = ("Bearer " + required_secret("EIPC_DEVICE_TOKEN")).encode()
    media = Media(args.media, args.control, args.stream, args.hls,
                  required_secret("EIPC_HLS_TOKEN") if args.hls else None,
                  args.compatibility_stream)
    viewers = Viewers()
    stop = Event()
    with Gateway((args.bind, args.port), media, viewers, viewer, board) as server:
        if args.cert:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(args.cert, args.key)
            server.socket = context.wrap_socket(server.socket, server_side=True, do_handshake_on_connect=False)
        signal.signal(signal.SIGTERM, stop_server)
        reaper = Thread(target=cleanup, args=(server.viewing, stop), daemon=True)
        reaper.start()
        try:
            server.serve_forever()
        except KeyboardInterrupt:
            pass
        finally:
            stop.set()
            reaper.join()
            server.viewing.reap(shutdown=True)


if __name__ == "__main__":
    main()
