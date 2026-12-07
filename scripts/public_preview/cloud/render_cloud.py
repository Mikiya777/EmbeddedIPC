"""Render the public media topology without touching a running deployment."""

import argparse
from ipaddress import IPv4Address
import json
import os
from pathlib import Path
import re


HOME = Path(__file__).resolve().parent
PORTS = {"gateway": 29850, "rtsp": 29854, "hls": 29888,
         "whep": 29889, "control": 29979}
STREAM = "public"
COMPATIBILITY_STREAM = "public-h264"
PLACEHOLDER = re.compile(r"@([A-Z][A-Z0-9_]*)@")


def render(output, public_ip, publisher, hls_secret):
    if not publisher or not hls_secret:
        raise ValueError("public media credentials must be nonempty")
    values = {f"{name.upper()}_ADDRESS": f"127.0.0.1:{port}"
              for name, port in PORTS.items()}
    values.update({
        "PUBLIC_IPV4": str(IPv4Address(public_ip)),
        "GATEWAY_PORT": str(PORTS["gateway"]),
        "STREAM": STREAM,
        "COMPATIBILITY_STREAM": COMPATIBILITY_STREAM,
        "PUBLISHER_SECRET": json.dumps(publisher),
        "HLS_SECRET": json.dumps(hls_secret),
    })
    templates = {
        "mediamtx.yml": HOME.parents[2] / "config" / "mediamtx-public-cloud.yml.in",
        "embeddedipc-public.service": HOME / "embeddedipc-public.service.in",
        "nginx-preview.conf": HOME / "nginx-preview.conf.in",
    }
    artifacts = {}
    for name, template in templates.items():
        artifacts[name] = PLACEHOLDER.sub(
            lambda match: values[match[1]], template.read_text(encoding="utf-8"))
    for name, content in artifacts.items():
        with (output / name).open("x", encoding="utf-8") as path:
            path.write(content)
    return f'http://{values["CONTROL_ADDRESS"]}/v3/config/global/get'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("public_ip", type=IPv4Address)
    parser.add_argument("publisher_key", type=Path)
    parser.add_argument("gateway_env", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    os.umask(0o077)
    entries = [line.partition("=")[2] for line in args.gateway_env.read_text().splitlines()
               if line.startswith("EIPC_HLS_TOKEN=")]
    if len(entries) != 1:
        parser.error("expected one EIPC_HLS_TOKEN in the gateway environment")
    try:
        health_url = render(args.output, args.public_ip,
                            args.publisher_key.read_text().strip(), entries[0])
        print(health_url)
    except (KeyError, OSError, ValueError):
        parser.exit(1, "Could not render the public media configuration.\n")


if __name__ == "__main__":
    main()
