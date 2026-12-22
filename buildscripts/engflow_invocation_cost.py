"""Log the estimated remote execution spend of the EngFlow invocations a task ran.

EngFlow has no endpoint that reports dollars. Its server-side profile of an invocation does record
how long every remotely executed action occupied a worker and in which pool, so the spend is
estimated as

    worker-hours x vCPUs of a worker slot in that pool x blended $ per vCPU-hour

Remote cache hits cost nothing here because they never occupy a worker. Idle workers, storage and
network are not part of the estimate.

EngFlow keeps adding the actions that finished last to the profile for a while after the
invocation ends, so the profile is polled until it holds as many actions as bazel reports having
executed remotely.

The spend of a single test target is needed while the invocation is still running, to report it
to Evergreen with the target's virtual result task. target_cost_from_bep estimates it from the
timings bazel records for the target's test attempts in the BEP, which are available as soon as
the target finishes.
"""

import json
import math
import os
import shutil
import subprocess
import sys
import time
from collections import defaultdict
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Annotated, Callable, Iterable, Optional

import requests
import typer

# Pricing inputs. Change these when the rates or the fleet mix change.
# Hardware cost of an m8g vCPU (a Graviton vCPU is a full core) in us-east-1 after our discounts:
#   spot: ~$0.015 average on the large sizes (12xlarge and up) x 0.74 (26% global compute discount)
#   on demand: $0.0449 list x 0.625 (60% savings plan at 80% utilization and 75% coverage:
#       0.75 * 0.40 / 0.80 + 0.25) x 0.74 = ~$0.021
SPOT_USD_PER_VCPU_HOUR = 0.011
ON_DEMAND_USD_PER_VCPU_HOUR = 0.021
# Share of worker time that runs on spot instances; the rest runs on demand.
SPOT_FRACTION = 0.70

# vCPUs of one worker slot in each remote execution pool. The test pools mirror
# POOLS_X86/POOLS_ARM in bazel/test_exec_properties.bzl; keep them in sync.
POOL_VCPUS = {
    "default": 1,
    "x86_64": 1,
    "large_mem_2core_x86_64": 2,
    "high_mem_2core_x86_64": 2,
    "test_runner_arm64_1core": 1,
    "test_runner_arm64_2core": 2,
    "test_runner_arm64_4core": 4,
    "arm_linker": 2,
}
# Pools missing from POOL_VCPUS are priced as this many vCPUs and called out in the report.
UNKNOWN_POOL_VCPUS = 1

# Pool a test of each bazel size runs in, by the cpu of its build configuration. Mirrors
# SIZE_TO_MEMORY_MB and test_exec_properties in bazel/test_exec_properties.bzl; keep them in sync.
TEST_POOLS = {
    "aarch64": {
        "SMALL": "test_runner_arm64_1core",
        "MEDIUM": "test_runner_arm64_1core",
        "LARGE": "test_runner_arm64_2core",
        "ENORMOUS": "test_runner_arm64_4core",
    },
    "k8": {
        "SMALL": "x86_64",
        "MEDIUM": "x86_64",
        "LARGE": "large_mem_2core_x86_64",
        "ENORMOUS": "high_mem_2core_x86_64",
    },
}
# The parts of a remotely executed test attempt's BEP timing breakdown during which it held a
# worker: fetching inputs, executing and uploading outputs. Their sum matches the worker_time
# EngFlow's profile records for the attempt.
WORKER_TIMINGS = ("setupTime", "executionWallTime", "uploadTime")

ENGFLOW_CLUSTER = "sodalite.cluster.engflow.com"
PROFILE_URL = f"https://{ENGFLOW_CLUSTER}/api/profiling/v1/instances/default/invocations/{{}}"
FETCH_ATTEMPTS = 3
FETCH_RETRY_SECONDS = 10
# (connect, read) seconds. The profile of a full resmoke_tests run is tens of megabytes.
FETCH_TIMEOUT_SECONDS = (10, 180)
# How often and how many times to fetch a profile while waiting for EngFlow to record every
# remote action of the invocation. After the last fetch the estimate is reported as a lower bound.
PROFILE_POLL_SECONDS = 15
PROFILE_FETCHES = 13

# Where tasks write the credentials of the service user that reports to Evergreen.
EVG_CONFIG_FILE = "./.evergreen.yml"
# Where a host task keeps the spend of the invocations it has reported to Evergreen so far.
# Evergreen overwrites a task's EngFlow cost with every report, and a task can run several bazel
# commands that each report, so every report has to carry the total of the task.
TASK_SPEND_FILE = "engflow_task_spend.json"
# Evergreen rejects a report that names more invocations than this.
MAX_REPORTED_INVOCATION_IDS = 100

app = typer.Typer(pretty_exceptions_show_locals=False)


class ProfileUnavailable(Exception):
    """EngFlow did not serve the profile of an invocation."""


@dataclass
class PoolUsage:
    """Remote execution an invocation did in one pool."""

    actions: int = 0
    worker_seconds: float = 0.0

    @property
    def worker_hours(self) -> float:
        return self.worker_seconds / 3600


@dataclass
class TargetCost:
    """Estimated remote execution spend of one test target."""

    worker_hours: float
    usd_per_worker_hour: float

    @property
    def estimated_usd(self) -> float:
        return self.worker_hours * self.usd_per_worker_hour

    def external_metadata(self) -> dict[str, float]:
        """The estimate as the cost fields of an Evergreen virtual task's external metadata."""
        return {
            "estimated_cost_usd": round(self.estimated_usd, 4),
            "worker_hours": round(self.worker_hours, 4),
            "rate_usd_per_worker_hour": round(self.usd_per_worker_hour, 4),
        }


@dataclass
class InvocationSpend:
    """Estimated remote execution spend of one invocation."""

    estimated_cost_usd: float
    worker_hours: float


@dataclass
class BepInfo:
    """What a --build_event_json_file says about its invocation."""

    invocation_id: str
    # Actions bazel executed remotely, or None when bazel did not get to write its build metrics.
    remote_actions: Optional[int]


@dataclass
class InvocationUsage:
    """Remote execution of one invocation, keyed by pool."""

    invocation_id: str
    pools: dict[str, PoolUsage]
    # Remote actions bazel reported for the invocation, when known.
    expected_actions: Optional[int] = None

    @property
    def recorded_actions(self) -> int:
        return sum(usage.actions for usage in self.pools.values())

    @property
    def is_complete(self) -> bool:
        """Whether EngFlow's profile holds every remote action bazel reported."""
        return self.expected_actions is None or self.recorded_actions >= self.expected_actions


def blended_usd_per_vcpu_hour(
    spot_usd_per_vcpu_hour: float = SPOT_USD_PER_VCPU_HOUR,
    on_demand_usd_per_vcpu_hour: float = ON_DEMAND_USD_PER_VCPU_HOUR,
    spot_fraction: float = SPOT_FRACTION,
) -> float:
    """Return the $ per vCPU-hour of the spot/on demand mix."""
    return (
        spot_fraction * spot_usd_per_vcpu_hour + (1 - spot_fraction) * on_demand_usd_per_vcpu_hour
    )


def pool_vcpus(pool: str) -> int:
    """Return the vCPUs of one worker slot in the pool."""
    return POOL_VCPUS.get(pool, UNKNOWN_POOL_VCPUS)


def pool_vcpu_hours(pool: str, usage: PoolUsage) -> float:
    return usage.worker_hours * pool_vcpus(pool)


def pool_cost_usd(pool: str, usage: PoolUsage) -> float:
    return pool_vcpu_hours(pool, usage) * blended_usd_per_vcpu_hour()


def summarize_worker_time(trace_events: Iterable[dict]) -> dict[str, PoolUsage]:
    """Sum the worker time of an EngFlow profile per pool.

    A worker_time event spans everything the action held the worker for: fetching inputs,
    executing and uploading outputs. Retried actions have one event per attempt.
    """
    pools: dict[str, PoolUsage] = defaultdict(PoolUsage)
    for event in trace_events:
        if event.get("cat") != "worker_time":
            continue
        usage = pools[event.get("args", {}).get("action_pool", "unknown")]
        usage.actions += 1
        usage.worker_seconds += event.get("dur", 0) / 1_000_000
    return dict(pools)


def read_bep(build_events_file: str) -> Optional[BepInfo]:
    """Return the invocation recorded in a --build_event_json_file, if any."""
    if not os.path.isfile(build_events_file):
        return None
    invocation_id = None
    remote_actions = None
    with open(build_events_file) as bep:
        for line in bep:
            # The BEP of a full run is large; only parse the two events that are needed.
            if '"started"' not in line and '"buildMetrics"' not in line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue  # A line cut short by a killed bazel.
            if "started" in event:
                invocation_id = event["started"].get("uuid")
            elif "buildMetrics" in event:
                runners = event["buildMetrics"].get("actionSummary", {}).get("runnerCount", [])
                remote_actions = sum(
                    int(runner.get("count", 0))
                    for runner in runners
                    if runner.get("name") == "remote"
                )
    if not invocation_id:
        return None
    return BepInfo(invocation_id, remote_actions)


def _attempt_worker_seconds(test_result: dict) -> float:
    """Return how long a test attempt held a remote worker, from its BEP testResult."""
    execution = test_result.get("executionInfo", {})
    # Cache hits and locally executed attempts never hold a worker.
    if (
        execution.get("strategy") != "remote"
        or execution.get("cachedRemotely")
        or test_result.get("cachedLocally")
    ):
        return 0.0
    timings = execution.get("timingBreakdown", {}).get("child", [])
    return sum(
        float(timing.get("time", "0s").rstrip("s"))
        for timing in timings
        if timing.get("name") in WORKER_TIMINGS
    )


def target_cost_from_bep(build_events_file: str, label: str) -> Optional[TargetCost]:
    """Estimate the remote execution spend of a test target from a --build_event_json_file.

    Returns None when the BEP does not say which pool the target's tests ran in.
    """
    if not os.path.isfile(build_events_file):
        return None
    needle = json.dumps(label)
    cpus: dict[str, str] = {}
    size = None
    config_id = None
    worker_seconds = 0.0
    with open(build_events_file) as bep:
        for line in bep:
            # The BEP of a full run is large; only parse the events that are needed.
            if needle not in line and '"cpu"' not in line:
                continue
            try:
                event = json.loads(line)
            except json.JSONDecodeError:
                continue  # A line cut short by a killed bazel.
            event_id = event.get("id", {})
            if "configuration" in event_id:
                cpus[event_id["configuration"].get("id")] = event.get("configuration", {}).get(
                    "cpu"
                )
            elif event_id.get("targetConfigured", {}).get("label") == label:
                size = event.get("configured", {}).get("testSize")
            elif event_id.get("testResult", {}).get("label") == label:
                config_id = event_id["testResult"].get("configuration", {}).get("id", config_id)
                worker_seconds += _attempt_worker_seconds(event.get("testResult", {}))

    pool = TEST_POOLS.get(cpus.get(config_id), {}).get(size)
    if pool is None:
        return None
    return TargetCost(
        worker_hours=worker_seconds / 3600,
        usd_per_worker_hour=pool_vcpus(pool) * blended_usd_per_vcpu_hour(),
    )


def fetch_trace_events(
    session: requests.Session,
    invocation_id: str,
    sleep: Callable[[float], None] = time.sleep,
) -> list[dict]:
    """Download the EngFlow profile of an invocation and return its trace events."""
    url = PROFILE_URL.format(invocation_id)
    failure = ""
    for attempt in range(1, FETCH_ATTEMPTS + 1):
        try:
            response = session.get(url, timeout=FETCH_TIMEOUT_SECONDS)
            if response.status_code == 200:
                return response.json().get("traceEvents", [])
            failure = f"HTTP {response.status_code}"
        except (requests.RequestException, ValueError) as err:
            failure = str(err)
        if attempt < FETCH_ATTEMPTS:
            sleep(FETCH_RETRY_SECONDS)
    raise ProfileUnavailable(f"No EngFlow profile for invocation {invocation_id}: {failure}")


def fetch_invocation_usage(
    session: requests.Session,
    bep: BepInfo,
    fetch: Callable[[requests.Session, str], list[dict]] = fetch_trace_events,
    sleep: Callable[[float], None] = time.sleep,
) -> InvocationUsage:
    """Return the remote execution of an invocation, waiting for its profile to fill in."""
    for attempt in range(1, PROFILE_FETCHES + 1):
        usage = InvocationUsage(
            bep.invocation_id,
            summarize_worker_time(fetch(session, bep.invocation_id)),
            expected_actions=bep.remote_actions,
        )
        if usage.is_complete or attempt == PROFILE_FETCHES:
            break
        print(
            f"EngFlow has recorded {usage.recorded_actions} of {usage.expected_actions} remote "
            f"actions of invocation {bep.invocation_id}; checking again in "
            f"{PROFILE_POLL_SECONDS} seconds."
        )
        sleep(PROFILE_POLL_SECONDS)
    return usage


def make_session(cert: str, key: str) -> Optional[requests.Session]:
    """Return a session authenticated to EngFlow, or None when there are no credentials.

    Evergreen tasks hold a client certificate. Workstations have the engflow_auth credential
    helper instead.
    """
    session = requests.Session()
    if os.path.isfile(cert) and os.path.isfile(key):
        session.cert = (cert, key)
        return session

    helper = shutil.which("engflow_auth")
    if helper is None:
        return None
    result = subprocess.run(
        [helper, "get"],
        input=json.dumps({"uri": f"https://{ENGFLOW_CLUSTER}"}),
        capture_output=True,
        text=True,
        check=False,
    )
    if result.returncode != 0:
        return None
    token = json.loads(result.stdout)["headers"]["x-engflow-auth-token"][0]
    session.headers["Authorization"] = f"Bearer {token}"
    return session


def invocation_spend(invocation: InvocationUsage) -> InvocationSpend:
    """Return the estimated spend of an invocation."""
    return InvocationSpend(
        estimated_cost_usd=sum(
            pool_cost_usd(pool, usage) for pool, usage in invocation.pools.items()
        ),
        worker_hours=sum(usage.worker_hours for usage in invocation.pools.values()),
    )


def read_task_spend(spend_file: str, task_id: str, execution: int) -> dict[str, InvocationSpend]:
    """Return the spend this execution of the task has recorded so far, keyed by invocation.

    A task group reuses its working directory, so a file left by another task or execution, or
    one that cannot be read, counts as nothing recorded.
    """
    try:
        with open(spend_file) as file:
            recorded = json.load(file)
        if recorded["task_id"] != task_id or recorded["execution"] != execution:
            return {}
        return {
            invocation_id: InvocationSpend(
                float(spend["estimated_cost_usd"]), float(spend["worker_hours"])
            )
            for invocation_id, spend in recorded["invocations"].items()
        }
    except (OSError, ValueError, KeyError, TypeError, AttributeError):
        return {}


def record_task_spend(
    spend_file: str, task_id: str, execution: int, invocations: list[InvocationUsage]
) -> dict[str, InvocationSpend]:
    """Add the invocations to the spend recorded for this execution of the task.

    Returns the spend of every invocation the execution has recorded, oldest first. An invocation
    that was recorded before has its spend replaced.
    """
    spend = read_task_spend(spend_file, task_id, execution)
    for invocation in invocations:
        spend[invocation.invocation_id] = invocation_spend(invocation)
    recorded = {
        "task_id": task_id,
        "execution": execution,
        "invocations": {invocation_id: asdict(each) for invocation_id, each in spend.items()},
    }
    # Replace the file in one step, so that a killed task cannot leave half of it behind.
    partial_file = f"{spend_file}.partial"
    with open(partial_file, "w") as file:
        json.dump(recorded, file)
    os.replace(partial_file, spend_file)
    return spend


def elb_transfer_cost(
    directory: Path, task_id: str, execution: int, usd_per_gb: str
) -> float | None:
    """Price complete packet captures from this task execution, in decimal GB."""
    try:
        rate = float(usd_per_gb)
        if not math.isfinite(rate) or rate < 0:
            raise ValueError
    except ValueError:
        print("WARNING: EngFlow ELB price must be a finite, nonnegative USD/GB value.")
        return None

    count = total_bytes = 0
    for path in directory.glob("*.json"):
        try:
            record = json.loads(path.read_text(encoding="utf-8"))
            if (
                record["task_id"] != task_id
                or type(record["execution"]) is not int
                or record["execution"] != execution
                or record["status"] != "complete"
                or record["endpoint"] != ENGFLOW_CLUSTER
            ):
                continue
            sent, received = record["sent_bytes"], record["received_bytes"]
            if any(type(value) is not int or not 0 <= value < 2**64 for value in (sent, received)):
                raise ValueError
        except (OSError, ValueError, TypeError, KeyError):
            print(f"WARNING: ignoring an unreadable EngFlow transfer summary: {path.name}")
            continue
        count += 1
        total_bytes += sent + received
    if not count:
        return None

    gb = total_bytes / 1e9
    cost = gb * rate
    if not math.isfinite(cost):
        print("WARNING: ignoring a non-finite EngFlow ELB transfer estimate.")
        return None
    print(
        f"Estimated EngFlow ELB transfer spend: ${cost:.6f} "
        f"({gb:.6f} GB at ${rate:g}/GB across {count} complete capture(s))."
    )
    return cost


def evergreen_cost_report(
    spend: dict[str, InvocationSpend], execution: int, elb_usd: float = 0.0
) -> dict:
    """Return the body of the request that reports a host task's EngFlow spend to Evergreen.

    Takes the spend of every invocation of the task, since the report replaces the task's cost.
    """
    worker_hours = sum(each.worker_hours for each in spend.values())
    cost = sum(each.estimated_cost_usd for each in spend.values())
    return {
        "execution": execution,
        # The amounts cover every invocation even when only the latest ones can be named.
        "engflow_invocation_ids": list(spend)[-MAX_REPORTED_INVOCATION_IDS:],
        "estimated_cost_usd": round(cost + elb_usd, 4),
        "worker_hours": round(worker_hours, 4),
        # Pools differ in vCPUs, so the rate of the task is the average of its worker hours.
        "rate_usd_per_worker_hour": round(cost / worker_hours, 4) if worker_hours else 0.0,
    }


def make_evergreen_api(evergreen_config: str):
    """Return the Evergreen client to report with.

    Reporting must not hold up its task, so the client gives up quickly, and at once when the task
    or the route is missing (404). Imported here because only reporting needs evergreen.py.
    """
    from buildscripts.util.evergreen_retry import get_best_effort_evergreen_api

    return get_best_effort_evergreen_api(evergreen_config)


def report_to_evergreen(evg_api, task_id: str, report: dict) -> str:
    """Report the EngFlow spend of a host task to Evergreen, which shows it as the task's cost.

    Returns the reason Evergreen gave for ignoring the report, if it did.
    """
    url = evg_api._create_url(f"/task/{task_id}/engflow_cost")
    response = evg_api._call_api(url, method="POST", data=json.dumps(report))
    return response.json().get("reason", "")


def format_report(invocations: list[InvocationUsage]) -> str:
    """Render the spend of a task's invocations as the message to log."""
    rate = blended_usd_per_vcpu_hour()
    total_vcpu_hours = sum(
        pool_vcpu_hours(pool, usage)
        for invocation in invocations
        for pool, usage in invocation.pools.items()
    )
    at_least = "" if all(invocation.is_complete for invocation in invocations) else "at least "
    lines = [
        f"Estimated remote execution spend of this task: {at_least}${total_vcpu_hours * rate:.2f} "
        f"({total_vcpu_hours:.1f} vCPU-hours at ${rate:.3f} per vCPU-hour: "
        f"{SPOT_FRACTION:.0%} spot at ${SPOT_USD_PER_VCPU_HOUR:.3f}, "
        f"{1 - SPOT_FRACTION:.0%} on demand at ${ON_DEMAND_USD_PER_VCPU_HOUR:.3f})"
    ]
    unknown_pools: set[str] = set()
    for invocation in invocations:
        cost = sum(pool_cost_usd(pool, usage) for pool, usage in invocation.pools.items())
        lines.append(f"  Invocation {invocation.invocation_id}: ${cost:.2f}")
        if not invocation.is_complete:
            lines.append(
                f"    Lower bound: EngFlow has only recorded {invocation.recorded_actions} of "
                f"{invocation.expected_actions} remote actions so far."
            )
        by_cost = sorted(invocation.pools.items(), key=lambda item: -pool_cost_usd(*item))
        for pool, usage in by_cost:
            lines.append(
                f"    {pool}: ${pool_cost_usd(pool, usage):.2f} "
                f"({usage.actions} actions, {usage.worker_hours:.1f} worker-hours "
                f"x {pool_vcpus(pool)} vCPU)"
            )
            if pool not in POOL_VCPUS:
                unknown_pools.add(pool)
    if unknown_pools:
        lines.append(
            f"  Pools priced as {UNKNOWN_POOL_VCPUS} vCPU because they are missing from "
            f"POOL_VCPUS in buildscripts/engflow_invocation_cost.py: "
            f"{', '.join(sorted(unknown_pools))}"
        )
    return "\n".join(lines)


@app.command()
def main(
    build_events_file: Annotated[
        list[str] | None,
        typer.Option(
            help="--build_event_json_file of an invocation to price. Repeat for several "
            "invocations. Files that do not exist are skipped."
        ),
    ] = None,
    cert: Annotated[str, typer.Option(help="EngFlow client certificate.")] = "engflow.cert",
    key: Annotated[str, typer.Option(help="EngFlow client key.")] = "engflow.key",
    report_to_evergreen_flag: Annotated[
        bool,
        typer.Option(
            "--report-to-evergreen/--no-report-to-evergreen",
            help="Also report the spend to Evergreen as the EngFlow cost of --task-id. For host "
            "tasks; virtual result tasks report theirs when they are push-completed.",
        ),
    ] = False,
    task_id: Annotated[str, typer.Option(help="Evergreen task to report the spend to.")] = "",
    execution: Annotated[int, typer.Option(help="Execution of --task-id.")] = 0,
    evergreen_config: Annotated[
        str, typer.Option(help="Location of evergreen configuration file.")
    ] = EVG_CONFIG_FILE,
    task_spend_file: Annotated[
        str,
        typer.Option(
            help="Where to keep the spend reported for --task-id so far. Each report adds the "
            "given invocations to it and sends Evergreen the total, which replaces the task's cost."
        ),
    ] = TASK_SPEND_FILE,
    elb_captures_dir: Annotated[
        Path | None, typer.Option(help="Directory with complete packet capture summaries.")
    ] = None,
    elb_usd_per_gb: Annotated[
        str, typer.Option(help="Estimated Sodalite ELB charge per decimal GB. Unset disables it.")
    ] = "",
) -> None:
    """Estimate EngFlow compute and, when configured, measured host traffic."""
    elb_usd = (
        elb_transfer_cost(elb_captures_dir, task_id, execution, elb_usd_per_gb)
        if report_to_evergreen_flag and task_id and elb_captures_dir and elb_usd_per_gb
        else None
    )
    beps = [bep for bep in map(read_bep, build_events_file or []) if bep]
    if not beps and elb_usd is None:
        print("No bazel invocations to price; not estimating the remote execution spend.")
        return

    # An invocation that executed nothing remotely has no profile to fetch.
    session = None
    if any(bep.remote_actions != 0 for bep in beps):
        session = make_session(cert, key)
        if session is None:
            print("No EngFlow credentials found; not estimating the remote execution spend.")
            if elb_usd is None:
                raise typer.Exit(code=1)

    invocations = []
    for bep in beps:
        if bep.remote_actions == 0:
            invocations.append(InvocationUsage(bep.invocation_id, {}, expected_actions=0))
            continue
        if session is None:
            continue
        try:
            invocations.append(fetch_invocation_usage(session, bep))
        except ProfileUnavailable as err:
            print(err)
            if elb_usd is None:
                raise typer.Exit(code=1)

    if invocations:
        print(format_report(invocations))

    if report_to_evergreen_flag:
        if not task_id:
            print("No --task-id to report the remote execution spend to.")
            raise typer.Exit(code=1)
        try:
            # Recorded before it is sent, so that a later report makes up for one that failed.
            spend = record_task_spend(task_spend_file, task_id, execution, invocations)
            report = evergreen_cost_report(spend, execution, elb_usd or 0.0)
            reason = report_to_evergreen(make_evergreen_api(evergreen_config), task_id, report)
        except Exception as err:
            print(f"Could not report the EngFlow spend to Evergreen: {err!r}")
            raise typer.Exit(code=1)
        print(
            f"Reported ${report['estimated_cost_usd']:.4f} to Evergreen as the EngFlow spend "
            f"of this task ({len(spend)} priced invocation(s)"
            f"{', including measured ELB transfer' if elb_usd is not None else ''})"
            f"{f' ({reason})' if reason else ''}."
        )


if __name__ == "__main__":
    sys.exit(app())
