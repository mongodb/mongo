"""Verify installed package binaries using the host-validated release hashes.

This module runs in package-test containers, including their system Python interpreters.
"""

import hashlib
import logging
from pathlib import Path
from typing import Dict


def validate_installed_release_binaries(expected_hashes: Dict[str, str],
                                        binary_dir: Path = Path('/usr/bin')) -> None:
    """Require both installed server binaries to match the validated release archive."""
    if set(expected_hashes) != {'mongod', 'mongos'}:
        raise ValueError('Installed package provenance must contain mongod and mongos hashes')
    for name, expected_hash in expected_hashes.items():
        digest = hashlib.sha256()
        with (binary_dir / name).open('rb') as binary:
            chunk = binary.read(1024 * 1024)
            while chunk:
                digest.update(chunk)
                chunk = binary.read(1024 * 1024)
        if digest.hexdigest() != expected_hash:
            raise ValueError('Installed release binary hash mismatch for ' + name)
    logging.info('Installed mongod and mongos match the validated release binary provenance')
