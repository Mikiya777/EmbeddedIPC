#!/usr/bin/env python3
"""Run the public preview worker for as long as the gateway requests it."""

import argparse
import json
import os
from pathlib import Path
import signal
import ssl
import subprocess
from threading import Event
from time import monotonic
from urllib.error import URLError
from urllib.parse import urlsplit
from urllib.request import ProxyHandler, Request, build_opener, HTTPSHandler, HTTPRedirectHandler


class NoRedirect(HTTPRedirectHandler):
    def redirect_request(self, *args, **kwargs):
        return None


def stop_process(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def set_demand_file(path, wanted):
    if wanted:
        path.touch(mode=0o600)
    else:
        try:
            path.unlink()
        except FileNotFoundError:
            pass


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--gateway", required=True)
    parser.add_argument("--ca")
    parser.add_argument("--demand-file", type=Path)
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    base = urlsplit(args.gateway)
    if base.scheme != "https" or not base.hostname or base.path not in ("", "/") or base.query or base.fragment:
        parser.error("--gateway must be an HTTPS origin")
    command = args.command[1:] if args.command[:1] == ["--"] else args.command
    if bool(command) == bool(args.demand_file):
        parser.error("provide --demand-file or a standalone preview worker command after --")
    token = os.environ.get("EIPC_DEVICE_TOKEN", "")
    if len(token) < 20:
        parser.error("set EIPC_DEVICE_TOKEN")
    worker_env = {key: value for key, value in os.environ.items() if key != "EIPC_DEVICE_TOKEN"}
    request = Request(args.gateway.rstrip("/") + "/api/device",
                      headers={"Authorization": "Bearer " + token})
    context = ssl.create_default_context(cafile=args.ca)
    opener = build_opener(NoRedirect(), ProxyHandler({}), HTTPSHandler(context=context))
    stop = Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stop.set())
    child = None
    valid_until = 0
    last = None
    if args.demand_file:
        set_demand_file(args.demand_file, False)
    try:
        while not stop.is_set():
            decision = None
            try:
                with opener.open(request, timeout=2) as response:
                    decision = json.load(response)["start"]
                if type(decision) is not bool:
                    raise ValueError("invalid device response")
                valid_until = monotonic() + 8 if decision else 0
                if decision != last:
                    print("demand=" + ("start" if decision else "idle"), flush=True)
                    last = decision
            except (URLError, OSError, ValueError, KeyError):
                if last is not None:
                    print("device control unavailable", flush=True)
                    last = None
                decision = None
            if args.demand_file:
                # On loss of control, stop refreshing. The board pipeline
                # expires the last request even if this process is killed.
                if decision is not None:
                    set_demand_file(args.demand_file, decision)
                stop.wait(1)
                continue
            if monotonic() < valid_until and not stop.is_set():
                if child is None or child.poll() is not None:
                    try:
                        child = subprocess.Popen(command, env=worker_env)
                    except OSError:
                        print("could not start preview worker", flush=True)
            elif child is not None:
                stop_process(child)
                child = None
                print("preview worker stopped", flush=True)
            stop.wait(1)
    finally:
        if args.demand_file:
            set_demand_file(args.demand_file, False)
        if child is not None:
            stop_process(child)


if __name__ == "__main__":
    main()
