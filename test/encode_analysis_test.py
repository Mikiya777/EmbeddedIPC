"""Check metric units, window boundaries, and rejection of inconsistent runs."""

import csv
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
from analyze_encode import analyze, measure_ssim, peak_bps, verify_experiment_run


class EncodeAnalysisTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        self.prefix = self.root / "encode"
        self.reference = self.root / "input.nv12"
        self.encoded = self.root / "video.h264"
        self.reference.write_bytes(bytes(8 * 6))  # Eight 2x2 NV12 frames.
        self.encoded.write_bytes(bytes(36))
        self.run = {"schema_version": 1, "status": "complete",
                    "configured": {"width": 2, "height": 2, "fps": 2, "gop": 4},
                    "frames": 8, "bytes": 36, "idr_frames": 2,
                    "wall_us": 1000000, "cpu_user_us": 100000,
                    "cpu_system_us": 20000, "max_rss_kib": 100}
        self.rows = [[index, index * 500000, index + 1, int(index in (0, 4)),
                      1, index + 1] for index in range(8)]

    def run_analysis(self):
        Path(str(self.prefix) + ".run.json").write_text(json.dumps(self.run))
        with Path(str(self.prefix) + ".frames.csv").open("w", newline="") as stream:
            writer = csv.writer(stream)
            writer.writerow(["sequence", "pts_us", "bytes", "is_idr", "prepare_us", "encode_us"])
            writer.writerows(self.rows)
        return analyze(self.prefix, self.reference, self.encoded, self.root / "analysis")

    def test_rates_percentiles_and_actual_idr_intervals(self):
        report = self.run_analysis()
        self.assertEqual(report["duration_s"], 4)
        self.assertEqual(report["average_bps"], 72)
        self.assertEqual(report["peak_1s_bps"], 120)
        self.assertEqual(report["first_gop"]["average_bps"], 40)
        self.assertEqual(report["first_gop"]["peak_1s_bps"], 56)
        self.assertEqual(report["steady"]["average_bps"], 104)
        self.assertEqual(report["steady"]["peak_1s_bps"], 120)
        self.assertEqual(report["idr_intervals_frames"], [4])
        self.assertTrue(report["gop_matches_configuration"])
        self.assertEqual(report["encode"]["p50_us"], 4)
        self.assertEqual(report["encode"]["p95_us"], 8)
        self.assertEqual(report["process_cpu_percent_one_core"], 12)
        with (self.root / "analysis/windows.csv").open() as stream:
            windows = list(csv.DictReader(stream))
        self.assertEqual(len(windows), 7)
        self.assertEqual(int(windows[-1]["end_frame_exclusive"]), 8)

    def test_sliding_window_crosses_aligned_second_boundary(self):
        self.assertEqual(peak_bps([1, 10, 10, 1], 2), 160)
        self.assertIsNone(peak_bps([10], 2))

    def test_initial_gop_uses_actual_second_idr(self):
        self.rows[4][3], self.rows[3][3] = 0, 1
        report = self.run_analysis()
        self.assertEqual(report["first_gop"]["frames"], 3)
        self.assertEqual(report["idr_intervals_frames"], [3])
        self.assertFalse(report["gop_matches_configuration"])

    def test_sequence_gap_rejected(self):
        self.rows[3][0] = 4
        with self.assertRaisesRegex(ValueError, "reordered"):
            self.run_analysis()

    def test_looped_input_retains_continuous_pts_and_marks_boundaries(self):
        self.run.update(schema_version=2, source_frames=4, input_loops=2)
        self.reference.write_bytes(bytes(4 * 6))
        report = self.run_analysis()
        self.assertEqual(report["loop_boundary_frames"], [4])
        self.assertEqual(report["source_frames"], 4)
        self.assertEqual(report["frames"], 8)
        self.assertEqual(report["duration_s"], 4)
        self.assertEqual(report["average_bps"], 72)

    def test_wrong_loop_count_rejected(self):
        self.run.update(schema_version=2, source_frames=4, input_loops=3)
        with self.assertRaisesRegex(ValueError, "loop count"):
            self.run_analysis()

    def test_missing_loop_metadata_rejected(self):
        self.run["schema_version"] = 2
        with self.assertRaisesRegex(ValueError, "missing loop metadata"):
            self.run_analysis()

    def test_wrong_timebase_rejected(self):
        self.rows[3][1] += 1
        with self.assertRaisesRegex(ValueError, "reordered"):
            self.run_analysis()

    def test_incomplete_reference_rejected(self):
        self.reference.write_bytes(bytes(47))
        with self.assertRaisesRegex(ValueError, "reference size"):
            self.run_analysis()

    def test_truncated_encoded_file_rejected(self):
        self.encoded.write_bytes(bytes(35))
        with self.assertRaisesRegex(ValueError, "disagree"):
            self.run_analysis()

    def test_failed_run_rejected(self):
        self.run["status"] = "failed"
        with self.assertRaisesRegex(ValueError, "not complete"):
            self.run_analysis()

    def test_experiment_identity_matches_legacy_runs_and_rejects_other_inputs(self):
        report = self.run_analysis()
        reference = report["reference_sha256"]
        verify_experiment_run(report, reference, 8, 1, {"fps": 2, "gop": 4})
        for sha, frames, loops, config, error in (
            ("wrong", 8, 1, {"gop": 4}, "fixed sample"),
            (reference, 4, 2, {"gop": 4}, "frames or loops"),
            (reference, 8, 1, {"gop": 2}, "different gop"),
        ):
            with self.subTest(error=error):
                with self.assertRaisesRegex(ValueError, error):
                    verify_experiment_run(report, sha, frames, loops, config)

    def test_existing_analysis_is_preserved(self):
        self.run_analysis()
        before = (self.root / "analysis/summary.json").read_bytes()
        with self.assertRaises(FileExistsError):
            self.run_analysis()
        self.assertEqual((self.root / "analysis/summary.json").read_bytes(), before)


@unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"),
                     "FFmpeg tools are not installed")
class QualityRangeTest(unittest.TestCase):
    def check_lossless(self, color_range):
        encoders = subprocess.check_output(["ffmpeg", "-hide_banner", "-encoders"],
                                           stderr=subprocess.DEVNULL,
                                           universal_newlines=True)
        if not any(len(line.split()) >= 2 and line.split()[1] == "libx264"
                   for line in encoders.splitlines()):
            self.skipTest("lossless H.264 reference encoder not installed")
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            planar, nv12 = [], []
            for reverse in (False, True):
                values = bytes(range(256)) if color_range == "full" else bytes(range(16, 236))
                if reverse:
                    values = values[::-1]
                y = (values * (1024 // len(values) + 1))[:1024]
                u, v = (192, 64) if reverse else (64, 192)
                planar.append(y + bytes([u]) * 256 + bytes([v]) * 256)
                nv12.append(y + bytes([u, v]) * 256)
            (root / "expanded.yuv").write_bytes(b"".join(planar) * 2)
            (root / "reference.nv12").write_bytes(b"".join(nv12))
            range_flag = "pc" if color_range == "full" else "tv"
            subprocess.run(["ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin", "-n",
                            "-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "32x32",
                            "-framerate", "30", "-color_range", range_flag, "-i", str(root / "expanded.yuv"),
                            "-c:v", "libx264", "-preset", "ultrafast", "-qp", "0",
                            "-color_range", range_flag, "-f", "h264", str(root / "lossless.h264")],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            result = root / "analysis"
            result.mkdir()
            score = measure_ssim(root / "lossless.h264", root / "reference.nv12",
                                 {"width": 32, "height": 32, "fps": 30,
                                  "color_range": color_range}, 4, result, input_loops=2)
            self.assertEqual(score, 1.0)
            if color_range == "full":
                mismatch = root / "mismatched-range"
                mismatch.mkdir()
                with self.assertRaisesRegex(ValueError, "coded color range"):
                    measure_ssim(root / "lossless.h264", root / "reference.nv12",
                                 {"width": 32, "height": 32, "fps": 30,
                                  "color_range": "limited"}, 4, mismatch, input_loops=2)

    def test_full_range_lossless_has_no_artificial_quality_loss(self):
        self.check_lossless("full")

    def test_limited_range_lossless_has_no_artificial_quality_loss(self):
        self.check_lossless("limited")


if __name__ == "__main__":
    unittest.main()
