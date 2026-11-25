#!/usr/bin/env python3
#
# Component/Team Smoke Tests
#
# To be run prior to submitting evergreen patches.
# Runs the following locally and makes sure they pass:
#   * clang format
#   * clang tidy
#   * build install-dist-test
#   * <component/team> unit tests
#   * <component/team> smoke tests
#
# By default, notifies the locally configured Evergreen user
# via slack once the smoke test are finished.
#

import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
from collections import defaultdict, deque
from dataclasses import dataclass
from pathlib import Path
from socket import gethostname
from typing import Any, Optional, Union

from rich.status import Status

SMOKE_TEST_DIR = Path(__file__).resolve().parent
ROOT = SMOKE_TEST_DIR.parent.parent
MONGO_PYTHON = ROOT.joinpath("python3-venv")
MONGO_PYTHON_INTERPRETER = MONGO_PYTHON.joinpath("bin", "python")
BAZEL = Path(shutil.which("bazel"))


def make_unique_name():
    ctx = hashlib.new("sha256")
    ctx.update(ROOT.resolve().as_posix().encode())
    return ctx.hexdigest()[-8:]


REPO_UNIQUE_NAME = make_unique_name()


def ensure_python3_venv():
    if sys.executable != MONGO_PYTHON_INTERPRETER.as_posix():
        os.execv(
            MONGO_PYTHON_INTERPRETER,
            [MONGO_PYTHON_INTERPRETER, *sys.argv],
        )
    # needed for relative imports for eg: buildscripts
    sys.path.append(ROOT.as_posix())


ensure_python3_venv()
# can import these after verifying we're running with the correct venv
from buildscripts.resmokelib.utils.evergreen_conn import get_evergreen_api


@dataclass
class Node:
    name: str
    args: list[str]
    popen_kwargs: dict[str, str]
    log_file: Path
    deps: set["Node"]
    _start_time: Optional[float] = None
    _finish_time: Optional[float] = None
    _proc: Optional[subprocess.Popen] = None

    def __str__(self):
        return f'Node("{self.name}")'

    def __repr__(self):
        return f'Node("{self.name}")'

    def __hash__(self):
        return hash(self.name)

    def __eq__(self, other: "Node"):
        return self.name == other.name

    def __lt__(self, other: "Node"):
        return self.name < other.name

    def start(self):
        self._start_time = time.monotonic()
        logstream = self.log_file.open("w")
        self._proc = subprocess.Popen(
            self.args,
            stdout=logstream,
            stderr=logstream,
        )

    def returncode(self):
        if self._proc is None:
            return None
        if self._finish_time is not None:
            return self._proc.returncode
        if self._proc.poll() is None:
            return None
        self._finish_time = time.monotonic()
        return self._proc.returncode

    def deps_are_satisfied(self, finished: set["Node"]):
        return self.deps.issubset(finished)


def normalize_deps(x: Union[None, Node, set[Node]]):
    if x is None:
        return set()
    elif isinstance(x, (tuple, list, set)):
        return set(x)
    else:
        return {x}


def schedule_evergreen_patch(project: str) -> None:
    # Get the current branch name for the description
    try:
        result = subprocess.run(
            ["git", "rev-parse", "--abbrev-ref", "HEAD"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
        branch_name = result.stdout.strip()
    except subprocess.CalledProcessError:
        branch_name = "unknown"

    description = f"{ROOT} on branch: {branch_name}"

    print("Saving original git staged state...")
    try:
        result = subprocess.run(
            ["git", "diff", "--cached", "--name-only"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
        originally_staged = result.stdout.strip().split("\n") if result.stdout.strip() else []
    except subprocess.CalledProcessError as e:
        print(f"Warning: Failed to get staged files: {e.stderr}")
        originally_staged = []

    print("Temporarily staging all changes (including untracked files) for Evergreen patch...")
    try:
        subprocess.run(
            ["git", "add", "-A"],
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
    except subprocess.CalledProcessError as e:
        print(f"Warning: Failed to stage changes: {e.stderr}")

    command = [
        "evergreen",
        "patch",
        "--yes",
        "--finalize",
        "--uncommitted",
        "--alias",
        "required",
        "--project",
        project,
        "--description",
        description,
    ]

    print(f"Scheduling Evergreen patch on project '{project}' with alias 'required'...")
    patch_success = False
    try:
        result = subprocess.run(
            command,
            cwd=ROOT,
            capture_output=True,
            text=True,
            check=True,
        )
        patch_success = True
        print("Evergreen patch submitted successfully:")
        print(result.stdout)
    except subprocess.CalledProcessError as e:
        print("Failed to schedule Evergreen patch:")
        print(f"Error: {e.stderr}")
    finally:
        print("Restoring original git staged state...")
        try:
            # Unstage everything
            subprocess.run(
                ["git", "reset"],
                cwd=ROOT,
                capture_output=True,
                text=True,
                check=True,
            )
            # Re-stage originally staged files
            if originally_staged:
                for file in originally_staged:
                    subprocess.run(
                        ["git", "add", file],
                        cwd=ROOT,
                        capture_output=True,
                        text=True,
                        check=True,
                    )
        except subprocess.CalledProcessError as e:
            print(f"Warning: Failed to restore git staged state: {e.stderr}")

        if not patch_success:
            raise RuntimeError("Failed to create Evergreen patch")


def send_slack_notification(nodes: list[Node], total_elapsed: float, component_name: str):
    overall_success = True
    lines = [
        "```",
        f"id={REPO_UNIQUE_NAME} host={gethostname()} root={ROOT}",
    ]

    failure_lines = list()

    for node in nodes:
        rc = node.returncode()
        succeeded = rc == 0
        finished = rc is not None
        command = " ".join(node.args)
        overall_success &= succeeded
        if succeeded:
            elapsed = node._finish_time - node._start_time
            lines.append(f"{time.strftime('%H:%M:%S', time.gmtime(elapsed))} {node.name} ✔")
        elif not finished:
            lines.append(f"            {node.name}")
        else:
            elapsed = node._finish_time - node._start_time
            lines.append(f"{time.strftime('%H:%M:%S', time.gmtime(elapsed))} {node.name} ✖")
            failure_lines.append(f"Command '{node.name}', rc={node._proc.returncode}:")
            failure_lines.append(f"```\n{command}\n```")
            failure_lines.append(f"Log: {node.log_file}")

    lines.append("```")
    lines.extend(failure_lines)

    if overall_success:
        lines.insert(
            0,
            f"SUCCESS - {component_name} smoke tests passed in {time.strftime('%H:%M:%S', time.gmtime(total_elapsed))}",
        )
    else:
        lines.insert(
            0,
            f"FAILURE - {component_name} smoke tests failed in {time.strftime('%H:%M:%S', time.gmtime(total_elapsed))}",
        )

    evg = get_evergreen_api()
    evg.send_slack_message(
        target=f"@{evg._auth.username}",
        msg="\n".join(lines),
    )


class CommandRunner:
    def __init__(
        self,
        *,
        log_path: Path,
        notify_slack: bool,
        parallelism: int,
        component_name: str,
        schedule_patch: Optional[str],
    ):
        self._log_path = log_path
        self._parallelism = parallelism
        self._downstream: dict[Node, set[Node]] = defaultdict(set)
        self._nodes: set[Node] = set()
        self._finished: set[Node] = set()
        self._ready: deque[Node] = deque()
        self._running: set[Node] = set()
        self._status = Status(status=f"{component_name} smoke tests")
        self._start_time = time.monotonic()
        self._finish_time: Optional[float] = None
        self._notify_slack = notify_slack
        self._component_name = component_name
        self._schedule_patch = schedule_patch

    def _notify(self, event: str, node: Node):
        if event == "spawn":
            print(f"{' '.join(node.args)}")
        self._update_display()

    def _update_display(self):
        nrun = len(self._running)
        nfin = len(self._finished)
        ntot = len(self._nodes)
        elapsed = time.monotonic() - self._start_time
        self._status.update(
            status=f"running {nrun}, completed {nfin}/{ntot} {time.strftime('%H:%M:%S', time.gmtime(elapsed))}"
        )

    def command(
        self,
        *,
        name: str,
        args: list[Any],
        log_file: str,
        deps: Union[None, Node, set[Node]] = None,
        **kwargs,
    ) -> Node:
        log_file = self._log_path.joinpath(log_file)
        kwargs.setdefault("cwd", ROOT)

        node = Node(
            name=name,
            args=list(map(str, args)),
            popen_kwargs=kwargs,
            log_file=log_file,
            deps=normalize_deps(deps),
        )
        self._nodes.add(node)
        if len(node.deps) == 0:
            self._notify("ready", node)
            self._ready.append(node)

        for dep in node.deps:
            self._downstream[dep].add(node)

        return node

    def run(self):
        print(f"Logging results to {self._log_path}")
        self._status.start()
        try:
            iter_finished: set[Node] = set()
            while self._finished != self._nodes:
                while len(self._running) < self._parallelism and len(self._ready) > 0:
                    node = self._ready.popleft()
                    node.start()
                    self._running.add(node)
                    self._notify("spawn", node)

                for node in self._running:
                    rc = node.returncode()
                    if rc is not None:
                        self._notify("reap", node)
                        iter_finished.add(node)
                        self._finished.add(node)
                        if rc != 0:
                            raise subprocess.CalledProcessError(
                                returncode=rc,
                                cmd=" ".join(node.args),
                                output=f"Log: {node.log_file}",
                            )
                        for down in self._downstream[node]:
                            if down.deps_are_satisfied(self._finished):
                                self._notify("ready", down)
                                self._ready.append(down)
                for node in iter_finished:
                    self._running.remove(node)
                if len(iter_finished) == 0:
                    time.sleep(0.1)
                iter_finished.clear()
                self._update_display()

            elapsed = time.monotonic() - self._start_time

            if self._schedule_patch:
                schedule_evergreen_patch(self._schedule_patch)

            if self._notify_slack:
                send_slack_notification(
                    nodes=sorted(self._nodes),
                    total_elapsed=elapsed,
                    component_name=self._component_name,
                )
            print(f"Completed {len(self._finished)}/{len(self._nodes)} in {elapsed:.3f}s.")
        except subprocess.CalledProcessError as cpe:
            print(f"""\
Failure:
    command {cpe.cmd}
    rc      {cpe.returncode}
    log     {cpe.output}""")
            send_slack_notification(
                nodes=sorted(self._nodes),
                total_elapsed=time.monotonic() - self._start_time,
                component_name=self._component_name,
            )
            raise
        finally:
            self._status.stop()


component_name_to_formal_name = {
    "catalog-and-routing": "Catalog and Routing",
    "replication": "Replication",
    "server-integration": "Storage Engines Server Integration",
    "server-programmability": "Server Programmability",
    "storage-execution": "Storage Execution",
    "server-bsoncolumn": "Server BSONColumn",
    "server-collection-write-path": "Server Collection Write Path",
    "server-external-sorter": "Server External Sorter",
    "server-index-builds": "Server Index Builds",
    "server-key-string": "Server Key String",
    "server-storage-engine-integration": "Server Storage Engine Integration",
    "server-timeseries-bucket-catalog": "Server Timeseries Bucket Catalog",
    "server-transactions": "Server Transactions",
    "server-ttl": "Server TTL",
    "streams": "Atlas Stream Processing",
}

component_name_to_test_tag = {
    "catalog-and-routing": "catalog-and-routing",
    "server-integration": "server-integration-smoke",
    "replication": "mongo_unittest,replication-smoke",
    "storage-execution": "server-bsoncolumn,server-collection-write-path,server-external-sorter,server-index-builds,server-key-string,server-storage-engine-integration,server-timeseries-bucket-catalog,server-tracking-allocators,server-transactions,server-ttl",
    "server-bsoncolumn": "server-bsoncolumn",
    "server-collection-write-path": "server-collection-write-path",
    "server-external-sorter": "server-external-sorter",
    "server-index-builds": "server-index-builds",
    "server-key-string": "server-key-string",
    "server-programmability": "server-programmability",
    "server-storage-engine-integration": "server-storage-engine-integration",
    "server-timeseries-bucket-catalog": "server-timeseries-bucket-catalog",
    "server-tracking-allocators": "server-tracking-allocators",
    "server-transactions": "server-transactions",
    "server-ttl": "server-ttl",
    "streams": "streams-smoke",
}

for _metadata_path in ROOT.glob("buildscripts/modules/*/smoke_tests/smoke_tests_metadata.json"):
    with _metadata_path.open() as _f:
        for _component, _data in json.load(_f).items():
            component_name_to_formal_name[_component] = _data["formal_name"]
            component_name_to_test_tag[_component] = _data["test_tag"]


def run_smoke_tests(
    *,
    component_name,
    log_path: Path,
    bazel_args: list[str],
    run_clang_tidy: bool,
    send_slack_notification: bool,
    schedule_patch: Optional[str],
):
    log_path = log_path.joinpath(REPO_UNIQUE_NAME)
    log_path.mkdir(parents=True, exist_ok=True)

    test_tag = (
        component_name_to_test_tag[component_name]
        if component_name in component_name_to_test_tag
        else ""
    )

    test_build_target = (
        ["//src/mongo/db/repl/...", "//buildscripts/smoke_tests/..."]
        if component_name == "replication"
        else ["//..."]
    )

    component_name_for_messages = component_name_to_formal_name[component_name]

    runner = CommandRunner(
        component_name=component_name_for_messages,
        log_path=log_path,
        notify_slack=send_slack_notification,
        parallelism=os.cpu_count(),
        schedule_patch=schedule_patch,
    )

    formatters = [
        runner.command(
            name="quality checks",
            args=[
                BAZEL,
                "run",
                "checks",
                "--",
                "--fix",
                "--group",
                "format",
                "--group",
                "lint",
            ],
            log_file="quality_checks.log",
        ),
    ]

    install = runner.command(
        name="build install executables",
        args=[
            BAZEL,
            "build",
            *bazel_args,
            "//:install-dist-test",
        ],
        log_file="build_install_dist_test.log",
        deps=formatters,
    )

    tests = None
    if test_tag != "":
        tests = runner.command(
            name=f"run {component_name} tests",
            args=[
                BAZEL,
                "test",
                *bazel_args,
                f"--test_tag_filters={test_tag},-intermediate_debug",
                "--test_output=summary",
                "--dev_stacktrace=False",
                *test_build_target,
            ],
            # NOTE: bazel already stores the real logs somewhere else
            log_file="tests.log",
            # not a true dep, but bazel access has to be serialized
            deps=install,
        )

    if run_clang_tidy:
        runner.command(
            name="clang tidy",
            args=[
                BAZEL,
                "build",
                # NOTE: don't use user-provided bazel args for clang-tidy
                "--config=clang-tidy",
                "--verbose_failures",
                "--keep_going",
                "//src/mongo/...",
            ],
            log_file="clang_tidy.log",
            # serializes bazel access. Also prevents clang-tidy from changing
            # the build config from under the smoke test suite before it's
            # finished running.
            deps=(tests),
        )

    runner.run()


def main():
    from argparse import ArgumentParser

    p = ArgumentParser()

    p.add_argument(
        "component",
        type=str,
        help="Component that you wish to run the smoke test suite for. The available components are: catalog-and-routing, server-integration, replication, server-bsoncolumn, server-collection-write-path, server-external-sorter, server-index-builds, server-storage-engine-integration, server-timeseries-bucket-catalog, server-tracking-allocator, server-transactions, server-ttl. Additional components may be available depending on which modules are checked out.",
    )

    p.add_argument(
        "--log-path",
        type=Path,
        help="Directory to place logs from smoke test stages",
        default=Path("~/.logs/smoke_tests").expanduser(),
    )

    p.add_argument(
        "--run-clang-tidy",
        type=bool,
        default=False,
        help="Run clang tidy. This might take a while to run, and will also change the build config to config=clang-tidy.",
    )

    p.add_argument(
        "--send-slack-notification",
        type=int,
        default=1,
        help='Send a slack notification based on the local evergreen configuration to "yourself"',
    )

    p.add_argument(
        "--schedule-patch",
        type=str,
        nargs="?",
        const="mongodb-mongo-master",
        default=None,
        help="Automatically schedule an Evergreen patch with the 'required' alias after successful smoke tests. "
        "The patch will include any uncommitted changes. "
        "If provided without a value, uses 'mongodb-mongo-master'. "
        "Examples: --schedule-patch, --schedule-patch=mongodb-mongo-v8.0",
    )

    args, bazel_args = p.parse_known_args()
    run_smoke_tests(
        component_name=args.component,
        log_path=args.log_path,
        bazel_args=bazel_args,
        run_clang_tidy=args.run_clang_tidy,
        send_slack_notification=args.send_slack_notification,
        schedule_patch=args.schedule_patch,
    )


if __name__ == "__main__":
    main()
