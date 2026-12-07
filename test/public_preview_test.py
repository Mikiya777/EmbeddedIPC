import sys
from pathlib import Path
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts" / "public_preview"))

from gateway import Media, Viewers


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


if __name__ == "__main__":
    unittest.main()
