#!/usr/bin/env bash

# Shared build directories and executable sets for build and deployment.
select_profile() {
    case "$1" in
        capture)
            BUILD_DIR=build/rk3568-debian10
            BUILD_PROGRAMS=(ipc_test ipc_capture_fixture)
            ;;
        mpp)
            BUILD_DIR=build/rk3568-debian10-mpp
            BUILD_PROGRAMS=(ipc_record ipc_encode ipc_test ipc_capture_fixture)
            ;;
        rtmp|rtsp)
            BUILD_DIR=build/rk3568-debian10-mpp-rtmp
            BUILD_PROGRAMS=(ipc_record ipc_encode ipc_test ipc_capture_fixture)
            ;;
        *)
            echo "Unknown build profile: $1" >&2
            return 2
            ;;
    esac
}

sha256_file() {
    if command -v sha256sum >/dev/null; then
        sha256sum < "$1"
    else
        shasum -a 256 < "$1"
    fi | cut -d ' ' -f 1
}

write_artifact_manifest() (
    local directory=$1 temporary name digest
    temporary=$(mktemp "$directory/.artifacts.XXXXXX")
    trap 'rm -f -- "$temporary"' EXIT
    for name in "${BUILD_PROGRAMS[@]}"; do
        test -x "$directory/$name"
        digest=$(sha256_file "$directory/$name")
        [[ $digest =~ ^[0-9a-f]{64}$ ]]
        printf '%s  %s\n' "$digest" "$name"
    done > "$temporary"
    mv -f -- "$temporary" "$directory/artifacts.sha256"
)
