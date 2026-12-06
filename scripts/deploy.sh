#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
source "$SCRIPT_DIR/build_artifacts.sh"

TARGET_USER="${TARGET_USER:-cat}"
TARGET_HOST="${TARGET_HOST:-192.168.124.18}"
TARGET_DIR="${TARGET_DIR:-/home/cat}"
if [[ $# == 1 && $1 == --help ]]; then
    printf '%s\n' "Usage: $0 [--profile capture|mpp|rtsp|rtmp [--program NAME]]"
    exit 0
fi

legacy=false
if [[ $# == 0 ]]; then
    legacy=true
    profile=capture
elif [[ ( $# == 2 || $# == 4 ) && $1 == --profile ]]; then
    profile=$2
else
    echo "Usage: $0 [--profile capture|mpp|rtsp|rtmp [--program NAME]]" >&2
    exit 2
fi
select_profile "$profile"
program=${BUILD_PROGRAMS[0]}
if [[ $# == 4 ]]; then
    if [[ $3 != --program ]]; then
        echo "Expected --program NAME" >&2
        exit 2
    fi
    program=$4
fi
supported=false
for candidate in "${BUILD_PROGRAMS[@]}"; do
    if [[ $program == "$candidate" ]]; then supported=true; break; fi
done
if ! "$supported"; then
    echo "$program is not built by profile $profile" >&2
    exit 2
fi

directory="$PROJECT_ROOT/$BUILD_DIR"
binary="$directory/$program"
if [[ ! -x $binary ]]; then
    echo "Missing executable: $binary. Run build.sh for this profile first." >&2
    exit 1
fi
digest=$(sha256_file "$binary")
[[ $digest =~ ^[0-9a-f]{64}$ ]]
manifest="$directory/artifacts.sha256"
if [[ -f $manifest ]] || ! "$legacy"; then
    if [[ ! -f $manifest ]] || ! grep -Fxq -- "$digest  $program" "$manifest"; then
        echo "Executable does not match a completed build: $binary" >&2
        exit 1
    fi
fi

# Keep the original no-argument destination. Profile deployments keep each
# verified binary at its own path so an acceptance run can select it directly.
name=$program
if ! "$legacy"; then name="$program-$digest"; fi
ssh_options=()
if [[ -n ${EMBEDDEDIPC_BOARD_SOCKET:-} ]]; then
    ssh_options=(-S "$EMBEDDEDIPC_BOARD_SOCKET")
fi
shell_quote() {
    local escaped=${1//\'/\'\\\'\'}
    printf "'%s'" "$escaped"
}
install_script='
    set -eu
    destination=$1/$2
    temporary=$(mktemp "$destination.tmp.XXXXXX")
    trap '\''rm -f -- "$temporary"'\'' EXIT
    cat > "$temporary"
    actual=$(sha256sum < "$temporary")
    test "${actual%% *}" = "$3"
    chmod 755 "$temporary"
    mv -f -- "$temporary" "$destination"
'
ssh "${ssh_options[@]}" "$TARGET_USER@$TARGET_HOST" \
    "sh -c $(shell_quote "$install_script") sh $(shell_quote "$TARGET_DIR") $(shell_quote "$name") $(shell_quote "$digest")" \
    < "$binary"
printf 'DEPLOYED_PATH=%s/%s\nDEPLOYED_SHA256=%s\n' "${TARGET_DIR%/}" "$name" "$digest"
