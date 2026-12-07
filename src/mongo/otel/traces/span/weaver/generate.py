import argparse
import os
import shutil
import subprocess
import sys
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, help="Directory the generated files are written to")
    parser.add_argument(
        "--weaver",
        default=os.environ.get("WEAVER_BINARY_PATH"),
        help="Path to the Weaver binary; defaults to $WEAVER_BINARY_PATH",
    )
    parser.add_argument(
        "--weaver-posix",
        help="Weaver binary to use when this script runs on a POSIX system. Windows builds run "
        "their genrules in Linux containers, where the host (Windows) binary cannot execute.",
    )
    args = parser.parse_args()
    if os.name != "nt" and args.weaver_posix:
        args.weaver = args.weaver_posix
    if not args.weaver:
        sys.exit("No Weaver binary: pass --weaver or set WEAVER_BINARY_PATH")
    if (
        os.name == "nt"
        and not args.weaver.endswith(".exe")
        and os.path.exists(args.weaver + ".exe")
    ):
        args.weaver += ".exe"

    package_dir = os.path.dirname(os.path.abspath(__file__))

    # Weaver only loads templates that are regular files, and a Bazel sandbox may present this
    # target's runfiles as symlinks ("Available templates: []"). Run it over a copy made of real
    # files instead, which behaves the same under every sandbox.
    with tempfile.TemporaryDirectory() as scratch:
        registry = os.path.join(scratch, "registry")
        templates = os.path.join(scratch, "templates")
        shutil.copytree(os.path.join(package_dir, "registry", "model"), registry)
        shutil.copytree(os.path.join(package_dir, "templates"), templates)
        result = subprocess.run(
            [
                args.weaver,
                "registry",
                "generate",
                "cpp",
                "--registry",
                registry,
                "--templates",
                templates,
                "--diagnostic-template",
                os.path.join(templates, "diagnostics"),
                args.out,
            ],
            check=False,
        )
    sys.exit(result.returncode)


if __name__ == "__main__":
    main()
