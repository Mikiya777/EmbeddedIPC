#!/usr/bin/env python3
"""Analyze constant-fps, one-input-frame/one-access-unit ipc_encode runs."""

import argparse
import csv
import hashlib
import json
import math
from pathlib import Path
import re
import subprocess


def sha256(path):
    digest = hashlib.sha256()
    with Path(path).open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def percentile(values, percent):
    """Nearest rank; measured integer microseconds, no histogram rounding."""
    return sorted(values)[math.ceil(len(values) * percent / 100) - 1]


def latency(values):
    return {"first_us": values[0], "p50_us": percentile(values, 50),
            "p95_us": percentile(values, 95), "max_us": max(values)}


def peak_bps(sizes, fps):
    """Maximum full one-second window, advanced by one frame."""
    if len(sizes) < fps:
        return None
    window = sum(sizes[:fps])
    peak = window
    for end in range(fps, len(sizes)):
        window += sizes[end] - sizes[end - fps]
        peak = max(peak, window)
    return peak * 8


def stream_format(config):
    codec = config.get("codec", "h264")
    if codec == "h264":
        return "h264"
    if codec == "h265":
        return "hevc"
    raise ValueError("invalid configured codec")


def measure_ssim(encoded, reference, config, frames, directory,
                 ffmpeg="ffmpeg", ffprobe="ffprobe", input_loops=1):
    demuxer = stream_format(config)
    with (directory / "quality.ffprobe.json").open("x") as output, \
            (directory / "quality.ffprobe.log").open("x") as errors:
        subprocess.run(
            [ffprobe, "-v", "error", "-f", demuxer, "-count_frames",
             "-select_streams", "v:0", "-show_entries",
             "stream=codec_name,width,height,nb_read_frames,color_range",
             "-of", "json", str(encoded)],
            check=True, stdout=output, stderr=errors, timeout=120)
    streams = json.loads((directory / "quality.ffprobe.json").read_text())["streams"]
    if len(streams) != 1 or any(int(streams[0][key]) != expected for key, expected in
                              [("width", config["width"]),
                               ("height", config["height"]),
                               ("nb_read_frames", frames)]):
        raise ValueError("decoded dimensions/frame count differ from input")
    if streams[0].get("codec_name") != demuxer:
        raise ValueError("decoded codec differs from configuration")
    fps = config["fps"]
    color_range = config["color_range"]
    if color_range not in ("full", "limited"):
        raise ValueError("invalid reference color range")
    coded_range = streams[0].get("color_range", "unknown")
    if ((color_range == "full" and coded_range != "pc")
            or (color_range == "limited" and coded_range == "pc")):
        raise ValueError("coded color range differs from reference")
    # Explicitly preserve sample range on both sides when converting NV12
    # or deprecated yuvj420p into planar yuv420p for SSIM. Otherwise swscale
    # can silently compress full-range decoded values into limited range.
    graph = ("[0:v]settb=AVTB,setpts=N/({0}*TB),"
             "scale=in_range={1}:out_range={1},format=yuv420p[dist];"
             "[1:v]settb=AVTB,setpts=N/({0}*TB),"
             "scale=in_range={1}:out_range={1},format=yuv420p[ref];"
             "[dist][ref]ssim=stats_file=quality.ssim.log:shortest=1:repeatlast=0"
             ).format(fps, color_range)
    # Use a fixed filter log name in an exclusive result directory. File paths
    # are subprocess arguments, never interpolated into the filter graph.
    with (directory / "quality.ffmpeg.log").open("x") as log:
        subprocess.run(
            [ffmpeg, "-hide_banner", "-nostdin", "-xerror", "-f", demuxer,
             "-i", str(encoded), "-stream_loop", str(input_loops - 1),
             "-f", "rawvideo", "-pixel_format", "nv12",
             "-video_size", "{}x{}".format(config["width"], config["height"]),
             "-framerate", str(fps), "-color_range", "pc" if color_range == "full" else "tv",
             "-i", str(reference), "-filter_complex",
             graph, "-an", "-f", "null", "-"], cwd=str(directory),
            stdout=log, stderr=subprocess.STDOUT, check=True, timeout=120)
    scores = []
    with (directory / "quality.ssim.log").open() as stream:
        for number, line in enumerate(stream, 1):
            match = re.search(r"\bn:(\d+)\b.*\bAll:([0-9.eE+-]+)", line)
            if not match or int(match[1]) != number:
                raise ValueError("SSIM frame order is incomplete")
            score = float(match[2])
            if not math.isfinite(score) or not 0 <= score <= 1:
                raise ValueError("invalid SSIM score")
            scores.append(score)
    if len(scores) != frames:
        raise ValueError("SSIM did not compare every input frame")
    return sum(scores) / frames


def verify_experiment_run(report, reference_hash, source_frames, input_loops,
                          configured):
    """Match an analyzed run to the experiment that requested it."""
    if report["reference_sha256"] != reference_hash:
        raise ValueError("run used a different fixed sample")
    if (report["source_frames"] != source_frames
            or report["input_loops"] != input_loops
            or report["frames"] != source_frames * input_loops):
        raise ValueError("run used a different number of source frames or loops")
    for key, expected in configured.items():
        if report["configured"].get(key) != expected:
            raise ValueError("run used a different " + key)
    if not report["gop_matches_configuration"]:
        raise ValueError("observed IDR positions differ from configured GOP")


def analyze(prefix, reference, encoded, output_dir, quality=False):
    prefix, reference, encoded = map(Path, (prefix, reference, encoded))
    with Path(str(prefix) + ".run.json").open() as stream:
        run = json.load(stream)
    if run.get("schema_version") not in (1, 2) or run.get("status") != "complete":
        raise ValueError("run is not complete or uses an unsupported schema")
    config = run["configured"]
    stream_format(config)
    for key in ("width", "height", "fps", "gop"):
        if type(config[key]) is not int or config[key] <= 0:
            raise ValueError("invalid configured " + key)
    if config["width"] % 2 or config["height"] % 2:
        raise ValueError("NV12 requires even dimensions")
    fps = config["fps"]
    rows = []
    fields = ["sequence", "pts_us", "bytes", "is_idr", "prepare_us", "encode_us"]
    with Path(str(prefix) + ".frames.csv").open(newline="") as stream:
        reader = csv.DictReader(stream)
        if reader.fieldnames != fields:
            raise ValueError("unexpected frame metrics schema")
        for index, row in enumerate(reader):
            row = {key: int(row[key]) for key in fields}
            if (row["sequence"] != index or row["pts_us"] != index * 1000000 // fps
                    or row["bytes"] <= 0 or row["is_idr"] not in (0, 1)
                    or row["prepare_us"] < 0 or row["encode_us"] < 0):
                raise ValueError("invalid, missing, or reordered frame metrics")
            rows.append(row)
    if not rows or not rows[0]["is_idr"]:
        raise ValueError("run has no frames or does not start with an IDR")
    sizes = [row["bytes"] for row in rows]
    total = sum(sizes)
    idrs = [row["sequence"] for row in rows if row["is_idr"]]
    if (run["frames"] != len(rows) or run["bytes"] != total
            or run["idr_frames"] != len(idrs) or encoded.stat().st_size != total):
        raise ValueError("metrics and encoded output disagree")
    source_frames = run.get("source_frames", len(rows))
    input_loops = run.get("input_loops", 1)
    if (type(source_frames) is not int or type(input_loops) is not int
            or source_frames <= 0 or not 1 <= input_loops <= 1000
            or source_frames * input_loops != len(rows)):
        raise ValueError("input loop count differs from encoded frame count")
    if run["schema_version"] == 2 and ("source_frames" not in run or "input_loops" not in run):
        raise ValueError("missing loop metadata")
    if reference.stat().st_size != source_frames * config["width"] * config["height"] * 3 // 2:
        raise ValueError("reference size differs from encoded frame count")
    if run["wall_us"] <= 0 or min(run["cpu_user_us"], run["cpu_system_us"],
                                 run["max_rss_kib"]) < 0:
        raise ValueError("invalid resource measurements")
    first_gop = idrs[1] if len(idrs) > 1 else len(rows)
    steady = sizes[first_gop:]
    encode_times = [row["encode_us"] for row in rows]
    report = {
        "schema_version": 2, "configured": config,
        "source_frames": source_frames, "input_loops": input_loops,
        "loop_boundary_frames": [source_frames * i for i in range(1, input_loops)],
        "reference_sha256": sha256(reference), "encoded_sha256": sha256(encoded),
        "frames": len(rows), "bytes": total, "duration_s": len(rows) / fps,
        "average_bps": total * 8 * fps / len(rows),
        "peak_1s_bps": peak_bps(sizes, fps),
        "first_gop": {"frames": first_gop, "complete": len(idrs) > 1,
                      "average_bps": sum(sizes[:first_gop]) * 8 * fps / first_gop,
                      "peak_1s_bps": peak_bps(sizes[:first_gop], fps)},
        "steady": {"frames": len(steady),
                   "average_bps": sum(steady) * 8 * fps / len(steady) if steady else None,
                   "peak_1s_bps": peak_bps(steady, fps)},
        "idr_frames": len(idrs),
        "gop_matches_configuration": idrs == list(range(0, len(rows), config["gop"])),
        "idr_intervals_frames": [right - left for left, right in zip(idrs, idrs[1:])],
        "prepare": latency([row["prepare_us"] for row in rows]),
        "encode": latency(encode_times),
        "encode_only_fps": len(rows) * 1000000 / sum(encode_times) if sum(encode_times) else None,
        "wall_fps": len(rows) * 1000000 / run["wall_us"],
        "process_cpu_percent_one_core": (run["cpu_user_us"] + run["cpu_system_us"]) * 100 / run["wall_us"],
        "max_rss_kib": run["max_rss_kib"], "ssim_all": None,
        "ssim_method": "yuv420p_preserve_source_range" if quality else None}
    directory = Path(output_dir).resolve()
    directory.mkdir(parents=True, exist_ok=False)
    with (directory / "windows.csv").open("x", newline="") as stream:
        writer = csv.writer(stream)
        writer.writerow(["start_frame", "end_frame_exclusive", "start_s", "end_s", "bps"])
        window = sum(sizes[:fps])
        for start in range(len(rows) - fps + 1):
            if start:
                window += sizes[start + fps - 1] - sizes[start - 1]
            writer.writerow([start, start + fps, start / fps, (start + fps) / fps, window * 8])
    if quality:
        report["ssim_all"] = measure_ssim(encoded.resolve(), reference.resolve(),
                                          config, len(rows), directory,
                                          input_loops=input_loops)
    # Only publish a summary after all requested checks succeed.
    with (directory / "summary.json").open("x") as stream:
        json.dump(report, stream, ensure_ascii=False, indent=2, allow_nan=False)
        stream.write("\n")
    return report


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--metrics-prefix", required=True)
    parser.add_argument("--reference", required=True, help="same tightly packed NV12 input")
    parser.add_argument("--encoded", required=True)
    parser.add_argument("--output-dir", required=True, help="new analysis directory")
    parser.add_argument("--quality", action="store_true", help="also decode and measure SSIM using FFmpeg")
    args = parser.parse_args()
    try:
        report = analyze(args.metrics_prefix, args.reference, args.encoded,
                         args.output_dir, args.quality)
    except (ValueError, KeyError, TypeError, OSError, subprocess.SubprocessError) as error:
        parser.exit(1, "analysis failed: {}\n".format(error))
    print(json.dumps(report, ensure_ascii=False, indent=2, allow_nan=False))


if __name__ == "__main__":
    main()
