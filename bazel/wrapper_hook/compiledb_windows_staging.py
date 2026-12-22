"""Build a compile database filesystem view inside the WSL2 action container."""

import argparse
import json
import os
import re
import shutil
import stat
import time
from pathlib import Path


def _link_unstaged_entries(mirror: Path) -> None:
    # List the mount once per directory we created for staged inputs. Names we
    # didn't copy still resolve through links, and absent names stay absent on
    # Linux. An untouched subtree needs only one link; never walk it.
    for parent, _, _ in os.walk(mirror):
        staged = Path(parent)
        original = Path("/") / staged.relative_to(mirror)
        present = {child.name for child in staged.iterdir()}
        with os.scandir(original) as entries:
            for entry in entries:
                if entry.name not in present:
                    (staged / entry.name).symlink_to(entry.path)


def stage_inputs(
    snapshot: Path, files: dict[str, list[str]], include_dirs: list[str]
) -> tuple[int, int, int]:
    """Copy declared files and resolve header lookup misses on the Linux filesystem."""
    snapshot.mkdir(mode=0o700)
    roots = {Path(root): set(paths) for root, paths in files.items()}
    for root in roots:
        if not root.is_absolute() or ".." in root.parts:
            raise ValueError(f"invalid compile database input root: {root}")
    for directory in map(Path, include_dirs):
        root = next((root for root in roots if directory.is_relative_to(root)), None)
        if root is None or ".." in directory.parts:
            raise ValueError(
                f"include directory is outside the compile database roots: {directory}"
            )
        for parent, _, names in os.walk(directory):
            roots[root].update(str(Path(parent, name).relative_to(root)) for name in names)

    sources = set()
    for root, paths in roots.items():
        for relative in paths:
            if any(part in ("", ".", "..") for part in relative.split("/")):
                raise ValueError(f"invalid compile database input: {relative!r}")
            sources.add(root / relative)

    mirror = snapshot / "filesystem"
    mirror.mkdir()
    by_inode: dict[tuple[int, int], Path] = {}
    copied = size = skipped = 0
    for source in sorted(sources):
        try:
            info = source.stat()
            if not stat.S_ISREG(info.st_mode):
                skipped += 1
                continue
            destination = mirror / source.relative_to("/")
            destination.parent.mkdir(parents=True, exist_ok=True)
            inode = (info.st_dev, info.st_ino)
            if inode in by_inode:
                os.link(by_inode[inode], destination)
            else:
                shutil.copyfile(source, destination)
                os.utime(destination, ns=(info.st_atime_ns, info.st_mtime_ns))
                size += info.st_size
                if info.st_ino:
                    # Virtual includes can alias the same header. Preserve its
                    # identity so Clang can still apply #pragma once.
                    by_inode[inode] = destination
            copied += 1
        except FileNotFoundError:
            skipped += 1

    _link_unstaged_entries(mirror)
    # Remap each top-level entry rather than "/" (which Clang does not handle
    # as a directory-remap). Disable fallback so a miss never probes the mount again.
    overlay = {
        "version": 0,
        "use-external-names": False,
        "redirecting-with": "redirect-only",
        "roots": [
            {
                "type": "directory-remap" if path.is_dir() else "file",
                "name": f"/{path.name}",
                "external-contents": str(path),
            }
            for path in sorted(mirror.iterdir())
        ],
    }
    (snapshot / "overlay.json").write_text(json.dumps(overlay), encoding="utf-8")
    return copied, size, skipped


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("session")
    parser.add_argument("manifest", nargs="?", type=Path, help="Omit to remove the snapshot")
    options = parser.parse_args()
    if not re.fullmatch(r"[0-9a-f]{32}", options.session):
        parser.error("invalid staging session")
    snapshot = Path("/tmp") / f"mongo-compiledb-{options.session}"
    if options.manifest is None:
        if snapshot.exists():
            shutil.rmtree(snapshot)
        return

    start = time.monotonic()
    spec = json.loads(options.manifest.read_text(encoding="utf-8"))
    copied, size, skipped = stage_inputs(snapshot, spec["files"], spec["include_dirs"])
    if not copied:
        parser.error("compile database snapshot has no inputs")
    print(
        f"Windows compile database staged {copied:,} inputs "
        f"({size / (1024 ** 2):.1f} MiB, {skipped:,} skipped) in {time.monotonic() - start:.1f}s.",
        flush=True,
    )


if __name__ == "__main__":
    main()
