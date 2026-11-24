#!/usr/bin/env bash

set -euo pipefail

# 1. 定位项目根目录
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

# 2. 部署配置
TARGET_USER="${TARGET_USER:-cat}"
TARGET_HOST="${TARGET_HOST:-192.168.124.18}"
TARGET_DIR="${TARGET_DIR:-/home/cat}"

BINARY="$PROJECT_ROOT/build/rk3568-debian10/ipc_test"

echo "========== EmbeddedIPC Deploy =========="

# 3. 检查编译产物
if [[ ! -f "$BINARY" ]]; then
    echo "Error: executable not found: $BINARY" >&2
    echo "Please run build.sh first." >&2
    exit 1
fi

# 4. 上传程序
echo "Deploying to $TARGET_USER@$TARGET_HOST"

scp "$BINARY" \
    "$TARGET_USER@$TARGET_HOST:$TARGET_DIR/ipc_test"

echo "========== Deploy Success =========="
