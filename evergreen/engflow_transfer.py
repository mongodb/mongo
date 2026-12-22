"""Measure task host traffic to Sodalite and spool an Evergreen trace span."""

import argparse
import hashlib
import json
import os
import secrets
import shutil
import sys
import time
from ipaddress import ip_address
from pathlib import Path

from engflow_transfer_capture import (
    CAPTURE_DIR_PATTERN,
    CAPTURE_ERRORS,
    HOST,
    WINDOWS_FILTER_STATE,
    CaptureResult,
    Totals,
    cleanup_windows_captures,
    finish_unix,
    finish_windows,
    resolve_addresses,
    start_unix,
    start_windows,
)

CAPTURE_BACKENDS = {"win32": "pktmon", "linux": "tcpdump", "darwin": "tcpdump"}
OTEL_DIR = Path("../build/OTelTraces")  # Invoked from the Evergreen src directory.
TASK_FIELDS = {
    "evergreen.project.identifier": "ENGFLOW_TRANSFER_PROJECT",
    "evergreen.build.name": "ENGFLOW_TRANSFER_VARIANT",
    "evergreen.task.name": "ENGFLOW_TRANSFER_TASK_NAME",
    "evergreen.task.id": "ENGFLOW_TRANSFER_TASK_ID",
    "evergreen.task.execution": "ENGFLOW_TRANSFER_EXECUTION",
    "evergreen.version.requester": "ENGFLOW_TRANSFER_REQUESTER",
    "evergreen.distro.id": "ENGFLOW_TRANSFER_DISTRO",
}


def selected(task_id: str, execution: str, percent: int) -> bool:
    # Select an entire execution, so build and test phases have the same sampling rate.
    key = hashlib.sha256(f"{task_id}:{execution}".encode()).digest()
    return bool(task_id) and int.from_bytes(key[:8], "big") % 100 < percent


def start_capture(directory: Path, owner_pid: int) -> None:
    backend = CAPTURE_BACKENDS.get(sys.platform)
    if backend is None:
        raise ValueError(f"Unsupported capture platform: {sys.platform}")
    addresses = resolve_addresses()
    (directory / "capture.json").write_text(
        json.dumps({"addresses": addresses, "start_ns": time.time_ns(), "owner_pid": owner_pid}),
        encoding="utf-8",
    )
    if backend == "pktmon":
        start_windows(directory, addresses)
    else:
        start_unix(directory)


def finish_capture(directory: Path) -> CaptureResult:
    if sys.platform == "win32":
        metadata = json.loads((directory / "capture.json").read_text(encoding="utf-8"))
        return finish_windows(
            directory, {ip_address(address).packed for address in metadata["addresses"]}
        )
    return finish_unix(directory)


def write_cost_record(directory: Path, capture_id: str, counts: Totals) -> None:
    """Keep a task-scoped summary for the existing Evergreen cost reporter."""
    task_id = os.environ.get("ENGFLOW_TRANSFER_TASK_ID", "")
    if not task_id:
        return
    sent, received = counts
    record = {
        "task_id": task_id,
        "execution": int(os.environ.get("ENGFLOW_TRANSFER_EXECUTION", "0")),
        "endpoint": HOST,
        "status": "complete",
        "sent_bytes": sent,
        "received_bytes": received,
    }
    directory.mkdir(mode=0o700, exist_ok=True)
    partial = directory / f"{capture_id}.tmp"
    partial.write_text(json.dumps(record), encoding="utf-8")
    partial.replace(directory / f"{capture_id}.json")


def attribute(name: str, value: str | bool | int) -> dict[str, str | dict[str, str | bool]]:
    encoded: dict[str, str | bool]
    if isinstance(value, bool):
        encoded = {"boolValue": value}
    elif isinstance(value, int):
        encoded = {"intValue": str(value)}
    else:
        encoded = {"stringValue": value}
    return {"key": name, "value": encoded}


def valid_id(candidate: str, size: int) -> bool:
    try:
        decoded = bytes.fromhex(candidate)
        return len(decoded) == size and any(decoded)
    except ValueError:
        return False


def write_span(
    phase: str,
    status: str,
    counts: tuple[int, int] | None,
    start_ns: int,
    end_ns: int,
    percent: int,
    exit_code: int | None,
    output_dir: Path = OTEL_DIR,
) -> None:
    attrs: dict[str, str | bool | int] = {
        key: os.environ[env] for key, env in TASK_FIELDS.items() if os.environ.get(env)
    }
    attrs.update(
        {
            "engflow.transfer.endpoint": HOST,
            "engflow.transfer.phase": phase,
            "engflow.transfer.backend": CAPTURE_BACKENDS.get(sys.platform, "unsupported"),
            "engflow.transfer.status": status,
            "engflow.transfer.complete": counts is not None,
            "engflow.transfer.sample_percent": percent,
        }
    )
    if exit_code is not None:
        attrs["engflow.transfer.bazel_exit_code"] = exit_code
    if counts is not None:
        sent, received = counts
        attrs.update(
            {
                "engflow.transfer.sent_bytes": sent,
                "engflow.transfer.received_bytes": received,
                "engflow.transfer.total_bytes": sent + received,
            }
        )
    span_id = secrets.token_hex(8)
    trace_id = os.environ.get("ENGFLOW_TRANSFER_TRACE_ID", "")
    parent_id = os.environ.get("ENGFLOW_TRANSFER_PARENT_ID", "")
    span = {
        "name": "engflow_transfer",
        "spanId": span_id,
        "traceId": trace_id if valid_id(trace_id, 16) else secrets.token_hex(16),
        "kind": 1,  # Internal span
        "startTimeUnixNano": str(start_ns),
        "endTimeUnixNano": str(max(start_ns, end_ns)),
        "attributes": [attribute(key, value) for key, value in attrs.items()],
    }
    if valid_id(trace_id, 16) and valid_id(parent_id, 8):
        span["parentSpanId"] = parent_id
    # The Evergreen agent handles collection and authentication for files in this directory.
    payload = {
        "resourceSpans": [
            {
                "resource": {"attributes": [attribute("service.name", "evergreen-agent")]},
                "scopeSpans": [
                    {"scope": {"name": "mongodb.evergreen.engflow_transfer"}, "spans": [span]}
                ],
            }
        ]
    }
    output_dir.mkdir(parents=True, exist_ok=True)
    (output_dir / f"engflow-transfer-{span_id}.json").write_text(
        json.dumps(payload, separators=(",", ":")) + "\n",
        encoding="utf-8",
    )
    print(f"EngFlow transfer telemetry: {phase} {status} {counts or ''}", flush=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    modes.add_parser("cleanup-windows")
    for mode in ("start", "finish"):
        command = modes.add_parser(mode)
        command.add_argument("directory", type=Path)
        command.add_argument("phase", choices=("build", "test", "run"))
        command.add_argument("sample_percent", type=int, choices=range(101))
        command.add_argument("--exit-code", type=int)
        command.add_argument("--owner-pid", type=int, default=os.getppid())
    args = parser.parse_args(argv)
    workdir = Path.cwd().resolve().parent  # The Evergreen workspace contains src/.
    if args.mode == "cleanup-windows":
        return int(sys.platform == "win32" and not cleanup_windows_captures(workdir))
    directory = args.directory.resolve()
    if directory.parent != workdir or not CAPTURE_DIR_PATTERN.fullmatch(directory.name):
        parser.error("expected a temporary capture directory in the workspace")

    if args.owner_pid < 1:
        parser.error("expected a positive owner PID")

    start_ns = time.time_ns()
    counts = None
    if args.mode == "start":
        task_id = os.environ.get("ENGFLOW_TRANSFER_TASK_ID", "")
        execution = os.environ.get("ENGFLOW_TRANSFER_EXECUTION", "0")
        if not selected(task_id, execution, args.sample_percent):
            return 1
        distro = os.environ.get("ENGFLOW_TRANSFER_DISTRO", "")
        verified_distros = os.environ.get("ENGFLOW_TRANSFER_VERIFIED_DISTROS", "").split()
        if distro not in verified_distros:
            status, end_ns = "unverified_distro", time.time_ns()
        else:
            try:
                start_capture(directory, args.owner_pid)
                return 0
            except CAPTURE_ERRORS as err:
                print(f"EngFlow transfer: cannot start packet capture: {err}", flush=True)
                status, end_ns = "start_failed", time.time_ns()
    else:
        try:
            start_ns = json.loads((directory / "capture.json").read_text(encoding="utf-8"))[
                "start_ns"
            ]
            status, counts, end_ns = finish_capture(directory)
        except CAPTURE_ERRORS as err:
            print(f"EngFlow transfer: cannot read packet capture: {err}", flush=True)
            status, end_ns = "read_failed", time.time_ns()
    cost_dir = os.environ.get("ENGFLOW_TRANSFER_COST_DIR")
    if counts is not None and cost_dir:
        try:
            write_cost_record(Path(cost_dir), directory.name, counts)
        except (OSError, ValueError) as err:
            print(f"EngFlow transfer: cannot record bytes for cost reporting: {err}", flush=True)
    # A failed stop can leave a Windows system session running. Its marker must survive until
    # Evergreen teardown so it can verify ownership and retry cleanup.
    if not (directory / WINDOWS_FILTER_STATE).exists():
        shutil.rmtree(directory, ignore_errors=True)
    write_span(args.phase, status, counts, start_ns, end_ns, args.sample_percent, args.exit_code)
    return 0 if args.mode == "finish" else 1


if __name__ == "__main__":
    raise SystemExit(main())
