"""Docker primitives and supervised action transport shared by cross-build runners.

Callers supply the resolved container working directory.
Container startup, mount policy, and tool preparation remain in platform runners.
"""

from __future__ import annotations

import contextlib
import dataclasses
import errno
import http.client
import io
import json
import os
import pathlib
import re
import signal
import socket
import subprocess
import sys
import tarfile
import threading
import time
import urllib.parse
import uuid
from collections.abc import Iterator, Mapping, Sequence

try:
    import fcntl
except ImportError:
    fcntl = None

try:
    import msvcrt
except ImportError:
    msvcrt = None

# ``docker exec`` reserves these exit codes for failures to start the requested
# command: 125 is a Docker/daemon error, 126 means the command could not be
# invoked, and 127 means it could not be found. A tool that starts successfully
# never returns them, except when its dynamic loader cannot find a shared
# library (also 127). Any of them means the failure is in the container setup
# rather than in the tool's own work, so collect container-side diagnostics.
CONTAINER_EXEC_FAILURE_CODES = frozenset({125, 126, 127})
# ``docker exec`` streams a command's output over a hijacked HTTP connection and
# reads its exit status once that stream ends. The TCP relay in front of the WSL
# Docker Engine on the Windows CI images closes the stream early: the output is
# lost and the CLI reports an exit status while the command is still running.
# Windows actions therefore start their command detached (``docker exec -d``),
# redirect its output to a container-side file, have the shell record the exit
# status next to it, and copy those files back to the host.
ACTION_OUTPUT_LOG_ENV = "MONGO_CROSS_ACTION_OUTPUT_LOG"
ACTION_EXIT_FILE_SUFFIX = ".exit"
# Control and log files live in the container independently of the bind mounts.
CONTAINER_ACTION_STATE_DIR = pathlib.PurePosixPath("/tmp/mongo-cross-actions")
# The action environment replaces PATH with the toolchain's relative directories, so the
# shell must not rely on PATH to find coreutils.
ACTION_HEARTBEAT_SUFFIX = ".heartbeat"
ACTION_CANCEL_SUFFIX = ".cancel"
ACTION_LEASE_SECONDS = 30
ACTION_HEARTBEAT_INTERVAL_SECONDS = 5
ACTION_TERMINATION_GRACE_SECONDS = 1
# Opt-in scratch ownership stays with the supervisor, outside the tool process group.
# It can therefore remove link temporary files even after killing an unresponsive tool.
ACTION_PRIVATE_SCRATCH_ENV = "MONGO_CROSS_ACTION_PRIVATE_SCRATCH"
# Bash job control gives only this tool and its descendants a fresh process group. The
# supervisor stays outside that group so it can stop and reap the tool before acknowledging
# cancellation. A renewable lease also stops actions when Windows terminates the host runner
# without giving Python a chance to run a signal handler or finally block.
# Only policy values are rendered; the shell program is a standalone source file.
ACTION_OUTPUT_CAPTURE_SCRIPT = (
    f"lease_seconds={ACTION_LEASE_SECONDS}\n"
    f"termination_grace_seconds={ACTION_TERMINATION_GRACE_SECONDS}\n"
    + (pathlib.Path(__file__).parent / "scripts" / "action_supervisor.sh").read_text(
        encoding="utf-8"
    )
)
ACTION_COMPLETION_TIMEOUT_ENV = "MONGO_CROSS_ACTION_TIMEOUT_SECONDS"
ACTION_COMPLETION_TIMEOUT_DEFAULT_SECONDS = 10800.0
ACTION_COMPLETION_POLL_SECONDS = 0.25
DOCKER_REQUEST_TIMEOUT_SECONDS = 30.0
ACTION_LOG_TIMEOUT_SECONDS = 30.0
CONTAINER_IDENTITY_CHECK_INTERVAL_POLLS = 8


def docker_info_os_type(docker: Sequence[str]) -> str:
    try:
        result = run(
            [*docker, "info", "--format", "{{.OSType}}"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
        )
    except (OSError, subprocess.TimeoutExpired):
        return ""
    if result.returncode:
        return ""
    return (result.stdout or "").strip().lower()


def run(
    args: Sequence[str],
    *,
    stdout=None,
    stderr=None,
    timeout=DOCKER_REQUEST_TIMEOUT_SECONDS,
    input: bytes | None = None,
    text: bool = True,
) -> subprocess.CompletedProcess:
    # Tool output is replayed rather than parsed, so never fail on bytes that the
    # host locale cannot decode (Windows console code pages are not UTF-8).
    # Archive transfers opt into binary stdin/stdout to preserve their bytes.
    return subprocess.run(
        args,
        check=False,
        stdout=stdout,
        stderr=stderr,
        text=text,
        errors="replace" if text else None,
        input=input,
        timeout=timeout,
    )


def _request_timeout(deadline: float) -> float:
    """Bound requests so polling and lease renewal cannot be blocked by the Docker CLI."""
    return max(0.001, min(ACTION_HEARTBEAT_INTERVAL_SECONDS, deadline - time.monotonic()))


CONTAINER_INPUT_PROBE_SETUP_SCRIPT = (
    pathlib.Path(__file__).parent / "scripts" / "input_probe_setup.sh"
).read_text(encoding="utf-8")

CONTAINER_INPUT_PROBE_SCRIPT = (
    pathlib.Path(__file__).parent / "scripts" / "input_probe.sh"
).read_text(encoding="utf-8")


WINDOWS_DRIVE_MOUNT_SCRIPT = (
    pathlib.Path(__file__).parent / "scripts" / "mount_windows_drives.sh"
).read_text(encoding="utf-8")


def missing_container_path_indices(
    docker: Sequence[str], name: str, paths: Sequence[str], *, deadline: float
) -> set[int] | None:
    """Check a NUL-separated manifest with bounded Docker requests.

    Return missing indices, or None when visibility could not be verified. The
    detached probe publishes a complete result via docker cp, avoiding both the
    Windows exec relay and command-line limits. Its read-only shell loop also
    expires if the host disappears. Privileged setup gives the private probe
    artifacts to the configured container user; path checks keep that user's
    access permissions. Setup and cleanup share the caller's deadline.
    """
    if not paths:
        return set()

    def request(
        command: Sequence[str], *, input: bytes | None = None
    ) -> subprocess.CompletedProcess:
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise subprocess.TimeoutExpired(command, 0)
        return run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            timeout=min(ACTION_HEARTBEAT_INTERVAL_SECONDS, remaining),
            input=input,
            text=False,
        )

    if time.monotonic() >= deadline:
        return None
    identity = f"mongo-input-probe-{uuid.uuid4().hex}"
    container_dir = f"/tmp/{identity}"
    uploaded = False
    try:
        inspected = request([*docker, "inspect", "--format", "{{json .Config.User}}", name])
        if inspected.returncode:
            return None
        user = json.loads(inspected.stdout)
        if not isinstance(user, str):
            return None
        manifest = ("\0".join(paths) + "\0").encode("utf-8")
        archive = io.BytesIO()
        with tarfile.open(fileobj=archive, mode="w") as tar:
            member = tarfile.TarInfo(f"{identity}/manifest")
            member.size = len(manifest)
            member.mode = 0o600
            tar.addfile(member, io.BytesIO(manifest))
        # Stream an archive instead of a host filename: a WSL Docker client
        # cannot open Windows temporary paths, and needs no host drive mounts.
        uploaded = True  # A failed CLI may still have completed its copy.
        if request([*docker, "cp", "-", f"{name}:/tmp"], input=archive.getvalue()).returncode:
            return None
        # docker cp creates root-owned artifacts. Only their setup runs as root;
        # the probe itself must observe the same permissions as the action.
        # Transfer directory access last because detached exec can return before
        # setup ends; until then only root can observe the ready marker.
        if request(
            [
                *docker,
                "exec",
                "-d",
                "-u",
                "0",
                name,
                "/bin/bash",
                "-c",
                CONTAINER_INPUT_PROBE_SETUP_SCRIPT,
                "_",
                container_dir,
                user or "0:0",
            ]
        ).returncode:
            return None
        budget = max(0.001, deadline - time.monotonic())
        if request(
            [
                *docker,
                "exec",
                "-d",
                name,
                "/bin/bash",
                "-c",
                CONTAINER_INPUT_PROBE_SCRIPT,
                "_",
                container_dir,
                str(budget),
                str(len(paths)),
            ]
        ).returncode:
            return None
        while True:
            copied = request([*docker, "cp", f"{name}:{container_dir}/result", "-"])
            if copied.returncode == 0:
                with tarfile.open(fileobj=io.BytesIO(copied.stdout), mode="r:*") as tar:
                    result = tar.extractfile("result")
                    if result is None:
                        return None
                    lines = result.read().decode("ascii").splitlines()
                if not lines or lines[-1] != f"done {len(paths)}":
                    return None
                indices = {int(line) for line in lines[:-1]}
                return indices if all(0 <= index < len(paths) for index in indices) else None
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                return None
            time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, remaining))
    except (OSError, ValueError, KeyError, tarfile.TarError, subprocess.TimeoutExpired):
        return None
    finally:
        if uploaded and time.monotonic() < deadline:
            try:
                request([*docker, "exec", "-d", "-u", "0", name, "/bin/rm", "-rf", container_dir])
            except (OSError, subprocess.TimeoutExpired):
                pass


def safe_name(value: str) -> str:
    return re.sub(r"[^A-Za-z0-9_.-]", "_", value)


def container_running(docker: Sequence[str], name: str) -> bool:
    result = run(
        [*docker, "inspect", "-f", "{{.State.Running}}", name],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
    )
    return result.returncode == 0 and result.stdout.strip() == "true"


def container_exists(docker: Sequence[str], name: str) -> bool:
    return (
        run(
            [*docker, "inspect", name], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL
        ).returncode
        == 0
    )


@contextlib.contextmanager
def exclusive_file_lock(
    lock_path: pathlib.Path, *, required: bool = False, blocking: bool = True
) -> Iterator[bool]:
    """Acquire a process lock on Unix and Windows, yielding whether it was acquired."""

    lock_path.parent.mkdir(parents=True, exist_ok=True)
    with lock_path.open("a+b") as lock_file:
        if fcntl is not None:
            try:
                fcntl.flock(lock_file, fcntl.LOCK_EX | (0 if blocking else fcntl.LOCK_NB))
            except OSError as exc:
                if not blocking and exc.errno in {errno.EACCES, errno.EAGAIN}:
                    yield False
                    return
                raise
            try:
                yield True
            finally:
                fcntl.flock(lock_file, fcntl.LOCK_UN)
            return

        if msvcrt is not None:
            lock_file.seek(0, os.SEEK_END)
            if lock_file.tell() == 0:
                lock_file.write(b"\0")
                lock_file.flush()
            lock_file.seek(0)
            lock_mode = getattr(msvcrt, "LK_NBLCK", None)
            if lock_mode is None:
                if not blocking:
                    raise RuntimeError("no nonblocking Windows file locking primitive is available")
                lock_mode = msvcrt.LK_LOCK
            while True:
                try:
                    msvcrt.locking(lock_file.fileno(), lock_mode, 1)
                    break
                except OSError as exc:
                    if exc.errno not in {
                        errno.EACCES,
                        errno.EAGAIN,
                        errno.EDEADLK,
                    } and getattr(exc, "winerror", None) not in {33, 36}:
                        raise
                    if not blocking:
                        yield False
                        return
                    time.sleep(0.1)
            try:
                yield True
            finally:
                lock_file.seek(0)
                msvcrt.locking(lock_file.fileno(), msvcrt.LK_UNLCK, 1)
            return

        if required:
            raise RuntimeError(f"no file locking primitive is available for {lock_path}")
        yield False


def _run_helper_container(
    docker: Sequence[str], image: str, command: Sequence[str], timeout: float = 120.0
) -> tuple[int, str]:
    """Runs a short privileged helper container and returns its exit status and logs.

    The container is started detached and observed through ``docker inspect`` and
    ``docker logs``, which are plain HTTP requests: the attached ``docker run``
    stream is not usable through the TCP relay in front of the WSL Docker Engine.
    """
    name = safe_name(f"mongo_cross_helper_{uuid.uuid4().hex[:12]}")
    deadline = time.monotonic() + timeout
    try:
        started = run(
            [*docker, "run", "-d", "--name", name, "--privileged", "--pid=host", image, *command],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=max(0.001, min(DOCKER_REQUEST_TIMEOUT_SECONDS, timeout)),
        )
        if started.returncode != 0:
            return started.returncode or 125, (
                (started.stderr or "") + (started.stdout or "")
            ).strip()
        while time.monotonic() < deadline:
            inspect = run(
                [*docker, "inspect", "-f", "{{.State.Status}} {{.State.ExitCode}}", name],
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=_request_timeout(deadline),
            )
            fields = (inspect.stdout or "").split()
            if inspect.returncode == 0 and len(fields) == 2 and fields[0] in {"exited", "dead"}:
                try:
                    exit_code = int(fields[1])
                except ValueError:
                    exit_code = 125
                logs = run(
                    [*docker, "logs", name],
                    stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT,
                    timeout=_request_timeout(deadline),
                )
                if logs.returncode:
                    return (
                        125,
                        f"could not retrieve logs from helper container {name}: {logs.stdout}",
                    )
                return exit_code, (logs.stdout or "").strip()
            time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, max(0, deadline - time.monotonic())))
        return 125, f"helper container {name} did not finish within {timeout:g}s"
    except (OSError, subprocess.TimeoutExpired) as exc:
        return 125, f"Docker request for helper container {name} failed: {exc}"
    finally:
        try:
            run(
                [*docker, "rm", "-f", name],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                timeout=ACTION_HEARTBEAT_INTERVAL_SECONDS,
            )
        except (OSError, subprocess.TimeoutExpired):
            pass


def mount_windows_drives_in_docker_vm(
    docker: Sequence[str], image: str, drives: Sequence[str], prefix: str
) -> tuple[bool, str]:
    """Mounts Windows drives inside the WSL distribution that runs the Docker Engine.

    On the Windows CI images the only Linux engine is a dockerd inside a WSL
    distribution registered to another user, reached over TCP. That distribution
    may not have the host drives automounted, and Docker then silently bind-mounts
    empty directories for ``/mnt/<drive>`` sources. ``wsl.exe`` cannot reach the
    distribution from this user, but a privileged container sharing the daemon's
    PID namespace can enter its init mount namespace and mount the drives
    through drvfs exactly as automount would have.
    """
    if not drives:
        return True, "no drives to mount"
    exit_code, logs = _run_helper_container(
        docker,
        image,
        [
            "nsenter",
            "-t",
            "1",
            "-m",
            "--",
            "sh",
            "-c",
            WINDOWS_DRIVE_MOUNT_SCRIPT,
            "mount-windows-drives",
            prefix,
            *drives,
        ],
    )
    ok = exit_code == 0 and "failed" not in logs
    return ok, f"exit {exit_code}\n{logs}"


def action_completion_timeout() -> float:
    value = os.environ.get(ACTION_COMPLETION_TIMEOUT_ENV, "")
    try:
        return float(value) if value else ACTION_COMPLETION_TIMEOUT_DEFAULT_SECONDS
    except ValueError:
        return ACTION_COMPLETION_TIMEOUT_DEFAULT_SECONDS


def _parse_exit_status(contents: bytes) -> int | None:
    """Returns the recorded exit status, or ``None`` while the command is still running."""
    text = contents.decode("utf-8", errors="replace").strip()
    if not text:
        # The shell has created the file but the status has not been flushed yet.
        return None
    try:
        return int(text.split()[0])
    except ValueError:
        return 125


@contextlib.contextmanager
def _action_interrupt_handlers(*, cleanup: bool = False) -> Iterator[None]:
    """Let cancellation unwind into action cleanup instead of killing only the runner."""
    if threading.current_thread() is not threading.main_thread():
        yield
        return

    def interrupt(signum: int, _frame: object) -> None:
        if cleanup:
            # Cleanup must acknowledge termination or wait out the lease before returning.
            return
        if signum == signal.SIGINT:
            raise KeyboardInterrupt
        raise SystemExit(128 + signum)

    previous = {
        signum: signal.signal(signum, interrupt) for signum in (signal.SIGINT, signal.SIGTERM)
    }
    try:
        yield
    finally:
        for signum, handler in previous.items():
            signal.signal(signum, handler)


class _DockerExecNotFound(OSError):
    """Docker no longer has the exec's state."""


class _LocalDockerAPI:
    """Reuse the loopback Engine connection for a Windows action's requests."""

    def __init__(self, connection: http.client.HTTPConnection, name: str):
        self.connection = connection
        self.container = f"/containers/{urllib.parse.quote(name, safe='')}"
        self._write_markers_with_exec = False

    def _connect(self, deadline: float) -> socket.socket:
        connection = self.connection
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise TimeoutError("Docker API connect deadline exceeded")
        # Use the same literal loopback endpoint as the CLI; no DNS or address fallback.
        sock = socket.socket(socket.AF_INET)
        try:
            sock.settimeout(remaining)
            sock.connect(("127.0.0.1", connection.port))
        except BaseException:
            sock.close()
            raise
        connection.sock = sock
        return sock

    def _request(
        self,
        method: str,
        path: str,
        deadline: float,
        body: bytes | None = None,
        content_type: str = "",
    ) -> tuple[int, bytes]:
        connection = self.connection
        deadline = min(deadline, time.monotonic() + ACTION_HEARTBEAT_INTERVAL_SECONDS)
        try:
            sock = connection.sock if connection.sock is not None else self._connect(deadline)
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError("request deadline exceeded")
            sock.settimeout(remaining)

            # The socket timeout limits inactivity. Shutdown also interrupts a response
            # that trickles data, even if HTTPConnection has handed the socket to it.
            def abort() -> None:
                with contextlib.suppress(OSError):
                    sock.shutdown(socket.SHUT_RDWR)

            watchdog = threading.Timer(max(0, deadline - time.monotonic()), abort)
            watchdog.daemon = True
            watchdog.start()
            try:
                if body is None:
                    connection.request(method, path)
                else:
                    connection.request(
                        method, path, body=body, headers={"Content-Type": content_type}
                    )
                with contextlib.closing(connection.getresponse()) as response:
                    result = response.status, response.read()
            finally:
                watchdog.cancel()
                watchdog.join()  # Do not let this watchdog interrupt the next request.
            if time.monotonic() >= deadline:
                raise TimeoutError("request deadline exceeded")
            return result
        except BaseException as exc:
            connection.close()
            if isinstance(exc, (OSError, http.client.HTTPException)):
                detail = "request deadline exceeded" if time.monotonic() >= deadline else str(exc)
                raise OSError(f"Docker API {method} {path} failed: {detail}") from exc
            raise

    @staticmethod
    def _json_object(contents: bytes) -> dict[str, object]:
        try:
            value = json.loads(contents)
            if isinstance(value, dict):
                return value
        except ValueError:
            pass
        raise OSError("Docker API returned an invalid JSON object")

    def pin_container(self, deadline: float) -> None:
        status, contents = self._request("GET", self.container + "/json", deadline)
        if status != 200:
            raise OSError(f"Docker inspect for {self.container} returned {status}")
        identity = self._json_object(contents).get("Id")
        if not isinstance(identity, str) or not identity:
            raise OSError("Docker inspect returned no container ID")
        # A same-name replacement must not receive this action's markers or cleanup.
        self.container = f"/containers/{urllib.parse.quote(identity, safe='')}"

    def container_stopped(self, deadline: float) -> bool:
        status, contents = self._request("GET", self.container + "/json", deadline)
        if status == 404:
            return True
        if status != 200:
            raise OSError(f"Docker inspect for {self.container} returned {status}")
        state = self._json_object(contents).get("State")
        return isinstance(state, dict) and state.get("Running") is False

    def _post(
        self,
        path: str,
        data: dict[str, object],
        expected_status: int,
        deadline: float,
        *,
        starting_exec: str | None = None,
    ) -> bytes:
        body = json.dumps(data).encode("utf-8")
        while True:
            try:
                status, contents = self._request("POST", path, deadline, body, "application/json")
            except OSError as exc:
                failure = exc
            else:
                if status == expected_status:
                    return contents
                failure = OSError(
                    f"Docker API POST {path} returned {status}: "
                    f"{contents[:400].decode('utf-8', errors='replace').strip()}"
                )
                if status == 409 and starting_exec is not None:
                    # These are Docker's per-exec conflicts. Other 409s describe
                    # container state and do not establish that this exec started.
                    try:
                        message = self._json_object(contents).get("message")
                    except OSError:
                        message = None
                    if message in (
                        f"Error: Exec command {starting_exec} is already running",
                        f"Error: Exec command {starting_exec} has already run",
                    ):
                        return b""
                    raise failure
                elif status not in {502, 503, 504}:
                    raise failure
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise failure
            time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, remaining))

    def create_exec(
        self,
        cwd: pathlib.PurePosixPath,
        command: Sequence[str],
        environment: Sequence[str],
        deadline: float,
    ) -> str:
        contents = self._post(
            self.container + "/exec",
            {"Cmd": list(command), "Env": list(environment), "WorkingDir": cwd.as_posix()},
            201,
            deadline,
        )
        exec_id = self._json_object(contents).get("Id")
        if not isinstance(exec_id, str) or not exec_id:
            raise OSError("Docker API returned no exec ID")
        return urllib.parse.quote(exec_id, safe="")

    def start_exec(self, exec_id: str, deadline: float) -> None:
        path = f"/exec/{exec_id}"
        self._post(
            path + "/start",
            {"Detach": True, "Tty": False},
            200,
            deadline,
            starting_exec=urllib.parse.unquote(exec_id),
        )

    def exec_exit_code(self, exec_id: str, deadline: float) -> int | None:
        status, contents = self._request("GET", f"/exec/{exec_id}/json", deadline)
        if status == 404:
            raise _DockerExecNotFound(f"Docker no longer knows exec {exec_id}")
        if status != 200:
            raise OSError(f"Docker exec inspect for {exec_id} returned {status}")
        state = self._json_object(contents)
        code = state.get("ExitCode")
        # Only inspect execs that Docker confirmed had started. Some engines
        # report a zero exit code even for a newly created exec.
        return code if state.get("Running") is False and type(code) is int else None

    def _archive_path(self, path: pathlib.PurePosixPath) -> str:
        return self.container + "/archive?" + urllib.parse.urlencode({"path": path.as_posix()})

    def read_archive(self, path: pathlib.PurePosixPath, deadline: float) -> bytes:
        status, contents = self._request("GET", self._archive_path(path), deadline)
        if status == 404:
            raise FileNotFoundError(f"Docker archive is not ready: {path}")
        if status != 200:
            raise OSError(f"Docker archive request for {path} returned {status}")
        return contents

    def write_action_marker(
        self, path: pathlib.PurePosixPath, marker: bytes, deadline: float
    ) -> bool:
        if not self._write_markers_with_exec:
            try:
                status, _ = self._request(
                    "PUT",
                    self._archive_path(path.parent),
                    deadline,
                    _action_marker_archive(path, marker),
                    "application/x-tar",
                )
                if status == 200:
                    return True
            except OSError:
                pass
            # Archive requests can stall even when the Engine can still run execs.
            # Avoid the stalled endpoint for the rest of this action, including cancellation.
            self._write_markers_with_exec = True
        exec_id = self.create_exec(
            pathlib.PurePosixPath("/"),
            [
                "/bin/sh",
                "-c",
                '/bin/mkdir -p -- "${1%/*}" || exit; '
                'temporary=$(/usr/bin/mktemp -- "$1.XXXXXXXX") || exit; '
                """trap '/bin/rm -f -- "$temporary"' EXIT; """
                'printf "%s" "$2" >"$temporary" && /bin/mv -f -- "$temporary" "$1"',
                "action-marker",
                path.as_posix(),
                marker.decode("ascii"),
            ],
            [],
            deadline,
        )
        self.start_exec(exec_id, deadline)
        # Acknowledging the detached launch is not enough to extend the lease.
        # Wait for the marker write to finish; this exec never runs the tool.
        while time.monotonic() < deadline:
            try:
                code = self.exec_exit_code(exec_id, deadline)
            except _DockerExecNotFound:
                return False
            if code is not None:
                return code == 0
            time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, max(0, deadline - time.monotonic())))
        return False


def _action_marker_archive(path: pathlib.PurePosixPath, marker: bytes) -> bytes:
    archive = io.BytesIO()
    with tarfile.open(fileobj=archive, mode="w") as tar:
        member = tarfile.TarInfo(path.name)
        # docker cp creates root-owned files; the action supervisor must read it.
        member.mode = 0o644
        member.size = len(marker)
        tar.addfile(member, io.BytesIO(marker))
    return archive.getvalue()


def _write_container_action_state(
    docker: Sequence[str],
    name: str,
    container_file: pathlib.PurePosixPath,
    deadline: float,
    api: _LocalDockerAPI | None = None,
) -> bool:
    """Publish a fresh lease or cancellation marker without a host disk write."""
    # Host writes can stall beyond the lease while Windows/WSL builds saturate
    # the shared disk. Stream the tiny marker from memory, like the input probe.
    marker = (uuid.uuid4().hex + "\n").encode()
    if api is not None:
        return api.write_action_marker(container_file, marker, deadline)
    if time.monotonic() >= deadline:
        raise subprocess.TimeoutExpired("Docker action marker upload", 0)
    result = run(
        [*docker, "cp", "-", f"{name}:{container_file.parent.as_posix()}"],
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
        timeout=_request_timeout(deadline),
        input=_action_marker_archive(container_file, marker),
        text=False,
    )
    return result.returncode == 0


@_action_interrupt_handlers(cleanup=True)
def _cancel_container_action(
    docker: Sequence[str],
    name: str,
    container_log: pathlib.PurePosixPath,
    api: _LocalDockerAPI | None = None,
    exec_id: str | None = None,
) -> bool:
    """Cancel the tool and return whether it stopped; never kill a shared container."""
    cancel_file = pathlib.PurePosixPath(str(container_log) + ACTION_CANCEL_SUFFIX)
    exit_file = pathlib.PurePosixPath(str(container_log) + ACTION_EXIT_FILE_SUFFIX)
    # Give a running supervisor time to expire its lease even if Docker loses contact.
    deadline = time.monotonic() + ACTION_LEASE_SECONDS + ACTION_TERMINATION_GRACE_SECONDS + 2
    published = False
    failure = "Docker did not confirm the marker write"
    while time.monotonic() < deadline:
        if not published:
            # Leave time for another attempt if an archive write or marker exec stalls.
            attempt_deadline = min(
                deadline, time.monotonic() + 2 * ACTION_HEARTBEAT_INTERVAL_SECONDS
            )
            try:
                published = _write_container_action_state(
                    docker, name, cancel_file, attempt_deadline, api
                )
            except (OSError, subprocess.TimeoutExpired) as exc:
                failure = str(exc)
        try:
            if _action_exit_code(docker, name, exit_file, deadline, api, exec_id) is not None:
                return True
        except _DockerExecNotFound:
            exec_id = None  # The supervisor's sidecar may still be available.
        except (OSError, subprocess.TimeoutExpired):
            pass
        time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, max(0, deadline - time.monotonic())))
    if not published:
        print(
            f"WARNING: could not publish cancellation of {container_log}: {failure}",
            file=sys.stderr,
        )
    print(f"WARNING: could not confirm termination of {container_log}", file=sys.stderr)
    return False


def run_container_command(
    docker: Sequence[str],
    name: str,
    container_cwd: pathlib.PurePosixPath,
    env_args: Sequence[str],
    command: Sequence[str],
    timeout: float | None = None,
    *,
    action_engine_address: tuple[str, int] | None = None,
    action_environment: Mapping[str, str] | None = None,
) -> tuple[int, str, list[str]]:
    """Run an owned container action, cleaning it up when the host runner is interrupted."""
    with _action_interrupt_handlers(), contextlib.ExitStack() as resources:
        api = None
        if action_engine_address is not None:
            if env_args:
                raise ValueError("use action_environment for Docker API actions")
            if action_engine_address[0] != "127.0.0.1":
                raise ValueError("Docker API actions require a literal IPv4 loopback endpoint")
            connection = http.client.HTTPConnection(*action_engine_address)
            resources.callback(connection.close)
            api = _LocalDockerAPI(connection, name)
        return _run_container_command_impl(
            docker, name, container_cwd, env_args, command, timeout, api, action_environment
        )


def _run_container_command_impl(
    docker: Sequence[str],
    name: str,
    container_cwd: pathlib.PurePosixPath,
    env_args: Sequence[str],
    command: Sequence[str],
    timeout: float | None,
    api: _LocalDockerAPI | None,
    action_environment: Mapping[str, str] | None,
) -> tuple[int, str, list[str]]:
    """Runs ``command`` in the action container without relying on the exec stream.

    Returns the command's exit status, its combined output, and the ``docker``
    command line that launched it. The exit status is 125 when the exec could not
    be created or when the command did not report completion within the timeout.
    """
    identity = f"{os.getpid()}-{uuid.uuid4().hex}"
    container_log = CONTAINER_ACTION_STATE_DIR / f"{identity}.log"
    container_exit_file = container_log.with_name(container_log.name + ACTION_EXIT_FILE_SUFFIX)
    capture_environment, capture_command = _action_output_capture(container_log, command)
    launch = [
        *docker,
        "exec",
        "-d",
        "-w",
        container_cwd.as_posix(),
        *env_args,
        *capture_environment,
        name,
        *capture_command,
    ]
    launched = False
    completed = False
    preserve_log = False
    timeout = timeout if timeout is not None else action_completion_timeout()
    deadline = time.monotonic() + timeout
    exec_id: str | None = None
    confirmed_exec_id: str | None = None
    try:
        if api is not None:
            launch = ["Docker API", "exec", name, "-w", container_cwd.as_posix(), *command]
            variables = dict(action_environment or {})
            variables[ACTION_OUTPUT_LOG_ENV] = container_log.as_posix()
            create_deadline = min(deadline, time.monotonic() + DOCKER_REQUEST_TIMEOUT_SECONDS)
            api.pin_container(create_deadline)
            exec_id = api.create_exec(
                container_cwd,
                capture_command,
                [f"{key}={value}" for key, value in variables.items()],
                create_deadline,
            )
        launch_started = time.monotonic()
        # Reserve time to renew the earliest possible supervisor lease, including
        # when Docker started the detached exec before reporting success.
        launch_deadline = min(
            deadline,
            launch_started + ACTION_LEASE_SECONDS - 2 * ACTION_HEARTBEAT_INTERVAL_SECONDS,
        )
        launched = True
        if api is not None:
            api.start_exec(exec_id, launch_deadline)
            confirmed_exec_id = exec_id
        else:
            # A new CLI launch would create a second exec if the first reply was lost.
            started = run(
                launch,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                timeout=max(0.001, launch_deadline - launch_started),
            )
            if started.returncode != 0:
                detail = ((started.stderr or "") + (started.stdout or "")).strip()
                return (
                    started.returncode or 125,
                    f"docker exec could not start {command[0]} in the container: "
                    f"{detail or '<no detail>'}",
                    launch,
                )

        container_state = None
        polls = 0
        next_heartbeat = launch_started + ACTION_HEARTBEAT_INTERVAL_SECONDS
        # Retry transient Docker requests while the supervisor's lease is live.
        # Leave one request interval to cancel before it can expire. A failed
        # heartbeat never extends this deadline.
        lease_deadline = min(
            deadline, launch_started + ACTION_LEASE_SECONDS - ACTION_HEARTBEAT_INTERVAL_SECONDS
        )
        while True:
            if time.monotonic() >= deadline:
                preserve_log = not _cancel_container_action(
                    docker, name, container_log, api, confirmed_exec_id
                )
                completed = True
                try:
                    output = _collect_action_output(docker, name, container_log, api)
                except OSError as exc:
                    preserve_log = True
                    output = f"could not retrieve action output: {exc}; log retained at {name}:{container_log}"
                return (
                    125,
                    output.rstrip()
                    + f"\n{command[0]} did not report completion within {timeout:g}s",
                    launch,
                )
            try:
                if time.monotonic() >= lease_deadline:
                    raise subprocess.TimeoutExpired(
                        "Docker action lease renewal", ACTION_LEASE_SECONDS
                    )
                # Renew before polling so a slow exit/inspect request cannot
                # repeatedly defer the heartbeat.
                if time.monotonic() >= next_heartbeat:
                    renewal_started = time.monotonic()
                    renewed = _write_container_action_state(
                        docker,
                        name,
                        pathlib.PurePosixPath(str(container_log) + ACTION_HEARTBEAT_SUFFIX),
                        lease_deadline,
                        api,
                    )
                    if renewed and time.monotonic() < lease_deadline:
                        next_heartbeat = time.monotonic() + ACTION_HEARTBEAT_INTERVAL_SECONDS
                        lease_deadline = min(
                            deadline,
                            renewal_started
                            + ACTION_LEASE_SECONDS
                            - ACTION_HEARTBEAT_INTERVAL_SECONDS,
                        )
                if api is None and polls % CONTAINER_IDENTITY_CHECK_INTERVAL_POLLS == 0:
                    current_state = _container_state(docker, name, lease_deadline)
                    if current_state is None:
                        raise OSError(f"the action container {name} could not be inspected")
                    failure = None
                    if not current_state.running:
                        failure = "stopped"
                    elif container_state is not None:
                        if current_state.identity != container_state.identity:
                            failure = "was replaced"
                        elif current_state.started_at != container_state.started_at:
                            failure = "restarted"
                    if failure is not None:
                        completed = True
                        return (
                            125,
                            f"the action container {name} {failure} while {command[0]} was running; retry the action",
                            launch,
                        )
                    container_state = current_state
                polls += 1
                try:
                    exit_code = _action_exit_code(
                        docker, name, container_exit_file, lease_deadline, api, confirmed_exec_id
                    )
                except _DockerExecNotFound:
                    assert api is not None
                    # Never renew a lost exec. Read the exit file only from the pinned
                    # container, and use it for cancellation if that container is still up.
                    confirmed_exec_id = None
                    exit_code = None
                    with contextlib.suppress(OSError):
                        exit_code = _action_exit_code(
                            docker, name, container_exit_file, lease_deadline, api, None
                        )
                    if exit_code is None:
                        with contextlib.suppress(OSError):
                            completed = api.container_stopped(lease_deadline)
                        raise
                if exit_code is not None:
                    completed = True
                    break
            except _DockerExecNotFound:
                raise
            except (OSError, subprocess.TimeoutExpired):
                if time.monotonic() >= lease_deadline:
                    raise
            time.sleep(ACTION_COMPLETION_POLL_SECONDS)

        try:
            output = _collect_action_output(docker, name, container_log, api)
        except OSError as exc:
            preserve_log = True
            return (
                125,
                f"could not retrieve action output (tool exited {exit_code}): {exc}; log retained at {name}:{container_log}",
                launch,
            )
        return exit_code, output, launch
    except (OSError, subprocess.TimeoutExpired) as exc:
        preserve_log = True
        if isinstance(exc, _DockerExecNotFound):
            return 125, f"{exc}; retry the action for {command[0]}", launch
        return (
            125,
            f"Docker request for {command[0]} failed: {exc}; log retained at {name}:{container_log}",
            launch,
        )
    finally:
        with _action_interrupt_handlers(cleanup=True):
            if launched and not completed:
                # A delayed /start can still reach the supervisor after the lease
                # wait. Keep its cancellation marker unless termination is known.
                stopped = _cancel_container_action(
                    docker, name, container_log, api, confirmed_exec_id
                )
                preserve_log = preserve_log or not stopped
            if launched and not preserve_log:
                cleanup = [
                    "/bin/rm",
                    "-f",
                    str(container_log),
                    str(container_exit_file),
                    str(container_log) + ACTION_HEARTBEAT_SUFFIX,
                    str(container_log) + ACTION_CANCEL_SUFFIX,
                ]
                try:
                    if api is not None:
                        cleanup_deadline = time.monotonic() + ACTION_HEARTBEAT_INTERVAL_SECONDS
                        cleanup_id = api.create_exec(
                            pathlib.PurePosixPath("/"), cleanup, [], cleanup_deadline
                        )
                        api.start_exec(cleanup_id, cleanup_deadline)
                    else:
                        run(
                            [*docker, "exec", "-d", name, *cleanup],
                            stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL,
                            timeout=ACTION_HEARTBEAT_INTERVAL_SECONDS,
                        )
                except (OSError, subprocess.TimeoutExpired):
                    pass


@dataclasses.dataclass(frozen=True)
class _ContainerState:
    identity: str
    running: bool
    started_at: str


def _container_state(docker: Sequence[str], name: str, deadline: float) -> _ContainerState | None:
    """Inspect identity and lifetime together; restarting preserves a container's ID."""
    result = run(
        [*docker, "inspect", "-f", "{{.Id}} {{.State.Running}} {{.State.StartedAt}}", name],
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        timeout=_request_timeout(deadline),
    )
    if result.returncode != 0:
        return None
    fields = (result.stdout or "").split()
    if len(fields) != 3 or fields[1] not in {"true", "false"}:
        return None
    return _ContainerState(fields[0], fields[1] == "true", fields[2])


def _read_container_file(
    docker: Sequence[str],
    name: str,
    container_path: pathlib.PurePosixPath,
    deadline: float,
    api: _LocalDockerAPI | None = None,
) -> bytes:
    """Read one regular file through Docker's archive stream, without host disk writes."""
    if api is None:
        result = run(
            [*docker, "cp", f"{name}:{container_path.as_posix()}", "-"],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=_request_timeout(deadline),
            text=False,
        )
        if result.returncode != 0:
            detail = result.stderr or b""
            if isinstance(detail, bytes):
                detail = detail.decode("utf-8", errors="replace")
            detail = detail.strip()
            raise OSError(f"docker cp exited {result.returncode}: {detail or '<no detail>'}")
        archive = result.stdout
    else:
        archive = api.read_archive(container_path, deadline)
    try:
        with tarfile.open(fileobj=io.BytesIO(archive), mode="r:*") as tar:
            member = tar.getmember(container_path.name)
            if not member.isfile():
                raise OSError(f"Docker returned a non-regular file for {container_path}")
            contents = tar.extractfile(member)
            if contents is None:
                raise OSError(f"Docker returned no contents for {container_path}")
            return contents.read()
    except (KeyError, ValueError, tarfile.TarError) as exc:
        raise OSError(f"invalid Docker archive for {container_path}: {exc}") from exc


def _action_exit_code(
    docker: Sequence[str],
    name: str,
    exit_file: pathlib.PurePosixPath,
    deadline: float,
    api: _LocalDockerAPI | None,
    exec_id: str | None,
) -> int | None:
    # Use the supervisor's status file when Docker has not confirmed that this
    # exec started; inspecting an unstarted exec can report a misleading zero.
    if api is not None and exec_id is not None:
        return api.exec_exit_code(exec_id, deadline)
    return _parse_exit_status(_read_container_file(docker, name, exit_file, deadline, api))


def _collect_action_output(
    docker: Sequence[str],
    name: str,
    container_log: pathlib.PurePosixPath,
    api: _LocalDockerAPI | None = None,
) -> str:
    """Retry failed log requests; an empty log is different from a failed copy."""
    deadline = time.monotonic() + ACTION_LOG_TIMEOUT_SECONDS
    while True:
        try:
            return _read_container_file(docker, name, container_log, deadline, api).decode(
                "utf-8", errors="replace"
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            last_error = exc
        remaining = deadline - time.monotonic()
        if remaining <= 0:
            raise OSError(
                f"log retrieval failed after {ACTION_LOG_TIMEOUT_SECONDS:g}s: {last_error}"
            )
        time.sleep(min(ACTION_COMPLETION_POLL_SECONDS, remaining))


def _action_output_capture(
    log_file: pathlib.PurePosixPath, command: Sequence[str]
) -> tuple[list[str], list[str]]:
    """Returns the exec environment and command that redirect output to ``log_file``."""
    return (
        ["-e", f"{ACTION_OUTPUT_LOG_ENV}={log_file.as_posix()}"],
        # Absolute: the exec environment may carry the action's PATH, which only lists
        # toolchain directories, and the container runtime resolves the command with it.
        ["/bin/bash", "-c", ACTION_OUTPUT_CAPTURE_SCRIPT, *command],
    )


def _read_and_remove_output_log(log_file: pathlib.Path) -> str | None:
    """Returns the redirected output, or ``None`` when the container never wrote it."""
    try:
        content = log_file.read_text(encoding="utf-8", errors="replace")
    except FileNotFoundError:
        return None
    except OSError as exc:
        return f"<could not read {log_file}: {exc}>"
    try:
        log_file.unlink()
    except (OSError, subprocess.TimeoutExpired):
        pass
    return content
