import io
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time
import unittest
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
from unittest.mock import patch

from engflow_transfer import main, write_cost_record, write_span
from engflow_transfer_capture import (
    WINDOWS_FILTER_STATE,
    cleanup_windows_captures,
    collect_tcpdump,
    finish_windows,
    pcap_counts,
    pcapng_counts,
    route_interface,
    start_windows,
)


def pcap_block(kind: int, data: bytes) -> bytes:
    data += b"\0" * (-len(data) % 4)
    length = len(data) + 12
    return struct.pack("<II", kind, length) + data + struct.pack("<I", length)


def ipv4_frame(src: bytes, dst: bytes, ports: tuple[int, int]) -> bytes:
    header = b"\0" * 12 + b"\x08\x00" + b"\x45" + b"\0" * 8 + b"\x06" + b"\0" * 2
    return header + src + dst + struct.pack("!HH", *ports)


def frame(src: bytes, dst: bytes, ports: tuple[int, int], original: int) -> bytes:
    packet = ipv4_frame(src, dst, ports)
    return pcap_block(6, struct.pack("<IIIII", 0, 0, 0, len(packet), original) + packet)


def classic_pcap(packets: list[tuple[bytes, int]], *, endian: str = "<", link: int = 1) -> bytes:
    return struct.pack(f"{endian}IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 96, link) + b"".join(
        struct.pack(f"{endian}IIII", 0, 0, len(packet), original) + packet
        for packet, original in packets
    )


class EngFlowTransferTest(unittest.TestCase):
    def test_counts_only_sodalite_tls_and_uses_original_packet_lengths(self):
        client = socket.inet_aton("192.0.2.1")
        server = socket.inet_aton("198.51.100.1")
        other = socket.inet_aton("198.51.100.2")
        data = (
            pcap_block(0x0A0D0D0A, struct.pack("<IHHq", 0x1A2B3C4D, 1, 0, -1))
            + pcap_block(1, struct.pack("<HHI", 1, 0, 64))
            + frame(client, server, (52345, 443), 800)
            + frame(server, client, (443, 52345), 1400)
            + frame(other, client, (443, 52345), 500)
            + frame(client, server, (52345, 80), 400)
        )
        self.assertEqual(pcapng_counts(io.BytesIO(data), {server}), {0: (800, 1400)})

    def test_unix_counts_only_the_endpoint_and_port_for_both_pcap_byte_orders(self):
        client = socket.inet_aton("192.0.2.1")
        server = socket.inet_aton("198.51.100.1")
        other = socket.inet_aton("198.51.100.2")
        packets = [
            (ipv4_frame(client, server, (52500, 443)), 70),
            (ipv4_frame(server, client, (443, 52500)), 1400),
            (ipv4_frame(other, client, (443, 52500)), 200),
            (ipv4_frame(client, server, (52500, 80)), 500),
        ]
        for endian in ("<", ">"):
            data = classic_pcap(packets, endian=endian)
            self.assertEqual(pcap_counts(io.BytesIO(data), {server}), (70, 1400))
            with self.assertRaisesRegex(ValueError, "Incomplete PCAP packet"):
                pcap_counts(io.BytesIO(data[:-1]), {server})

    def test_unix_capture_can_read_ipv6_on_a_raw_ip_interface(self):
        client = socket.inet_pton(socket.AF_INET6, "2001:db8::1")
        server = socket.inet_pton(socket.AF_INET6, "2001:db8::2")
        packet = (
            b"\x60" + b"\0" * 5 + b"\x06\x40" + server + client + struct.pack("!HH", 443, 50000)
        )
        data = classic_pcap([(packet, 1500)], link=101)
        self.assertEqual(pcap_counts(io.BytesIO(data), {server}), (0, 1500))

    def test_uses_the_host_route_instead_of_capturing_all_interfaces(self):
        addresses = ["192.0.2.1", "192.0.2.2"]
        with (
            patch("engflow_transfer_capture.sys.platform", "linux"),
            patch("engflow_transfer_capture.shutil.which", return_value="/sbin/ip"),
            patch(
                "engflow_transfer_capture.subprocess.check_output",
                return_value=b'[{"dev": "eth0"}]',
            ),
        ):
            self.assertEqual(route_interface(addresses), "eth0")
        with (
            patch("engflow_transfer_capture.sys.platform", "darwin"),
            patch(
                "engflow_transfer_capture.subprocess.check_output",
                side_effect=["  interface: en0\n", "  interface: utun4\n"],
            ),
        ):
            with self.assertRaisesRegex(ValueError, "more than one"):
                route_interface(addresses)

    @unittest.skipIf(os.name == "nt", "tcpdump runs on Linux and macOS")
    def test_unix_capture_waits_for_readiness_and_requires_clean_stop_statistics(self):
        client = socket.inet_aton("192.0.2.1")
        server = socket.inet_aton("198.51.100.1")
        pcap = classic_pcap([(ipv4_frame(client, server, (50000, 443)), 300)])
        for drops, sudo_wrapper in ((0, False), (1, False), (0, True)):
            with (
                self.subTest(drops=drops, sudo_wrapper=sudo_wrapper),
                tempfile.TemporaryDirectory() as tmp,
                ThreadPoolExecutor(1) as pool,
            ):
                directory = Path(tmp)
                fake = f"""
import os
import signal
import sys

def stop(*args):
    if {sudo_wrapper!r} and os.getpgrp() == os.getpgid(os.getppid()):
        # Old sudo does not forward signals from the command's process group.
        # Fail immediately here instead of waiting for the stop timeout.
        sys.exit(130)
    print("{drops} packets dropped by kernel", file=sys.stderr, flush=True)
    sys.exit(0)

signal.signal(signal.SIGINT, stop)
print("tcpdump: listening on en0", file=sys.stderr, flush=True)
sys.stdout.buffer.write({pcap!r})
sys.stdout.buffer.flush()
while True:
    signal.pause()
"""
                pending = pool.submit(
                    collect_tcpdump,
                    directory,
                    [sys.executable, "-c", fake],
                    ["198.51.100.1"],
                    os.getpid(),
                )
                deadline = time.monotonic() + 5
                try:
                    while not (directory / "ready").exists() and time.monotonic() < deadline:
                        self.assertFalse(pending.done())
                        time.sleep(0.01)
                    self.assertTrue((directory / "ready").exists())
                finally:
                    (directory / "stop").touch()
                listening, (status, counts, _) = pending.result(timeout=5)
                self.assertTrue(listening)
                self.assertEqual(
                    (status, counts),
                    ("events_lost_or_unknown", None) if drops else ("complete", (300, 0)),
                )

    def test_circular_limit_and_lost_events_do_not_publish_byte_estimates(self):
        with tempfile.TemporaryDirectory() as tmp:
            directory = Path(tmp)
            trace = directory / "capture.etl"
            trace.touch()
            active = f"Log file name: {trace}\n"
            state = directory / WINDOWS_FILTER_STATE
            state.write_text("[]", encoding="utf-8")
            with patch(
                "engflow_transfer_capture.pktmon", side_effect=[active, "(4 events lost)\n"]
            ) as pktmon:
                self.assertEqual(
                    finish_windows(directory, set())[:2], ("events_lost_or_unknown", None)
                )
                self.assertEqual(
                    [("status",), ("stop",)], [call.args for call in pktmon.call_args_list]
                )
            with trace.open("wb") as file:
                file.truncate(2**20)
            state.write_text("[]", encoding="utf-8")
            with (
                patch("engflow_transfer_capture.CAPTURE_MIB", 2),
                patch(
                    "engflow_transfer_capture.pktmon", side_effect=[active, "(No events lost)\n"]
                ) as pktmon,
            ):
                self.assertEqual(finish_windows(directory, set())[:2], ("size_limit", None))
                self.assertEqual(
                    [("status",), ("stop",)], [call.args for call in pktmon.call_args_list]
                )

    def test_windows_teardown_recovers_an_interrupted_capture_on_a_reused_host(self):
        session: str | None = None
        registered = {"other-tool"}

        def packet_monitor(*args: str, timeout: float) -> str:
            nonlocal session
            match args:
                case ("filter", "add", name, *_):
                    registered.add(name)
                case ("filter", "list"):
                    return "\n".join(registered)
                case ("filter", "remove", name):
                    registered.remove(name)
                case ("start", *_):
                    self.assertIsNone(session, "the previous task's session was not stopped")
                    session = args[args.index("--file-name") + 1]
                case ("status",):
                    return (
                        f'Log file name: "{session}"'
                        if session
                        else "Packet Monitor is not running."
                    )
                case ("stop",):
                    self.assertIsNotNone(session)
                    session = None
                case _:
                    self.fail(f"unexpected Packet Monitor command: {args}")
            return ""

        with (
            tempfile.TemporaryDirectory() as tmp,
            patch("engflow_transfer_capture.CAPTURE_MIB", 1),
            patch("engflow_transfer_capture.pktmon", side_effect=packet_monitor) as pktmon,
        ):
            workdir = Path(tmp)
            first = workdir / ".engflow-transfer.first1"
            first.mkdir()
            start_windows(first, ["198.51.100.1", "198.51.100.2"])
            # Simulate aborting the shell without ever calling finish.
            self.assertTrue(cleanup_windows_captures(workdir))
            self.assertFalse(first.exists())
            self.assertEqual({"other-tool"}, registered)

            second = workdir / ".engflow-transfer.second"
            second.mkdir()
            start_windows(second, ["198.51.100.1"])
            # If another tool is now using Packet Monitor, never stop that session.
            session = str(workdir / "other-tool.etl")
            pktmon.reset_mock()
            self.assertTrue(cleanup_windows_captures(workdir))
            self.assertNotIn(("stop",), [call.args for call in pktmon.call_args_list])
            self.assertEqual(str(workdir / "other-tool.etl"), session)
            self.assertEqual({"other-tool"}, registered)

    def test_windows_teardown_removes_trace_files_left_during_conversion(self):
        with tempfile.TemporaryDirectory() as tmp:
            workdir = Path(tmp)
            directory = workdir / ".engflow-transfer.orphan"
            directory.mkdir()
            for filename in ("capture.etl", "capture.pcapng"):
                (directory / filename).touch()
            with patch("engflow_transfer_capture.pktmon") as pktmon:
                self.assertTrue(cleanup_windows_captures(workdir))
            self.assertFalse(directory.exists())
            pktmon.assert_not_called()

    def test_windows_finalize_uses_one_deadline_and_keeps_state_if_stop_times_out(self):
        for timeout_stage in ("stop", "etl2pcap"):
            with self.subTest(timeout_stage=timeout_stage), tempfile.TemporaryDirectory() as tmp:
                directory = Path(tmp)
                state = directory / WINDOWS_FILTER_STATE
                state.write_text("[]", encoding="utf-8")
                trace = directory / "capture.etl"
                trace.touch()
                clock = 0.0

                def packet_monitor(*args: str, timeout: float) -> str:
                    nonlocal clock
                    if args[0] == timeout_stage:
                        expected = 10 if timeout_stage == "stop" else 22
                        self.assertEqual(expected, timeout)
                        raise subprocess.TimeoutExpired(args, timeout)
                    if args[0] == "status":
                        clock += 2
                        return f"Log file name: {trace}\n"
                    if args[0] == "stop":
                        clock += 6
                        return "(No events lost)"
                    self.fail(f"unexpected Packet Monitor command: {args}")

                with (
                    patch("engflow_transfer_capture.time.monotonic", side_effect=lambda: clock),
                    patch("engflow_transfer_capture.pktmon", side_effect=packet_monitor),
                ):
                    self.assertEqual(("finish_timeout", None), finish_windows(directory, set())[:2])
                self.assertEqual(timeout_stage == "stop", state.exists())

    def test_unverified_distro_emits_coverage_without_starting_capture(self):
        with tempfile.TemporaryDirectory() as tmp:
            workdir = Path(tmp)
            directory = workdir / ".engflow-transfer.test01"
            directory.mkdir()
            with (
                patch("engflow_transfer.Path.cwd", return_value=workdir / "src"),
                patch.dict(
                    os.environ,
                    {
                        "ENGFLOW_TRANSFER_TASK_ID": "task_1",
                        "ENGFLOW_TRANSFER_DISTRO": "rhel8.8-large",
                        "ENGFLOW_TRANSFER_VERIFIED_DISTROS": "macos-15-arm64 windows-2022-wsl2-xxlarge",
                    },
                ),
                patch("engflow_transfer.start_capture") as start,
                patch("engflow_transfer.write_span") as emit,
                patch("engflow_transfer.write_cost_record") as charge,
            ):
                self.assertEqual(1, main(["start", str(directory), "build", "100"]))
            start.assert_not_called()
            charge.assert_not_called()
            self.assertEqual(("build", "unverified_distro", None), emit.call_args.args[:3])
            self.assertFalse(directory.exists())

    def test_cost_summary_is_scoped_to_the_task_execution(self):
        with (
            tempfile.TemporaryDirectory() as tmp,
            patch.dict(
                "os.environ",
                {"ENGFLOW_TRANSFER_TASK_ID": "task_1", "ENGFLOW_TRANSFER_EXECUTION": "3"},
            ),
        ):
            directory = Path(tmp)
            write_cost_record(directory, "capture", (10, 200_000_000))
            self.assertEqual(
                json.loads((directory / "capture.json").read_text(encoding="utf-8")),
                {
                    "task_id": "task_1",
                    "execution": 3,
                    "endpoint": "sodalite.cluster.engflow.com",
                    "status": "complete",
                    "sent_bytes": 10,
                    "received_bytes": 200_000_000,
                },
            )

    def test_emits_numeric_fields_on_a_linked_otel_span_only_for_complete_capture(self):
        trace_id = "11" * 16
        parent_id = "22" * 8
        with (
            tempfile.TemporaryDirectory() as tmp,
            patch.dict(
                "os.environ",
                {
                    "ENGFLOW_TRANSFER_TASK_NAME": "archive_dist_test",
                    "ENGFLOW_TRANSFER_TRACE_ID": trace_id,
                    "ENGFLOW_TRANSFER_PARENT_ID": parent_id,
                },
            ),
        ):
            directory = Path(tmp)
            write_span("build", "complete", (0, 5_000_000_000), 1, 10, 100, 0, directory)
            write_span("test", "size_limit", None, 12, 40, 100, 1, directory)
            phases = {}
            for file in directory.glob("*.json"):
                with file.open(encoding="utf-8") as stream:
                    payload = json.loads(next(stream))
                    self.assertFalse(stream.read(), "Evergreen reads compact, single-line JSON")
                span = payload["resourceSpans"][0]["scopeSpans"][0]["spans"][0]
                self.assertEqual(span["name"], "engflow_transfer")
                self.assertEqual(span["traceId"], trace_id)
                self.assertEqual(span["parentSpanId"], parent_id)
                attrs = {item["key"]: item["value"] for item in span["attributes"]}
                phases[attrs["engflow.transfer.phase"]["stringValue"]] = attrs
            self.assertEqual(
                phases["build"]["engflow.transfer.total_bytes"], {"intValue": "5000000000"}
            )
            self.assertEqual(phases["build"]["engflow.transfer.sent_bytes"], {"intValue": "0"})
            self.assertEqual(
                phases["build"]["evergreen.task.name"], {"stringValue": "archive_dist_test"}
            )
            self.assertEqual(phases["test"]["engflow.transfer.complete"], {"boolValue": False})
            self.assertNotIn("engflow.transfer.total_bytes", phases["test"])


if __name__ == "__main__":
    unittest.main()
