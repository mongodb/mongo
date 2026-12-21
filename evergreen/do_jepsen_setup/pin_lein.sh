# Replaces the distro image's /usr/local/bin/lein with a pinned launcher.
#
# The distro images install /usr/local/bin/lein from upstream's 'stable'
# branch at image-build time (see 10gen/buildhost-configuration,
# roles/jepsen/tasks). Upstream moved 'stable' to Leiningen 2.13.1 in December
# 2026, which requires Java 11+ (leiningen.core.eval/write-pom-properties calls
# java.nio.file.Path.of), while the images only ship OpenJDK 8. On hosts built
# from those images, every host-side `lein` invocation fails with:
#
#   Execution error (NoSuchMethodError) at
#   leiningen.core.eval/write-pom-properties (eval.clj:51).
#   java.nio.file.Path.of(Ljava/lang/String;[Ljava/lang/String;)
#
# Pin the launcher to 2.12.0, the last release that runs on Java 8 and the
# version the images previously shipped. Replacing /usr/local/bin/lein itself
# (rather than pinning per-invocation) covers every later `lein` call in the
# task, e.g. jepsen_test_run.sh's `lein run test`.
#
# If the images are ever updated to ship a JDK 11+ for the control host or
# upstream pins 'stable' back to a Java-8-compatible release, this script can
# be removed.

set -o errexit

LEIN_PINNED_VERSION=2.12.0

tmp_lein="$(mktemp)"
trap 'rm -f "${tmp_lein}"' EXIT

curl -fsSL \
    "https://raw.githubusercontent.com/technomancy/leiningen/${LEIN_PINNED_VERSION}/bin/lein" \
    -o "${tmp_lein}"
chmod 0755 "${tmp_lein}"
sudo install -m 0755 "${tmp_lein}" /usr/local/bin/lein

lein --version
