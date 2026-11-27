#!/usr/bin/env bash

set -euo pipefail

# 1. 定位项目根目录 
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# Keep the capture-only build independent from the target MPP SDK.
IMAGE="embeddedipc-build:debian10"
BUILD_DIR="build/rk3568-debian10"
SDK_MOUNT=()
MPP_OPTIONS=(-DEMBEDDEDIPC_ENABLE_MPP=OFF)

if [[ "$#" == 2 && "$1" == --mpp ]]; then
    SDK_ROOT="$(cd "$2" && pwd -P)"
    BUILD_DIR="build/rk3568-debian10-mpp"
    SDK_MOUNT=(--mount "type=bind,source=$SDK_ROOT,target=/mpp-sdk,readonly")
    MPP_OPTIONS=(-DEMBEDDEDIPC_ENABLE_MPP=ON -DEMBEDDEDIPC_MPP_ROOT=/mpp-sdk)
elif [[ "$#" != 0 ]]; then
    echo "Usage: $0 [--mpp SDK_ROOT]" >&2
    exit 2
fi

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
    ' build "$BUILD_DIR" "${MPP_OPTIONS[@]}"

echo "========== Build Success =========="
