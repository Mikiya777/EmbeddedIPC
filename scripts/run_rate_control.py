#!/usr/bin/env python3
"""Run a repeatable one-variable-at-a-time MPP rate-control comparison."""

import argparse
import csv
import json
from pathlib import Path
import platform
import random
import shutil
import subprocess
import sys

from analyze_encode import analyze, sha256


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--encoder", required=True)
    parser.add_argument("--input", required=True, help="tightly packed fixed NV12 clip")
    parser.add_argument("--output-dir", required=True, help="new experiment directory")
    parser.add_argument("--width", type=int, default=1632)
    parser.add_argument("--height", type=int, default=1224)
    parser.add_argument("--fps", type=int, default=30)
    parser.add_argument("--color-range", choices=["limited", "full"], default="limited")
    parser.add_argument("--repeats", type=int, default=3)
    parser.add_argument("--input-loops", type=int, default=1,
                        help="replay the source N times without expanding its file")
    parser.add_argument("--quality", action="store_true")
    args = parser.parse_args()
    if (not 1 <= args.repeats <= 20 or not 1 <= args.input_loops <= 1000
            or not 1 <= args.fps <= 120
            or not 2 <= args.width <= 4096 or args.width % 2
            or not 2 <= args.height <= 4096 or args.height % 2):
        parser.error("invalid repeat count, dimensions, or fps")
    encoder = Path(args.encoder).resolve(strict=True)
    reference = Path(args.input).resolve(strict=True)
    frame_bytes = args.width * args.height * 3 // 2
    source_frames, trailing = divmod(reference.stat().st_size, frame_bytes)
    frames = source_frames * args.input_loops
    # Ten GOPs for the longest configuration; shorter clips are smoke tests
    # and should use ipc_encode + analyze_encode directly.
    if trailing or not 1200 <= frames <= 1000000:
        parser.error("comparison requires 1200..1000000 complete encoded frames")
    if args.input_loops > 1 and source_frames % 120:
        parser.error("looped comparison needs a source frame count divisible by 120 to align all GOPs")
    capture_path = reference.with_suffix(".capture.json")
    capture_metadata = None
    if capture_path.exists():
        capture_metadata = json.loads(capture_path.read_text())
        expected = {"status": "complete", "width": args.width,
                    "height": args.height, "frames": source_frames,
                    "color_range": args.color_range, "sequence_gaps": 0,
                    "returned_buffers": source_frames}
        if any(capture_metadata.get(key) != value for key, value in expected.items()):
            parser.error("capture metadata differs from requested input or is incomplete")
    if args.quality and (not shutil.which("ffmpeg") or not shutil.which("ffprobe")):
        parser.error("--quality requires ffmpeg and ffprobe")
    directory = Path(args.output_dir).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    manifest = {"schema_version": 1, "status": "running", "platform": platform.platform(),
                "python": sys.version, "reference": str(reference),
                "reference_sha256": sha256(reference), "encoder": str(encoder),
                "encoder_sha256": sha256(encoder), "frames": frames,
                "source_frames": source_frames, "input_loops": args.input_loops,
                "capture_metadata": capture_metadata,
                "arguments": vars(args), "order_seed": 0, "runs": []}
    if args.quality:
        manifest["ffmpeg_version"] = subprocess.check_output(
            ["ffmpeg", "-version"], universal_newlines=True).splitlines()[0]
    if shutil.which("pkg-config"):
        mpp_version = subprocess.run(["pkg-config", "--modversion", "rockchip_mpp"],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                     universal_newlines=True)
        manifest["mpp_pkg_config_version"] = mpp_version.stdout.strip() if mpp_version.returncode == 0 else None
    cases = [("baseline", "cbr", 4000000, 60), ("vbr", "vbr", 4000000, 60),
             ("bps2m", "cbr", 2000000, 60), ("gop30", "cbr", 4000000, 30),
             ("gop120", "cbr", 4000000, 120)]
    jobs = [(repeat, case) for repeat in range(1, args.repeats + 1) for case in cases]
    random.Random(0).shuffle(jobs)
    fields = ["run", "rate_control", "target_bps", "gop", "average_bps", "peak_1s_bps",
              "steady_average_bps", "steady_peak_1s_bps", "encode_p50_us", "encode_p95_us",
              "encode_max_us", "wall_fps", "cpu_percent_one_core", "max_rss_kib", "ssim_all"]
    try:
        with (directory / "comparison.csv").open("x", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=fields)
            writer.writeheader()
            for repeat, (name, mode, bps, gop) in jobs:
                run_name = "{}-r{}".format(name, repeat)
                run_dir = directory / run_name
                run_dir.mkdir()
                output, prefix = run_dir / "video.h264", run_dir / "encode"
                command = [str(encoder), str(reference), str(output), str(args.width),
                           str(args.height), str(args.fps), str(bps), str(gop), mode,
                           args.color_range, "--metrics", str(prefix),
                           "--input-loops", str(args.input_loops)]
                evidence = {"name": run_name, "command": command, "status": "running"}
                manifest["runs"].append(evidence)
                print("Encoding " + run_name, flush=True)
                with (run_dir / "encode.log").open("x") as log:
                    subprocess.run(command, stdout=log, stderr=subprocess.STDOUT,
                                   check=True, timeout=300)
                report = analyze(prefix, reference, output, run_dir / "analysis", args.quality)
                expected = {"width": args.width, "height": args.height,
                            "fps": args.fps, "gop": gop,
                            "rate_control": mode, "target_bps": bps,
                            "color_range": args.color_range}
                if any(report["configured"][key] != value
                       for key, value in expected.items()):
                    raise ValueError("encoder reported a different configuration")
                if not report["gop_matches_configuration"]:
                    raise ValueError("observed IDR positions differ from configured GOP")
                if report["source_frames"] != source_frames or report["input_loops"] != args.input_loops:
                    raise ValueError("encoder reported a different input loop count")
                writer.writerow(dict(zip(fields, [run_name, mode, bps, gop,
                    report["average_bps"], report["peak_1s_bps"], report["steady"]["average_bps"],
                    report["steady"]["peak_1s_bps"], report["encode"]["p50_us"],
                    report["encode"]["p95_us"], report["encode"]["max_us"], report["wall_fps"],
                    report["process_cpu_percent_one_core"], report["max_rss_kib"], report["ssim_all"]])))
                stream.flush()
                evidence["status"] = "complete"
        if (sha256(reference) != manifest["reference_sha256"]
                or sha256(encoder) != manifest["encoder_sha256"]):
            raise ValueError("input or encoder changed during the experiment")
        manifest["status"] = "complete"
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        manifest["status"], manifest["error"] = "failed", str(error)
        raise
    finally:
        with (directory / "manifest.json").open("x") as stream:
            json.dump(manifest, stream, ensure_ascii=False, indent=2, allow_nan=False)
            stream.write("\n")
    print("Comparison saved to " + str(directory))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        sys.exit("comparison failed: {}".format(error))
