"""Push-complete the virtual result tasks of resmoke bazel suites from the resmoke_tests runner.

Each RBE result task is an Evergreen virtual task (see generate_result_tasks.py). Instead of
activating it to fetch its results on a host, the runner stages the target's results on its own
host with fetch_remote_test_results.sh, uploads the target's artifacts and test results on the
virtual task's behalf, and push-completes it. A virtual task only runs on a host when it is activated
or restarted, which re-executes its target.

Targets with core dumps are held back from streaming: their completion is pushed at the end of the
runner, after the runner has generated their core analysis tasks, so that it can link to them.

See docs/evergreen-testing/resmoke_bazel_execution.md.
"""

import fnmatch
import glob
import json
import os
import re
import shutil
import subprocess
import sys
import threading
import time
import uuid
from dataclasses import asdict, dataclass, field
from datetime import datetime, timezone
from typing import Annotated, Callable, Optional

import requests
import structlog
import typer

if __name__ == "__main__" and __package__ is None:
    sys.path.append(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))

from buildscripts.engflow_invocation_cost import target_cost_from_bep
from buildscripts.generate_result_tasks import RESULT_ARTIFACT_PATTERNS
from buildscripts.util.evergreen_retry import get_extra_retry_evergreen_api
from buildscripts.util.fileops import read_yaml_file

LOGGER = structlog.getLogger(__name__)

EVG_CONFIG_FILE = "./.evergreen.yml"
S3_BUCKET = "mciuploads"
STATUS_SERVER_URL = "http://localhost:2285"
FETCH_SCRIPT = os.path.join("evergreen", "fetch_remote_test_results.sh")
STAGING_DIRNAME = "virtual_result_tasks"
STAGED_FILE = "staged.json"
FETCH_LOG = "fetch_remote_test_results.log"
TRUNK_UPLOAD_SCRIPT = os.path.join("evergreen", "upload_test_results_to_trunk.sh")
TRUNK_UPLOAD_LOG = "trunk_upload.log"
# The task link Trunk shows for a test run, like JOB_URL in "trunk_upload_env".
SPRUCE_TASK_URL = "https://spruce.mongodb.com/task/{task_id}?execution={execution}"

# Staging every target on the runner is bound by the throughput of its disk, so targets are staged
# in memory while there is room for them. The runner's "complete virtual result tasks" removes them.
RAM_STAGING_ROOT = "/dev/shm"
# Memory left for the rest of the runner, e.g. bazel and the agent uploading test results.
RAM_STAGING_RESERVE_BYTES = 32 * 2**30
# Bounds the staged size of a target by the size of its outputs in the BEP, to place it before
# fetching it. Resmoke's outputs compress up to ~12x.
MAX_OUTPUTS_COMPRESSION_RATIO = 16
# What the fetch's commands report when the staging space is full.
_OUT_OF_SPACE_MESSAGES = ("No space left on device", "disk full", "Failure writing output")

# Completion files consumed by the runner's virtual_tasks.complete commands, relative to src/.
COMPLETIONS_FILE = "virtual_task_completions.json"
CORE_COMPLETIONS_FILE = "virtual_task_completions_cores.json"
HANG_ANALYZER_TASKS_FILE = "hang_analyzer_tasks.json"
# The staged targets behind CORE_COMPLETIONS_FILE, for linking them to their core analysis.
HELD_TARGETS_FILE = "virtual_result_tasks_held.json"

FINISHED_STATUSES = ("success", "failed")

# Evergreen never dispatches a task with this priority to a host.
DISABLED_PRIORITY = -1
# The original priorities of the virtual tasks disabled for their restart, relative to src/.
DISABLED_TASKS_FILE = "virtual_result_tasks_disabled.jsonl"
_DISABLED_TASKS_LOCK = threading.Lock()

ARTIFACT_VISIBILITY = "signed"
ENGFLOW_INVOCATION_LINK_NAME = "EngFlow remote execution details - invocation"


def _mem_available() -> int:
    with open("/proc/meminfo") as f:
        for line in f:
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) * 1024
    return 0


class StagingSpace:
    """The memory targets are staged in while it has room for them.

    The memory used by staged targets is accounted for by the host. Only the targets being fetched
    need to be accounted for here, by an upper bound of their size.
    """

    def __init__(
        self,
        root: str,
        reserve_bytes: int = RAM_STAGING_RESERVE_BYTES,
        mem_available: Callable[[], int] = _mem_available,
        free_bytes: Callable[[str], int] = lambda path: shutil.disk_usage(path).free,
    ):
        self.root = root
        self._reserve_bytes = reserve_bytes
        self._mem_available = mem_available
        self._free_bytes = free_bytes
        self._lock = threading.Lock()
        self._fetching: dict[str, int] = {}

    def claim(self, name: str, max_bytes: int) -> Optional[str]:
        """Return the directory to stage a target of at most max_bytes in, or None if it won't fit."""
        with self._lock:
            available = min(
                self._mem_available() - self._reserve_bytes, self._free_bytes(self.root)
            ) - sum(self._fetching.values())
            if max_bytes > available:
                return None
            self._fetching[name] = max_bytes
        return os.path.join(self.root, STAGING_DIRNAME, name)

    def release(self, name: str) -> None:
        with self._lock:
            self._fetching.pop(name, None)


@dataclass(frozen=True)
class RunnerContext:
    """The runner task and the host locations the virtual tasks' results are staged from."""

    workdir: str
    project: str
    build_variant: str
    revision: str
    task_id: str
    execution: int
    build_events_file: str
    # The environment of the result task's "fetch remote test results", which adds the expansions.
    fetch_env: dict = field(default_factory=dict)
    # Where targets are staged in memory, or None to stage them all on disk.
    staging_space: Optional[StagingSpace] = field(default=None, compare=False)

    @classmethod
    def from_expansions(cls, expansions: dict, build_events_file: str) -> "RunnerContext":
        return cls(
            workdir=expansions["workdir"],
            project=expansions["project"],
            build_variant=expansions["build_variant"],
            revision=expansions["revision"],
            task_id=expansions["task_id"],
            execution=int(expansions.get("execution", 0)),
            build_events_file=os.path.abspath(build_events_file),
            fetch_env={
                key: str(value)
                for key, value in expansions.items()
                if isinstance(value, (str, int, float, bool))
            },
            staging_space=StagingSpace(RAM_STAGING_ROOT)
            if os.path.isdir(RAM_STAGING_ROOT)
            else None,
        )

    @property
    def staging_root(self) -> str:
        return os.path.join(self.workdir, STAGING_DIRNAME)

    def s3_prefix(self, task_id: str) -> str:
        """The key prefix a result task's teardown uploads its results/ files to."""
        return f"{self.project}/{self.build_variant}/{self.revision}/{task_id}"


@dataclass
class StagedTarget:
    """The results of one target staged on the runner host for its virtual task."""

    label: str
    task_id: str
    execution: int
    workdir: str
    status: str
    has_cores: bool
    # The target's combined report, or None if it has no results.
    report_file: Optional[str]
    engflow_invocation_id: str
    artifacts: list[dict] = field(default_factory=list)
    # The cost fields of the virtual task's external metadata, or empty if the cost is unknown.
    engflow_cost: dict = field(default_factory=dict)


def staging_dir(ctx: RunnerContext, label: str) -> str:
    """Where a target is staged, which links to its staging in memory if it is staged there."""
    return os.path.join(ctx.staging_root, re.sub(r"[^A-Za-z0-9_.-]", "_", label.lstrip("/")))


def remove_staging(path: str) -> None:
    if os.path.islink(path):
        shutil.rmtree(os.path.realpath(path), ignore_errors=True)
        os.unlink(path)
    else:
        shutil.rmtree(path, ignore_errors=True)


def outputs_bytes(build_events_file: str, label: str) -> Optional[int]:
    """The total size of a target's test outputs in the BEP, or None if it doesn't have them all."""
    total = 0
    found = False
    needle = json.dumps(label)
    with open(build_events_file) as f:
        for line in f:
            if needle not in line or '"testResult"' not in line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue
            if event.get("id", {}).get("testResult", {}).get("label") != label:
                continue
            for output in event.get("testResult", {}).get("testActionOutput", []):
                # bytestream://<host>/blobs/<hash>/<size>
                size = output.get("uri", "").rsplit("/", 1)[-1]
                if not size.isdigit():
                    return None
                total += int(size)
                found = True
    return total if found else None


def _make_staging(ctx: RunnerContext, label: str, link: str) -> str:
    """Create the directory to stage a target in, in memory if there's room, and return it."""
    os.makedirs(os.path.dirname(link), exist_ok=True)
    if ctx.staging_space:
        size = outputs_bytes(ctx.build_events_file, label)
        if size is not None:
            ram_dir = ctx.staging_space.claim(
                os.path.basename(link), size * MAX_OUTPUTS_COMPRESSION_RATIO
            )
            if ram_dir:
                shutil.rmtree(ram_dir, ignore_errors=True)
                os.makedirs(ram_dir)
                os.symlink(ram_dir, link)
                return ram_dir
    os.makedirs(link)
    return link


def _out_of_space(workdir: str) -> bool:
    try:
        with open(os.path.join(workdir, FETCH_LOG), errors="replace") as f:
            log = f.read()
    except OSError:
        return False
    return any(message in log for message in _OUT_OF_SPACE_MESSAGES)


def _fetch(ctx: RunnerContext, label: str, workdir: str) -> int:
    # The runner's own invocation, which write_bazel_invocation rewrites for this target.
    if os.path.exists("bazel-invocation.txt"):
        shutil.copy(
            "bazel-invocation.txt", os.path.join(workdir, "resmoke-tests-bazel-invocation.txt")
        )

    env = {**os.environ, **ctx.fetch_env}
    env.update(_resolve_engflow_creds(ctx.workdir))
    env.update({"workdir": workdir, "test_label": label, "BEP_FILE": ctx.build_events_file})
    with open(os.path.join(workdir, FETCH_LOG), "w") as log:
        return subprocess.run(
            ["bash", os.path.abspath(FETCH_SCRIPT)],
            cwd=workdir,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
        ).returncode


def _stage(ctx: RunnerContext, label: str, link: str) -> tuple[str, int]:
    """Fetch a target's results into its staging, and return where and the fetch's returncode."""
    workdir = _make_staging(ctx, label, link)
    in_memory = workdir != link
    try:
        returncode = _fetch(ctx, label, workdir)
    finally:
        if in_memory:
            ctx.staging_space.release(os.path.basename(link))
    if in_memory and returncode != 0 and _out_of_space(workdir):
        LOGGER.warning("Ran out of memory to stage target, staging it on disk", label=label)
        remove_staging(link)
        os.makedirs(link)
        workdir = link
        returncode = _fetch(ctx, label, workdir)
    return workdir, returncode


def _resolve_engflow_creds(workdir: str) -> dict[str, str]:
    """Mirror fetch_remote_test_results.sh's lookup, which can't see the runner's real workdir."""
    candidates = {
        "ENGFLOW_CERT": [
            os.path.join(workdir, "src", "engflow.cert"),
            os.path.expanduser("~/.engflow/creds/engflow.crt"),
        ],
        "ENGFLOW_KEY": [
            os.path.join(workdir, "src", "engflow.key"),
            os.path.expanduser("~/.engflow/creds/engflow.key"),
        ],
    }
    creds = {}
    for name, paths in candidates.items():
        for path in paths:
            if os.path.isfile(path):
                creds[name] = path
                break
    return creds


def target_status(fetch_returncode: int, workdir: str) -> str:
    """The status the target's result task would have finished with on a host."""
    if fetch_returncode != 0:
        # TIMEOUT, NO_REPORT, or no results for the target at all.
        return "failed"
    if os.path.exists(os.path.join(workdir, "results", "test_failures_exist.yml")):
        return "failed"
    if _read_report(workdir).get("failures", 0) > 0:
        return "failed"
    return "success"


def _read_report(workdir: str) -> dict:
    """The target's combined report.json."""
    try:
        with open(os.path.join(workdir, "report.json")) as f:
            return json.load(f)
    except FileNotFoundError:
        return {}


def report_file(workdir: str) -> Optional[str]:
    """The target's combined report, if it has test results.

    Evergreen rejects test results files without any results, e.g. of a suite whose tests were all
    excluded on this variant.
    """
    if not _read_report(workdir).get("results"):
        return None
    return os.path.join(workdir, "report.json")


def test_logs_dir(workdir: str) -> str:
    """The folder the log_info paths of the target's report are relative to.

    fetch_remote_test_results.sh links each shard's test logs there, like the result task's own
    build/TestLogs on a host. It's under the target's staging rather than the runner's own
    build/TestLogs, everything in which Evergreen also uploads for the runner.
    """
    return os.path.join(workdir, "build", "TestLogs")


def _test_results(staged: "StagedTarget") -> dict:
    """The target's test results in Evergreen's virtual task test results schema.

    Evergreen uploads the log files that the report's log_info references from log_dir as the
    virtual task's test logs.
    """
    return {
        "files": [{"type": "native", "files": [staged.report_file]}],
        "log_dir": test_logs_dir(staged.workdir),
    }


def find_cores(workdir: str) -> bool:
    """Whether the target left core dumps, like generate_core_analysis_task.sh checks."""
    for outputs_dir in glob.glob(
        os.path.join(workdir, "results", "**", "test.outputs"), recursive=True
    ):
        if glob.glob(os.path.join(outputs_dir, "*.core")) or glob.glob(
            os.path.join(outputs_dir, "*.mdmp")
        ):
            return True
    return False


def _invocation_id(build_events_file: str) -> str:
    with open(build_events_file) as f:
        for line in f:
            if '"started"' not in line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue
            if uuid_ := event.get("started", {}).get("uuid"):
                return uuid_
    raise RuntimeError(f"No started event with an invocation id in {build_events_file}")


def _engflow_cost(build_events_file: str, label: str) -> dict:
    """The estimated remote execution spend of a target, for Evergreen's cost of its virtual task.

    Only the target's own test attempts are priced: the runner's build and the other targets are
    not part of it. Failing to price a target never fails its completion.
    """
    try:
        cost = target_cost_from_bep(build_events_file, label)
    except Exception:
        LOGGER.warning("Failed to estimate the remote execution cost", label=label, exc_info=True)
        return {}
    return cost.external_metadata() if cost else {}


def _s3_url(key: str) -> str:
    return f"https://{S3_BUCKET}.s3.amazonaws.com/{key}"


def _private_artifact(name: str, key: str) -> dict:
    """A signed artifact, which Evergreen presigns with the named project variables' credentials.

    They're the credentials the result task's s3.put signs its artifacts with.
    """
    return {
        "name": name,
        "url": _s3_url(key),
        "visibility": ARTIFACT_VISIBILITY,
        "bucket": S3_BUCKET,
        "file_key": key,
        "aws_key_var_name": "aws_key_new",
        "aws_secret_var_name": "aws_secret",
    }


def collect_artifact_uploads(ctx: RunnerContext, staged: StagedTarget) -> list[tuple]:
    """List the (local path, key, content type, public, artifact) uploads for a staged target.

    Matches the names and keys of the result task teardown's s3.put uploads, which name each file
    by its basename and key it by its path under results/.
    """
    prefix = ctx.s3_prefix(staged.task_id)
    results_dir = os.path.join(staged.workdir, "results")
    uploads = []
    for root, _, files in os.walk(results_dir):
        for name in sorted(files):
            path = os.path.join(root, name)
            # S3 keys and the s3.put patterns use "/" on every platform.
            rel_path = os.path.relpath(path, results_dir).replace(os.sep, "/")
            for pattern, content_type in RESULT_ARTIFACT_PATTERNS:
                # s3.put's "**/" also matches files directly under the prefix.
                if fnmatch.fnmatch(rel_path, pattern) or fnmatch.fnmatch(
                    rel_path, pattern.removeprefix("**/")
                ):
                    key = f"{prefix}/{rel_path}"
                    uploads.append((path, key, content_type, False, _private_artifact(name, key)))
                    break

    invocation = os.path.join(staged.workdir, "bazel-invocation.txt")
    if os.path.exists(invocation):
        key = f"{ctx.project}/{ctx.build_variant}/{ctx.revision}/bazel-invocation-{staged.task_id}.txt"
        artifact = {
            "name": "Bazel invocation for local usage",
            "url": _s3_url(key),
            "visibility": "public",
        }
        uploads.append((invocation, key, "text/plain", True, artifact))

    logs = ((FETCH_LOG, "Result fetch log"), (TRUNK_UPLOAD_LOG, "Trunk upload log"))
    for log_name, artifact_name in logs:
        log = os.path.join(staged.workdir, log_name)
        if os.path.exists(log):
            key = f"{prefix}/{log_name}"
            uploads.append((log, key, "text/plain", False, _private_artifact(artifact_name, key)))
    return uploads


def engflow_link_artifacts(workdir: str) -> list[dict]:
    """Convert the attach.artifacts entries in engflow_links.json to virtual task artifacts.

    The virtual task completion route URL-escapes every artifact link, ignoring do_not_encode_link,
    which breaks the query and fragment of the per-target link. Until Evergreen honors it, links that
    need it are cut down to the EngFlow invocation, whose URL survives escaping.
    """
    links_file = os.path.join(workdir, "src", "engflow_links.json")
    if not os.path.exists(links_file):
        return []
    with open(links_file) as f:
        entries = json.load(f)
    artifacts = []
    for entry in entries:
        name, url = entry["name"], entry["link"]
        if entry.get("do_not_encode_link"):
            stripped = re.split(r"[?#]", url, maxsplit=1)[0]
            if stripped != url:
                name, url = ENGFLOW_INVOCATION_LINK_NAME, stripped
        artifacts.append(
            {"name": name, "url": url, "visibility": entry.get("visibility", "public")}
        )
    return artifacts


def runner_binaries_artifact(ctx: RunnerContext) -> dict:
    """The relinked binaries the runner archives for its failed targets (see "save failed tests")."""
    key = (
        f"{ctx.project}/{ctx.build_variant}/{ctx.revision}/tests/"
        f"mongo-tests-{ctx.task_id}-{ctx.execution}.tgz"
    )
    return _private_artifact("Test binaries and libraries (resmoke_tests)", key)


# The Trunk variables of the runner's environment that describe the runner rather than the target.
_RUNNER_TRUNK_VARS = (
    "TRUNK_DISPLAY_TASK_NAME",
    "TRUNK_TASK_NAME",
    "TRUNK_REPORT_FILE",
    "TRUNK_JUNIT_PATHS",
)


def upload_to_trunk(ctx: RunnerContext, staged: StagedTarget) -> None:
    """Upload the target's report to Trunk, like the result task's "attach report" on a host."""
    if not staged.report_file:
        return
    env = {key: value for key, value in os.environ.items() if key not in _RUNNER_TRUNK_VARS}
    env.update(
        {
            "TRUNK_REPORT_FILE": staged.report_file,
            "TRUNK_TASK_NAME": staged.label,
            # The runner's are of the runner task, not of the virtual task.
            "JOB_NAME": f"{ctx.build_variant}/{staged.label}",
            "JOB_URL": SPRUCE_TASK_URL.format(task_id=staged.task_id, execution=staged.execution),
            # The task's own cache, e.g. restored by cache.restore, else one for this runner.
            "TRUNK_CLI_DIR": os.environ.get("TRUNK_CLI_DIR")
            or os.path.join(ctx.staging_root, "trunk-cli"),
            "workdir": staged.workdir,
        }
    )
    start = time.monotonic()
    with open(os.path.join(staged.workdir, TRUNK_UPLOAD_LOG), "w") as log:
        subprocess.run(
            ["bash", os.path.abspath(TRUNK_UPLOAD_SCRIPT)],
            cwd=staged.workdir,
            env=env,
            stdout=log,
            stderr=subprocess.STDOUT,
        )
    LOGGER.info(
        "Uploaded test results to Trunk",
        label=staged.label,
        seconds=round(time.monotonic() - start, 1),
    )


ResultProcessor = Callable[[RunnerContext, StagedTarget], None]

# Run in order on each staged target, once per execution, before its results are uploaded. A
# processor may rewrite the target's report and status, which its virtual task is completed with.
RESULT_PROCESSORS: tuple[ResultProcessor, ...] = (upload_to_trunk,)


def process_results(ctx: RunnerContext, staged: StagedTarget) -> None:
    """Run the result processors on a staged target. A failed processor never fails the target."""
    for processor in RESULT_PROCESSORS:
        try:
            processor(ctx, staged)
        except Exception:
            LOGGER.warning(
                "Result processor failed",
                processor=processor.__name__,
                label=staged.label,
                exc_info=True,
            )


def stage_target(ctx: RunnerContext, label: str, task_id: str, execution: int, s3) -> StagedTarget:
    """Fetch, evaluate, process, and upload the results of a target for its virtual task.

    Staging is reused if the target was already staged for the same execution, e.g. a target with
    cores held back by the streaming watcher.
    """
    link = staging_dir(ctx, label)
    staged_file = os.path.join(link, STAGED_FILE)
    if os.path.exists(staged_file):
        with open(staged_file) as f:
            staged = StagedTarget(**json.load(f))
        if staged.task_id == task_id and staged.execution == execution:
            return staged

    remove_staging(link)
    fetch_start = time.monotonic()
    workdir, returncode = _stage(ctx, label, link)

    report = report_file(workdir)
    staged = StagedTarget(
        label=label,
        task_id=task_id,
        execution=execution,
        workdir=workdir,
        status=target_status(returncode, workdir),
        has_cores=find_cores(workdir),
        report_file=report,
        engflow_invocation_id=_invocation_id(ctx.build_events_file),
        engflow_cost=_engflow_cost(ctx.build_events_file, label),
    )
    fetch_seconds = round(time.monotonic() - fetch_start, 1)
    LOGGER.info(
        "Staged results for virtual task",
        fetch_seconds=fetch_seconds,
        tests=len(_read_report(workdir).get("results", [])),
        label=label,
        task_id=task_id,
        status=staged.status,
        has_cores=staged.has_cores,
        in_memory=workdir != link,
    )
    process_results(ctx, staged)

    upload_start = time.monotonic()
    for path, key, content_type, public, artifact in collect_artifact_uploads(ctx, staged):
        extra_args = {"ContentType": content_type}
        # Everything but the bazel invocation is private.
        if public:
            extra_args["ACL"] = "public-read"
        s3.upload_file(path, S3_BUCKET, key, ExtraArgs=extra_args)
        staged.artifacts.append(artifact)
    LOGGER.info(
        "Uploaded artifacts for virtual task",
        label=label,
        seconds=round(time.monotonic() - upload_start, 1),
    )
    staged.artifacts += engflow_link_artifacts(workdir)
    if staged.status == "failed":
        staged.artifacts.append(runner_binaries_artifact(ctx))

    with open(staged_file, "w") as f:
        json.dump(asdict(staged), f)
    return staged


def upload_test_results(staged: StagedTarget) -> Optional[dict]:
    """Upload the target's reports for its virtual task through the agent's status server.

    Returns the uploaded test results' metadata, which the push-completion must carry.
    """
    if not staged.report_file:
        return None

    body = {
        "tasks": [
            {
                "task_id": staged.task_id,
                "execution": staged.execution,
                "test_results": _test_results(staged),
            }
        ]
    }
    start = time.monotonic()
    response = requests.post(f"{STATUS_SERVER_URL}/virtual_tasks/test_results", json=body)
    LOGGER.info(
        "Uploaded test results for virtual task",
        label=staged.label,
        seconds=round(time.monotonic() - start, 1),
    )
    response.raise_for_status()
    (result,) = response.json()["results"]
    if result.get("error"):
        raise RuntimeError(f"Uploading test results for {staged.label}: {result['error']}")
    return result["test_results"]


def _completion(staged: StagedTarget) -> dict:
    completion = {
        "task_id": staged.task_id,
        "execution": staged.execution,
        "status": staged.status,
        "artifacts": staged.artifacts,
        "external_metadata": {
            "engflow_invocation_id": staged.engflow_invocation_id,
            **staged.engflow_cost,
        },
    }
    return completion


def push_completion(evg_api, ctx: RunnerContext, staged: StagedTarget) -> None:
    """Upload the target's test results and push-complete its virtual task over REST."""
    completion = _completion(staged)
    test_results = upload_test_results(staged)
    if test_results:
        completion["test_results"] = test_results
    url = evg_api._create_url(f"/task/{ctx.task_id}/virtual_tasks/complete")
    response = evg_api._call_api(url, method="POST", data=json.dumps({"tasks": [completion]}))
    (result,) = response.json()["results"]
    if result["outcome"] != "success":
        raise RuntimeError(f"Push-completing {staged.label} failed: {result.get('reason')}")
    if result.get("reason"):
        # The task was already finished or running, or its execution moved on.
        LOGGER.info("Push-completion no-oped", label=staged.label, reason=result["reason"])


def command_completion(staged: StagedTarget, extra_artifacts: list[dict] = ()) -> dict:
    """The completion of a staged target in the virtual_tasks.complete file schema."""
    completion = _completion(staged)
    completion["artifacts"] = staged.artifacts + list(extra_artifacts)
    if staged.report_file:
        completion["test_results"] = {
            **_test_results(staged),
            "created_at": datetime.now(timezone.utc).isoformat(),
        }
    return completion


def export_otel_traces(ctx: RunnerContext, staged: StagedTarget) -> None:
    """Move the target's OTel traces into the runner's, which Evergreen exports for the runner."""
    src_dir = os.path.join(staged.workdir, "build", "OTelTraces")
    if not os.path.isdir(src_dir):
        return
    dest_dir = os.path.join(ctx.workdir, "build", "OTelTraces")
    os.makedirs(dest_dir, exist_ok=True)
    for name in os.listdir(src_dir):
        path = os.path.join(src_dir, name)
        if os.path.getsize(path) > 0:
            shutil.move(path, os.path.join(dest_dir, f"{uuid.uuid4().hex}_{name}"))


def cleanup(ctx: RunnerContext, staged: StagedTarget) -> None:
    export_otel_traces(ctx, staged)
    remove_staging(staging_dir(ctx, staged.label))
    shutil.rmtree(staged.workdir, ignore_errors=True)


def target_execution(task) -> int:
    """The execution of a virtual task the runner should push results to.

    A virtual task finished by a previous execution of the runner is pushed to its next execution,
    which restart_if_needed starts.
    """
    return task.execution + 1 if task.status in FINISHED_STATUSES else task.execution


def _record_disabled(task_id: str, priority: int) -> None:
    with _DISABLED_TASKS_LOCK, open(DISABLED_TASKS_FILE, "a") as f:
        f.write(json.dumps({"task_id": task_id, "priority": priority}) + "\n")


def restart_if_needed(evg_api, task_id: str, execution: int) -> None:
    """Start the execution a task is about to be pushed to, if it has not been started yet.

    A restart always activates the task, and Evergreen ignores a push once a host has started it.
    So the task is disabled with priority -1 first, which the restart keeps and which hosts never
    dispatch. Its original priority is recorded for restore_priorities, which re-enables it once the
    runner is done pushing.

    A task already at the execution was restarted by an earlier attempt at this push, which must not
    be discarded.
    """
    task = evg_api.task_by_id(task_id)
    if task.execution >= execution:
        return
    priority = task.priority or 0
    _record_disabled(task_id, priority)
    evg_api.configure_task(task_id, priority=DISABLED_PRIORITY)
    try:
        evg_api.restart_task(task_id)
    except Exception:
        # The task is still finished, so nothing will push to it.
        evg_api.configure_task(task_id, priority=priority)
        raise


def restore_priorities(evg_api, path: str = DISABLED_TASKS_FILE) -> None:
    """Re-enable the virtual tasks restart_if_needed disabled, at their original priorities.

    A pushed task is finished, but would never run again if restarted while disabled. A task whose
    push did not land runs on a host once re-enabled, as a virtual task without a push does.
    """
    if not os.path.exists(path):
        return
    priorities: dict[str, int] = {}
    with open(path) as f:
        for line in f:
            if line.strip():
                entry = json.loads(line)
                priorities.setdefault(entry["task_id"], entry["priority"])
    for task_id, priority in priorities.items():
        try:
            evg_api.configure_task(task_id, priority=priority)
        except Exception as err:
            LOGGER.error(
                "Failed to re-enable virtual task; it will not run until its priority is reset",
                task_id=task_id,
                priority=priority,
                error=repr(err),
            )


def restart_for_completions(evg_api, completions: list[dict]) -> None:
    """Restart the finished tasks of completions that virtual_tasks.complete is about to push."""
    for completion in completions:
        try:
            restart_if_needed(evg_api, completion["task_id"], completion["execution"])
        except Exception:
            LOGGER.error(
                "Failed to restart virtual task", task_id=completion["task_id"], exc_info=True
            )


def complete_target(evg_api, ctx: RunnerContext, task, execution: int, s3) -> bool:
    """Stage and push-complete a target's virtual task at the given execution.

    Returns False when the target is held back for core analysis at the end of the runner.
    """
    staged = stage_target(ctx, task.display_name, task.task_id, execution, s3)
    if staged.has_cores:
        LOGGER.info("Holding back target with core dumps for core analysis", label=staged.label)
        return False
    restart_if_needed(evg_api, task.task_id, execution)
    push_completion(evg_api, ctx, staged)
    cleanup(ctx, staged)
    return True


def make_s3_client(ctx: RunnerContext):
    """An S3 client with the credentials the result tasks upload their artifacts with."""
    import boto3

    return boto3.client(
        "s3",
        aws_access_key_id=ctx.fetch_env["aws_key_new"],
        aws_secret_access_key=ctx.fetch_env["aws_secret"],
    )


def generate_core_analysis_tasks(ctx: RunnerContext, staged_targets: list[StagedTarget]) -> dict:
    """Generate the core analysis tasks of held targets on their virtual tasks' behalf."""
    from buildscripts.resmokelib.hang_analyzer.gen_hang_analyzer_tasks import (
        BazelCoreAnalysisTaskGenerator,
    )

    project = {"buildvariants": [], "tasks": []}
    for staged in staged_targets:
        generator = BazelCoreAnalysisTaskGenerator(
            overrides={
                "task_id": staged.task_id,
                "task_name": staged.label,
                "execution": str(staged.execution),
                "workdir": staged.workdir,
                "core_analyzer_results_url": core_analyzer_results_key(ctx, staged),
            },
        )
        try:
            config = generator.generate()
        except Exception:
            LOGGER.warning("Failed to generate core analysis", label=staged.label, exc_info=True)
            continue
        if config:
            project["tasks"] += config.get("tasks", [])
            project["buildvariants"] += config.get("buildvariants", [])
    return project


def finalize(evg_api, ctx: RunnerContext, tasks: list, s3=None) -> list:
    """Stage every target the streaming watcher did not push, for the runner's final commands.

    Targets without cores go to COMPLETIONS_FILE. Targets with cores go to CORE_COMPLETIONS_FILE,
    which attach_core_analysis later rewrites to link to the core analysis tasks written to
    HANG_ANALYZER_TASKS_FILE.

    Returns the tasks whose targets could not be staged. The caller activates them instead, so they
    fetch their results on a host rather than staying unscheduled.
    """
    s3 = s3 or make_s3_client(ctx)
    completions = []
    held = []
    failed = []
    for task in tasks:
        try:
            execution = target_execution(task)
            staged = stage_target(ctx, task.display_name, task.task_id, execution, s3)
        except Exception:
            LOGGER.error("Failed to stage results", label=task.display_name, exc_info=True)
            failed.append(task)
            continue
        if staged.has_cores:
            held.append(staged)
        else:
            completions.append(command_completion(staged))
            export_otel_traces(ctx, staged)

    _write_json(COMPLETIONS_FILE, completions)
    # Complete even without the links to their core analysis, if linking them fails.
    _write_json(CORE_COMPLETIONS_FILE, [command_completion(staged) for staged in held])
    _write_json(HELD_TARGETS_FILE, [asdict(staged) for staged in held])
    hang_analyzer_tasks = generate_core_analysis_tasks(ctx, held)
    if hang_analyzer_tasks["tasks"]:
        _write_json(HANG_ANALYZER_TASKS_FILE, hang_analyzer_tasks)
    LOGGER.info(
        "Staged remaining virtual tasks",
        completions=len(completions),
        held=len(held),
        failed=len(failed),
    )
    return failed


def core_analyzer_results_key(ctx: RunnerContext, staged: StagedTarget) -> str:
    """The key the core analysis task uploads its results to (see "generate result task hang
    analyzer")."""
    return (
        f"{ctx.project}/{ctx.build_variant}/{staged.task_id}/{staged.execution}/"
        "core-analyzer-results.tgz"
    )


def core_analysis_artifacts(evg_api, ctx: RunnerContext, staged: StagedTarget, s3) -> list[dict]:
    """Link a held target's virtual task to the core analysis task the runner generated for it."""
    from buildscripts.resmokelib.hang_analyzer.attach_core_analyzer_task import (
        find_generated_core_analysis_task,
        get_core_analysis_artifact_name,
        get_core_analysis_placeholder,
        get_core_analysis_task_url,
    )

    build_id = evg_api.task_by_id(ctx.task_id).build_id
    match = find_generated_core_analysis_task(evg_api, build_id, staged.label, ctx.task_id)
    if not match:
        return []
    task, analysis_execution = match
    url = get_core_analysis_task_url(task)
    artifacts = [
        {
            "name": get_core_analysis_artifact_name(staged.execution, analysis_execution),
            "url": url,
            "visibility": "public",  # A link to the task in Evergreen, which holds nothing private.
        }
    ]
    if staged.execution == int(analysis_execution):
        # A placeholder, until the core analysis task overwrites it with its results.
        key = core_analyzer_results_key(ctx, staged)
        s3.put_object(
            Bucket=S3_BUCKET,
            Key=key,
            Body=get_core_analysis_placeholder(url).encode("utf-8"),
            ContentType="text/plain",
        )
        artifacts.append(_private_artifact("Core Analyzer Results", key))
    return artifacts


def attach_core_analysis(evg_api, ctx: RunnerContext, s3=None) -> None:
    """Rewrite CORE_COMPLETIONS_FILE into completions linking to the generated analysis tasks."""
    if not os.path.exists(HELD_TARGETS_FILE):
        return
    s3 = s3 or make_s3_client(ctx)
    with open(HELD_TARGETS_FILE) as f:
        held = [StagedTarget(**entry) for entry in json.load(f)]
    completions = []
    for staged in held:
        try:
            extra_artifacts = core_analysis_artifacts(evg_api, ctx, staged, s3)
        except Exception:
            # Still push the completion, so the task is not left pending.
            LOGGER.warning("Failed to find core analysis task", label=staged.label, exc_info=True)
            extra_artifacts = []
        completions.append(command_completion(staged, extra_artifacts))
        export_otel_traces(ctx, staged)
    _write_json(CORE_COMPLETIONS_FILE, completions)
    # Right before the function's virtual_tasks.complete pushes them.
    restart_for_completions(evg_api, completions)


def _write_json(path: str, value) -> None:
    with open(path, "w") as f:
        json.dump(value, f, indent=2)


app = typer.Typer(pretty_exceptions_show_locals=False)


@app.command("attach-core-analysis")
def attach_core_analysis_cmd(
    expansion_file: Annotated[
        str, typer.Option(help="Location of expansions file generated by evergreen.")
    ] = "../expansions.yml",
    evergreen_config: Annotated[
        str, typer.Option(help="Location of evergreen configuration file.")
    ] = EVG_CONFIG_FILE,
    build_events_file: Annotated[
        str, typer.Option(help="Path to the runner's Bazel build events NDJSON file.")
    ] = "build_events.json",
) -> None:
    """Link held virtual tasks to their generated core analysis tasks before they are pushed."""
    if not os.path.exists(HELD_TARGETS_FILE):
        return
    ctx = RunnerContext.from_expansions(read_yaml_file(expansion_file), build_events_file)
    attach_core_analysis(get_extra_retry_evergreen_api(evergreen_config), ctx)


@app.command("restart-completed")
def restart_completed_cmd(
    completions_file: Annotated[
        str, typer.Option(help="The virtual_tasks.complete file about to be pushed.")
    ] = COMPLETIONS_FILE,
    evergreen_config: Annotated[
        str, typer.Option(help="Location of evergreen configuration file.")
    ] = EVG_CONFIG_FILE,
) -> None:
    """Restart the finished virtual tasks of the completions about to be pushed to a new execution."""
    if not os.path.exists(completions_file):
        return
    with open(completions_file) as f:
        completions = json.load(f)
    restart_for_completions(get_extra_retry_evergreen_api(evergreen_config), completions)


@app.command("restore-priorities")
def restore_priorities_cmd(
    evergreen_config: Annotated[
        str, typer.Option(help="Location of evergreen configuration file.")
    ] = EVG_CONFIG_FILE,
) -> None:
    """Re-enable the virtual tasks disabled for their restart, once the runner has pushed them."""
    restore_priorities(get_extra_retry_evergreen_api(evergreen_config))


if __name__ == "__main__":
    app()
