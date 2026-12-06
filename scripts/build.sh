#!/usr/bin/env bash

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
source "$SCRIPT_DIR/build_artifacts.sh"

# Keep the capture-only build independent from the target MPP SDK.
IMAGE="embeddedipc-build:debian10"
PROFILE=capture
SDK_MOUNT=()
MPP_OPTIONS=(-DEMBEDDEDIPC_ENABLE_MPP=OFF)
RTMP_OPTION=-DEMBEDDEDIPC_ENABLE_RTMP=OFF

if [[ "$#" -ge 2 && "$1" == --mpp ]]; then
    SDK_ROOT="$(cd "$2" && pwd -P)"
    PROFILE=mpp
    SDK_MOUNT=(--mount "type=bind,source=$SDK_ROOT,target=/mpp-sdk,readonly")
    MPP_OPTIONS=(-DEMBEDDEDIPC_ENABLE_MPP=ON -DEMBEDDEDIPC_MPP_ROOT=/mpp-sdk)
    shift 2
    if [[ "$#" == 1 && ( "$1" == --rtmp || "$1" == --rtsp ) ]]; then
        IMAGE="embeddedipc-build:debian10-rtmp"
        PROFILE=rtmp
        RTMP_OPTION=-DEMBEDDEDIPC_ENABLE_RTMP=ON
        shift
    fi
fi
if [[ "$#" != 0 ]]; then
    echo "Usage: $0 [--mpp SDK_ROOT [--rtsp|--rtmp]]" >&2
    exit 2
fi

select_profile "$PROFILE"
rm -f -- "$PROJECT_ROOT/$BUILD_DIR/artifacts.sha256"

echo "========== EmbeddedIPC Build =========="
echo "Project: $PROJECT_ROOT"
echo "Image:   $IMAGE"

docker run --rm \
    --platform linux/arm64 \
    --user "$(id -u):$(id -g)" \
    -v "$PROJECT_ROOT:/workspace" \
    -w /workspace \
    ${SDK_MOUNT[@]+"${SDK_MOUNT[@]}"} \
    "$IMAGE" \
    bash -ec '
        build_dir=$1
        shift
        cmake -S . -B "$build_dir" -DCMAKE_BUILD_TYPE=Debug "$@"
        cmake --build "$build_dir" -j2
    ' build "$BUILD_DIR" "${MPP_OPTIONS[@]}" "$RTMP_OPTION"

write_artifact_manifest "$PROJECT_ROOT/$BUILD_DIR"
echo "Artifacts: $PROJECT_ROOT/$BUILD_DIR/artifacts.sha256"
echo "========== Build Success =========="
