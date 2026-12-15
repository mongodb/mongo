"""Tests for shared Docker action supervision and process locking."""

from __future__ import annotations

import errno
import http.client
import io
import json
import os
import pathlib
import signal
import socket
import subprocess
import tarfile
import tempfile
import threading
import time
import unittest
from contextlib import redirect_stderr
from io import StringIO
from unittest import mock
from urllib.parse import parse_qs, urlsplit

from bazel.toolchains.cc import container_action as shared


class ContainerActionTest(unittest.TestCase):
    @staticmethod
    def _state_upload_name(args, kwargs):
        if args[1:3] != ["cp", "-"]:
            return ""
        with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
            return tar.getmembers()[0].name

    def test_action_markers_stream_without_accessing_the_host_filesystem(self):
        markers = []

        def upload(args, **kwargs):
            self.assertEqual(args, ["docker", "cp", "-", "container:/tmp/actions"])
            self.assertFalse(kwargs["text"])
            with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
                member = tar.getmembers()[0]
                self.assertEqual(member.mode, 0o644)
                markers.append((member.name, tar.extractfile(member).read()))
            return subprocess.CompletedProcess(args, 0)

        with (
            mock.patch.object(shared, "run", side_effect=upload),
            mock.patch.object(pathlib.Path, "write_text", side_effect=OSError("slow host disk")),
        ):
            for suffix in (shared.ACTION_HEARTBEAT_SUFFIX, shared.ACTION_CANCEL_SUFFIX):
                for _ in range(2):
                    self.assertTrue(
                        shared._write_container_action_state(
                            ["docker"],
                            "container",
                            pathlib.PurePosixPath("/tmp/actions/1.log" + suffix),
                            time.monotonic() + 5,
                        )
                    )
        self.assertEqual(
            [name for name, _ in markers], ["1.log.heartbeat"] * 2 + ["1.log.cancel"] * 2
        )
        self.assertEqual(len({content for _, content in markers}), 4)

    @staticmethod
    def _container_user_result(args, user=""):
        return subprocess.CompletedProcess(args, 0, json.dumps(user).encode(), b"")

    @staticmethod
    def _probe_archive(contents: bytes, name: str = "result") -> bytes:
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w") as tar:
            member = tarfile.TarInfo(name)
            member.size = len(contents)
            tar.addfile(member, io.BytesIO(contents))
        return archive.getvalue()

    def test_input_probe_transfers_large_manifest_without_expanding_command_line(self):
        paths = [f"/container/{index:05d}/" + "long name;\n'" * 20 for index in range(2000)]
        uploaded = []

        def docker_run(args, **kwargs):
            self.assertLess(len(subprocess.list2cmdline(args)), 32767)
            if args[1] == "inspect":
                return self._container_user_result(args)
            if args[1] == "cp":
                if args[2].startswith("container:"):
                    return subprocess.CompletedProcess(
                        args, 0, self._probe_archive(b"7\n1999\ndone 2000\n"), b""
                    )
                else:
                    self.assertEqual(args[2:], ["-", "container:/tmp"])
                    with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
                        uploaded.append(tar.extractfile(tar.getmembers()[0]).read())
            return subprocess.CompletedProcess(args, 0, "", "")

        with mock.patch.object(shared, "run", side_effect=docker_run) as run:
            missing = shared.missing_container_path_indices(
                ["docker"], "container", paths, deadline=time.monotonic() + 30
            )
        self.assertEqual(missing, {7, 1999})
        self.assertEqual(uploaded, [("\0".join(paths) + "\0").encode("utf-8")])
        self.assertEqual(run.call_count, 6)

    def test_input_probe_owns_private_artifacts_as_the_container_user(self):
        for user in ("501:20", "1001", "builder:staff", ""):
            owner = "0:0"
            manifest = b""
            container_dir = ""
            checked_as_action_user = False
            cleaned = False

            def docker_run(args, **kwargs):
                nonlocal owner, manifest, container_dir, checked_as_action_user, cleaned
                if args[1] == "inspect":
                    return self._container_user_result(args, user)
                if args[1:3] == ["cp", "-"]:
                    with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
                        member = tar.getmembers()[0]
                        self.assertEqual((member.uid, member.gid, member.mode), (0, 0, 0o600))
                        manifest = tar.extractfile(member).read()
                        container_dir = "/tmp/" + member.name.split("/")[0]
                elif args[1] == "exec":
                    if shared.CONTAINER_INPUT_PROBE_SETUP_SCRIPT in args:
                        self.assertEqual(args[2:6], ["-d", "-u", "0", "container"])
                        self.assertEqual(args[-2:], [container_dir, user or "0:0"])
                        owner = args[-1]
                    elif shared.CONTAINER_INPUT_PROBE_SCRIPT in args:
                        self.assertEqual(args[2:4], ["-d", "container"])
                        self.assertEqual(owner, user or "0:0", "probe artifacts are inaccessible")
                        checked_as_action_user = True
                    elif "/bin/rm" in args:
                        self.assertEqual(args[2:6], ["-d", "-u", "0", "container"])
                        self.assertEqual(args[-1], container_dir)
                        cleaned = True
                elif args[1] == "cp":
                    self.assertTrue(checked_as_action_user)
                    self.assertEqual(manifest, b"/bin/bash\0/missing\0")
                    return subprocess.CompletedProcess(
                        args, 0, self._probe_archive(b"1\ndone 2\n"), b""
                    )
                return subprocess.CompletedProcess(args, 0, b"", b"")

            with self.subTest(user=user), mock.patch.object(shared, "run", side_effect=docker_run):
                self.assertEqual(
                    shared.missing_container_path_indices(
                        ["docker"],
                        "container",
                        ["/bin/bash", "/missing"],
                        deadline=time.monotonic() + 30,
                    ),
                    {1},
                )
            self.assertTrue(cleaned)

    @unittest.skipUnless(
        hasattr(os, "geteuid") and os.geteuid() == 0 and os.name == "posix",
        "Ownership regression needs a root Linux runner to launch a nonroot probe",
    )
    def test_input_probe_transport_checks_paths_as_nonroot(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            root.chmod(0o755)
            private_input = root / "root-only"
            private_input.mkdir(mode=0o700)
            (private_input / "input").touch()
            processes = []
            probe_dir = None

            def docker_run(args, **kwargs):
                nonlocal probe_dir
                if args[1] == "inspect":
                    return self._container_user_result(args, "1001:1001")
                if args[1:3] == ["cp", "-"]:
                    with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
                        member = tar.getmembers()[0]
                        probe_dir = root / member.name.split("/")[0]
                        probe_dir.mkdir(mode=0o700)
                        manifest = probe_dir / "manifest"
                        manifest.write_bytes(tar.extractfile(member).read())
                        manifest.chmod(member.mode)
                elif args[1] == "exec":
                    command = args[args.index("container") + 1 :]
                    command = [
                        str(probe_dir) if value.startswith("/tmp/mongo-input-probe-") else value
                        for value in command
                    ]
                    privileged = "-u" in args
                    if command[0] == "/bin/rm":
                        return subprocess.run(
                            command, capture_output=True, timeout=kwargs["timeout"]
                        )
                    if privileged:
                        # Force the probe to start while its private directory
                        # still belongs to root, as detached Docker exec can.
                        command[2] = "/bin/sleep 0.1\n" + command[2]
                    processes.append(
                        subprocess.Popen(
                            command,
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.PIPE,
                            user=0 if privileged else 1001,
                            group=0 if privileged else 1001,
                            extra_groups=[],
                        )
                    )
                elif args[1] == "cp":
                    result = probe_dir / "result"
                    if not result.exists():
                        return subprocess.CompletedProcess(args, 1, b"", b"")
                    self.assertEqual(probe_dir.stat().st_uid, 1001)
                    self.assertEqual((probe_dir / "manifest").stat().st_uid, 1001)
                    self.assertEqual(result.stat().st_uid, 1001)
                    return subprocess.CompletedProcess(
                        args, 0, self._probe_archive(result.read_bytes()), b""
                    )
                return subprocess.CompletedProcess(args, 0, b"", b"")

            try:
                with mock.patch.object(shared, "run", side_effect=docker_run):
                    self.assertEqual(
                        shared.missing_container_path_indices(
                            ["docker"],
                            "container",
                            ["/bin/bash", str(private_input / "input")],
                            deadline=time.monotonic() + 5,
                        ),
                        {1},
                    )
                self.assertFalse(probe_dir.exists())
            finally:
                for process in processes:
                    _, error = process.communicate(timeout=5)
                    self.assertEqual(process.returncode, 0, error)

    def test_input_probe_fails_closed_on_transport_and_protocol_errors(self):
        for output in (None, b"", b"0\n", b"done 2\n", b"99\ndone 1\n", b"bad\ndone 1\n"):

            def docker_run(args, **kwargs):
                if args[1] == "inspect":
                    return self._container_user_result(args)
                if args[1] == "cp" and args[2].startswith("container:"):
                    if output is None:
                        raise subprocess.TimeoutExpired(args, kwargs["timeout"])
                    return subprocess.CompletedProcess(args, 0, self._probe_archive(output), b"")
                return subprocess.CompletedProcess(args, 0, "", "")

            with (
                self.subTest(output=output),
                mock.patch.object(shared, "run", side_effect=docker_run),
            ):
                self.assertIsNone(
                    shared.missing_container_path_indices(
                        ["docker"], "container", ["/input"], deadline=time.monotonic() + 30
                    )
                )

    def test_input_probe_retries_until_atomic_result_is_available(self):
        copies = 0

        def docker_run(args, **kwargs):
            nonlocal copies
            if args[1] == "inspect":
                return self._container_user_result(args)
            if args[1] == "cp" and args[2].startswith("container:"):
                copies += 1
                if copies == 1:
                    return subprocess.CompletedProcess(args, 1, b"", b"")
                return subprocess.CompletedProcess(
                    args, 0, self._probe_archive(b"0\ndone 1\n"), b""
                )
            return subprocess.CompletedProcess(args, 0, b"", b"")

        with (
            mock.patch.object(shared, "run", side_effect=docker_run),
            mock.patch.object(shared.time, "sleep") as sleep,
        ):
            self.assertEqual(
                shared.missing_container_path_indices(
                    ["docker"], "container", ["/missing"], deadline=time.monotonic() + 30
                ),
                {0},
            )
        self.assertEqual(copies, 2)
        sleep.assert_called_once_with(shared.ACTION_COMPLETION_POLL_SECONDS)

    def test_input_probe_rejects_failed_upload_launch_and_invalid_archives(self):
        for failure in ("inspect", "upload", "setup", "launch", "archive"):

            def docker_run(args, **kwargs):
                if args[1] == "inspect":
                    if failure == "inspect":
                        return subprocess.CompletedProcess(args, 1, b"", b"")
                    return self._container_user_result(args)
                if failure == "upload" and args[1:3] == ["cp", "-"]:
                    return subprocess.CompletedProcess(args, 1, b"", b"")
                if failure == "launch" and shared.CONTAINER_INPUT_PROBE_SCRIPT in args:
                    return subprocess.CompletedProcess(args, 1, b"", b"")
                if failure == "setup" and shared.CONTAINER_INPUT_PROBE_SETUP_SCRIPT in args:
                    return subprocess.CompletedProcess(args, 1, b"", b"")
                return subprocess.CompletedProcess(args, 0, b"invalid archive", b"")

            with (
                self.subTest(failure=failure),
                mock.patch.object(shared, "run", side_effect=docker_run),
            ):
                self.assertIsNone(
                    shared.missing_container_path_indices(
                        ["docker"], "container", ["/input"], deadline=time.monotonic() + 30
                    )
                )

    @unittest.skipIf(os.name == "nt", "The probe script executes inside Linux containers")
    def test_input_probe_script_preserves_arbitrary_filenames(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            present = root / "space; quote'\nnew line"
            present.touch()
            missing = root / " missing\npath "
            (root / "manifest").write_bytes(f"{present}\0{missing}\0".encode("utf-8"))
            (root / "ready").touch()
            # macOS has no coreutils timeout; run the inner Bash loop directly.
            script = shared.CONTAINER_INPUT_PROBE_SCRIPT.replace(
                '/usr/bin/timeout --kill-after=1s "${budget}s" ', ""
            )
            result = subprocess.run(
                ["/bin/bash", "-c", script, "_", directory, "5", "2"],
                capture_output=True,
                timeout=5,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertEqual((root / "result").read_bytes(), b"1\ndone 2\n")

    def test_input_probe_bounds_every_request_and_cleanup_by_deadline(self):
        for stalled_request in range(6):
            now = 0.0
            calls = []

            def docker_run(args, **kwargs):
                nonlocal now
                self.assertLess(now, 2)
                self.assertGreater(kwargs["timeout"], 0)
                self.assertLessEqual(kwargs["timeout"], 2 - now)
                calls.append(args)
                if len(calls) == stalled_request + 1:
                    now += kwargs["timeout"]
                    raise subprocess.TimeoutExpired(args, kwargs["timeout"])
                now += 0.1
                if args[1] == "inspect":
                    return self._container_user_result(args)
                if args[1] == "cp" and args[2].startswith("container:"):
                    return subprocess.CompletedProcess(
                        args, 0, self._probe_archive(b"done 1\n"), b""
                    )
                return subprocess.CompletedProcess(args, 0, "", "")

            with (
                self.subTest(request=stalled_request),
                mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                mock.patch.object(shared, "run", side_effect=docker_run),
            ):
                result = shared.missing_container_path_indices(
                    ["docker"], "container", ["/input"], deadline=2
                )
            self.assertEqual(len(calls), stalled_request + 1)
            self.assertEqual(result, set() if stalled_request == 5 else None)

    def test_input_probe_does_not_start_requests_after_expiry(self):
        with (
            mock.patch.object(shared.time, "monotonic", return_value=2),
            mock.patch.object(shared, "run") as run,
        ):
            self.assertIsNone(
                shared.missing_container_path_indices(
                    ["docker"], "container", ["/input"], deadline=2
                )
            )
        run.assert_not_called()

    @unittest.skipIf(os.name == "nt", "Process-backed container simulation needs a POSIX shell")
    def test_detached_actions_stop_descendants_on_timeout_interruption_and_lost_runner(self):
        for failure in (
            "timeout",
            "interrupt",
            "terminate",
            "repeated-interrupt",
            "repeated-terminate",
            "launch-error",
            "lost-runner",
        ):
            with self.subTest(failure=failure), tempfile.TemporaryDirectory() as temp_dir:
                root = pathlib.Path(temp_dir)
                processes = []
                tool_ready = root / "tool-ready"
                child_ready = root / "child-ready"
                tool_output = root / "tool-output"
                child_output = root / "child-output"
                unrelated_output = root / "unrelated-output"
                unrelated = subprocess.Popen(
                    [
                        "/bin/sh",
                        "-c",
                        'sleep 0.5; echo alive >"$1"',
                        "unrelated",
                        str(unrelated_output),
                    ]
                )
                command = [
                    "/bin/sh",
                    "-c",
                    'trap "" TERM; echo ready >"$1"; (echo ready >"$2"; sleep 3; echo child >"$4") & '
                    'sleep 3; echo tool >"$3"; wait',
                    "test-tool",
                    str(tool_ready),
                    str(child_ready),
                    str(tool_output),
                    str(child_output),
                ]
                interrupted = False
                cancellation_sent = False
                interrupt_failure = failure in {
                    "interrupt",
                    "terminate",
                    "repeated-interrupt",
                    "repeated-terminate",
                }
                interrupt_signal = signal.SIGTERM if "terminate" in failure else signal.SIGINT

                def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
                    nonlocal interrupted, cancellation_sent
                    if args[1] == "exec":
                        index = args.index("container") + 1
                        if shared.ACTION_OUTPUT_CAPTURE_SCRIPT in args:
                            environment = dict(os.environ)
                            for offset, token in enumerate(args[:index]):
                                if token == "-e":
                                    key, value = args[offset + 1].split("=", 1)
                                    environment[key] = value
                            process = subprocess.Popen(
                                args[index:],
                                env=environment,
                                start_new_session=True,
                                stdout=subprocess.DEVNULL,
                                stderr=subprocess.DEVNULL,
                            )
                            processes.append(process)
                            deadline = time.monotonic() + 5
                            while not (tool_ready.exists() and child_ready.exists()):
                                self.assertLess(time.monotonic(), deadline)
                                time.sleep(0.01)
                            if failure == "launch-error":
                                return subprocess.CompletedProcess(args, 1, "", "connection reset")
                        else:
                            if failure.startswith("repeated-"):
                                os.kill(os.getpid(), signal.SIGINT)
                                os.kill(os.getpid(), signal.SIGTERM)
                            subprocess.run(args[index:], check=True)
                    elif args[1] == "inspect":
                        return subprocess.CompletedProcess(
                            args, 0, "container-id true started\n", ""
                        )
                    elif args[1] == "cp":
                        if args[2].startswith("container:"):
                            source = pathlib.Path(args[2].split(":", 1)[1])
                            if not source.exists():
                                if cancellation_sent and failure.startswith("repeated-"):
                                    os.kill(os.getpid(), signal.SIGINT)
                                    os.kill(os.getpid(), signal.SIGTERM)
                                if interrupt_failure and not interrupted:
                                    interrupted = True
                                    os.kill(os.getpid(), interrupt_signal)
                                return subprocess.CompletedProcess(args, 1, "", "")
                            return subprocess.CompletedProcess(
                                args, 0, self._probe_archive(source.read_bytes(), source.name), b""
                            )
                        else:
                            member_name = self._state_upload_name(args, kwargs)
                            if member_name.endswith(shared.ACTION_CANCEL_SUFFIX):
                                if failure.startswith("repeated-"):
                                    os.kill(os.getpid(), signal.SIGINT)
                                    os.kill(os.getpid(), signal.SIGTERM)
                                cancellation_sent = True
                            with tarfile.open(fileobj=io.BytesIO(kwargs["input"])) as tar:
                                member = tar.getmembers()[0]
                                destination = pathlib.Path(args[3].split(":", 1)[1]) / member.name
                                destination.write_bytes(tar.extractfile(member).read())
                    return subprocess.CompletedProcess(args, 0, "", "")

                try:
                    with (
                        mock.patch.object(shared, "run", side_effect=fake_run),
                        mock.patch.object(
                            shared,
                            "CONTAINER_ACTION_STATE_DIR",
                            pathlib.PurePosixPath(root),
                        ),
                    ):
                        if failure == "lost-runner":
                            _, capture = shared._action_output_capture(
                                pathlib.PurePosixPath(root / "lost.log"), command
                            )
                            capture[2] = capture[2].replace("lease_seconds=30", "lease_seconds=1")
                            environment = dict(
                                os.environ, MONGO_CROSS_ACTION_OUTPUT_LOG=str(root / "lost.log")
                            )
                            processes.append(
                                subprocess.Popen(
                                    capture,
                                    env=environment,
                                    start_new_session=True,
                                    stdout=subprocess.DEVNULL,
                                    stderr=subprocess.DEVNULL,
                                )
                            )
                            processes[-1].wait(timeout=5)
                        elif interrupt_failure:
                            exception = (
                                KeyboardInterrupt
                                if interrupt_signal == signal.SIGINT
                                else SystemExit
                            )
                            previous_handlers = {
                                signum: signal.getsignal(signum)
                                for signum in (signal.SIGINT, signal.SIGTERM)
                            }
                            with self.assertRaises(exception) as caught:
                                shared.run_container_command(
                                    ["docker"], "container", root, [], command
                                )
                            if exception is SystemExit:
                                self.assertEqual(caught.exception.code, 128 + signal.SIGTERM)
                            self.assertTrue(cancellation_sent)
                            for signum, handler in previous_handlers.items():
                                self.assertEqual(signal.getsignal(signum), handler)
                        else:
                            result = shared.run_container_command(
                                ["docker"], "container", root, [], command, timeout=0
                            )
                            self.assertEqual(result[0], 1 if failure == "launch-error" else 125)
                    for process in processes:
                        process.wait(timeout=5)
                    unrelated.wait(timeout=5)
                    time.sleep(3)
                    self.assertFalse(tool_output.exists())
                    self.assertFalse(child_output.exists())
                    self.assertEqual(unrelated_output.read_text().strip(), "alive")
                    if failure != "lost-runner":
                        self.assertEqual(list(root.glob("*.log*")), [])
                finally:
                    for process in processes:
                        if process.poll() is None:
                            os.killpg(process.pid, signal.SIGKILL)
                            process.wait()
                    if unrelated.poll() is None:
                        unrelated.kill()
                        unrelated.wait()

    @unittest.skipIf(os.name == "nt", "Process-backed container simulation needs a POSIX shell")
    def test_action_supervisor_preserves_tool_exit_code_and_output(self):
        for status in (0, 42, 127):
            with self.subTest(status=status), tempfile.TemporaryDirectory() as temp_dir:
                log_file = pathlib.Path(temp_dir) / "action.log"
                _, command = shared._action_output_capture(
                    pathlib.PurePosixPath(log_file),
                    [
                        "/bin/sh",
                        "-c",
                        'printf "out\\n"; printf "err\\n" >&2; exit "$1"',
                        "tool",
                        str(status),
                    ],
                )
                result = subprocess.run(
                    command,
                    env=dict(os.environ, MONGO_CROSS_ACTION_OUTPUT_LOG=str(log_file)),
                    stdout=subprocess.PIPE,
                    stderr=subprocess.PIPE,
                    timeout=5,
                )
                self.assertEqual(result.returncode, status, result.stderr)
                self.assertEqual(log_file.read_text(), "out\nerr\n")
                self.assertEqual(
                    log_file.with_name(log_file.name + ".exit").read_text(), f"{status}\n"
                )

    def test_cancellation_waits_for_the_lease_when_docker_is_unreachable(self):
        now = 0.0

        def sleep(seconds):
            nonlocal now
            now += seconds

        with (
            mock.patch.object(shared, "run", side_effect=OSError("connection lost")),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
            redirect_stderr(StringIO()),
        ):
            shared._cancel_container_action(
                ["docker"],
                "container",
                pathlib.PurePosixPath("/tmp/action.log"),
            )
        self.assertGreaterEqual(
            now,
            shared.ACTION_LEASE_SECONDS + shared.ACTION_TERMINATION_GRACE_SECONDS,
        )

    @unittest.skipIf(os.name == "nt", "Signal delivery needs POSIX")
    def test_repeated_signals_do_not_skip_the_lease_when_docker_is_unreachable(self):
        now = 0.0

        def sleep(seconds):
            nonlocal now
            os.kill(os.getpid(), signal.SIGINT)
            os.kill(os.getpid(), signal.SIGTERM)
            now += seconds

        previous_handlers = {
            signum: signal.getsignal(signum) for signum in (signal.SIGINT, signal.SIGTERM)
        }
        with (
            mock.patch.object(shared, "run", side_effect=OSError("connection lost")),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
            redirect_stderr(StringIO()),
        ):
            shared._cancel_container_action(
                ["docker"],
                "container",
                pathlib.PurePosixPath("/tmp/action.log"),
            )
        self.assertGreaterEqual(
            now, shared.ACTION_LEASE_SECONDS + shared.ACTION_TERMINATION_GRACE_SECONDS
        )
        for signum, handler in previous_handlers.items():
            self.assertEqual(signal.getsignal(signum), handler)

    def test_requests_are_bounded_including_stalled_cancellation_and_cleanup(self):
        now = 0.0
        timeouts = []

        def sleep(seconds):
            nonlocal now
            now += seconds

        def stalled(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            nonlocal now
            self.assertIsNotNone(timeout)
            self.assertGreater(timeout, 0)
            self.assertLessEqual(timeout, shared.ACTION_HEARTBEAT_INTERVAL_SECONDS)
            timeouts.append(timeout)
            now += timeout
            raise subprocess.TimeoutExpired(args, timeout)

        with (
            mock.patch.object(shared, "run", side_effect=stalled),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
            redirect_stderr(StringIO()),
        ):
            status, output, _ = shared.run_container_command(
                ["docker"],
                "container",
                pathlib.PurePosixPath("/"),
                [],
                ["/tool"],
                timeout=0.5,
            )
        self.assertEqual(status, 125)
        self.assertIn("Docker request", output)
        self.assertGreaterEqual(now, shared.ACTION_LEASE_SECONDS)
        self.assertLess(now, shared.ACTION_LEASE_SECONDS + 5)
        self.assertGreater(len(timeouts), 2)

    def test_stalled_polling_cancels_action_and_cleanup_does_not_mask_error(self):
        for stalled_request in ("inspect", "exit", "heartbeat"):
            with self.subTest(request=stalled_request):
                now = 0.0

                def sleep(seconds):
                    nonlocal now
                    now += seconds

                def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
                    nonlocal now
                    self.assertGreater(timeout, 0)
                    self.assertLessEqual(timeout, 10 if "exec" in args and "-d" in args else 5)
                    is_exit = "cp" in args and args[2].endswith(".exit")
                    is_heartbeat = self._state_upload_name(args, kwargs).endswith(".heartbeat")
                    if (
                        args[1] == stalled_request
                        or (stalled_request == "exit" and is_exit)
                        or (stalled_request == "heartbeat" and is_heartbeat)
                        or "/bin/rm" in args
                    ):
                        now += timeout
                        raise subprocess.TimeoutExpired(args, timeout)
                    return subprocess.CompletedProcess(
                        args, 1 if "cp" in args else 0, "id true started", ""
                    )

                with (
                    mock.patch.object(shared, "run", side_effect=fake_run),
                    mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                    mock.patch.object(shared.time, "sleep", side_effect=sleep),
                    mock.patch.object(shared, "_cancel_container_action") as cancel,
                ):
                    status, output, _ = shared.run_container_command(
                        ["docker"],
                        "container",
                        pathlib.PurePosixPath("/"),
                        [],
                        ["/tool"],
                        timeout=10,
                    )
                self.assertEqual(status, 125)
                self.assertIn("Docker request", output)
                cancel.assert_called_once()

    def test_slow_detached_launch_renews_its_original_lease_without_relaunching(self):
        runtime, calls, files = self._fake_container_runtime({"/tool": ("compiled\n", 0)})
        now = 0.0
        events = []

        def slow_launch(args, **kwargs):
            nonlocal now
            if shared.ACTION_OUTPUT_CAPTURE_SCRIPT in args:
                self.assertGreater(kwargs["timeout"], 12)
                self.assertLess(kwargs["timeout"], shared.ACTION_LEASE_SECONDS)
                now += 12
                events.append("launch")
            elif self._state_upload_name(args, kwargs).endswith(".heartbeat"):
                events.append("heartbeat")
                return subprocess.CompletedProcess(args, 0, "", "")
            elif args[1] == "cp" and args[2].endswith(".exit"):
                events.append("poll")
            return runtime(args, **kwargs)

        with (
            mock.patch.object(shared, "run", side_effect=slow_launch),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared, "_cancel_container_action") as cancel,
        ):
            status, output, _ = shared.run_container_command(
                ["docker"],
                "container",
                pathlib.PurePosixPath("/"),
                [],
                ["/tool"],
                timeout=60,
            )
        self.assertEqual(status, 0, output)
        self.assertEqual(output, "compiled\n")
        self.assertEqual(events[:3], ["launch", "heartbeat", "poll"])
        self.assertEqual(events.count("launch"), 1)
        cancel.assert_not_called()

    def test_missing_exit_files_preserve_the_container_inspection_interval(self):
        runtime, calls, _ = self._fake_container_runtime({"/tool": ("compiled\n", 0)})
        exit_polls = 0

        def running_tool(args, **kwargs):
            nonlocal exit_polls
            if args[1] == "cp" and args[2].endswith(".exit"):
                exit_polls += 1
                if exit_polls <= 16:
                    return subprocess.CompletedProcess(args, 1, b"", b"Could not find the file")
            return runtime(args, **kwargs)

        with (
            mock.patch.object(shared, "run", side_effect=running_tool),
            mock.patch.object(shared.time, "sleep"),
        ):
            status, output, _ = shared.run_container_command(
                ["docker"], "container", pathlib.PurePosixPath("/"), [], ["/tool"]
            )

        self.assertEqual((status, output), (0, "compiled\n"))
        self.assertEqual(exit_polls, 17)
        self.assertEqual(sum(call[1] == "inspect" for call in calls), 3)

    def test_transient_polling_timeouts_preserve_the_running_action(self):
        for request in ("inspect", "exit", "heartbeat"):
            with self.subTest(request=request):
                runtime, calls, files = self._fake_container_runtime({"/tool": ("linked\n", 0)})
                failures = 2
                now = 0.0
                exit_polls = 0
                heartbeats = []

                def sleep(seconds):
                    nonlocal now
                    now += seconds

                def flaky(args, **kwargs):
                    nonlocal failures, now, exit_polls
                    is_exit = args[1] == "cp" and args[2].endswith(".exit")
                    is_heartbeat = self._state_upload_name(args, kwargs).endswith(".heartbeat")
                    if failures and (
                        (request == "inspect" and args[1] == "inspect")
                        or (request == "exit" and is_exit)
                        or (request == "heartbeat" and is_heartbeat)
                    ):
                        failures -= 1
                        now += kwargs["timeout"]
                        raise subprocess.TimeoutExpired(args, kwargs["timeout"])
                    if is_heartbeat:
                        heartbeats.append(now)
                        return subprocess.CompletedProcess(args, 0, "", "")
                    if is_exit:
                        exit_polls += 1
                        if exit_polls < 32:
                            return subprocess.CompletedProcess(args, 1, "", "")
                    return runtime(args, **kwargs)

                with (
                    mock.patch.object(shared, "run", side_effect=flaky),
                    mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                    mock.patch.object(shared.time, "sleep", side_effect=sleep),
                    mock.patch.object(shared, "_cancel_container_action") as cancel,
                ):
                    status, output, _ = shared.run_container_command(
                        ["docker"],
                        "container",
                        pathlib.PurePosixPath("/"),
                        [],
                        ["/tool"],
                        timeout=60,
                    )
                self.assertEqual(status, 0, output)
                self.assertEqual(output, "linked\n")
                self.assertEqual(failures, 0)
                self.assertTrue(heartbeats)
                cancel.assert_not_called()
                self.assertEqual(
                    sum(shared.ACTION_OUTPUT_CAPTURE_SCRIPT in call for call in calls), 1
                )

    def test_failed_heartbeats_cannot_extend_the_supervisor_lease(self):
        for times_out in (False, True):
            with self.subTest(times_out=times_out):
                now = 0.0
                heartbeats = []

                def sleep(seconds):
                    nonlocal now
                    now += seconds

                def fake_run(args, **kwargs):
                    nonlocal now
                    if self._state_upload_name(args, kwargs).endswith(".heartbeat"):
                        heartbeats.append(now)
                        if times_out:
                            now += kwargs["timeout"]
                            raise subprocess.TimeoutExpired(args, kwargs["timeout"])
                        return subprocess.CompletedProcess(args, 1, "", "")
                    return subprocess.CompletedProcess(
                        args, 1 if args[1] == "cp" else 0, "id true started", ""
                    )

                with (
                    mock.patch.object(shared, "run", side_effect=fake_run),
                    mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                    mock.patch.object(shared.time, "sleep", side_effect=sleep),
                    mock.patch.object(shared, "_cancel_container_action") as cancel,
                ):
                    status, output, _ = shared.run_container_command(
                        ["docker"],
                        "container",
                        pathlib.PurePosixPath("/"),
                        [],
                        ["/tool"],
                        timeout=60,
                    )
                self.assertEqual(status, 125)
                self.assertIn("Docker request", output)
                self.assertGreater(len(heartbeats), 1)
                self.assertLessEqual(now, shared.ACTION_LEASE_SECONDS)
                cancel.assert_called_once()

    def test_output_copy_retries_and_retains_unrecoverable_logs(self):
        for failures in (0, 1, 1000):
            for output in ("", "compiler diagnostic\n"):
                with (
                    self.subTest(failures=failures, output=output),
                ):
                    runtime, calls, files = self._fake_container_runtime({"/tool": (output, 0)})
                    remaining_failures = failures
                    now = 0.0

                    def sleep(seconds):
                        nonlocal now
                        now += seconds

                    def flaky(args, **kwargs):
                        nonlocal remaining_failures
                        if "cp" in args and args[2].endswith(".log") and remaining_failures:
                            remaining_failures -= 1
                            return subprocess.CompletedProcess(args, 1, b"", b"connection reset")
                        return runtime(args, **kwargs)

                    with (
                        mock.patch.object(shared, "run", side_effect=flaky),
                        mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                        mock.patch.object(shared.time, "sleep", side_effect=sleep),
                    ):
                        status, actual_output, _ = shared.run_container_command(
                            ["docker"],
                            "container",
                            pathlib.PurePosixPath("/"),
                            [],
                            ["/tool"],
                        )
                    if failures == 1000:
                        self.assertEqual(status, 125)
                        self.assertIn("log retained at container:", actual_output)
                        self.assertIn("connection reset", actual_output)
                        self.assertFalse(any("/bin/rm" in call for call in calls))
                        self.assertEqual(now, shared.ACTION_LOG_TIMEOUT_SECONDS)
                    else:
                        self.assertEqual(status, 0)
                        self.assertEqual(actual_output, output)
                        self.assertTrue(any("/bin/rm" in call for call in calls))

    def test_completed_action_retries_slow_log_transfers(self):
        runtime, _, _ = self._fake_container_runtime({"/tool": ("diagnostic\n", 7)})
        now = 0.0
        failures = 2

        def flaky(args, **kwargs):
            nonlocal now, failures
            if args[1] == "cp" and args[2].endswith(".log") and failures:
                failures -= 1
                now += kwargs["timeout"]
                raise subprocess.TimeoutExpired(args, kwargs["timeout"])
            return runtime(args, **kwargs)

        def sleep(seconds):
            nonlocal now
            now += seconds

        with (
            mock.patch.object(shared, "run", side_effect=flaky),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
        ):
            status, output, _ = shared.run_container_command(
                ["docker"], "container", pathlib.PurePosixPath("/"), [], ["/tool"]
            )
        self.assertEqual((status, output), (7, "diagnostic\n"))
        self.assertGreater(now, 5)
        self.assertEqual(failures, 0)

    def test_container_file_stream_rejects_invalid_archives(self):
        path = pathlib.PurePosixPath("/tmp/result")
        buffer = io.BytesIO()
        with tarfile.open(fileobj=buffer, mode="w") as tar:
            member = tarfile.TarInfo("result")
            member.type = tarfile.DIRTYPE
            tar.addfile(member)
        for archive in (b"not a tar", buffer.getvalue()):
            with mock.patch.object(
                shared, "run", return_value=subprocess.CompletedProcess([], 0, archive, b"")
            ):
                with self.assertRaises(OSError):
                    shared._read_container_file(["docker"], "container", path, time.monotonic() + 5)

    def test_container_output_replaces_invalid_utf8(self):
        archive = self._probe_archive(b"compiler: \xff\n", "result")
        with mock.patch.object(
            shared, "run", return_value=subprocess.CompletedProcess([], 0, archive, b"")
        ):
            output = shared._collect_action_output(
                ["docker"], "container", pathlib.PurePosixPath("/tmp/result")
            )
        self.assertEqual(output, "compiler: \ufffd\n")

    def test_helper_start_inspect_logs_and_cleanup_use_deadlines(self):
        for failure in ("run", "inspect", "logs", "rm"):
            calls = []

            def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
                self.assertIsNotNone(timeout)
                self.assertGreater(timeout, 0)
                self.assertLessEqual(timeout, 0.5 if args[1] != "rm" else 5)
                calls.append(args[1])
                if args[1] == failure:
                    raise subprocess.TimeoutExpired(args, timeout)
                return subprocess.CompletedProcess(args, 0, "exited 0", "")

            with mock.patch.object(shared, "run", side_effect=fake_run):
                status, output = shared._run_helper_container(
                    ["docker"], "image", ["/tool"], timeout=0.5
                )
            self.assertIn("rm", calls)
            self.assertEqual(status, 0 if failure == "rm" else 125)

    def test_windows_lock_fallback_does_not_require_fcntl(self):
        class Msvcrt:
            LK_LOCK = 1
            LK_UNLCK = 2

            calls: list[tuple[int, int, int]] = []

            @classmethod
            def locking(cls, descriptor: int, mode: int, size: int) -> None:
                cls.calls.append((descriptor, mode, size))

        with tempfile.TemporaryDirectory() as temp_dir:
            lock_path = pathlib.Path(temp_dir) / "container.lock"
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", Msvcrt),
                shared.exclusive_file_lock(lock_path),
            ):
                self.assertTrue(lock_path.exists())

        self.assertEqual([mode for _, mode, _ in Msvcrt.calls], [Msvcrt.LK_LOCK, Msvcrt.LK_UNLCK])

    def test_action_output_capture_records_status_next_to_the_container_log(self):
        log_file = pathlib.PurePosixPath("/tmp/mongo-cross-actions/1-abc.log")
        environment, command = shared._action_output_capture(
            log_file, ["/z/b/b/external/toolchain/llvm/bin/lld", "-flavor", "link", "@params"]
        )
        self.assertEqual(
            environment,
            ["-e", "MONGO_CROSS_ACTION_OUTPUT_LOG=/tmp/mongo-cross-actions/1-abc.log"],
        )
        self.assertEqual(
            command,
            [
                "/bin/bash",
                "-c",
                shared.ACTION_OUTPUT_CAPTURE_SCRIPT,
                "/z/b/b/external/toolchain/llvm/bin/lld",
                "-flavor",
                "link",
                "@params",
            ],
        )

    @staticmethod
    def _fake_container_runtime(records: dict[str, tuple[str, int]]):
        """Simulates ``docker exec -d`` plus ``docker cp`` against an in-memory container.

        ``records`` maps a command's first argument to the (output, status) the
        container should produce for it. Files become copyable only after the
        command "ran".
        """
        container_files: dict[str, str] = {}
        calls: list[list[str]] = []
        capture_script = shared.ACTION_OUTPUT_CAPTURE_SCRIPT

        def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            calls.append(list(args))
            if "info" in args:
                return subprocess.CompletedProcess(
                    args=args, returncode=0, stdout="linux\n", stderr=""
                )
            if "inspect" in args:
                return subprocess.CompletedProcess(args, 0, "container-id true started\n", "")
            if "exec" in args and "-d" in args and capture_script in args:
                command = args[args.index(capture_script) + 1 :]
                log_env = next(token for token in args if "MONGO_CROSS_ACTION_OUTPUT_LOG=" in token)
                log_path = log_env.split("=", 1)[1]
                output, status = records.get(command[0], ("", 0))
                container_files[log_path] = output
                container_files[f"{log_path}.exit"] = f"{status}\n"
                return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")
            if "cp" in args:
                if not args[2].startswith("container:"):
                    return subprocess.CompletedProcess(args, 0, "", "")
                source = args[args.index("cp") + 1].split(":", 1)[1]
                if source not in container_files:
                    return subprocess.CompletedProcess(
                        args=args, returncode=1, stdout="", stderr="Could not find the file\n"
                    )
                archive = io.BytesIO()
                with tarfile.open(fileobj=archive, mode="w") as tar:
                    data = container_files[source].encode("utf-8")
                    member = tarfile.TarInfo(pathlib.PurePosixPath(source).name)
                    member.size = len(data)
                    tar.addfile(member, io.BytesIO(data))
                return subprocess.CompletedProcess(args, 0, archive.getvalue(), b"")
            return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")

        return fake_run, calls, container_files

    def test_run_container_command_takes_status_and_output_through_docker_cp(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            repo_root = pathlib.Path(temp_dir).resolve()
            fake_run, calls, _ = self._fake_container_runtime(
                {"/z/toolchain/llvm/bin/lld": ("lld: error while loading shared libraries\n", 127)}
            )

            with (
                mock.patch.object(shared, "run", side_effect=fake_run),
                mock.patch.object(pathlib.Path, "mkdir", side_effect=OSError("busy host disk")),
                mock.patch.object(
                    pathlib.Path, "write_text", side_effect=OSError("busy host disk")
                ),
            ):
                exit_code, output, launch = shared.run_container_command(
                    ["docker"],
                    "container",
                    pathlib.Path("/mongo-execroot"),
                    ["-e", "LIB=/z/lib"],
                    ["/z/toolchain/llvm/bin/lld", "-flavor", "link", "@params"],
                )

            self.assertEqual(exit_code, 127)
            self.assertEqual(output, "lld: error while loading shared libraries\n")
            self.assertEqual(launch, calls[0])
            self.assertEqual(launch[:6], ["docker", "exec", "-d", "-w", "/mongo-execroot", "-e"])
            self.assertEqual(launch[6], "LIB=/z/lib")
            self.assertEqual(
                launch[-4:], ["/z/toolchain/llvm/bin/lld", "-flavor", "link", "@params"]
            )
            self.assertTrue(
                any(
                    "cp" in call
                    and call[call.index("cp") + 1].startswith("container:/tmp/mongo-cross-actions/")
                    and call[-1] == "-"
                    for call in calls
                )
            )
            # Action results never create files in the host directory.
            log_dir = repo_root
            self.assertEqual(list(log_dir.iterdir()), [])

    def test_local_engine_recovers_lost_start_reply_and_stalled_archive_writes(self):
        connection = mock.Mock()
        now = 0.0
        execs: list[str] = []
        starts: list[str] = []
        marker_execs: dict[str, str] = {}
        written_markers: list[str] = []
        archive_writes: list[str] = []
        archive_polls: list[str] = []
        log = ""

        def sleep(seconds):
            nonlocal now
            now += seconds

        def request(method, path, body=None, headers=None):
            nonlocal log, now
            path = path.replace("%2F", "/")
            status, payload = 200, b""
            if method == "POST" and path == "/containers/container/exec":
                data = json.loads(body)
                if not execs:
                    self.assertEqual(data["Cmd"][-2:], ["/tool", "arg with spaces"])
                    self.assertEqual(data["WorkingDir"], "/sandbox")
                    self.assertIn("INCLUDE=path = with spaces", data["Env"])
                    log = next(
                        value.split("=", 1)[1]
                        for value in data["Env"]
                        if value.startswith(shared.ACTION_OUTPUT_LOG_ENV + "=")
                    )
                    exec_id = "action"
                elif data["Cmd"][:2] == ["/bin/rm", "-f"]:
                    exec_id = "cleanup"
                else:
                    marker = data["Cmd"][-2]
                    self.assertEqual(marker, log + ".heartbeat")
                    exec_id = f"marker-{len(marker_execs)}"
                    marker_execs[exec_id] = marker
                execs.append(exec_id)
                status, payload = 201, json.dumps({"Id": exec_id}).encode()
            elif method == "POST" and path.startswith("/exec/"):
                self.assertTrue(json.loads(body)["Detach"])
                exec_id = path.split("/")[2]
                starts.append(exec_id)
                if starts == ["action"]:
                    raise TimeoutError("lost start response after launch")
                if exec_id == "action":
                    status = 409  # The same exec was already started by the first POST.
                    payload = b'{"message":"Error: Exec command action is already running"}'
                if exec_id in marker_execs:
                    written_markers.append(marker_execs[exec_id])
            elif method == "GET" and path == "/exec/action/json":
                finished = now >= shared.ACTION_LEASE_SECONDS + 5 and bool(written_markers)
                payload = json.dumps(
                    {"Running": not finished, "ExitCode": 42 if finished else None}
                ).encode()
            elif (
                method == "GET"
                and path.removeprefix("/exec/").removesuffix("/json") in marker_execs
            ):
                payload = b'{"Running": false, "ExitCode": 0}'
            elif method == "GET" and path == "/containers/container/json":
                payload = b'{"Id": "container", "State": {"Running": true, "StartedAt": "now"}}'
            elif (
                method == "PUT"
                and path == "/containers/container/archive?path=/tmp/mongo-cross-actions"
            ):
                with tarfile.open(fileobj=io.BytesIO(body)) as tar:
                    marker = tar.getmembers()[0].name
                archive_writes.append(marker)
                now += connection.sock.settimeout.call_args.args[0]
                raise TimeoutError("archive writes are stuck")
            elif method == "GET" and path.endswith(log + ".exit"):
                archive_polls.append(path)
                status = 404
            elif method == "GET" and path.endswith(log):
                payload = self._probe_archive(
                    b"compiler diagnostic\n", pathlib.PurePosixPath(log).name
                )
            else:
                self.fail(f"unexpected Engine request {method} {path}")
            connection.getresponse.return_value = mock.Mock(
                status=status, read=mock.Mock(return_value=payload)
            )

        connection.request.side_effect = request
        with (
            mock.patch.object(shared, "run", side_effect=AssertionError("Docker CLI used")),
            mock.patch.object(http.client, "HTTPConnection", return_value=connection),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
        ):
            status, output, _ = shared.run_container_command(
                ["docker"],
                "container",
                pathlib.PurePosixPath("/sandbox"),
                [],
                ["/tool", "arg with spaces"],
                timeout=60,
                action_engine_address=("127.0.0.1", 2375),
                action_environment={"INCLUDE": "path = with spaces"},
            )

        self.assertEqual((status, output), (42, "compiler diagnostic\n"))
        self.assertEqual(execs.count("action"), 1)
        self.assertEqual(starts.count("action"), 2)
        self.assertEqual(execs[-1], "cleanup")
        self.assertEqual(archive_writes, [pathlib.PurePosixPath(log).name + ".heartbeat"])
        self.assertEqual(archive_polls, [])
        self.assertGreater(len(written_markers), 1)

    def test_engine_deadline_includes_slow_headers_and_body(self):
        headers = b"HTTP/1.1 200 OK\r\nConnection: close\r\nContent-Length: 80\r\n\r\n"
        for slow_headers in (True, False):
            with self.subTest(slow_headers=slow_headers):
                client, peer = socket.socketpair()
                stop = threading.Event()

                def serve():
                    with peer, peer.makefile("rb") as request:
                        while request.readline() not in (b"\r\n", b""):
                            pass
                        if not slow_headers:
                            peer.sendall(headers)
                        for byte in headers if slow_headers else b"x" * 80:
                            if stop.is_set():
                                return
                            try:
                                peer.sendall(bytes([byte]))
                            except OSError:
                                return
                            time.sleep(0.02)

                server = threading.Thread(target=serve, daemon=True)
                server.start()
                connection = http.client.HTTPConnection("127.0.0.1")
                connection.sock = client
                api = shared._LocalDockerAPI(connection, "container")
                try:
                    deadline = time.monotonic() + 0.2
                    with self.assertRaisesRegex(OSError, "deadline"):
                        api.read_archive(pathlib.PurePosixPath("/action.log"), deadline)
                    self.assertLess(time.monotonic(), deadline + 0.6)
                    self.assertIsNone(connection.sock)
                finally:
                    stop.set()
                    connection.close()
                    server.join(timeout=2)

    def test_engine_start_rejects_container_conflicts_with_ambiguous_exit_status(self):
        api = shared._LocalDockerAPI(mock.Mock(), "container")
        for failure in ("Container is paused", "Container is restarting"):
            with (
                self.subTest(failure=failure),
                mock.patch.object(
                    api,
                    "_request",
                    side_effect=[
                        (409, json.dumps({"message": failure}).encode()),
                        (200, b'{"Running":false,"ExitCode":0,"Pid":0}'),
                    ],
                ),
                self.assertRaisesRegex(OSError, failure),
            ):
                api.start_exec("action", time.monotonic() + 1)

    @unittest.skipIf(os.name == "nt", "Process-backed container simulation needs a POSIX shell")
    def test_engine_cancellation_retries_and_blocks_delayed_supervisor(self):
        api = shared._LocalDockerAPI(mock.Mock(), "container")
        api._request = mock.Mock(return_value=(200, b'{"Id":"container-id"}'))
        api.create_exec = mock.Mock(return_value="action")
        api.start_exec = mock.Mock(side_effect=KeyboardInterrupt)
        api.exec_exit_code = mock.Mock(return_value=0)  # Created, but never started.
        api.read_archive = mock.Mock(side_effect=FileNotFoundError)

        def write_marker(path, contents, _deadline):
            if api.write_action_marker.call_count == 1:
                return False
            pathlib.Path(path).write_bytes(contents)
            return True

        api.write_action_marker = mock.Mock(side_effect=write_marker)
        now = 0.0

        def sleep(seconds):
            nonlocal now
            now += seconds

        with (
            tempfile.TemporaryDirectory() as temp_dir,
            mock.patch.object(shared, "_LocalDockerAPI", return_value=api),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
            redirect_stderr(StringIO()),
        ):
            root = pathlib.Path(temp_dir)
            output = root / "tool-output"
            with (
                mock.patch.object(
                    shared, "CONTAINER_ACTION_STATE_DIR", pathlib.PurePosixPath(root)
                ),
                self.assertRaises(KeyboardInterrupt),
            ):
                shared.run_container_command(
                    ["docker"],
                    "container",
                    pathlib.PurePosixPath("/sandbox"),
                    [],
                    ["/usr/bin/touch", str(output)],
                    action_engine_address=("127.0.0.1", 2375),
                )

            api.create_exec.assert_called_once()  # Cleanup must not remove the cancellation marker.
            _, command, variables, _ = api.create_exec.call_args.args
            env = os.environ | dict(variable.split("=", 1) for variable in variables)
            result = subprocess.run(command, env=env, check=False, timeout=5)
            self.assertFalse(output.exists())
            self.assertEqual(result.returncode, 125)
            log = pathlib.Path(env[shared.ACTION_OUTPUT_LOG_ENV])
            self.assertEqual(log.with_suffix(".log.exit").read_text(), "125\n")

        self.assertEqual(api.write_action_marker.call_count, 2)
        self.assertGreaterEqual(now, shared.ACTION_LEASE_SECONDS)

    def test_engine_stops_polling_lost_exec_without_touching_the_replacement(self):
        self._assert_engine_lost_exec(recover_exit_status=False)

    def test_engine_recovers_exit_status_from_original_container_after_losing_exec(self):
        self._assert_engine_lost_exec(recover_exit_status=True)

    def _assert_engine_lost_exec(self, *, recover_exit_status: bool):
        api = shared._LocalDockerAPI(mock.Mock(), "reused-name")
        now = 0.0
        marker_targets = []
        lost_at = shared.ACTION_HEARTBEAT_INTERVAL_SECONDS + 1

        def sleep(seconds):
            nonlocal now
            now += seconds

        def request(method, path, _deadline, *_):
            if path == "/containers/reused-name/json":
                return 200, b'{"Id":"original"}'
            if path == "/containers/original/json":
                return 404, b""
            if method == "POST" and path.endswith("/exec"):
                return 201, b'{"Id":"action"}'
            if path == "/exec/action/start":
                return 200, b""
            if path == "/exec/action/json":
                return (200, b'{"Running":true}') if now < lost_at else (404, b"")
            if method == "PUT":
                marker_targets.append((now, path.split("?", 1)[0]))
                return 200, b""
            if recover_exit_status and path.startswith("/containers/original/archive?"):
                file = pathlib.PurePosixPath(parse_qs(urlsplit(path).query)["path"][0])
                data = b"42\n" if file.suffix == ".exit" else b"compiler diagnostic\n"
                return 200, self._probe_archive(data, file.name)
            return 404, b""

        with (
            mock.patch.object(shared, "_LocalDockerAPI", return_value=api),
            mock.patch.object(api, "_request", side_effect=request),
            mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
            mock.patch.object(shared.time, "sleep", side_effect=sleep),
            redirect_stderr(StringIO()),
        ):
            status, output, _ = shared.run_container_command(
                ["docker"],
                "reused-name",
                pathlib.PurePosixPath("/sandbox"),
                [],
                ["/tool"],
                timeout=120,
                action_engine_address=("127.0.0.1", 2375),
            )

        if recover_exit_status:
            self.assertEqual((status, output), (42, "compiler diagnostic\n"))
        else:
            self.assertEqual(status, 125)
            self.assertIn("Docker no longer knows exec action", output)
        self.assertLessEqual(now, lost_at + shared.ACTION_COMPLETION_POLL_SECONDS)
        self.assertEqual(marker_targets, [(5, "/containers/original/archive")])

    def test_run_container_command_reports_exec_start_failures_and_timeouts(self):
        with mock.patch.object(
            shared,
            "run",
            return_value=subprocess.CompletedProcess(
                args=[], returncode=1, stdout="", stderr="Error: No such container: x\n"
            ),
        ):
            with mock.patch.object(shared, "_cancel_container_action") as cancel:
                exit_code, output, _ = shared.run_container_command(
                    ["docker"], "x", pathlib.Path("/"), [], ["/tool"]
                )
            cancel.assert_called_once()
        self.assertEqual(exit_code, 1)
        self.assertIn("No such container", output)

        def never_completes(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            # exec -d succeeds, but docker cp never finds the status file.
            if "cp" in args:
                return subprocess.CompletedProcess(args=args, returncode=1, stdout="", stderr="")
            if "inspect" in args:
                return subprocess.CompletedProcess(args, 0, "container-id true started\n", "")
            return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")

        with mock.patch.object(shared, "run", side_effect=never_completes):
            with mock.patch.object(shared, "_cancel_container_action") as cancel:
                exit_code, output, _ = shared.run_container_command(
                    ["docker"], "x", pathlib.Path("/"), [], ["/tool"], timeout=0.0
                )
            cancel.assert_called_once()
        self.assertEqual(exit_code, 125)
        self.assertIn("did not report completion", output)

    def test_mount_windows_drives_in_docker_vm_uses_a_privileged_helper(self):
        calls: list[list[str]] = []

        def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            calls.append(list(args))
            if "run" in args:
                return subprocess.CompletedProcess(
                    args=args, returncode=0, stdout="abc123\n", stderr=""
                )
            if "inspect" in args:
                return subprocess.CompletedProcess(
                    args=args, returncode=0, stdout="exited 0\n", stderr=""
                )
            if "logs" in args:
                return subprocess.CompletedProcess(
                    args=args,
                    returncode=0,
                    stdout="Z: /mnt/z 9p rw 0 0\nC: /mnt/c 9p rw 0 0\n",
                    stderr="",
                )
            return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")

        with mock.patch.object(shared, "run", side_effect=fake_run):
            mounted, detail = shared.mount_windows_drives_in_docker_vm(
                ["docker"], "example/image", ["c", "z"], "/mnt"
            )

        self.assertTrue(mounted, detail)
        run_call = next(call for call in calls if "run" in call)
        self.assertEqual(run_call[:3], ["docker", "run", "-d"])
        self.assertIn("--privileged", run_call)
        self.assertIn("--pid=host", run_call)
        image_index = run_call.index("example/image")
        self.assertEqual(
            run_call[image_index + 1 : image_index + 7], ["nsenter", "-t", "1", "-m", "--", "sh"]
        )
        self.assertEqual(
            run_call[image_index + 7 :],
            ["-c", shared.WINDOWS_DRIVE_MOUNT_SCRIPT, "mount-windows-drives", "/mnt", "c", "z"],
        )
        # The helper container is always removed again.
        self.assertTrue(any("rm" in call and "-f" in call for call in calls))

    @unittest.skipIf(os.name == "nt", "The mount helper executes inside Linux containers")
    def test_drive_mount_script_preserves_prefix_and_uppercases_drives(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            for name in ("mkdir", "mountpoint", "mount", "grep", "ls"):
                command = root / name
                command.write_text(
                    "#!/bin/sh\n"
                    'printf "%s\\0" "${0##*/}" "$@" >>"$COMMAND_LOG"\n'
                    'printf "\\n" >>"$COMMAND_LOG"\n'
                    '[ "${0##*/}" != "mountpoint" ]\n',
                    encoding="utf-8",
                )
                command.chmod(0o755)
            log = root / "commands"
            prefix = "/drive mounts;literal'"
            result = subprocess.run(
                ["/bin/sh", "-c", shared.WINDOWS_DRIVE_MOUNT_SCRIPT, "_", prefix, "c", "z"],
                env={**os.environ, "PATH": f"{root}:/usr/bin:/bin", "COMMAND_LOG": str(log)},
                capture_output=True,
                timeout=5,
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            calls = [
                line.decode().rstrip("\0").split("\0") for line in log.read_bytes().splitlines()
            ]
            self.assertEqual(
                [call for call in calls if call[0] == "mount"],
                [
                    ["mount", "-t", "drvfs", "C:", f"{prefix}/c"],
                    ["mount", "-t", "drvfs", "Z:", f"{prefix}/z"],
                ],
            )

    def test_mount_windows_drives_in_docker_vm_reports_failures(self):
        def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            if "run" in args:
                return subprocess.CompletedProcess(
                    args=args, returncode=0, stdout="abc123\n", stderr=""
                )
            if "inspect" in args:
                return subprocess.CompletedProcess(
                    args=args, returncode=0, stdout="exited 0\n", stderr=""
                )
            if "logs" in args:
                return subprocess.CompletedProcess(
                    args=args,
                    returncode=0,
                    stdout="mount: unknown filesystem type 'drvfs'\nmount of Z: at /mnt/z failed\n",
                    stderr="",
                )
            return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")

        with mock.patch.object(shared, "run", side_effect=fake_run):
            mounted, detail = shared.mount_windows_drives_in_docker_vm(
                ["docker"], "example/image", ["z"], "/mnt"
            )
        self.assertFalse(mounted)
        self.assertIn("unknown filesystem type", detail)

    def test_run_container_command_stops_when_the_container_is_replaced(self):
        identities = iter(["sha256:old", "sha256:new"])

        def fake_run(args, *, stdout=None, stderr=None, timeout=None, **kwargs):
            if "inspect" in args:
                return subprocess.CompletedProcess(
                    args=args,
                    returncode=0,
                    stdout=next(identities, "sha256:new") + " true started\n",
                    stderr="",
                )
            if "cp" in args:
                return subprocess.CompletedProcess(args=args, returncode=1, stdout="", stderr="")
            return subprocess.CompletedProcess(args=args, returncode=0, stdout="", stderr="")

        with (
            mock.patch.object(shared, "run", side_effect=fake_run),
            mock.patch.object(shared, "ACTION_COMPLETION_POLL_SECONDS", 0.0),
        ):
            exit_code, output, _ = shared.run_container_command(
                ["docker"], "x", pathlib.Path("/"), [], ["/tool"], timeout=30.0
            )
        self.assertEqual(exit_code, 125)
        self.assertIn("was replaced", output)

    def test_stopped_and_restarted_containers_fail_without_waiting_for_action_timeout(self):
        for state, detail in (
            ("container-id false started", "stopped"),
            ("container-id true restarted", "restarted"),
        ):
            with self.subTest(state=state):
                now = 0.0
                states = iter(["container-id true started", state])

                def sleep(seconds):
                    nonlocal now
                    now += seconds
                    self.assertLess(now, 5, "dead actions must fail promptly")

                def fake_run(args, **kwargs):
                    if args[1] == "inspect":
                        return subprocess.CompletedProcess(args, 0, next(states, state), "")
                    return subprocess.CompletedProcess(args, 1 if args[1] == "cp" else 0, "", "")

                with (
                    mock.patch.object(shared, "run", side_effect=fake_run),
                    mock.patch.object(shared.time, "monotonic", side_effect=lambda: now),
                    mock.patch.object(shared.time, "sleep", side_effect=sleep),
                    mock.patch.object(shared, "_cancel_container_action") as cancel,
                ):
                    status, output, _ = shared.run_container_command(
                        ["docker"],
                        "container",
                        pathlib.PurePosixPath("/"),
                        [],
                        ["/tool"],
                    )
                self.assertEqual(status, 125)
                self.assertIn(detail, output)
                cancel.assert_not_called()

    def test_parse_exit_status(self):
        self.assertIsNone(shared._parse_exit_status(b""))
        self.assertEqual(shared._parse_exit_status(b"3\n"), 3)
        self.assertEqual(shared._parse_exit_status(b"garbage\n"), 125)

    def test_read_and_remove_output_log(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            log_file = pathlib.Path(temp_dir) / "action.log"
            self.assertIsNone(shared._read_and_remove_output_log(log_file))
            log_file.write_text("ld.so: missing library\n", encoding="utf-8")
            self.assertEqual(
                shared._read_and_remove_output_log(log_file),
                "ld.so: missing library\n",
            )
            self.assertFalse(log_file.exists())

    def test_windows_lock_retries_when_another_action_is_starting(self):
        class Msvcrt:
            LK_NBLCK = 3
            LK_UNLCK = 2
            attempts = 0
            calls: list[tuple[int, int, int]] = []

            @classmethod
            def locking(cls, descriptor: int, mode: int, size: int) -> None:
                cls.calls.append((descriptor, mode, size))
                if mode == cls.LK_NBLCK and cls.attempts == 0:
                    cls.attempts += 1
                    raise OSError(errno.EDEADLK, "Resource deadlock avoided")

        with tempfile.TemporaryDirectory() as temp_dir:
            lock_path = pathlib.Path(temp_dir) / "container.lock"
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", Msvcrt),
                mock.patch.object(shared.time, "sleep"),
                shared.exclusive_file_lock(lock_path),
            ):
                pass

        self.assertEqual(
            [mode for _, mode, _ in Msvcrt.calls],
            [Msvcrt.LK_NBLCK] * 2 + [Msvcrt.LK_UNLCK],
        )

    def test_required_lock_fails_when_no_locking_api_is_available(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", None),
                self.assertRaisesRegex(RuntimeError, "no file locking primitive"),
                shared.exclusive_file_lock(pathlib.Path(temp_dir) / "config.lock", required=True),
            ):
                self.fail("Required locking must not silently continue")

    @unittest.skipIf(shared.fcntl is None, "POSIX lock contention test")
    def test_nonblocking_lock_reports_contention_and_can_be_reacquired(self):
        with tempfile.TemporaryDirectory() as directory:
            lock = pathlib.Path(directory) / "action.lock"
            with shared.exclusive_file_lock(lock, required=True):
                with shared.exclusive_file_lock(lock, required=True, blocking=False) as acquired:
                    self.assertFalse(acquired)
            with shared.exclusive_file_lock(lock, required=True, blocking=False) as acquired:
                self.assertTrue(acquired)

    def test_nonblocking_windows_lock_does_not_wait_or_unlock_another_owner(self):
        runtime = mock.Mock(LK_NBLCK=3, LK_UNLCK=2)
        runtime.locking.side_effect = OSError(errno.EACCES, "locked")
        with tempfile.TemporaryDirectory() as directory:
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", runtime),
                mock.patch.object(shared.time, "sleep") as sleep,
                shared.exclusive_file_lock(
                    pathlib.Path(directory) / "action.lock", required=True, blocking=False
                ) as acquired,
            ):
                self.assertFalse(acquired)
        sleep.assert_not_called()
        self.assertEqual(runtime.locking.call_count, 1)

    def test_windows_lock_does_not_retry_permanent_errors(self):
        runtime = mock.Mock(LK_NBLCK=3, LK_UNLCK=2)
        runtime.locking.side_effect = OSError(errno.EBADF, "Bad file descriptor")
        with tempfile.TemporaryDirectory() as temp_dir:
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", runtime),
                mock.patch.object(shared.time, "sleep") as sleep,
                self.assertRaises(OSError),
                shared.exclusive_file_lock(pathlib.Path(temp_dir) / "config.lock"),
            ):
                self.fail("Permanent errors must propagate")
        sleep.assert_not_called()

    def test_optional_lock_supports_dry_runs_without_locking_api(self):
        with tempfile.TemporaryDirectory() as temp_dir:
            with (
                mock.patch.object(shared, "fcntl", None),
                mock.patch.object(shared, "msvcrt", None),
                shared.exclusive_file_lock(pathlib.Path(temp_dir) / "container.lock"),
            ):
                pass


if __name__ == "__main__":
    unittest.main()
