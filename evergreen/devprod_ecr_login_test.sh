#!/usr/bin/env bash
# Tests devprod_ecr_login.sh and external_auth_ecr_login.sh with stand-ins for aws, docker and podman.

set -euo pipefail

scripts="${TEST_SRCDIR}/${TEST_WORKSPACE}/evergreen"
bash_path="$(command -v bash)"

# run_case <name> <script> <engine or "none"> <failing logins> <expected exit code> <expected logins>
run_case() {
    local name=$1 script=$2 engine=$3 failures=$4 want_status=$5 want_logins=$6
    local bin status=0
    bin="$(mktemp -d "${TEST_TMPDIR}/bin.XXXXXX")"
    export LOGIN_LOG="$bin/logins" LOGIN_FAILURES="$failures"
    : >"$LOGIN_LOG"
    for tool in bash cat dirname wc; do ln -s "$(command -v "$tool")" "$bin/$tool"; done
    printf '#!%s\n' "$bash_path" >"$bin/sleep"
    printf '#!%s\necho token\n' "$bash_path" >"$bin/aws"
    chmod +x "$bin/sleep" "$bin/aws"
    if [[ "$engine" != none ]]; then
        {
            echo "#!$bash_path"
            cat <<'STUB'
[[ "$(cat)" == token && "$*" == "login --username AWS --password-stdin "*.amazonaws.com ]] || exit 90
echo login >>"$LOGIN_LOG"
[[ $(wc -l <"$LOGIN_LOG") -gt $LOGIN_FAILURES ]]
STUB
        } >"$bin/$engine"
        chmod +x "$bin/$engine"
    fi

    PATH="$bin" "$bash_path" "$scripts/$script" || status=$?
    local logins
    logins=$(wc -l <"$LOGIN_LOG")
    if [[ "$status" -ne "$want_status" || "$logins" -ne "$want_logins" ]]; then
        echo "FAILED: $name: exit $status (want $want_status), $logins logins (want $want_logins)" >&2
        exit 1
    fi
}

run_case "podman" devprod_ecr_login.sh podman 0 0 1
run_case "docker" devprod_ecr_login.sh docker 0 0 1
run_case "recovers after failures" devprod_ecr_login.sh podman 2 0 3
run_case "gives up" devprod_ecr_login.sh podman 99 1 6
run_case "external_auth login" external_auth_ecr_login.sh podman 0 0 1
run_case "external_auth tolerates failure" external_auth_ecr_login.sh docker 99 0 6
run_case "external_auth without an engine" external_auth_ecr_login.sh none 0 0 0
echo "ECR login tests passed"
