#!/usr/bin/env python3
"""Prepare an isolated rootless Podman context for package tests."""

from __future__ import annotations

import json
import os
import pathlib
import platform
import re
import shutil
import stat
import subprocess
import sys
import uuid
from collections.abc import Callable, Mapping, Sequence

Runner = Callable[..., subprocess.CompletedProcess[str]]
_COMMAND_TIMEOUT_SECONDS = 60
_PODMAN_CONFIG_ENV = "CONTAINERS_CONF"
_PODMAN_AUTH_FILE_ENV = "REGISTRY_AUTH_FILE"
_PODMAN_TASK_ID_ENV = "MONGO_PODMAN_TASK_ID"
_PODMAN_RUNTIME_DIR_PREFIX = "mongo-linux-podman-runtime-"
_PODMAN_STORAGE_DIR_PREFIX = "mongo-linux-podman-storage-"


def _run(argv: Sequence[str], **kwargs) -> subprocess.CompletedProcess[str]:
    return subprocess.run(list(argv), check=False, text=True, **kwargs)


_PODMAN_RECOVERY_MARKERS = (
    "invalid internal status",
    "conmon exited prematurely",
    "overlay",
    "mount",
    "permission denied",
)


def _podman_task_root(env: Mapping[str, str], runtime_root: pathlib.Path | None) -> pathlib.Path:
    root = pathlib.Path("/tmp") if runtime_root is None else runtime_root
    task_id = env.get(_PODMAN_TASK_ID_ENV, "")
    if task_id:
        safe_task_id = re.sub(r"[^A-Za-z0-9_.-]", "_", task_id)
        root /= f"mongo-linux-podman-task-{safe_task_id}"
    return root


def _ensure_owned_directory(path: pathlib.Path, uid: int) -> None:
    path.mkdir(mode=0o700, parents=True, exist_ok=True)
    metadata = path.lstat()
    if not stat.S_ISDIR(metadata.st_mode) or (
        platform.system() == "Linux" and metadata.st_uid != uid
    ):
        raise OSError(f"Podman directory is not a directory owned by uid {uid}: {path}")
    path.chmod(0o700)


def _podman_storage_config(runtime_dir: pathlib.Path, uid: int) -> pathlib.Path:
    storage_dir = runtime_dir.parent / f"{_PODMAN_STORAGE_DIR_PREFIX}{uid}"
    graph_root = storage_dir / "graphroot"
    run_root = storage_dir / "runroot"
    _ensure_owned_directory(storage_dir, uid)
    _ensure_owned_directory(graph_root, uid)
    _ensure_owned_directory(run_root, uid)

    config_path = storage_dir / "storage.conf"
    content = "\n".join(
        [
            "[storage]",
            'driver = "overlay"',
            f"graphroot = {json.dumps(str(graph_root))}",
            f"runroot = {json.dumps(str(run_root))}",
            f"rootless_storage_path = {json.dumps(str(graph_root))}",
            "",
        ]
    )
    mount_program = shutil.which("fuse-overlayfs")
    if mount_program:
        content += "\n".join(
            [
                "[storage.options.overlay]",
                f"mount_program = {json.dumps(mount_program)}",
                "",
            ]
        )
    try:
        metadata = config_path.lstat()
    except FileNotFoundError:
        metadata = None
    if metadata is not None:
        if not stat.S_ISREG(metadata.st_mode) or (
            platform.system() == "Linux" and metadata.st_uid != uid
        ):
            raise OSError(
                "Podman storage configuration is not a file owned by " f"uid {uid}: {config_path}"
            )
        if config_path.read_text(encoding="utf-8") == content:
            config_path.chmod(0o600)
            return config_path

    temporary_path = config_path.with_name(f".{config_path.name}.{os.getpid()}.{uuid.uuid4().hex}")
    try:
        temporary_path.write_text(content, encoding="utf-8")
        temporary_path.chmod(0o600)
        temporary_path.replace(config_path)
    finally:
        temporary_path.unlink(missing_ok=True)
    return config_path


def _podman_containers_config(runtime_dir: pathlib.Path, uid: int) -> pathlib.Path:
    """Configure task-scoped rootless Podman for hosts without a user systemd session.

    Evergreen tasks do not normally have a systemd user session.  Podman otherwise
    probes the systemd cgroup manager on every invocation, emits a fallback warning,
    and then uses cgroupfs anyway.  The task runtime is ephemeral and does not need
    systemd delegation, so make the effective fallback explicit.
    """

    config_path = runtime_dir / "containers.conf"
    content = '[engine]\ncgroup_manager = "cgroupfs"\n'
    try:
        metadata = config_path.lstat()
    except FileNotFoundError:
        metadata = None
    if metadata is not None:
        if not stat.S_ISREG(metadata.st_mode) or (
            platform.system() == "Linux" and metadata.st_uid != uid
        ):
            raise OSError(
                "Podman configuration is not a file owned by " f"uid {uid}: {config_path}"
            )
        if config_path.read_text(encoding="utf-8") == content:
            config_path.chmod(0o600)
            return config_path

    temporary_path = config_path.with_name(f".{config_path.name}.{os.getpid()}.{uuid.uuid4().hex}")
    try:
        temporary_path.write_text(content, encoding="utf-8")
        temporary_path.chmod(0o600)
        temporary_path.replace(config_path)
    finally:
        temporary_path.unlink(missing_ok=True)
    return config_path


def _podman_auth_file(env: Mapping[str, str]) -> pathlib.Path | None:
    """Locate host registry credentials before task-scoping ``XDG_RUNTIME_DIR``."""

    explicit = env.get(_PODMAN_AUTH_FILE_ENV)
    if explicit:
        return pathlib.Path(explicit) if pathlib.Path(explicit).is_file() else None

    candidates: list[pathlib.Path] = []
    if env.get("XDG_RUNTIME_DIR"):
        candidates.append(pathlib.Path(env["XDG_RUNTIME_DIR"]) / "containers" / "auth.json")
    if env.get("XDG_CONFIG_HOME"):
        candidates.append(pathlib.Path(env["XDG_CONFIG_HOME"]) / "containers" / "auth.json")
    if env.get("DOCKER_CONFIG"):
        candidates.append(pathlib.Path(env["DOCKER_CONFIG"]) / "config.json")
    if env.get("HOME"):
        home = pathlib.Path(env["HOME"])
        candidates.extend(
            [home / ".config" / "containers" / "auth.json", home / ".docker" / "config.json"]
        )

    for candidate in candidates:
        if candidate.is_file():
            return candidate
    return None


def _podman_runtime_env(
    env: Mapping[str, str],
    *,
    uid: int,
    runtime_root: pathlib.Path | None,
) -> dict[str, str]:
    task_root = _podman_task_root(env, runtime_root)
    runtime_dir = task_root / f"{_PODMAN_RUNTIME_DIR_PREFIX}{uid}"
    _ensure_owned_directory(runtime_dir, uid)
    storage_config = _podman_storage_config(runtime_dir, uid)
    containers_config = env.get(_PODMAN_CONFIG_ENV) or str(
        _podman_containers_config(runtime_dir, uid)
    )

    runtime_env = dict(env)
    # Recovery must use the local task storage even on hosts configured for remote Podman.
    for name in (
        "CONTAINER_HOST",
        "CONTAINER_CONNECTION",
        "CONTAINERS_CONF_OVERRIDE",
        "CONTAINERS_CONF_MODULES",
        "PODMAN_CONNECTIONS_CONF",
    ):
        runtime_env.pop(name, None)
    runtime_env.update(
        {
            "CONTAINERS_STORAGE_CONF": str(storage_config),
            "XDG_RUNTIME_DIR": str(runtime_dir),
            "TMPDIR": str(runtime_dir),
            "TMP": str(runtime_dir),
            "TEMP": str(runtime_dir),
            _PODMAN_CONFIG_ENV: containers_config,
        }
    )
    auth_file = _podman_auth_file(env)
    if auth_file is not None:
        runtime_env[_PODMAN_AUTH_FILE_ENV] = str(auth_file)
    return runtime_env


def _emit(result: subprocess.CompletedProcess[str]) -> None:
    if result.stdout:
        sys.stdout.write(result.stdout)
    if result.stderr:
        sys.stderr.write(result.stderr)


def _podman_task_overlay(task_root: pathlib.Path, uid: int) -> pathlib.Path:
    # Rootless Podman mounts container writable layers below
    # ``overlay-containers/<id>/userdata/overlay``.  Unmount that parent rather
    # than ``graphroot/overlay`` (which is only the layer store and misses the
    # mount that Podman itself fails to clean up).
    return task_root / f"{_PODMAN_STORAGE_DIR_PREFIX}{uid}" / "graphroot" / "overlay-containers"


def _podman_result_detail(result: subprocess.CompletedProcess[str]) -> str:
    return (result.stderr or result.stdout or "").strip()


def _podman_failure_needs_mount_recovery(result: subprocess.CompletedProcess[str]) -> bool:
    # A negative return code means the Podman process was terminated by a signal
    # (the observed conmon/podman panic is SIGABRT, -6).  There is no useful
    # stderr in that case, but the task-scoped overlay still needs unmounting.
    if result.returncode < 0:
        return True
    detail = _podman_result_detail(result).casefold()
    return any(marker in detail for marker in _PODMAN_RECOVERY_MARKERS)


def _unmount_task_overlay(
    task_root: pathlib.Path,
    uid: int,
    runtime_env: Mapping[str, str],
    *,
    runner: Runner,
    force: bool = False,
) -> bool:
    """Best-effort unmount of this task's rootless overlay storage.

    Podman can leave a FUSE overlay mounted after conmon aborts.  Removing the
    task directory or running ``podman system reset`` then reports EPERM.  The
    path is derived solely from the task-scoped storage root; no shared Podman
    storage is ever passed to ``umount``.
    """

    overlay = _podman_task_overlay(task_root, uid)
    if not force and not overlay.exists():
        return True

    command = ["podman", "unshare", "umount", "-R", "-l", str(overlay)]
    try:
        result = runner(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=runtime_env,
            timeout=_COMMAND_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f"WARNING: Podman overlay unmount failed: {exc}", file=sys.stderr)
        return False

    # ``umount`` returns non-zero when no mount exists.  That is harmless during
    # best-effort teardown; retain diagnostics only for an actual failure.
    if result.returncode != 0 and _podman_result_detail(result):
        print(
            "WARNING: Podman overlay unmount exited with "
            f"{result.returncode}: {_podman_result_detail(result)}",
            file=sys.stderr,
        )
    return result.returncode == 0


def _emit_podman_failure(command: Sequence[str], result: subprocess.CompletedProcess[str]) -> None:
    """Report a bounded cleanup error without replaying a Podman panic trace."""

    detail = _podman_result_detail(result)
    if result.returncode < 0 or "panic:" in detail.casefold():
        detail = "Podman terminated while cleaning the task runtime"
    elif len(detail) > 1000:
        detail = detail[:500] + " ... " + detail[-500:]
    suffix = f": {detail}" if detail else ""
    print(
        f"WARNING: Podman cleanup command exited with {result.returncode}: "
        f"{' '.join(command)}{suffix}",
        file=sys.stderr,
    )


def _prepare_podman(
    env: Mapping[str, str] | None = None,
    *,
    runner: Runner = _run,
    uid: int | None = None,
    runtime_root: pathlib.Path | None = None,
) -> int:
    current_env = dict(env or os.environ)
    podman_uid = os.getuid() if uid is None else uid
    runtime_env = _podman_runtime_env(current_env, uid=podman_uid, runtime_root=runtime_root)
    print(f"Preparing Podman for package tests for uid {podman_uid}.")
    print(f"Using task-scoped Podman storage: {runtime_env['CONTAINERS_STORAGE_CONF']}.")

    try:
        linger = runner(
            ["sudo", "loginctl", "enable-linger", str(podman_uid)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            timeout=_COMMAND_TIMEOUT_SECONDS,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        print(f"WARNING: Could not enable systemd user lingering: {exc}", file=sys.stderr)
        linger = None
    if linger is not None:
        _emit(linger)
    if linger is None or linger.returncode != 0:
        print(
            "WARNING: Could not enable systemd user lingering; continuing with Podman cleanup.",
            file=sys.stderr,
        )

    for command in (
        ["podman", "system", "migrate"],
        ["podman", "rm", "--all", "--force"],
        ["podman", "system", "reset", "--force"],
        ["podman", "info"],
    ):
        try:
            result = runner(
                command,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                env=runtime_env,
                timeout=_COMMAND_TIMEOUT_SECONDS,
            )
        except (OSError, subprocess.TimeoutExpired) as exc:
            print(f"WARNING: Podman command failed: {' '.join(command)}: {exc}", file=sys.stderr)
            if command in (
                ["podman", "system", "migrate"],
                ["podman", "rm", "--all", "--force"],
            ):
                continue
            return 1
        if result.returncode == 0:
            _emit(result)
        if result.returncode != 0:
            if _podman_failure_needs_mount_recovery(result):
                _unmount_task_overlay(
                    _podman_task_root(current_env, runtime_root),
                    podman_uid,
                    runtime_env,
                    runner=runner,
                    force=True,
                )
            if command in (
                ["podman", "system", "migrate"],
                ["podman", "rm", "--all", "--force"],
            ):
                _emit_podman_failure(command, result)
                continue
            if command == ["podman", "system", "reset", "--force"]:
                # Reset can race an overlay teardown.  Once the private overlay
                # is detached, one retry is enough to clear the task state.
                try:
                    retry = runner(
                        command,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        env=runtime_env,
                        timeout=_COMMAND_TIMEOUT_SECONDS,
                    )
                except (OSError, subprocess.TimeoutExpired) as exc:
                    print(f"WARNING: Podman reset retry failed: {exc}", file=sys.stderr)
                else:
                    if retry.returncode == 0:
                        _emit(retry)
                        continue
                    _emit_podman_failure(command, retry)
            return result.returncode

    return 0


def prepare_podman_for_package_tests(
    env: Mapping[str, str] | None = None,
    *,
    runner: Runner = _run,
) -> int:
    """Use the shared master preflight in an isolated package-test Podman context."""
    current_env = dict(os.environ if env is None else env)
    if current_env.get("MONGO_PACKAGE_TEST_RUNTIME", "docker") != "podman":
        return 0
    task_id = current_env.get("MONGO_PACKAGE_TEST_TASK_ID")
    state_directory = current_env.get("MONGO_PACKAGE_TEST_STATE_DIR")
    if not task_id or not state_directory:
        raise ValueError("Podman package preparation requires a task ID and state directory")
    state = pathlib.Path(state_directory)
    uid = os.getuid()
    _ensure_owned_directory(state, uid)
    current_env[_PODMAN_TASK_ID_ENV] = task_id
    # Always generate the task's cgroupfs configuration, independently of the host.
    current_env.pop(_PODMAN_CONFIG_ENV, None)
    runtime_env = _podman_runtime_env(current_env, uid=uid, runtime_root=state)
    # Publish the context before recovery starts, so timeout/post teardown can
    # recover a preflight that was killed. These files contain paths, not secrets.
    for name in ("XDG_RUNTIME_DIR", "CONTAINERS_STORAGE_CONF", _PODMAN_CONFIG_ENV):
        (state / name).write_text(runtime_env[name], encoding="utf-8")
    (state / "active").write_text(task_id + "\n", encoding="utf-8")
    return _prepare_podman(runtime_env, runner=runner, uid=uid, runtime_root=state)


if __name__ == "__main__":
    sys.exit(prepare_podman_for_package_tests())
