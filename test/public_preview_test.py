from email.message import Message
from http.client import HTTPConnection
import json
import os
import re
import shutil
import signal
import subprocess
import sys
from tempfile import TemporaryDirectory
from threading import Thread
from time import monotonic, sleep
from pathlib import Path
import unittest
from unittest.mock import patch

PUBLIC_PREVIEW = Path(__file__).resolve().parents[1] / "scripts" / "public_preview"
sys.path.insert(0, str(PUBLIC_PREVIEW))
sys.path.insert(0, str(PUBLIC_PREVIEW / "cloud"))

from gateway import Gateway, Media, Viewers
from render_cloud import render


class PreviewLifecycleTest(unittest.TestCase):
    def setUp(self):
        self.now = 0
        self.viewers = Viewers(ttl=12, linger=3, clock=lambda: self.now)

    def connect(self, session):
        viewer = self.viewers.create()
        self.assertTrue(self.viewers.begin_offer(viewer))
        self.assertTrue(self.viewers.finish_offer(viewer, session))
        return viewer

    def test_missing_heartbeat_removes_only_expired_viewer(self):
        old = self.connect("old")
        self.now = 5
        alive = self.connect("alive")
        self.now = 12
        self.assertEqual(self.viewers.deletions(), ("old",))
        self.assertFalse(self.viewers.renew(old))
        self.assertTrue(self.viewers.renew(alive))
        self.assertTrue(self.viewers.wanted())
        self.viewers.remove(alive)
        self.assertEqual(set(self.viewers.deletions()), {"old", "alive"})
        self.now = 15
        self.assertFalse(self.viewers.wanted())

    def test_linger_tracks_latest_expiry_after_out_of_order_renewal(self):
        first = self.viewers.create()
        self.now = 1
        self.viewers.create()
        self.now = 2
        self.viewers.renew(first)
        self.now = 14
        self.assertTrue(self.viewers.wanted())
        self.now = 16.5
        self.assertTrue(self.viewers.wanted())
        self.now = 17
        self.assertFalse(self.viewers.wanted())

    def test_expired_inflight_offer_does_not_resurrect_viewer(self):
        viewer = self.viewers.create()
        self.assertTrue(self.viewers.begin_offer(viewer))
        self.assertFalse(self.viewers.begin_offer(viewer))
        self.now = 16
        self.assertFalse(self.viewers.finish_offer(viewer, "orphan"))
        self.assertEqual(self.viewers.deletions(), ("orphan",))
        self.assertFalse(self.viewers.wanted())

    def test_reconnect_replaces_old_media_session_and_keeps_lease(self):
        viewer = self.connect("old")
        self.viewers.begin_offer(viewer)
        self.assertTrue(self.viewers.finish_offer(viewer, "new"))
        self.assertFalse(self.viewers.owns(viewer, "old", retire=True))
        self.assertTrue(self.viewers.owns(viewer, "new"))
        self.assertEqual(self.viewers.deletions(), ("old",))
        self.viewers.deleted("old")
        self.assertEqual(self.viewers.deletions(), ())
        self.assertTrue(self.viewers.wanted())

    def test_whep_session_only_accepts_expected_media_path(self):
        media = Media("http://127.0.0.1:8889", "http://127.0.0.1:9997", "public")
        session = "11111111-1111-1111-1111-111111111111"
        self.assertEqual(media.session(f"/public/whep/{session}"), session)
        self.assertIsNone(media.session(f"http://invalid/public/whep/{session}"))
        self.assertIsNone(media.session(f"/other/whep/{session}"))

    def test_whep_compatibility_resource_is_scoped_and_cleaned_up(self):
        media = Media("http://127.0.0.1:8889", "http://127.0.0.1:9997", "public")
        session = "11111111-1111-1111-1111-111111111111"
        normal = f"{media.whep}/{session}"
        compatible = f"{media.compatibility_whep}/{session}"
        self.assertIsNone(media.session(normal, media.compatibility_whep))
        self.assertEqual(media.session(compatible, media.compatibility_whep), session)
        viewer = self.connect(compatible)
        self.assertFalse(self.viewers.owns(viewer, normal, retire=True))
        self.assertTrue(self.viewers.owns(viewer, compatible, retire=True))
        self.assertEqual(self.viewers.deletions(), (compatible,))
        with patch.object(media, "request", return_value=(204, {}, b"")) as request:
            self.assertTrue(media.close(compatible))
            request.assert_called_once_with(media.http, compatible, "DELETE")

    def test_hls_playlist_forwards_valid_low_latency_requests(self):
        media = Media("http://127.0.0.1:8889", "http://127.0.0.1:9997", "public",
                      "http://127.0.0.1:8888", "hls-token")
        with patch.object(media, "request") as request:
            media.hls_file(
                "video1_stream.m3u8", "_HLS_msn=12&_HLS_part=1&_HLS_skip=v2&ignored=1")
            self.assertEqual(
                request.call_args.args[1],
                "/public-h264/video1_stream.m3u8?_HLS_msn=12&_HLS_part=1&_HLS_skip=v2")
            self.assertEqual(request.call_args.kwargs["headers"]["Authorization"], "Bearer hls-token")

    def test_hls_drops_invalid_playlist_options_and_segment_queries(self):
        media = Media("http://127.0.0.1:8889", "http://127.0.0.1:9997", "public",
                      "http://127.0.0.1:8888", "hls-token")
        with patch.object(media, "request") as request:
            media.hls_file("video1_stream.m3u8", "_HLS_msn=-1&_HLS_part=no&_HLS_skip=INVALID")
            self.assertEqual(request.call_args.args[1], "/public-h264/video1_stream.m3u8")
            media.hls_file("video1_part8.mp4", "_HLS_msn=8")
            self.assertEqual(request.call_args.args[1], "/public-h264/video1_part8.mp4")

    def test_hevc_hls_reads_source_and_passes_native_player_byte_range(self):
        media = Media("http://127.0.0.1:8889", "http://127.0.0.1:9997", "camera",
                      "http://127.0.0.1:8888", "hls-token")
        with patch.object(media, "request") as request:
            media.hls_file("video1_init.mp4", hevc=True, byte_range="bytes=0-1")
            self.assertEqual(request.call_args.args[1], "/camera/video1_init.mp4")
            self.assertEqual(request.call_args.kwargs["headers"],
                             {"Authorization": "Bearer hls-token", "Range": "bytes=0-1"})
            media.hls_file("index.m3u8", hevc=True, byte_range="bytes=0-1")
            self.assertNotIn("Range", request.call_args.kwargs["headers"])


class TestMedia(Media):
    first = "11111111-1111-1111-1111-111111111111"
    second = "22222222-2222-2222-2222-222222222222"

    def __init__(self):
        super().__init__("http://media", "http://control", "camera",
                         "http://hls", "public-test-token", "compatible")
        self.deleted = []
        self.fail_delete = False
        self.on_offer = lambda: None

    def online(self):
        return "test-generation"

    def request(self, base, path, method="GET", body=None, headers=None, **options):
        reply = Message()
        if method == "POST":
            self.on_offer()
            session = self.second if path == self.compatibility_whep else self.first
            reply["Location"] = path + "/" + session
            reply["Content-Type"] = "application/sdp"
            return 201, reply, b"answer"
        if method == "DELETE":
            if self.fail_delete:
                self.fail_delete = False
                return 503, reply, b""
            self.deleted.append(path)
        return 204, reply, b""


class GatewaySessionTest(unittest.TestCase):
    def setUp(self):
        self.now = 0
        self.media = TestMedia()
        self.server = Gateway(("127.0.0.1", 0), self.media,
                              Viewers(clock=lambda: self.now),
                              b"Basic gateway-test", b"Bearer board-test")
        worker = Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.01})
        worker.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(worker.join)
        self.addCleanup(self.server.shutdown)

    def request(self, method, url, body=None, content_type=None):
        connection = HTTPConnection(*self.server.server_address, timeout=2)
        headers = {"Authorization": "Basic gateway-test"}
        if content_type:
            headers["Content-Type"] = content_type
        try:
            connection.request(method, url, body, headers)
            response = connection.getresponse()
            return response.status, response.getheader("Location"), response.read()
        finally:
            connection.close()

    def viewer(self):
        status, _, body = self.request("POST", "/api/viewers")
        self.assertEqual(status, 201)
        return "/api/viewers/" + json.loads(body)["viewer"]

    def test_replacement_scopes_and_retries_old_media_deletion(self):
        viewer = self.viewer()
        status, old, _ = self.request("POST", viewer + "/whep", "offer", "application/sdp")
        self.assertEqual(status, 201)
        status, new, _ = self.request("POST", viewer + "/whep-h264", "offer", "application/sdp")
        self.assertEqual(status, 201)
        self.assertEqual(new, viewer + "/whep-h264/" + self.media.second)
        content_type = "application/trickle-ice-sdpfrag"
        self.assertEqual(self.request("PATCH", old, "ice", content_type)[0], 404)
        self.assertEqual(self.request("PATCH", new, "ice", content_type)[0], 204)
        self.media.fail_delete = True
        self.server.viewing.reap()
        self.assertFalse(self.media.deleted)
        self.server.viewing.reap()
        self.assertEqual(self.media.deleted, ["/camera/whep/" + self.media.first])
        self.assertEqual(self.request("DELETE", viewer)[0], 204)
        self.server.viewing.reap()
        self.assertEqual(self.media.deleted[-1], "/compatible/whep/" + self.media.second)

    def test_offer_finishing_after_expiry_is_retired(self):
        viewer = self.viewer()

        def expire():
            self.now = 16

        self.media.on_offer = expire
        status, location, body = self.request("POST", viewer + "/whep", "offer", "application/sdp")
        self.assertEqual((status, location, body), (404, None, b""))
        self.server.viewing.reap()
        self.assertEqual(self.media.deleted, ["/camera/whep/" + self.media.first])


class CloudConfigTest(unittest.TestCase):
    def test_rendered_consumers_use_the_same_addresses_and_stream_paths(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            health = render(path, "192.0.2.12", 'publisher"&', "segment-token")
            media = (path / "mediamtx.yml").read_text()
            gateway = (path / "embeddedipc-public.service").read_text()
            nginx = (path / "nginx-preview.conf").read_text()
        for text in (media, gateway, nginx):
            self.assertNotRegex(text, r"@[A-Z_]+@")
        for setting, option in (("apiAddress", "control"), ("hlsAddress", "hls"),
                                ("webrtcAddress", "media")):
            address = re.search(r"^" + setting + r": (.+)$", media, re.MULTILINE)[1]
            self.assertIn(f"--{option} http://{address}", gateway)
        self.assertEqual(health, "http://127.0.0.1:29979/v3/config/global/get")
        port = re.search(r"--port (\d+)", gateway)[1]
        self.assertEqual(nginx.count(f"proxy_pass http://127.0.0.1:{port};"), 2)
        self.assertIn("rtsp://127.0.0.1:29854/public-h264", media)
        self.assertIn("--stream public --compatibility-stream public-h264", gateway)
        self.assertIn('pass: ' + json.dumps('publisher"&'), media)
        self.assertNotIn("segment-token", gateway + nginx)


class BoardSupervisorTest(unittest.TestCase):
    def test_public_relay_restarts_without_stopping_capture(self):
        with TemporaryDirectory() as temporary:
            path = Path(temporary)
            launcher = path / "start_public_preview.sh"
            shutil.copyfile(PUBLIC_PREVIEW / "board-service" / launcher.name, launcher)
            fake = """import signal
from pathlib import Path
from time import sleep


def stop(*_):
    Path(role + ".stopped").touch()
    raise SystemExit(0)


signal.signal(signal.SIGTERM, stop)
Path(role + ".ready").touch()
while True:
    sleep(.1)
"""
            for file, role in (("board.py", "demand"), ("start_lan.sh", "capture"),
                               ("mediamtx", "relay")):
                setup = f"role = {role!r}\n"
                if role == "relay":
                    setup += """from pathlib import Path
failed = Path("relay.failed")
if not failed.exists():
    failed.touch()
    raise SystemExit(1)
"""
                script = path / file
                script.write_text("#!/usr/bin/env python3\n" + setup + fake)
                script.chmod(0o700)

            env = dict(os.environ, EIPC_GATEWAY_URL="https://preview.example",
                       EIPC_DEVICE_TOKEN="local-supervisor-test-token", XDG_RUNTIME_DIR=temporary)
            process = subprocess.Popen(["bash", str(launcher)], env=env,
                                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            try:
                deadline = monotonic() + 8
                while not all((path / (role + ".ready")).exists()
                              for role in ("demand", "capture", "relay")):
                    if monotonic() > deadline or process.poll() is not None:
                        self.fail("main capture or public worker failed to start")
                    sleep(.025)
                self.assertTrue((path / "relay.failed").exists())
                self.assertFalse((path / "capture.stopped").exists())
            finally:
                process.terminate()
                try:
                    process.communicate(timeout=6)
                except subprocess.TimeoutExpired:
                    os.killpg(process.pid, signal.SIGKILL)
                    process.communicate()
                    raise
            self.assertEqual(process.returncode, 143)
            for role in ("demand", "capture", "relay"):
                self.assertTrue((path / (role + ".stopped")).exists())


if __name__ == "__main__":
    unittest.main()
