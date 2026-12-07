#!/usr/bin/env bash
set -euo pipefail
umask 077

if [[ ${1:-} == --help ]]; then
  printf '%s\n' "Usage: $0 [--seconds SECONDS] [--bps BPS] [--codec h264|h265] [--output FILE]" \
    "H.265 preview is the default. Add --output to record concurrently." \
    "Add --public-rtsp URL --public-demand FILE for a second, on-demand stream."
  exit 0
fi

cd "$(dirname "${BASH_SOURCE[0]}")"
if [[ ! -x ipc_record-lan || ! -x mediamtx || ! -r mediamtx-lan.yml ]]; then
  printf '%s\n' 'Place start_lan.sh next to ipc_record-lan, mediamtx and mediamtx-lan.yml.' >&2
  exit 1
fi
port=${EIPC_LAN_PORT:-8554}
if [[ ! $port =~ ^[1-9][0-9]{0,4}$ ]] || (( port > 65535 )); then
  printf 'Invalid EIPC_LAN_PORT\n' >&2
  exit 2
fi
host=${EIPC_LAN_HOST:-}
if [[ -z $host ]]; then
  read -r host _ <<< "$(hostname -I)"
  host=${host:-127.0.0.1}
fi
mode=preview
for ((index=1; index<=$#; index+=2)); do
  if (( index == $# )); then
    printf 'Missing value for %s\n' "${!index}" >&2
    exit 2
  fi
  case ${!index} in
    --output) mode=both ;;
    --bps|--codec|--seconds|--public-rtsp|--public-demand) ;;
    *) printf 'Unknown option %s\n' "${!index}" >&2; exit 2 ;;
  esac
done

if [[ -n ${EIPC_LAN_LOG_DIR:-} ]]; then
  logs=$EIPC_LAN_LOG_DIR
  mkdir -- "$logs"
else
  logs=$(mktemp -d /tmp/embeddedipc-lan.XXXXXX)
fi
printf 'LAN_LOGS=%s\n' "$logs"

relay=''
camera=''
cleanup() {
  local pid
  for pid in "$camera" "$relay"; do
    if [[ -n $pid ]] && jobs -pr | grep -Fxq "$pid"; then
      kill -TERM "$pid" 2>/dev/null || true
      wait "$pid" 2>/dev/null || true
    fi
  done
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM HUP

wait_log() {
  local file=$1 pattern=$2 pid=$3 attempts=$4 i
  for ((i=0; i<attempts; i++)); do
    if grep -qF "$pattern" "$file"; then return 0; fi
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.1
  done
  tail -n 25 "$file" >&2
  return 1
}

MTX_RTSPADDRESS=":$port" ./mediamtx mediamtx-lan.yml >"$logs/relay.log" 2>&1 &
relay=$!
printf '%s\n' "$relay" >"$logs/relay.pid"
wait_log "$logs/relay.log" '[RTSP] started' "$relay" 60

EMBEDDEDIPC_RTSP_URL="rtsp://127.0.0.1:$port/live" \
  ./ipc_record-lan --lan --mode "$mode" "$@" >"$logs/camera.log" 2>&1 &
camera=$!
if ! wait_log "$logs/relay.log" 'stream is available and online' "$camera" 100; then
  cat "$logs/camera.log" >&2
  exit 1
fi
printf 'LAN_READY=rtsp://%s:%s/live\n' "$host" "$port"
camera_status=0
wait "$camera" || camera_status=$?
camera=''
cat "$logs/camera.log"
exit "$camera_status"
