"""Packet capture backends for Evergreen's Sodalite transfer measurements."""

import json
import ntpath
import os
import re
import secrets
import shutil
import signal
import socket
import struct
import subprocess
import sys
import threading
import time
from collections import defaultdict
from concurrent.futures import Future
from ipaddress import ip_address
from itertools import count
from pathlib import Path
from typing import BinaryIO

HOST = "sodalite.cluster.engflow.com"
PORT = 443
CAPTURE_MIB = 4096
SNAPLEN = 96
START_TIMEOUT = 20
STOP_TIMEOUT = 35
WINDOWS_FINISH_TIMEOUT = 30
WINDOWS_CLEANUP_TIMEOUT = 10
WINDOWS_FILTER_STATE = "windows-filters.json"
CAPTURE_DIR_PATTERN = re.compile(r"\.engflow-transfer\.[A-Za-z0-9]{6}")
MAX_CAPTURE_SECONDS = 12 * 3600
POLL_SECONDS = 0.1
PCAPNG_MAGIC = b"\x0a\x0d\x0d\x0a"
# Ethernet, BSD loopback, raw IP, and the IPv4/IPv6-only raw link types.
LINK_TYPES = {0, 1, 101, 108, 228, 229}
SYSTEM_PATH = "/usr/sbin:/usr/bin:/sbin:/bin"
CAPTURE_ERRORS = (
    OSError,
    ValueError,
    KeyError,
    IndexError,
    struct.error,
    subprocess.SubprocessError,
)

type Totals = tuple[int, int]
type CaptureResult = tuple[str, Totals | None, int]


def resolve_addresses() -> list[str]:
    addresses = sorted(
        {
            str(ip_address(info[4][0]))
            for info in socket.getaddrinfo(HOST, PORT, type=socket.SOCK_STREAM)
        }
    )
    if not addresses:
        raise ValueError(f"No addresses for {HOST}")
    return addresses


def packet_direction(packet: bytes, servers: set[bytes], link: int) -> int | None:
    """Return 0 for client to endpoint, 1 for endpoint to client."""
    if link == 1:
        offset = 14
        protocol = packet[12:14]
        while protocol in (b"\x81\x00", b"\x88\xa8"):
            protocol = packet[offset + 2 : offset + 4]
            offset += 4
        if protocol not in (b"\x08\x00", b"\x86\xdd"):
            return None
    else:
        offset = 4 if link in (0, 108) else 0

    if len(packet) <= offset:
        return None
    version = packet[offset] >> 4
    if version == 4 and len(packet) >= offset + 20:
        ihl = (packet[offset] & 15) * 4
        frag_offset = struct.unpack_from("!H", packet, offset + 6)[0] & 0x1FFF
        if ihl < 20 or frag_offset or packet[offset + 9] != 6:
            return None
        src, dst = packet[offset + 12 : offset + 16], packet[offset + 16 : offset + 20]
        tcp = offset + ihl
    elif version == 6 and len(packet) >= offset + 40:
        src, dst = packet[offset + 8 : offset + 24], packet[offset + 24 : offset + 40]
        next_header = packet[offset + 6]
        tcp = offset + 40
        while next_header in (0, 43, 44, 60) and len(packet) >= tcp + 8:
            # Hop-by-hop, routing, fragment and destination headers.
            if next_header == 44:
                if struct.unpack_from("!H", packet, tcp + 2)[0] & 0xFFF8:
                    return None
                size = 8
            else:
                size = (packet[tcp + 1] + 1) * 8
            next_header = packet[tcp]
            tcp += size
        if next_header != 6:
            return None
    else:
        return None

    if len(packet) < tcp + 4:
        return None
    sport, dport = struct.unpack_from("!HH", packet, tcp)
    if dport == PORT and dst in servers:
        return 0
    if sport == PORT and src in servers:
        return 1
    return None


def pcapng_counts(
    stream: BinaryIO,
    servers: set[bytes],
    *,
    ethernet_only: bool = False,
    deadline: float | None = None,
) -> dict[int, Totals]:
    """Read enhanced packet blocks from Packet Monitor or tcpdump."""
    totals: dict[int, list[int]] = defaultdict(lambda: [0, 0])
    interfaces: list[int] = []
    interface_base = 0
    endian = "<"
    for index in count():
        if deadline is not None and index % 4096 == 0:
            time_left(deadline)
        if not (header := stream.read(8)):
            break
        kind = header[:4]
        if kind == PCAPNG_MAGIC:
            magic = stream.read(4)
            if magic not in (b"\x4d\x3c\x2b\x1a", b"\x1a\x2b\x3c\x4d"):
                raise ValueError("Invalid pcapng section")
            endian = "<" if magic == b"\x4d\x3c\x2b\x1a" else ">"
            interface_base += len(interfaces)
            interfaces.clear()
        else:
            magic = b""
        block_type, length = struct.unpack(f"{endian}II", header)
        if not 12 + len(magic) <= length <= 2**20:
            raise ValueError("Invalid pcapng block length")
        block = magic + stream.read(length - 8 - len(magic))
        if (
            len(block) != length - 8
            or struct.unpack_from(f"{endian}I", block, len(block) - 4)[0] != length
        ):
            raise ValueError("Incomplete pcapng block")
        if block_type == 1:
            interfaces.append(struct.unpack_from(f"{endian}H", block)[0])
        if block_type != 6:
            continue
        interface, _, _, captured, original = struct.unpack_from(f"{endian}IIIII", block)
        if captured > original or captured > len(block) - 24:
            raise ValueError("Invalid pcapng packet length")
        link = interfaces[interface]
        if ethernet_only and link != 1:
            continue
        if link not in LINK_TYPES:
            raise ValueError(f"Unsupported PCAP link type: {link}")
        direction = packet_direction(block[20 : 20 + captured], servers, link)
        if direction is not None:
            totals[interface_base + interface][direction] += original
    return {key: (value[0], value[1]) for key, value in totals.items()}


def pcap_counts(stream: BinaryIO, servers: set[bytes]) -> Totals:
    header = stream.read(24)
    match header[:4]:
        case b"\xd4\xc3\xb2\xa1" | b"\x4d\x3c\xb2\xa1":
            endian = "<"
        case b"\xa1\xb2\xc3\xd4" | b"\xa1\xb2\x3c\x4d":
            endian = ">"
        case _:
            raise ValueError("Invalid PCAP header")
    major, minor, _, _, snaplen, link = struct.unpack(f"{endian}HHIIII", header[4:])
    link &= 0xFFFF  # Upper bits may describe the frame check sequence.
    if (major, minor) != (2, 4) or not 0 < snaplen <= 2**20 or link not in LINK_TYPES:
        raise ValueError(f"Unsupported PCAP format or link type: {link}")
    totals = [0, 0]
    while record := stream.read(16):
        _, _, captured, original = struct.unpack(f"{endian}IIII", record)
        if captured > min(snaplen, original):
            raise ValueError("Invalid PCAP packet length")
        packet = stream.read(captured)
        if len(packet) != captured:
            raise ValueError("Incomplete PCAP packet")
        direction = packet_direction(packet, servers, link)
        if direction is not None:
            totals[direction] += original
    return totals[0], totals[1]


def time_left(deadline: float) -> float:
    remaining = deadline - time.monotonic()
    if remaining <= 0:
        raise TimeoutError("Packet capture deadline exceeded")
    return remaining


def windows_command(*args: str, timeout: float) -> str:
    result = subprocess.run(
        args,
        check=True,
        timeout=timeout,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        errors="replace",
    )
    return result.stdout


def pktmon(*args: str, timeout: float) -> str:
    return windows_command("pktmon.exe", *args, timeout=timeout)


def owns_windows_session(directory: Path, deadline: float) -> bool:
    """Identify our host-wide Packet Monitor session by its unique, absolute trace path."""
    expected = ntpath.normcase(str(directory / "capture.etl"))

    def traces(output: str) -> list[str]:
        # Both pktmon and logman print the ETL path on its own line or after a label.
        return [
            ntpath.normcase(line.rstrip(' \t"'))
            for line in output.splitlines()
            if line.rstrip(' \t"').lower().endswith(".etl")
        ]

    status = pktmon("status", timeout=time_left(deadline))
    locations = traces(status)
    if locations:
        return any(location.endswith(expected) for location in locations)
    if "not running" in status.lower():
        return False

    # Older Packet Monitor versions can omit the path from their status output.
    locations = traces(
        windows_command("logman.exe", "query", "PktMon", "-ets", timeout=time_left(deadline))
    )
    if not locations:
        raise ValueError("Could not identify Packet Monitor's active trace file")
    return any(location.endswith(expected) for location in locations)


def stop_and_clear_windows(directory: Path, deadline: float) -> str | None:
    state = directory / WINDOWS_FILTER_STATE
    filters = json.loads(state.read_text(encoding="utf-8"))
    if not isinstance(filters, list) or any(
        not isinstance(name, str) or re.fullmatch(r"egf[0-9a-f]{9,}", name) is None
        for name in filters
    ):
        raise ValueError("Invalid Packet Monitor filter state")

    # Keep the state file until cleanup completes so Evergreen teardown can retry after a timeout.
    stop_log = None
    if owns_windows_session(directory, deadline):
        stop_log = pktmon("stop", timeout=min(WINDOWS_CLEANUP_TIMEOUT, time_left(deadline)))
    if filters:
        registered = pktmon("filter", "list", timeout=time_left(deadline)).lower()
        for name in filters:
            # A task can be killed before all the intended filters were installed.
            if re.search(rf"\b{name}\b", registered):
                pktmon("filter", "remove", name, timeout=time_left(deadline))
    state.unlink()
    return stop_log


def cleanup_windows_captures(workdir: Path) -> bool:
    """Clean up captures left by a task in this workspace after its commands have stopped."""
    deadline = time.monotonic() + WINDOWS_CLEANUP_TIMEOUT
    success = True
    for directory in workdir.glob(".engflow-transfer.??????"):
        if (
            not CAPTURE_DIR_PATTERN.fullmatch(directory.name)
            or not directory.is_dir()
            or directory.is_symlink()
            or directory.is_junction()
        ):
            continue
        try:
            if (directory / WINDOWS_FILTER_STATE).is_file():
                stop_and_clear_windows(directory, deadline)
            # Cancellation during conversion can leave trace files after filters were cleared.
            shutil.rmtree(directory)
        except CAPTURE_ERRORS as err:
            print(f"EngFlow transfer: Windows cleanup did not complete: {err}", flush=True)
            success = False
    return success


def start_windows(directory: Path, addresses: list[str]) -> None:
    if shutil.disk_usage(directory).free < 2 * CAPTURE_MIB * 2**20:
        raise ValueError("Insufficient space for the packet trace and its conversion")
    tag = secrets.token_hex(4)
    filters = [f"egf{tag}{i:x}" for i in range(len(addresses))]
    # Record the intended system state before changing it, even if Evergreen kills this process.
    state = directory / WINDOWS_FILTER_STATE
    partial = state.with_suffix(".tmp")
    partial.write_text(json.dumps(filters), encoding="utf-8")
    partial.replace(state)
    deadline = time.monotonic() + START_TIMEOUT
    try:
        for name, address in zip(filters, addresses, strict=True):
            pktmon(
                "filter",
                "add",
                name,
                "-t",
                "TCP",
                "-i",
                address,
                "-p",
                str(PORT),
                timeout=time_left(deadline),
            )
        pktmon(
            "start",
            "--capture",
            "--comp",
            "nics",
            "--type",
            "flow",
            "--pkt-size",
            str(SNAPLEN),
            "--file-name",
            str(directory / "capture.etl"),
            "--file-size",
            str(CAPTURE_MIB),
            "--log-mode",
            "circular",
            timeout=time_left(deadline),
        )
    except CAPTURE_ERRORS:
        try:
            stop_and_clear_windows(directory, time.monotonic() + WINDOWS_CLEANUP_TIMEOUT)
        except CAPTURE_ERRORS as err:
            print(
                f"EngFlow transfer: deferring Windows cleanup to task teardown: {err}", flush=True
            )
        raise


def finish_windows(directory: Path, servers: set[bytes]) -> CaptureResult:
    deadline = time.monotonic() + WINDOWS_FINISH_TIMEOUT
    end_ns = time.time_ns()
    try:
        stop_log = stop_and_clear_windows(directory, deadline)
        end_ns = time.time_ns()
        if stop_log is None:
            return "session_not_owned", None, end_ns
        trace = directory / "capture.etl"
        if trace.stat().st_size >= (CAPTURE_MIB - 1) * 2**20:
            return "size_limit", None, end_ns
        if "(No events lost)" not in stop_log:
            return "events_lost_or_unknown", None, end_ns
        pcap = directory / "capture.pcapng"
        pktmon("etl2pcap", str(trace), "--out", str(pcap), timeout=time_left(deadline))
        with pcap.open("rb") as stream:
            totals = pcapng_counts(stream, servers, ethernet_only=True, deadline=deadline)
        time_left(deadline)
    except (TimeoutError, subprocess.TimeoutExpired):
        return "finish_timeout", None, end_ns
    if len(totals) > 1:
        return "multiple_interfaces", None, end_ns
    return "complete", next(iter(totals.values()), (0, 0)), end_ns


def route_interface(addresses: list[str]) -> str:
    """Capture only the egress interface, avoiding duplicates from bridges or containers."""
    interfaces = set()
    for address in addresses:
        if sys.platform == "darwin":
            family = "-inet6" if ":" in address else "-inet"
            route = subprocess.check_output(
                ["/sbin/route", "-n", "get", family, address],
                text=True,
                timeout=5,
            )
            match = re.search(r"^\s*interface:\s+(\S+)", route, flags=re.MULTILINE)
            if not match:
                raise ValueError("macOS did not report a route to Sodalite")
            interfaces.add(match[1])
        else:
            ip = shutil.which("ip") or shutil.which("ip", path=SYSTEM_PATH)
            if ip is None:
                raise ValueError("iproute2 is required to identify the Linux egress interface")
            routes = json.loads(
                subprocess.check_output([ip, "-j", "route", "get", address], timeout=5)
            )
            interfaces.add(routes[0]["dev"])
    if len(interfaces) != 1:
        raise ValueError("Sodalite addresses use more than one egress interface")
    interface = interfaces.pop()
    if not re.fullmatch(r"[a-zA-Z0-9_.-]+", interface) or interface == "any":
        raise ValueError("Invalid Sodalite egress interface")
    return interface


def is_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        pass
    return True


def no_packets_lost(log: str) -> bool:
    kernel = re.findall(r"^(\d+) packets? dropped by kernel\b", log, flags=re.MULTILINE)
    interface = re.findall(r"^(\d+) packets? dropped by interface\b", log, flags=re.MULTILINE)
    return bool(kernel) and not any(map(int, kernel + interface))


def stop_tcpdump(process: subprocess.Popen[bytes]) -> None:
    try:
        # sudo relays SIGINT to its child. tcpdump flushes the PCAP and logs drop counters.
        process.send_signal(signal.SIGINT)
        process.wait(timeout=20)
    except subprocess.TimeoutExpired:
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()


def collect_tcpdump(
    directory: Path, command: list[str], addresses: list[str], owner_pid: int
) -> tuple[bool, CaptureResult]:
    """Supervise tcpdump while draining its bounded snapshots in a background thread."""
    servers = {ip_address(address).packed for address in addresses}
    log_path = directory / "tcpdump.log"
    with log_path.open("wb") as log_file:
        process = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=log_file,
            # Older sudo ignores stop signals from inside the command's process group.
            process_group=0,
            env={**os.environ, "LC_ALL": "C"},
        )
    assert process.stdout is not None
    stream = process.stdout
    response: Future[Totals] = Future()

    def read_packets() -> None:
        try:
            with stream:
                if stream.peek(4)[:4] == PCAPNG_MAGIC:
                    totals = pcapng_counts(stream, servers)
                    if len(totals) > 1:
                        raise ValueError("Multiple interfaces in a tcpdump trace")
                    response.set_result(next(iter(totals.values()), (0, 0)))
                else:
                    response.set_result(pcap_counts(stream, servers))
        except CAPTURE_ERRORS as err:
            response.set_exception(err)

    threading.Thread(target=read_packets, daemon=True).start()
    start = time.monotonic()
    listening = False
    requested_stop = False
    stop_reason = "tcpdump exited on its own"
    try:
        while process.poll() is None:
            if not listening and "listening on " in log_path.read_text(errors="replace"):
                (directory / "ready").touch()
                listening = True
            requested_stop = (directory / "stop").exists()
            if requested_stop:
                stop_reason = "requested stop"
                break
            if response.done():
                stop_reason = "packet stream closed early"
                break
            if not directory.is_dir() or not is_alive(owner_pid):
                stop_reason = "capture workspace or owner process disappeared"
                break
            elapsed = time.monotonic() - start
            if elapsed >= (MAX_CAPTURE_SECONDS if listening else START_TIMEOUT - 2):
                stop_reason = "capture deadline exceeded"
                break
            time.sleep(POLL_SECONDS)
    finally:
        if process.poll() is None:
            stop_tcpdump(process)

    end_ns = time.time_ns()
    if not (listening and requested_stop and process.returncode == 0):
        if listening:
            print(f"tcpdump stop: {stop_reason}; exit code {process.returncode}", flush=True)
            if response.done() and (error := response.exception()) is not None:
                print(f"Invalid tcpdump trace: {error}", flush=True)
        return listening, ("read_failed" if listening else "start_failed", None, end_ns)
    if not no_packets_lost(log_path.read_text(errors="replace")):
        return listening, ("events_lost_or_unknown", None, end_ns)
    try:
        return listening, ("complete", response.result(timeout=5), end_ns)
    except CAPTURE_ERRORS as err:
        print(f"EngFlow transfer: invalid tcpdump trace: {err}", flush=True)
        return listening, ("read_failed", None, end_ns)


def tcpdump_worker(directory: Path) -> None:
    metadata = json.loads((directory / "capture.json").read_text(encoding="utf-8"))
    addresses = metadata["addresses"]
    interface = route_interface(addresses)
    tcpdump = shutil.which("tcpdump", path=SYSTEM_PATH)
    if tcpdump is None:
        raise ValueError("Install tcpdump on the Evergreen host to capture EngFlow transfer")
    # Each address is parsed as an IP before it is written to the capture metadata.
    hosts = " or ".join(f"host {address}" for address in addresses)
    command = [
        tcpdump,
        "-n",
        "-p",
        "-i",
        interface,
        "-s",
        str(SNAPLEN),
        "-B",
        "8192",
        "-w",
        "-",
        f"tcp port {PORT} and ({hosts})",
    ]
    listening, result = collect_tcpdump(directory, command, addresses, metadata["owner_pid"])
    if not listening and os.geteuid() != 0 and not (directory / "stop").exists():
        sudo = shutil.which("sudo", path=SYSTEM_PATH)
        if sudo:
            _, result = collect_tcpdump(
                directory, [sudo, "-n", "--", *command], addresses, metadata["owner_pid"]
            )
    if result[0] == "start_failed":
        raise ValueError((directory / "tcpdump.log").read_text(errors="replace").strip())
    partial = directory / "result.tmp"
    partial.write_text(json.dumps(result), encoding="utf-8")
    partial.replace(directory / "result.json")


def start_unix(directory: Path) -> None:
    with (directory / "worker.log").open("wb") as log:
        worker = subprocess.Popen(
            [sys.executable, str(Path(__file__).resolve()), str(directory)],
            stdin=subprocess.DEVNULL,
            stdout=log,
            stderr=log,
            start_new_session=True,
        )
    deadline = time.monotonic() + START_TIMEOUT
    while time.monotonic() < deadline:
        if worker.poll() is not None:
            raise ValueError((directory / "worker.log").read_text(errors="replace").strip())
        if (directory / "ready").exists():
            return
        time.sleep(POLL_SECONDS)
    (directory / "stop").touch()
    raise ValueError("Timed out starting tcpdump")


def report_unix_capture_failure(directory: Path) -> None:
    # These files contain worker errors and tcpdump statistics. Packet headers go only to the pipe.
    for name in ("worker.log", "tcpdump.log"):
        try:
            with (directory / name).open("rb") as log:
                log.seek(-min(os.fstat(log.fileno()).st_size, 2048), os.SEEK_END)
                message = log.read(2048).decode(errors="replace").strip()
        except OSError:
            continue
        if message:
            print(f"EngFlow transfer: {name}:\n{message}", flush=True)


def finish_unix(directory: Path) -> CaptureResult:
    (directory / "stop").touch()
    result = directory / "result.json"
    deadline = time.monotonic() + STOP_TIMEOUT
    while time.monotonic() < deadline:
        if result.is_file():
            status, counts, end_ns = json.loads(result.read_text(encoding="utf-8"))
            if status != "complete":
                report_unix_capture_failure(directory)
            return status, tuple(counts) if counts is not None else None, end_ns
        time.sleep(POLL_SECONDS)
    report_unix_capture_failure(directory)
    raise ValueError("tcpdump did not finish cleanly")


if __name__ == "__main__":
    try:
        tcpdump_worker(Path(sys.argv[1]))
    except CAPTURE_ERRORS as err:
        print(err, flush=True)
        raise SystemExit(1)
