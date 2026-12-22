#!/usr/bin/env bash
# Log in to DevProd's ECR, which includes the pull-through cache of Docker Hub.
# See: https://docs.devprod.prod.corp.mongodb.com/devprod-platforms-ecr/DockerHub
#
# Needs AWS credentials in the environment, from the "assume devprod ECR role" Evergreen function.
set -o errexit
set -o nounset
set -o pipefail

REGISTRY="901841024863.dkr.ecr.us-east-1.amazonaws.com"

# RHEL images ship podman instead of docker.
if command -v docker >/dev/null 2>&1; then ENGINE=docker; else ENGINE=podman; fi

# Retry login to handle transient network errors.
max_retries=5
retry=0
delay=5
until aws ecr get-login-password --region us-east-1 | "$ENGINE" login --username AWS --password-stdin "$REGISTRY"; do
    if ((retry >= max_retries)); then
        echo "Failed to log in to $REGISTRY after $((retry + 1)) attempts" >&2
        exit 1
    fi
    retry=$((retry + 1))
    echo "$ENGINE login failed; retrying in ${delay}s (retry ${retry}/${max_retries})"
    sleep "$delay"
    delay=$((delay * 2))
done
