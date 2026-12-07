#!/usr/bin/env bash
set -euo pipefail
umask 077

if (( $# != 3 )); then
  printf 'Usage: bash %s staging|certificate|activate PUBLIC_IPV4 NGINX_CONFIG_FILE\n' "$0" >&2
  exit 2
fi
mode=$1
public_ip=$(python3 -c 'import ipaddress, sys; print(ipaddress.IPv4Address(sys.argv[1]))' "$2")
nginx_file=$3
cd "$(dirname "${BASH_SOURCE[0]}")"
deployment=$PWD
root=/opt/embeddedipc-public
acme=$root/acme
live=$acme/config/live/embeddedipc-public
media_name=embeddedipc-public-media
media_image=bluenviron/mediamtx:1.22.1-ffmpeg
certbot=certbot/certbot:v5.4.0

install_nginx() {
  local input=$1 output=$2 previous
  previous=$(mktemp)
  if [[ -e $output ]]; then
    cp -- "$output" "$previous"
  fi
  install -m 644 "$input" "$output"
  if ! nginx -t; then
    if [[ -s $previous ]]; then
      install -m 644 "$previous" "$output"
    else
      : > "$output"
    fi
    rm -- "$previous"
    return 1
  fi
  rm -- "$previous"
  nginx -s reload
}

request_certificate() {
  if [[ -s $nginx_file ]] && ! cmp -s acme-location.conf "$nginx_file"; then
    printf 'Use a dedicated ACME include or configure the EmbeddedIPC webroot in the current site.\n' >&2
    exit 1
  fi
  install -d -m 755 "$root" "$acme" "$acme/www"
  install_nginx acme-location.conf "$nginx_file"
  local -a staging=()
  local config=$acme/config
  if [[ $mode == staging ]]; then
    config=$acme/staging
    staging=(--staging)
  fi
  install -d -m 700 "$config"
  docker run --rm --mount "type=bind,src=$acme/www,dst=/var/www/acme" \
    --mount "type=bind,src=$config,dst=/etc/letsencrypt" "$certbot" \
    certonly "${staging[@]}" --non-interactive --agree-tos --register-unsafely-without-email \
    --cert-name embeddedipc-public --preferred-profile shortlived --ip-address "$public_ip" \
    --webroot -w /var/www/acme --keep-until-expiring
}

activate() {
  openssl x509 -in "$live/fullchain.pem" -noout -checkend 3600
  openssl x509 -in "$live/fullchain.pem" -noout -checkip "$public_ip" |
    grep -Fx "IP $public_ip does match certificate"
  install -d -m 755 "$root/app"
  install -d -m 700 "$root/media"
  install -m 644 ../gateway.py ../index.html ../preview.js "$root/app/"
  if [[ ! -e $root/gateway.env ]]; then
    printf 'EIPC_VIEWER_PASSWORD=%s\nEIPC_DEVICE_TOKEN=%s\n' \
      "$(openssl rand -hex 24)" "$(openssl rand -hex 32)" > "$root/gateway.env"
  fi
  if ! grep -q '^EIPC_HLS_TOKEN=' "$root/gateway.env"; then
    printf 'EIPC_HLS_TOKEN=%s\n' "$(openssl rand -hex 32)" >> "$root/gateway.env"
  fi
  if [[ ! -e $root/media/publisher.key ]]; then
    openssl rand -hex 32 > "$root/media/publisher.key"
  fi
  if [[ ! -s $root/media/server.crt || ! -s $root/media/server.key ]]; then
    openssl req -x509 -newkey rsa:2048 -nodes -days 365 \
      -subj /CN=EmbeddedIPC-RTMPS -addext "subjectAltName=IP:$public_ip" \
      -keyout "$root/media/server.key" -out "$root/media/server.crt" 2>/dev/null
  fi
  local publisher hls_token
  read -r publisher < "$root/media/publisher.key"
  hls_token=$(sed -n 's/^EIPC_HLS_TOKEN=//p' "$root/gateway.env")
  sed -e 's/127.0.0.1:9997/127.0.0.1:29979/' \
      -e 's/127.0.0.1:8889/127.0.0.1:29889/' \
      -e '/^rtsp: false$/c\rtsp: true\nrtspAddress: 127.0.0.1:29854\nrtspTransports: [tcp]' \
      -e "/^hls: false$/c\hls: true\nhlsAddress: 127.0.0.1:29888\nhlsVariant: fmp4\nhlsSegmentMaxSize: 2M\nhlsMuxerCloseAfter: 6s\nhlsCDNSecret: $hls_token" \
      -e '/^      - action: api/i\      - action: read\n        path: public-h264\n      - action: publish\n        path: public-h264' \
      -e "/^webrtcLocalUDPAddress:/a webrtcLocalTCPAddress: :28000" \
      -e "s/preview.example.com/$public_ip/g" -e "s/REPLACE/$publisher/g" \
      ../../../config/mediamtx-public-cloud.yml > "$root/media/mediamtx.yml.next"
  cat mediamtx-compat-path.yml >> "$root/media/mediamtx.yml.next"
  docker image inspect "$media_image" >/dev/null 2>&1 || docker pull "$media_image"
  mv -f -- "$root/media/mediamtx.yml.next" "$root/media/mediamtx.yml"
  local previous=""
  local current
  if current=$(docker container inspect --format '{{.Config.Image}}' "$media_name" 2>/dev/null) &&
      [[ $current != "$media_image" ]]; then
    previous=$media_name-before-compat
    docker stop "$media_name" >/dev/null
    docker rename "$media_name" "$previous"
  fi
  if ! docker container inspect "$media_name" >/dev/null 2>&1; then
    docker run -d --name "$media_name" --restart unless-stopped --network host \
      --mount "type=bind,src=$root/media,dst=/deployment,readonly" --workdir /deployment \
      "$media_image" /deployment/mediamtx.yml >/dev/null
  else
    docker start "$media_name" >/dev/null
  fi
  curl -fsS --retry 10 --retry-connrefused --retry-delay 1 \
    http://127.0.0.1:29979/v3/config/global/get >/dev/null
  if [[ -n $previous ]]; then
    docker rm "$previous" >/dev/null
  fi
  install -m 644 embeddedipc-public.service embeddedipc-public-renew.{service,timer} /etc/systemd/system/
  systemctl daemon-reload
  systemctl enable embeddedipc-public.service
  systemctl restart embeddedipc-public.service
  sed "s/__PUBLIC_IPV4__/$public_ip/g" nginx-preview.conf.in > "$root/nginx-preview.conf"
  install_nginx "$root/nginx-preview.conf" "$nginx_file"
  systemctl enable --now embeddedipc-public-renew.timer
  printf 'Preview URL: https://%s/\n' "$public_ip"
}

case $mode in
  staging|certificate) request_certificate ;;
  activate) activate ;;
  *) printf 'Unknown deployment stage: %s\n' "$mode" >&2; exit 2 ;;
esac
