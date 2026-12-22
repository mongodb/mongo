#!/usr/bin/env bash
# Log in to DevProd's ECR for the external_auth suite, whose dns_container_tester.js may build on an
# image from there. The Dockerfile in external_auth/lib/ldap_dns decides which platforms do.
#
# Most of the suite needs no container, so a failed login does not fail the task. If the image does
# need the login, dns_container_tester.js fails and says so.
set -o errexit
set -o nounset
set -o pipefail

DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" >/dev/null 2>&1 && pwd)"

if ! command -v docker >/dev/null 2>&1 && ! command -v podman >/dev/null 2>&1; then
    echo "Neither docker nor podman is installed, skipping ECR login"
    exit 0
fi

if ! bash "$DIR/devprod_ecr_login.sh"; then
    echo "WARNING: ECR login failed. dns_container_tester.js will fail if its image comes from ECR." >&2
fi
