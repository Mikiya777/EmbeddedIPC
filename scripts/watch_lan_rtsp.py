#!/usr/bin/env python3
"""Watch an RTSP feed with ffplay and reopen the session after a disconnect."""

import argparse
from queue import Empty, SimpleQueue
import re
import shutil
import subprocess
from threading import Thread
from time import monotonic, sleep
from urllib.parse import urlsplit


RETRY_SECONDS = 1
FRAME_TIMEOUT_SECONDS = 8
FRAME = re.compile(r"showinfo.*\bn:\s*\d+\s+pts:.*\bs:\d+x\d+")


def player_command(url, *, autoexit=False, title="EmbeddedIPC LAN"):
    command = [
        "ffplay", "-hide_banner", "-loglevel", "info", "-nostats",
        "-rtsp_transport", "tcp", "-timeout", "8000000",
        "-analyzeduration", "1000000", "-probesize", "1000000",
        "-window_title", title, "-vf", "showinfo=checksum=0",
    ]
    if autoexit:
        command.append("-autoexit")
    return [*command, url]


def report_frames(source, frames):
    try:
        for line in source:
            if FRAME.search(line):
                frames.put(monotonic())
    finally:
        frames.put(None)


def play(url):
    frames = SimpleQueue()
    with subprocess.Popen(
        player_command(url, autoexit=True), stdin=subprocess.DEVNULL,
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, encoding="utf-8",
        errors="replace", start_new_session=True,
    ) as player:
        output = Thread(target=report_frames, args=(player.stderr, frames), daemon=True)
        output.start()
        first_frame = True
        last_frame = monotonic()
        try:
            while True:
                remaining = max(0, FRAME_TIMEOUT_SECONDS - (monotonic() - last_frame))
                try:
                    frame = frames.get(timeout=remaining)
                except Empty:
                    return f"No decoded frames for {FRAME_TIMEOUT_SECONDS:g} seconds"
                if frame is None:
                    return "Playback session ended"
                last_frame = frame
                if first_frame:
                    print("Video is playing.", flush=True)
                    first_frame = False
        finally:
            if player.poll() is None:
                player.terminate()
                try:
                    player.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    player.kill()
                    player.wait()
            output.join(timeout=3)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("url", help="RTSP URL of the camera, including its stream path.")
    args = parser.parse_args()
    try:
        parsed = urlsplit(args.url)
        if parsed.scheme != "rtsp" or not parsed.hostname:
            raise ValueError
    except ValueError:
        parser.error("Specify an rtsp:// URL with a host.")
    if not shutil.which("ffplay"):
        parser.error("ffplay must be installed and available on PATH.")

    print("Automatic reconnect is active. Press Ctrl+C here to stop.", flush=True)
    try:
        while True:
            print("Opening the RTSP viewer.", flush=True)
            reason = play(args.url)
            print(f"{reason}. Retrying in {RETRY_SECONDS} second.", flush=True)
            sleep(RETRY_SECONDS)
    except KeyboardInterrupt:
        return 0
    except OSError as error:
        parser.exit(1, f"Could not start the viewer: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
