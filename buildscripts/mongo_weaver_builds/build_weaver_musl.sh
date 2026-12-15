#!/usr/bin/env bash
set -euo pipefail

if [[ "${1:-}" == --help || "${1:-}" == -h ]]; then
    echo 'Usage: [ARCH=all|ppc64le|s390x] [OUT_DIR=dist] [JOBS=4] build_weaver_musl.sh'
    exit 0
fi
if (($# != 0)); then
    echo 'Pass architecture and build options through ARCH, OUT_DIR, and JOBS.' >&2
    exit 2
fi

case "${ARCH:-all}" in
all) architectures=(ppc64le s390x) ;;
ppc64le | ppc) architectures=(ppc64le) ;;
s390x | 390x) architectures=(s390x) ;;
*)
    echo "Unsupported ARCH='$ARCH'. Expected all, ppc64le, or s390x." >&2
    exit 2
    ;;
esac

jobs="${JOBS:-4}"
if [[ ! "$jobs" =~ ^[1-9][0-9]*$ ]]; then
    echo 'JOBS must be a positive integer.' >&2
    exit 2
fi

script_dir="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
output_dir="${OUT_DIR:-$PWD/dist}"
mkdir -p -- "$output_dir"
output_dir="$(cd -- "$output_dir" && pwd)"
build_output="$(mktemp -d "$output_dir/.weaver-build.XXXXXXXX")"
trap 'rm -rf -- "$build_output"' EXIT

for arch in "${architectures[@]}"; do
    echo "==> Build static Weaver for $arch"
    docker buildx build \
        --platform "linux/$arch" \
        --build-arg "JOBS=$jobs" \
        --output "type=local,dest=$build_output/$arch" \
        "$script_dir"
done

for arch in "${architectures[@]}"; do
    for artifact in "$build_output/$arch/"*; do
        mv -f -- "$artifact" "$output_dir/"
        echo "Wrote $output_dir/${artifact##*/}"
    done
done
