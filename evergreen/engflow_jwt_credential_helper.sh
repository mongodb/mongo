#!/bin/bash
# Bazel credential helper (https://github.com/bazelbuild/proposals/blob/main/designs/2022-06-07-bazel-credential-helpers.md)
# that authenticates to EngFlow with the static ci-release-2026 JWT downloaded by the
# "get engflow release jwt" Evergreen command. Bazel runs it with the request URI as JSON on stdin
# and expects the headers to attach as JSON on stdout.
set -o errexit
set -o nounset
set -o pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"
token_file="${ENGFLOW_JWT_FILE:-$DIR/../.tmp/ci_release_2026_jwt.txt}"

if [[ ! -s "$token_file" ]]; then
    echo "engflow_jwt_credential_helper: no JWT at $token_file" >&2
    exit 1
fi

token="$(tr -d '[:space:]' <"$token_file")"
# A JWT is three base64url segments, so it needs no JSON escaping; refuse anything else.
if [[ ! "$token" =~ ^[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+\.[A-Za-z0-9_-]+$ ]]; then
    echo "engflow_jwt_credential_helper: $token_file does not contain a JWT" >&2
    exit 1
fi

printf '{"headers":{"x-engflow-auth-method":["jwt-v0"],"x-engflow-auth-token":["%s"]}}\n' "$token"
