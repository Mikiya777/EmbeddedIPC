#!/usr/bin/env python3
"""Add host-side decoded quality checks to a completed device experiment."""

import argparse
import csv
import json
import math
from pathlib import Path
import platform
import subprocess
import sys

from analyze_encode import analyze, sha256


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--experiment", required=True, help="copied run_rate_control output")
    parser.add_argument("--reference", required=True, help="same original NV12 clip")
    parser.add_argument("--output-dir", required=True, help="new quality result directory")
    args = parser.parse_args()
    experiment = Path(args.experiment).resolve(strict=True)
    reference = Path(args.reference).resolve(strict=True)
    manifest_path = experiment / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    if manifest.get("status") != "complete" or not manifest.get("runs"):
        raise ValueError("device experiment is not complete")
    names = [run["name"] for run in manifest["runs"]]
    if (len(set(names)) != len(names)
            or any(run.get("status") != "complete" for run in manifest["runs"])
            or any(Path(name).name != name or name in (".", "..") for name in names)):
        raise ValueError("invalid or incomplete device run list")
    reference_hash = sha256(reference)
    if reference_hash != manifest["reference_sha256"]:
        raise ValueError("reference SHA-256 differs from the device experiment")
    with (experiment / "comparison.csv").open(newline="") as stream:
        reader = csv.DictReader(stream)
        fields = reader.fieldnames
        original = list(reader)
    rows = {row["run"]: row for row in original}
    if len(rows) != len(original) or set(rows) != set(names):
        raise ValueError("device table differs from its manifest")
    directory = Path(args.output_dir).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    result = {"schema_version": 1, "status": "running", "platform": platform.platform(),
              "python": sys.version, "reference_sha256": reference_hash,
              "device_manifest_sha256": sha256(manifest_path),
              "analyzer_sha256": sha256(Path(__file__).with_name("analyze_encode.py")),
              "ffmpeg_version": subprocess.check_output(
                  ["ffmpeg", "-version"], universal_newlines=True).splitlines()[0],
              "ssim_method": "yuv420p_preserve_source_range", "runs": []}
    try:
        with (directory / "comparison.csv").open("x", newline="") as stream:
            writer = csv.DictWriter(stream, fieldnames=fields + ["ssim_method"])
            writer.writeheader()
            for index, name in enumerate(names, 1):
                print("Analyzing {} ({}/{})".format(name, index, len(names)), flush=True)
                run_dir = experiment / name
                evidence = {"name": name, "status": "running"}
                result["runs"].append(evidence)
                report = analyze(run_dir / "encode", reference,
                                 run_dir / "video.h264", directory / name, quality=True)
                row = dict(rows[name])
                config = report["configured"]
                if (report["reference_sha256"] != reference_hash
                        or not report["gop_matches_configuration"]
                        or report["frames"] != manifest["frames"]
                        or report["source_frames"] != manifest.get("source_frames", manifest["frames"])
                        or report["input_loops"] != manifest.get("input_loops", 1)
                        or config["rate_control"] != row["rate_control"]
                        or config["target_bps"] != int(row["target_bps"])
                        or config["gop"] != int(row["gop"])):
                    raise ValueError("host analysis differs from device metadata")
                metrics = {"average_bps": report["average_bps"],
                           "peak_1s_bps": report["peak_1s_bps"],
                           "steady_average_bps": report["steady"]["average_bps"],
                           "steady_peak_1s_bps": report["steady"]["peak_1s_bps"],
                           "encode_p50_us": report["encode"]["p50_us"],
                           "encode_p95_us": report["encode"]["p95_us"],
                           "encode_max_us": report["encode"]["max_us"],
                           "wall_fps": report["wall_fps"],
                           "cpu_percent_one_core": report["process_cpu_percent_one_core"],
                           "max_rss_kib": report["max_rss_kib"]}
                for key, value in metrics.items():
                    if ((value is None and row[key] != "")
                            or (value is not None and not math.isclose(float(row[key]), value,
                                                                      rel_tol=1e-9, abs_tol=1e-6))):
                        raise ValueError("device metric changed: " + key)
                row["ssim_all"] = report["ssim_all"]
                row["ssim_method"] = report["ssim_method"]
                writer.writerow(row)
                stream.flush()
                evidence.update(status="complete", encoded_sha256=report["encoded_sha256"])
        if sha256(reference) != reference_hash:
            raise ValueError("reference changed during quality analysis")
        result["status"] = "complete"
    except (ValueError, KeyError, TypeError, OSError, subprocess.SubprocessError) as error:
        result["status"], result["error"] = "failed", str(error)
        raise
    finally:
        with (directory / "quality-manifest.json").open("x") as stream:
            json.dump(result, stream, ensure_ascii=False, indent=2, allow_nan=False)
            stream.write("\n")
    print("Quality results saved to " + str(directory))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, TypeError, OSError, subprocess.SubprocessError) as error:
        sys.exit("host quality analysis failed: {}".format(error))
