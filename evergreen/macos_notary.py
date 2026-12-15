import base64
import hashlib
import os
import platform
import re
import shutil
import stat
import subprocess
import sys
import tempfile
import time
import urllib.request
import zipfile
from pathlib import Path

APPLE_SUBMISSION_FAILURE = "notary v2 api error status code: 500"


def _verify_detached_signature(gpg: str, public_key: bytes, signature: Path, archive: Path) -> bool:
    signature_bytes = signature.read_bytes()
    with tempfile.TemporaryDirectory() as gnupghome:
        gpg_env = {**os.environ, "GNUPGHOME": gnupghome, "LC_ALL": "C"}
        command = [gpg, "--no-options", "--batch", "--no-auto-key-retrieve"]
        packets = subprocess.run(
            [*command, "--list-only", "--list-packets"],
            env=gpg_env,
            input=signature_bytes,
            stdout=subprocess.PIPE,
            check=False,
        )
        # OpenPGP packet type 2 is a signature. Reject any surrounding message
        # packets so verification necessarily takes its data from the ZIP.
        tags = re.findall(rb"(?m)^# off=\d+ ctb=[0-9a-fA-F]+ tag=(\d+)\b", packets.stdout)
        if packets.returncode != 0 or not tags or set(tags) != {b"2"}:
            return False

        subprocess.run([*command, "--import"], input=public_key, env=gpg_env, check=True)
        result = subprocess.run(
            [*command, "--status-fd=1", "--verify", "-", str(archive)],
            env=gpg_env,
            input=signature_bytes,
            stdout=subprocess.PIPE,
            check=False,
        )
        return result.returncode == 0 and any(
            line.startswith(b"[GNUPG:] VALIDSIG ") for line in result.stdout.splitlines()
        )


def sign_with_retry(command: list[str], env: dict[str, str], output: Path) -> int:
    for attempt in range(2):
        retryable = False
        with subprocess.Popen(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env=env,
            text=True,
            encoding="utf-8",
            errors="replace",
        ) as process:
            assert process.stdout is not None
            for line in process.stdout:
                print(f"macnotary: {line.rstrip()}", flush=True)
                if "CurrentStatus:ErrorSubmitting" in line and APPLE_SUBMISSION_FAILURE in line:
                    retryable = True
            exit_code = process.wait()

        print(f"Signing tool completed with exit code: {exit_code}", flush=True)
        if exit_code == 0 or not retryable or attempt == 1:
            return exit_code

        # Keep using the original unsigned input. Discard any partial output.
        output.unlink(missing_ok=True)
        print("Apple notarization submission returned HTTP 500; retrying once.", flush=True)
        time.sleep(10)
    raise AssertionError("No signing result")


def main() -> int:
    if platform.system().lower() != "darwin":
        print("Not a macos system, skipping macos signing.")
        return 0

    # Evergreen can leave the enterprise-only mongocryptd argument empty.
    archives = [archive for archive in sys.argv[1:] if archive]
    if not archives:
        print("Must provide at least 1 archive to sign.")
        return 1

    supported_archs = {"arm64": "arm64", "x86_64": "amd64"}
    arch = platform.uname().machine.lower()

    if arch not in supported_archs:
        print(f"Unsupported platform uname arch: {arch}, must be {supported_archs.keys()}")
        return 1

    macnotary_name = f"darwin_{supported_archs[arch]}"

    # Pinned client release and the base64 encoded PGP public key that signs it
    macnotary_version = os.getenv("macos_notary_client_version")
    if not macnotary_version:
        print("macos_notary_client_version must be set")
        return 1
    macnotary_pubkey_b64 = os.getenv("macos_notary_client_pubkey")
    if not macnotary_pubkey_b64:
        print("macos_notary_client_pubkey must be set")
        return 1
    gpg = shutil.which("gpg")
    if not gpg:
        print("gpg is required to verify the macnotary client signature but was not found")
        return 1

    # Defaults to the dev notary service via the Evergreen env block; release projects override it.
    macnotary_service_url = os.getenv("macos_notary_url")
    if not macnotary_service_url:
        print("macos_notary_url must be set")
        return 1
    print(f"Using macOS notary service: {macnotary_service_url}")

    if os.environ["project"] in ["mongodb-mongo-master-nightly", "mongo-release"]:
        signing_type = "notarizeAndSign"
    else:
        signing_type = "sign"

    macnotary_url = (
        "https://macos-notary-1628249594.s3.amazonaws.com/releases/client/"
        f"{macnotary_version}/{macnotary_name}.zip"
    )
    print(f"Fetching macnotary tool from: {macnotary_url}")
    urllib.request.urlretrieve(macnotary_url, f"{macnotary_name}.zip")

    # The checksum file is produced by `sha256sum "$pkg" > "$pkg.sha256"`, so take the leading digest.
    with urllib.request.urlopen(f"{macnotary_url}.sha256") as resp:
        macnotary_sha256 = resp.read().decode("utf-8").split()[0].lower()
    with open(f"{macnotary_name}.zip", "rb") as f:
        actual_sha256 = hashlib.sha256(f.read()).hexdigest()
    if actual_sha256 != macnotary_sha256:
        print(
            f"sha256 mismatch for {macnotary_url}: expected {macnotary_sha256}, got {actual_sha256}"
        )
        return 1

    # Verify the detached PGP signature against the trusted public key in an isolated keyring.
    urllib.request.urlretrieve(f"{macnotary_url}.sig", f"{macnotary_name}.zip.sig")
    if not _verify_detached_signature(
        gpg,
        base64.b64decode("".join(macnotary_pubkey_b64.split())),
        Path(f"{macnotary_name}.zip.sig"),
        Path(f"{macnotary_name}.zip"),
    ):
        print(f"Detached PGP signature verification failed for {macnotary_url}")
        return 1

    with zipfile.ZipFile(f"{macnotary_name}.zip") as zipf:
        zipf.extractall()

    st = os.stat(f"{macnotary_name}/macnotary")
    os.chmod(f"{macnotary_name}/macnotary", st.st_mode | stat.S_IEXEC)

    failed = False

    for archive in archives:
        archive_base, archive_ext = os.path.splitext(archive)
        unsigned_archive = f"{archive_base}_unsigned{archive_ext}"
        shutil.move(archive, unsigned_archive)

        signing_cmd = [
            f"./{macnotary_name}/macnotary",
            "-f",
            f"{unsigned_archive}",
            "-m",
            f"{signing_type}",
            "-u",
            macnotary_service_url,
            "-k",
            "server",
            "--entitlements",
            "etc/macos_entitlements.xml",
            "--verify",
            "--timeout",
            "30",
            "-b",
            "server.mongodb.com",
            "-i",
            f'{os.environ["task_id"]}',
            "-c",
            f'{os.environ["project"]}',
            "-o",
            f"{archive}",
        ]

        signing_env = os.environ.copy()
        signing_env["MACOS_NOTARY_SECRET"] = os.environ["macos_notarization_secret"]
        print(" ".join(signing_cmd))
        if sign_with_retry(signing_cmd, signing_env, Path(archive)) != 0:
            failed = True
            shutil.move(unsigned_archive, archive)
        else:
            os.unlink(unsigned_archive)

    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
