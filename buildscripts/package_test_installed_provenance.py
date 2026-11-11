"""Verify installed package binaries against host-validated release archive hashes."""

import hashlib
import logging
import pathlib
from functools import partial
from typing import Dict


def validate_installed_release_binaries(
    expected_hashes: Dict[str, str], binary_dir: pathlib.Path = pathlib.Path("/usr/bin")
) -> None:
    """Require each host-selected installed binary to match the validated release archive."""
    if not expected_hashes:
        raise ValueError("Installed package provenance must contain at least one binary hash")
    for name, expected_hash in expected_hashes.items():
        binary_path = binary_dir / name
        # Apply the host's case-insensitive selection rules even when the exact path exists.
        matching_binaries = [
            path
            for path in binary_dir.iterdir()
            if path.name.lower() == name.lower() and path.is_file()
        ]
        if len(matching_binaries) > 1:
            raise ValueError("Ambiguous installed release binary name: {}".format(name))
        if matching_binaries:
            binary_path = matching_binaries[0]
        digest = hashlib.sha256()
        with binary_path.open("rb") as binary:
            for chunk in iter(partial(binary.read, 1024 * 1024), b""):
                digest.update(chunk)
        actual_hash = digest.hexdigest()
        if actual_hash != expected_hash:
            raise ValueError(
                "Installed release binary hash mismatch for {}: {} != {}".format(
                    name, actual_hash, expected_hash
                )
            )
    logging.info(
        "Installed binaries match the validated release binary provenance: %s",
        ", ".join(sorted(expected_hashes)),
    )
