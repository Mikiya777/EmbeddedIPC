#!/usr/bin/env bash

set -euo pipefail

# 1. 定位项目根目录 
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# 2. 构建参数
IMAGE="embeddedipc-build:debian10"
BUILD_DIR="build/rk3568-debian10"

echo "========== EmbeddedIPC Build =========="
echo "Project: $PROJECT_ROOT"
echo "Image:   $IMAGE"

# 3. 启动 Docker 容器执行 CMake
docker run --rm \
    --platform linux/arm64 \
    --user "$(id -u):$(id -g)" \
    -v "$PROJECT_ROOT:/workspace" \
    -w /workspace \
    "$IMAGE" \
    bash -c "
        cmake -S . -B $BUILD_DIR \
            -DCMAKE_BUILD_TYPE=Debug &&
        cmake --build $BUILD_DIR -j2
    "

echo "========== Build Success =========="
