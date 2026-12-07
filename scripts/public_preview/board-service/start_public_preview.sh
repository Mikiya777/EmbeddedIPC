#!/usr/bin/env bash
set -euo pipefail
umask 077
cd "$(dirname "${BASH_SOURCE[0]}")"
: "${EIPC_GATEWAY_URL:?Set the public HTTPS origin}"
: "${EIPC_DEVICE_TOKEN:?Set the board credential}"

runtime=$(mktemp -d "${XDG_RUNTIME_DIR:-/tmp}/embeddedipc-public.XXXXXX")
demand=$runtime/wan.want
relay=''
agent=''
capture=''
cleanup() {
  local pid
  for pid in "$capture" "$agent" "$relay"; do
    if [[ -n $pid ]] && jobs -pr | grep -Fxq "$pid"; then
      kill -TERM "$pid" 2>/dev/null || true
    fi
  done
  wait || true
  rm -f -- "$demand"
  rmdir -- "$runtime"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

supervise_public_worker() {
  local name=$1 child=''
  shift
  stop_worker() {
    if [[ -n $child ]]; then
      kill -TERM "$child" 2>/dev/null || true
      wait "$child" 2>/dev/null || true
    fi
    exit 0
  }
  trap stop_worker TERM INT HUP
  while :; do
    "$@" &
    child=$!
    wait "$child" || true
    child=''
    printf 'Public preview %s stopped, retrying in 2 seconds.\n' "$name" >&2
    sleep 2 &
    child=$!
    wait "$child" || true
    child=''
  done
}

supervise_public_worker relay env -u EIPC_DEVICE_TOKEN ./mediamtx mediamtx-public-board.yml &
relay=$!
supervise_public_worker demand python3 -Bu board.py --gateway "$EIPC_GATEWAY_URL" --demand-file "$demand" &
agent=$!
if (( $# == 0 )); then
  # ipc_record accepts sessions of at most 24 hours. systemd restarts it.
  set -- --seconds 86400
fi
env -u EIPC_DEVICE_TOKEN ./start_lan.sh "$@" \
  --public-rtsp rtsp://127.0.0.1:29554/public --public-demand "$demand" &
capture=$!
# Only completion of the main capture determines this run's result.
wait "$capture"
