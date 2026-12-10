import ast
import datetime
import io
import json
import os
import re
import shlex
import shutil
import stat
import subprocess
import sys
import tempfile
import textwrap
import traceback
import unittest
from collections.abc import Sequence
from contextlib import contextmanager, redirect_stdout
from dataclasses import replace
from pathlib import Path
from unittest.mock import MagicMock, call, patch

from buildscripts.copybara import (
    forbidden_text_check,
    generate_evergreen,
    sync_repo_with_copybara,
)
from buildscripts.copybara.path_rules import render_copybara_path_rules_module_from_files

DEFAULT_COMMON_EXCLUDED_PATTERNS = [
    ".agents/**",
    ".claude/**",
    ".copybara_release_fragments/**",
    ".cursor/**",
    ".github/CODEOWNERS",
    ".github/workflows/**",
    "AGENTS.md",
    "CLAUDE.md",
    "buildscripts/copybara/**",
    "buildscripts/modules/**",
    "etc/evergreen_yml_components/**",
    "privmod/**",
    "sbom.private.json",
    "src/mongo/db/modules/**",
    "src/third_party/private/**",
]

# This file is synced, and a synced file may only have a line that starts with one of these markers
# when it is listed in `private_block_files`. The tests build their marker lines from these names,
# so that no line of this file starts with a marker.
PRIVATE_BLOCK_BEGIN = "# BEGIN COPYBARA PRIVATE BLOCK"
PRIVATE_BLOCK_END = "# END COPYBARA PRIVATE BLOCK"

DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES = ("**",)
DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES = tuple(DEFAULT_COMMON_EXCLUDED_PATTERNS)

REPO_COPYBARA_TEMPLATE_PATH = (
    Path(__file__).resolve().parents[2]
    / "buildscripts"
    / "copybara"
    / "copybara_path_rules.bara.sky.template"
)
COPYBARA_EVERGREEN_BUILD_VARIANT_PREFIX = "copybara-"
EVERGREEN_BUILD_VARIANT_ENV_KEYS = (
    "build_variant",
    "EVG_BUILD_VARIANT",
    "EVERGREEN_BUILD_VARIANT",
)
EVERGREEN_EXPANSIONS_PATHS = (Path("../expansions.yml"), Path("expansions.yml"))
GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED: bool | None = None


class CopybaraTestCase(unittest.TestCase):
    """Base class for Copybara unit tests.

    Copybara tests run locally on every supported developer platform, but in
    Evergreen CI they are only exercised by the Linux copybara sync variants
    (see etc/evergreen_yml_components/copybara/copybara.yml), so they must not
    be wired into any other CI build variant.
    """


# Some tests mock os.getcwd and os.chdir; capture the real functions so
# repo_temp_directory always operates on the real working directory.
_REAL_GETCWD = os.getcwd
_REAL_CHDIR = os.chdir


@contextmanager
def repo_temp_directory():
    """Temporary directory that is safe to clean up after git repo tests.

    The git repo tests chdir into repositories created under the temporary
    directory, and Windows cannot delete a directory that is the process
    working directory. Git also marks repository files read-only. Restore the
    working directory and clear read-only bits before removing the tree.
    """
    original_cwd = _REAL_GETCWD()
    tmpdir = tempfile.mkdtemp()
    try:
        yield tmpdir
    finally:
        _REAL_CHDIR(original_cwd)

        def make_writable(function, path, _excinfo):
            if not os.path.isdir(path) or os.path.islink(path):
                os.chmod(path, stat.S_IWRITE)
            function(path)

        shutil.rmtree(tmpdir, onexc=make_writable)


def get_current_evergreen_build_variant() -> str | None:
    for key in EVERGREEN_BUILD_VARIANT_ENV_KEYS:
        if value := os.environ.get(key):
            return value

    for expansions_path in EVERGREEN_EXPANSIONS_PATHS:
        if not expansions_path.is_file():
            continue

        try:
            expansions = sync_repo_with_copybara.read_config_file(expansions_path)
        except Exception:
            continue

        if not isinstance(expansions, dict):
            continue

        build_variant = expansions.get("build_variant")
        if isinstance(build_variant, str) and build_variant:
            return build_variant

    return None


def skip_copybara_project_guard_tests_on_non_copybara_variant() -> bool:
    build_variant = get_current_evergreen_build_variant()
    return build_variant is not None and not build_variant.startswith(
        COPYBARA_EVERGREEN_BUILD_VARIANT_PREFIX
    )


def initialize_git_repo_on_master() -> None:
    sync_repo_with_copybara.run_command("git init")
    sync_repo_with_copybara.run_command("git symbolic-ref HEAD refs/heads/master")


def run_git_probe_command(args: Sequence[str], cwd: Path) -> subprocess.CompletedProcess[str]:
    return subprocess.run(
        ["git", *args],
        cwd=cwd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        check=False,
    )


def check_git_probe_command(args: Sequence[str], cwd: Path) -> None:
    process = run_git_probe_command(args, cwd)
    if process.returncode != 0:
        raise RuntimeError(
            f"Git capability probe failed: {shlex.join(['git', *args])}\n{process.stdout}"
        )


def git_supports_filtered_fetch_into_plain_repo() -> bool:
    global GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED

    if GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED is not None:
        return GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED

    with repo_temp_directory() as tmpdir:
        tmpdir_path = Path(tmpdir)
        source_dir = tmpdir_path / "source"
        fetch_dir = tmpdir_path / "fetch"
        source_dir.mkdir()

        check_git_probe_command(["init"], source_dir)
        check_git_probe_command(["symbolic-ref", "HEAD", "refs/heads/master"], source_dir)
        check_git_probe_command(["config", "--local", "user.email", "test@example.com"], source_dir)
        check_git_probe_command(["config", "--local", "user.name", "Test User"], source_dir)
        check_git_probe_command(["config", "--local", "commit.gpgsign", "false"], source_dir)
        (source_dir / "test.txt").write_text("test")
        check_git_probe_command(["add", "test.txt"], source_dir)
        check_git_probe_command(["commit", "-m", "test commit"], source_dir)
        check_git_probe_command(["init", str(fetch_dir)], tmpdir_path)

        fetch_process = run_git_probe_command(
            [
                "-C",
                str(fetch_dir),
                "fetch",
                "--filter=blob:none",
                str(source_dir),
                "+refs/heads/master:refs/heads/copybara_target_branch_master",
            ],
            tmpdir_path,
        )
        if fetch_process.returncode == 0:
            GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED = True
        elif "extensions.partialClone" in fetch_process.stdout:
            GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED = False
        else:
            raise RuntimeError(
                "Git capability probe failed: "
                "git fetch --filter=blob:none into a plain repository\n"
                f"{fetch_process.stdout}"
            )

    return GIT_FILTERED_FETCH_INTO_PLAIN_REPO_SUPPORTED


def get_repo_base_copybara_config_path(root: Path) -> Path:
    return root / sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH


def get_repo_copybara_path_rules_path(root: Path) -> Path:
    return root / sync_repo_with_copybara.COPYBARA_PATH_RULES_PATH


def get_repo_copybara_path_rules_template_path(root: Path) -> Path:
    return root / sync_repo_with_copybara.COPYBARA_PATH_RULES_TEMPLATE_PATH


def get_repo_copybara_path_rules_module_path(root: Path) -> Path:
    return root / sync_repo_with_copybara.COPYBARA_PATH_RULES_MODULE_PATH


def write_copybara_path_rules(
    path: Path,
    *,
    common_includes: Sequence[str],
    common_excludes: Sequence[str],
) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(
            {
                "common_files_to_include": list(common_includes),
                "common_files_to_exclude": list(common_excludes),
            },
            indent=2,
        )
        + "\n"
    )


def write_copybara_path_rules_module(path: Path, path_rules_path: Path) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        render_copybara_path_rules_module_from_files(
            REPO_COPYBARA_TEMPLATE_PATH,
            path_rules_path,
        )
    )


def make_source_commit(
    sha: str, subject: str | None = None
) -> sync_repo_with_copybara.SourceCommit:
    return sync_repo_with_copybara.SourceCommit(
        sha=sha,
        author="Test User <test@example.com>",
        author_date="2026-05-01T00:00:00+00:00",
        committer_date="2026-05-01T00:00:00+00:00",
        subject=subject or f"Subject for {sha}",
    )


class FakeS3Body:
    def __init__(self, body: str):
        self.body = body

    def read(self) -> bytes:
        return self.body.encode("utf-8")


class FakeS3Client:
    def __init__(self):
        self.objects: dict[tuple[str, str], dict[str, str]] = {}
        self.put_calls: list[dict[str, object]] = []
        self.next_etag = 1

    @staticmethod
    def make_error(code: str, status_code: int):
        return sync_repo_with_copybara.ClientError(
            {
                "Error": {
                    "Code": code,
                    "Message": code,
                },
                "ResponseMetadata": {
                    "HTTPStatusCode": status_code,
                },
            },
            "FakeS3",
        )

    def put_object(self, **kwargs):
        self.put_calls.append(kwargs)
        object_key = (kwargs["Bucket"], kwargs["Key"])
        existing = self.objects.get(object_key)
        if kwargs.get("IfNoneMatch") == "*" and existing is not None:
            raise self.make_error("PreconditionFailed", 412)
        if "IfMatch" in kwargs and (existing is None or existing["etag"] != kwargs["IfMatch"]):
            raise self.make_error("PreconditionFailed", 412)

        body = kwargs["Body"]
        if isinstance(body, bytes):
            body = body.decode("utf-8")
        etag = f'"etag-{self.next_etag}"'
        self.next_etag += 1
        self.objects[object_key] = {
            "body": body,
            "etag": etag,
        }
        return {"ETag": etag}

    def get_object(self, **kwargs):
        object_key = (kwargs["Bucket"], kwargs["Key"])
        existing = self.objects.get(object_key)
        if existing is None:
            raise self.make_error("NoSuchKey", 404)
        return {
            "Body": FakeS3Body(existing["body"]),
            "ETag": existing["etag"],
        }


def write_copybara_path_rules_template(path: Path, template_text: str | None = None) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if template_text is None:
        template_text = REPO_COPYBARA_TEMPLATE_PATH.read_text()
    path.write_text(template_text)


def expected_single_branch_clone_command(
    branch: str, remote_url: str, destination_dir: Path
) -> str:
    return " ".join(
        [
            "git",
            "clone",
            "--filter=blob:none",
            "--no-checkout",
            "--single-branch",
            "-b",
            sync_repo_with_copybara.shell_quote(branch),
            sync_repo_with_copybara.shell_quote(remote_url),
            sync_repo_with_copybara.shell_quote(destination_dir),
        ]
    )


def expected_copybara_config_rev_parse_fragment() -> str:
    quoted_ref = sync_repo_with_copybara.shell_quote(
        sync_repo_with_copybara.COPYBARA_CONFIG_FETCH_REF
    )
    return f"rev-parse {quoted_ref}"


class TestRunCommand(CopybaraTestCase):
    def test_run_command_can_suppress_success_output(self):
        process = MagicMock()
        process.stdout = MagicMock()
        process.communicate.return_value = ("first noisy line\nsecond noisy line\n", None)
        process.returncode = 0

        stdout = io.StringIO()
        with (
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.subprocess.Popen",
                return_value=process,
            ),
            redirect_stdout(stdout),
        ):
            output = sync_repo_with_copybara.run_command("git noisy", log_output=False)

        self.assertEqual(output, "first noisy line\nsecond noisy line\n")
        self.assertIn("git noisy", stdout.getvalue())
        self.assertNotIn("first noisy line", stdout.getvalue())

    def test_run_command_can_suppress_success_command_and_output(self):
        process = MagicMock()
        process.stdout = MagicMock()
        process.communicate.return_value = ("first noisy line\nsecond noisy line\n", None)
        process.returncode = 0

        stdout = io.StringIO()
        with (
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.subprocess.Popen",
                return_value=process,
            ),
            redirect_stdout(stdout),
        ):
            output = sync_repo_with_copybara.run_command(
                "git noisy", log_output=False, log_command=False
            )

        self.assertEqual(output, "first noisy line\nsecond noisy line\n")
        self.assertEqual(stdout.getvalue(), "")

    def test_run_command_prints_suppressed_output_on_failure(self):
        process = MagicMock()
        process.stdout = MagicMock()
        process.communicate.return_value = ("fatal: something broke\n", None)
        process.returncode = 128

        stdout = io.StringIO()
        with (
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.subprocess.Popen",
                return_value=process,
            ),
            redirect_stdout(stdout),
            self.assertRaises(subprocess.CalledProcessError) as raised,
        ):
            sync_repo_with_copybara.run_command("git noisy", log_output=False)

        self.assertIn("fatal: something broke", stdout.getvalue())
        self.assertEqual(raised.exception.output, "fatal: something broke\n")

    def test_run_command_prints_suppressed_command_on_failure(self):
        process = MagicMock()
        process.stdout = MagicMock()
        process.communicate.return_value = ("fatal: something broke\n", None)
        process.returncode = 128

        stdout = io.StringIO()
        with (
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.subprocess.Popen",
                return_value=process,
            ),
            redirect_stdout(stdout),
            self.assertRaises(subprocess.CalledProcessError),
        ):
            sync_repo_with_copybara.run_command("git noisy", log_output=False, log_command=False)

        self.assertIn("git noisy", stdout.getvalue())
        self.assertIn("fatal: something broke", stdout.getvalue())

    def test_run_command_without_stderr_merge_returns_stdout_only(self):
        process = MagicMock()
        process.stdout = MagicMock()
        process.communicate.return_value = ("tracked.txt\0", "warning on stderr\n")
        process.returncode = 0

        with (
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.subprocess.Popen",
                return_value=process,
            ) as mock_popen,
            redirect_stdout(io.StringIO()),
        ):
            output = sync_repo_with_copybara.run_command("git diff -z", merge_stderr=False)

        self.assertEqual(output, "tracked.txt\0")
        mock_popen.assert_called_once()
        self.assertEqual(mock_popen.call_args.kwargs["stderr"], subprocess.PIPE)


class TestSourceCommitParsing(CopybaraTestCase):
    def test_parse_source_commit_log_handles_git_record_newlines(self):
        output = (
            "commit1\0Author One <one@example.com>\0"
            "2026-05-01T00:00:00+00:00\0"
            "2026-05-02T00:00:00+00:00\0Subject one\0\n"
            "commit2\0Author Two <two@example.com>\0"
            "2026-05-01T00:01:00+00:00\0"
            "2026-05-02T00:01:00+00:00\0Subject two\0\n"
        )

        self.assertEqual(
            sync_repo_with_copybara.parse_source_commit_log(output),
            [
                sync_repo_with_copybara.SourceCommit(
                    sha="commit1",
                    author="Author One <one@example.com>",
                    author_date="2026-05-01T00:00:00+00:00",
                    committer_date="2026-05-02T00:00:00+00:00",
                    subject="Subject one",
                ),
                sync_repo_with_copybara.SourceCommit(
                    sha="commit2",
                    author="Author Two <two@example.com>",
                    author_date="2026-05-01T00:01:00+00:00",
                    committer_date="2026-05-02T00:01:00+00:00",
                    subject="Subject two",
                ),
            ],
        )


class TestSourceCommitDelay(CopybaraTestCase):
    def test_filter_source_commits_by_delay_uses_committer_date(self):
        commits = [
            replace(
                make_source_commit("author-old-commit"),
                author_date="2026-07-20T00:00:00+00:00",
                committer_date="2026-07-27T00:00:00+00:00",
            ),
            replace(
                make_source_commit("recent-commit"),
                author_date="2026-07-20T00:00:00+00:00",
                committer_date="2026-07-27T00:00:01+00:00",
            ),
        ]

        eligible_commits = sync_repo_with_copybara.filter_source_commits_by_delay(
            commits,
            now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
        )

        self.assertEqual([commit.sha for commit in eligible_commits], ["author-old-commit"])

    def test_filter_source_commits_by_delay_stops_at_first_delayed_commit(self):
        commits = [
            replace(
                make_source_commit("old-commit"),
                committer_date="2026-07-26T00:00:00+00:00",
            ),
            replace(
                make_source_commit("newer-parent"),
                committer_date="2026-08-02T00:00:00+00:00",
            ),
            replace(
                make_source_commit("older-dated-descendant"),
                committer_date="2026-07-20T00:00:00+00:00",
            ),
        ]

        eligible_commits = sync_repo_with_copybara.filter_source_commits_by_delay(
            commits,
            now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
        )

        self.assertEqual([commit.sha for commit in eligible_commits], ["old-commit"])

    def test_filter_source_commits_by_delay_allows_future_clock_skew_at_limit(self):
        commit = replace(
            make_source_commit("clock-skewed-commit"),
            committer_date="2026-08-04T00:00:00+00:00",
        )

        eligible_commits = sync_repo_with_copybara.filter_source_commits_by_delay(
            [commit],
            now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
        )

        self.assertEqual(eligible_commits, [])

    def test_filter_source_commits_by_delay_rejects_far_future_commit(self):
        commits = [
            replace(
                make_source_commit("recent-commit"),
                committer_date="2026-08-02T00:00:00+00:00",
            ),
            replace(
                make_source_commit("far-future-commit"),
                committer_date="2036-08-03T00:00:00+00:00",
            ),
        ]

        with self.assertRaisesRegex(
            ValueError,
            "far-future-commit.*allowed 24-hour future clock skew",
        ):
            sync_repo_with_copybara.filter_source_commits_by_delay(
                commits,
                now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
            )

    def test_get_source_commits_eligible_for_sync_delays_public_master_only(self):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="master",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_master",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.build_copybara_config("prod", "master"),
        )
        recent_commit = replace(
            make_source_commit("recent-commit"),
            committer_date="2026-08-02T00:00:00+00:00",
        )

        self.assertEqual(
            sync_repo_with_copybara.get_source_commits_eligible_for_sync(
                sync,
                [recent_commit],
                now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
            ),
            [],
        )

        test_sync = replace(
            sync,
            branch="v8.2",
            workflow_name="prod_v8.2",
            copybara_config=sync_repo_with_copybara.build_copybara_config("prod", "v8.2"),
        )
        self.assertEqual(
            sync_repo_with_copybara.get_source_commits_eligible_for_sync(
                test_sync,
                [recent_commit],
                now=datetime.datetime(2026, 8, 3, tzinfo=datetime.timezone.utc),
            ),
            [recent_commit],
        )


class TestGitOriginRevIdParsing(CopybaraTestCase):
    def test_extract_git_origin_rev_id_returns_none_without_trailer(self):
        self.assertIsNone(sync_repo_with_copybara.extract_git_origin_rev_id("subject\n\nbody"))

    def test_extract_git_origin_rev_id_uses_bottom_most_trailer(self):
        commit_message = textwrap.dedent(
            """\
            SERVER-82640 Upload mongod --version output to S3 during compile.
            GitOrigin-RevId: bf6eaef

            (cherry picked from commit c97e1c1)

            GitOrigin-RevId: 757225a
            """
        )

        self.assertEqual(
            sync_repo_with_copybara.extract_git_origin_rev_id(commit_message),
            "757225a",
        )


class TestBranchFunctions(CopybaraTestCase):
    @staticmethod
    def create_mock_repo_git_config(mongodb_mongo_dir, config_content):
        """
        Create a mock Git repository configuration.

        :param mongodb_mongo_dir: The directory path of the mock MongoDB repository.
        :param config_content: The content to be written into the Git configuration file.
        """
        os.makedirs(mongodb_mongo_dir, exist_ok=True)

        # Create .git directory
        git_dir = os.path.join(mongodb_mongo_dir, ".git")
        os.makedirs(git_dir, exist_ok=True)

        # Write contents to .git/config
        config_path = os.path.join(git_dir, "config")
        with open(config_path, "w") as f:
            # Write contents to .git/config
            f.write(config_content)

    @staticmethod
    def create_mock_repo_commits(repo_directory, num_commits, private_commit_hashes=None):
        """
        Create mock commits in a Git repository.

        :param repo_directory: The directory path of the Git repository where the commits will be created.
        :param num_commits: The number of commits to create.
        :param private_commit_hashes: Optional. A list of private commit hashes to be included in the commit messages.
        :return: A list of commit hashes generated for the new commits.
        """
        os.chdir(repo_directory)
        initialize_git_repo_on_master()
        sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
        sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
        sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")
        # Used to store commit hashes
        commit_hashes = []
        for i in range(num_commits):
            with open("test.txt", "a") as f:
                f.write(str(i))

            sync_repo_with_copybara.run_command("git add test.txt")
            # Use separate -m flags instead of embedding a newline in the command string, since
            # cmd.exe splits commands on newlines when the tests run on Windows.
            commit_command = f'git commit -m "test commit {i}"'
            # If there are private commit hashes need to be added in public repo commits, include them in the commit message
            if private_commit_hashes:
                commit_command += f' -m "GitOrigin-RevId: {private_commit_hashes[i]}"'

            # Get the current commit hash
            sync_repo_with_copybara.run_command(commit_command)
            commit_hashes.append(
                sync_repo_with_copybara.run_command('git log --pretty=format:"%H" -1')
            )
        return commit_hashes

    @staticmethod
    def create_repo_branch(repo_directory, branch_name):
        """
        Create a branch in a Git repository

        :param repo_directory: The directory path of the Git repository where the branch will be created.
        :param branch_name: The name of the new branch
        """
        os.chdir(repo_directory)
        sync_repo_with_copybara.run_command(f"git branch {branch_name}")

    @staticmethod
    def make_target_sync(
        source_dir: str,
        destination_dir: str,
        target_ref: str,
        target_source_commit: str,
        branch: str = "master",
    ) -> sync_repo_with_copybara.PreparedBranchSync:
        return sync_repo_with_copybara.PreparedBranchSync(
            branch=branch,
            source_ref=target_source_commit,
            config_sha="local",
            workflow_name=f"prod_{branch}",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_dir,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=branch,
                    ref=target_source_commit,
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_dir,
                    repo_name=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_NAME,
                    branch=branch,
                ),
            ),
            target_ref=target_ref,
            target_source_commit=target_source_commit,
        )

    @staticmethod
    def make_branch_sync(
        source_dir: str,
        destination_dir: str,
        source_ref: str,
        branch: str = "master",
    ) -> sync_repo_with_copybara.PreparedBranchSync:
        return sync_repo_with_copybara.PreparedBranchSync(
            branch=branch,
            source_ref=source_ref,
            config_sha="local",
            workflow_name=f"prod_{branch}",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_dir,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=branch,
                    ref=source_ref,
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_dir,
                    repo_name=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_NAME,
                    branch=branch,
                ),
            ),
        )

    @staticmethod
    def mock_search(test_name, num_commits, matched_public_commits):
        """
        Mock search function to simulate finding matching commits.

        :param test_name: The name of the test.
        :param num_commits: The number of commits in the repository.
        :param matched_public_commits: The number of commits in the public repository that match the private repository with tag 'GitOrigin-RevId'.
        :return: True if the last commit in the search result matches the last commit in the public repository, False otherwise.
        """
        with repo_temp_directory() as tmpdir:
            try:
                os.chdir(tmpdir)
                mock_10gen_dir = os.path.join(tmpdir, "mock_10gen")
                mock_mongodb_dir = os.path.join(tmpdir, "mock_mongodb")
                os.mkdir(mock_10gen_dir)
                os.mkdir(mock_mongodb_dir)

                os.chdir(mock_10gen_dir)
                # Create a mock private repository and get all commit hashes
                private_hashes = TestBranchFunctions.create_mock_repo_commits(
                    mock_10gen_dir, num_commits
                )

                # Create a mock public repository and pass the list of private commit hashes
                if matched_public_commits != 0:
                    public_hashes = TestBranchFunctions.create_mock_repo_commits(
                        mock_mongodb_dir, matched_public_commits, private_hashes
                    )
                else:
                    public_hashes = TestBranchFunctions.create_mock_repo_commits(
                        mock_mongodb_dir, num_commits
                    )

                os.chdir(tmpdir)
                result = sync_repo_with_copybara.find_matching_commit(
                    mock_10gen_dir, mock_mongodb_dir
                )

                # Check if the commit in the search result matches the last commit in the public repository
                if result == public_hashes[-1]:
                    return True
                else:
                    assert result is None
            except Exception as err:
                print(f"{test_name}: FAIL!\n Exception occurred: {err}\n {traceback.format_exc()}")
                return False

    def test_no_search(self):
        """Perform a test where no search is required."""
        test_name = "no_search_test"
        result = self.mock_search(test_name, 5, 5)
        self.assertTrue(result, f"{test_name}: SUCCESS!")

    def test_search(self):
        """Perform a test where searching back 5 commits to find the matching commit."""
        test_name = "search_test"
        result = self.mock_search(test_name, 10, 5)
        self.assertTrue(result, f"{test_name}: SUCCESS!")

    def test_no_commit_found(self):
        """Perform a test where no matching commit is found."""
        test_name = "no_commit_found_test"
        result = self.mock_search(test_name, 2, 0)
        self.assertIsNone(result, f"{test_name}: SUCCESS!")

    def test_duplicate_destination_origin_commits_use_newest_same_branch_match(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 1)
            public_hashes = TestBranchFunctions.create_mock_repo_commits(
                destination_dir,
                2,
                [private_hashes[0], private_hashes[0]],
            )

            self.assertEqual(
                sync_repo_with_copybara.find_matching_commit(source_dir, destination_dir),
                public_hashes[-1],
            )

    def test_duplicate_destination_origin_commits_are_ignored_outside_source_ref(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            TestBranchFunctions.create_mock_repo_commits(source_dir, 1)
            unrelated_private_hash = "a" * 40
            TestBranchFunctions.create_mock_repo_commits(
                destination_dir,
                2,
                [unrelated_private_hash, unrelated_private_hash],
            )

            self.assertIsNone(
                sync_repo_with_copybara.find_matching_commit(source_dir, destination_dir)
            )

    def test_find_matching_commit_pair_ignores_unrelated_duplicates_before_relevant_match(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 3)
            unrelated_private_hash = "a" * 40
            public_hashes = TestBranchFunctions.create_mock_repo_commits(
                destination_dir,
                3,
                [unrelated_private_hash, unrelated_private_hash, private_hashes[1]],
            )

            result = sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir)

            self.assertEqual(
                result,
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=private_hashes[1],
                    destination_commit=public_hashes[2],
                ),
            )

    def test_duplicate_destination_origin_commits_on_unrelated_branches_are_candidates(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 1)
            os.chdir(destination_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")

            with open("test.txt", "w") as file:
                file.write("master")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "master commit" -m "GitOrigin-RevId: {private_hashes[0]}"'
            )
            master_public_hash = sync_repo_with_copybara.run_command(
                'git log --pretty=format:"%H" -1'
            )

            sync_repo_with_copybara.run_command("git checkout --orphan v8.2")
            with open("test.txt", "w") as file:
                file.write("release")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "release commit" -m "GitOrigin-RevId: {private_hashes[0]}"'
            )
            release_public_hash = sync_repo_with_copybara.run_command(
                'git log --pretty=format:"%H" -1'
            )

            self.assertIn(
                sync_repo_with_copybara.find_matching_commit(source_dir, destination_dir),
                {master_public_hash, release_public_hash},
            )

    def test_find_matching_commit_pair_uses_bottom_most_origin_trailer(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 3)

            os.chdir(destination_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")

            public_hashes = []
            stale_origin = private_hashes[2]
            for i in range(2):
                with open("test.txt", "a") as file:
                    file.write(str(i))
                sync_repo_with_copybara.run_command("git add test.txt")
                # Use separate -m flags instead of embedding newlines in the command string,
                # since cmd.exe splits commands on newlines when the tests run on Windows. Each
                # -m value becomes a paragraph separated by a blank line in the commit message.
                sync_repo_with_copybara.run_command(
                    f'git commit -m "public backport {i}"'
                    f' -m "GitOrigin-RevId: {stale_origin}"'
                    ' -m "(cherry picked from commit c97e1c1)"'
                    f' -m "GitOrigin-RevId: {private_hashes[i]}"'
                )
                public_hashes.append(
                    sync_repo_with_copybara.run_command('git log --pretty=format:"%H" -1')
                )

            result = sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir)

            self.assertEqual(
                result,
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=private_hashes[1],
                    destination_commit=public_hashes[1],
                ),
            )

    def test_find_matching_commit_pair_returns_source_and_destination(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 3)
            public_hashes = TestBranchFunctions.create_mock_repo_commits(
                destination_dir,
                2,
                [private_hashes[0], private_hashes[1]],
            )

            result = sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir)

            self.assertEqual(
                result,
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=private_hashes[1],
                    destination_commit=public_hashes[-1],
                ),
            )

    def test_find_matching_commit_pair_searches_all_destination_branches(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = TestBranchFunctions.create_mock_repo_commits(source_dir, 3)
            public_hashes = TestBranchFunctions.create_mock_repo_commits(
                destination_dir,
                1,
                [private_hashes[0]],
            )

            os.chdir(destination_dir)
            sync_repo_with_copybara.run_command("git checkout -b v8.2")
            with open("test.txt", "a") as file:
                file.write("release")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "release branch commit" -m "GitOrigin-RevId: {private_hashes[1]}"'
            )
            release_public_hash = sync_repo_with_copybara.run_command(
                'git log --pretty=format:"%H" -1'
            )

            result = sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir)

            self.assertEqual(
                result,
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=private_hashes[1],
                    destination_commit=release_public_hash,
                ),
            )
            self.assertNotEqual(result.destination_commit, public_hashes[0])

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_find_matching_commit_pair_scans_destination_history_once(self, mock_run_command):
        destination1, destination2 = "a" * 40, "b" * 40
        mock_run_command.side_effect = [
            "source3\nsource2\nsource1\n",
            f"{destination2}\0GitOrigin-RevId: source3\nGitOrigin-RevId: source2\n\0"
            f"{destination1}\0GitOrigin-RevId: source1\n\0",
        ]

        self.assertEqual(
            sync_repo_with_copybara.find_matching_commit_pair("source", "destination"),
            sync_repo_with_copybara.MatchingCommit("source2", destination2),
        )
        self.assertEqual(mock_run_command.call_count, 2)

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_find_matching_commit_pair_no_match_scans_destination_history_once(
        self, mock_run_command
    ):
        mock_run_command.side_effect = [
            "source3\nsource2\nsource1\n",
            f"{'a' * 40}\0GitOrigin-RevId: unrelated\n\0",
        ]

        self.assertIsNone(
            sync_repo_with_copybara.find_matching_commit_pair("source", "destination")
        )
        self.assertEqual(mock_run_command.call_count, 2)

    def test_find_matching_commit_pair_can_use_shared_history_without_origin_trailers(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            source_hashes = self.create_mock_repo_commits(source_dir, 3)
            sync_repo_with_copybara.run_command(
                f"git clone {sync_repo_with_copybara.shell_quote(source_dir)} "
                f"{sync_repo_with_copybara.shell_quote(destination_dir)}"
            )

            self.assertIsNone(
                sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir)
            )
            self.assertEqual(
                sync_repo_with_copybara.find_matching_commit_pair(
                    source_dir, destination_dir, allow_shared_history=True
                ),
                sync_repo_with_copybara.MatchingCommit(source_hashes[-1], source_hashes[-1]),
            )

            sync = self.make_branch_sync(source_dir, destination_dir, source_hashes[-1])
            self.assertEqual(
                sync_repo_with_copybara.find_destination_branch_start_point(
                    sync, Path(source_dir), Path(destination_dir)
                ),
                sync_repo_with_copybara.MatchingCommit(source_hashes[-1], source_hashes[-1]),
            )

            # Commits left in the object database do not qualify unless a destination ref
            # still reaches them.
            for ref in ("refs/heads/master", "refs/remotes/origin/master"):
                sync_repo_with_copybara.run_command(
                    f"git -C {sync_repo_with_copybara.shell_quote(destination_dir)} "
                    f"update-ref {ref} {source_hashes[0]}"
                )
            self.assertEqual(
                sync_repo_with_copybara.find_matching_commit_pair(
                    source_dir, destination_dir, allow_shared_history=True
                ),
                sync_repo_with_copybara.MatchingCommit(source_hashes[0], source_hashes[0]),
            )

    @patch("buildscripts.copybara.sync_repo_with_copybara.is_git_ancestor")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_destination_branch_start_point_scans_once_and_skips_unrelated_branch(
        self, mock_run_command, mock_is_git_ancestor
    ):
        destination1, destination2 = "a" * 40, "b" * 40
        mock_run_command.side_effect = [
            "head\n",
            "source3\nsource2\nsource1\n",
            f"{destination2}\0GitOrigin-RevId: source2\n\0"
            f"{destination1}\0GitOrigin-RevId: source1\n\0",
        ]
        mock_is_git_ancestor.side_effect = (
            lambda repo, ancestor, descendant: ancestor == destination1 and descendant == "head"
        )
        sync = self.make_branch_sync("source", "destination", "HEAD")

        self.assertEqual(
            sync_repo_with_copybara.find_destination_branch_start_point(
                sync, Path("source"), Path("destination")
            ),
            sync_repo_with_copybara.MatchingCommit("source1", destination1),
        )
        self.assertEqual(mock_run_command.call_count, 3)

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_shared_history_does_not_override_an_existing_origin_trailer(self, mock_run_command):
        source1, source2 = "a" * 40, "b" * 40
        mock_run_command.side_effect = [
            f"{source2}\n{source1}\n",
            f"{source2}\0GitOrigin-RevId: {source1}\n\0",
        ]

        self.assertEqual(
            sync_repo_with_copybara.find_matching_commit_pair(
                "source", "destination", allow_shared_history=True
            ),
            sync_repo_with_copybara.MatchingCommit(source1, source2),
        )

    def test_parse_destination_commit_log_validates_records(self):
        module = sync_repo_with_copybara
        self.assertEqual(list(module.parse_destination_commit_log("")), [])
        for destination_commit in ("a" * 40, "b" * 64):
            with self.subTest(destination_commit=destination_commit):
                self.assertEqual(
                    list(module.parse_destination_commit_log(f"{destination_commit}\0body\n\0")),
                    [(destination_commit, "body\n")],
                )
        for output in (
            f"{'a' * 40}\0body",
            f"{'a' * 40}\0body\0extra\0",
            "forged; touch injected\0body\0",
            f"{'a' * 39}\0body\0",
            f"{'a' * 41}\0body\0",
            f"{'a' * 40}\n\0body\0",
        ):
            with self.subTest(output=output), self.assertRaises(ValueError):
                list(module.parse_destination_commit_log(output))

    def test_destination_history_ignores_forged_record_boundaries(self):
        module = sync_repo_with_copybara
        with repo_temp_directory() as tmpdir:
            source_dir = Path(tmpdir) / "source"
            destination_dir = Path(tmpdir) / "destination"
            source_dir.mkdir()
            destination_dir.mkdir()
            source_hash = self.create_mock_repo_commits(source_dir, 1)[0]
            self.create_mock_repo_commits(destination_dir, 1)

            for forged_commit in ("forged; touch injected", "f" * 40):
                with self.subTest(forged_commit=forged_commit):
                    message_file = Path(tmpdir) / "message.txt"
                    message_file.write_text(
                        "Forged destination history record\n\n"
                        "---COPYBARA_EXACT_SYNC_RECORD_BOUNDARY---\n"
                        f"{forged_commit}\n\n"
                        "---COPYBARA_DESTINATION_ORIGIN_RECORD_BOUNDARY---\n"
                        f"{forged_commit}\n\n"
                        f"GitOrigin-RevId: {source_hash}\n"
                    )
                    module.run_command(
                        f"git -C {module.shell_quote(destination_dir)} commit --allow-empty"
                        f" -F {module.shell_quote(message_file)}"
                    )
                    destination_commit = module.run_command(
                        f"git -C {module.shell_quote(destination_dir)} rev-parse HEAD"
                    ).strip()
                    expected = module.MatchingCommit(source_hash, destination_commit)
                    self.assertEqual(
                        module.find_matching_commit_pair(str(source_dir), str(destination_dir)),
                        expected,
                    )
                    self.assertEqual(
                        module.find_destination_commits_for_source_commit(
                            destination_dir, source_hash
                        )[0],
                        destination_commit,
                    )
                    self.assertEqual(
                        module.find_latest_destination_origin_commit(destination_dir), expected
                    )

    def test_destination_index_matches_original_lookup_candidates(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)
            source_hashes = self.create_mock_repo_commits(source_dir, 6)
            os.chdir(destination_dir)
            initialize_git_repo_on_master()
            for key, value in (
                ("user.name", "Test User"),
                ("user.email", "test@example.com"),
                ("commit.gpgsign", "false"),
            ):
                sync_repo_with_copybara.run_command(
                    f"git config --local {key} {sync_repo_with_copybara.shell_quote(value)}"
                )

            messages = [
                "Initial destination history",
                f"GitOrigin-RevId: {source_hashes[0]}",
                f"GitOrigin-RevId: {source_hashes[0]}",
                f"GitOrigin-RevId: {source_hashes[4]}\n\nGitOrigin-RevId: {source_hashes[1]}",
                f"GitOrigin-RevId:{source_hashes[2]}",
                f"GitOrigin-RevId:\t{source_hashes[3]}",
                f"GitOrigin-RevId: {source_hashes[5]} extra text",
                f"GitOrigin-RevId: {source_hashes[2]}\n\nGitOrigin-RevId:{source_hashes[2]}",
            ]
            for index, message in enumerate(messages):
                message_file = Path(tmpdir) / "message.txt"
                message_file.write_text(message + "\n")
                sync_repo_with_copybara.run_command(
                    f"git commit --allow-empty -F {sync_repo_with_copybara.shell_quote(message_file)}"
                )
                if index == 1:
                    sync_repo_with_copybara.run_command("git branch sibling-base")
            sync_repo_with_copybara.run_command("git checkout -b sibling sibling-base")
            message_file.write_text(f"Unrelated duplicate\n\nGitOrigin-RevId: {source_hashes[0]}\n")
            sync_repo_with_copybara.run_command(
                f"git commit --allow-empty -F {sync_repo_with_copybara.shell_quote(message_file)}"
            )
            sync_repo_with_copybara.run_command("git checkout master")
            for branch in ("master", "sibling"):
                sync_repo_with_copybara.run_command(
                    f"git update-ref refs/remotes/origin/{branch} {branch}"
                )

            destination_index = sync_repo_with_copybara.index_destination_commits(
                destination_dir, source_hashes
            )
            for source_hash in [*source_hashes, "f" * 40]:
                with self.subTest(source_hash=source_hash):
                    old_candidates = (
                        sync_repo_with_copybara.find_destination_commits_for_source_commit(
                            destination_dir, source_hash
                        )
                    )
                    self.assertEqual(destination_index.get(source_hash, []), old_candidates)

                    sync = self.make_branch_sync(source_dir, destination_dir, source_hashes[-1])
                    for branch in ("master", "sibling"):
                        sync = replace(
                            sync,
                            copybara_config=sync.copybara_config._replace(
                                destination=sync.copybara_config.destination._replace(branch=branch)
                            ),
                        )
                        old_match = (
                            sync_repo_with_copybara.find_destination_branch_match_for_source_commit(
                                sync, Path(destination_dir), source_hash
                            )
                        )
                        new_match = (
                            sync_repo_with_copybara.find_destination_branch_match_for_source_commit(
                                sync,
                                Path(destination_dir),
                                source_hash,
                                destination_index=destination_index,
                            )
                        )
                        self.assertEqual(new_match, old_match)

            old_pair = next(
                (
                    sync_repo_with_copybara.MatchingCommit(source_hash, candidates[0])
                    for source_hash in reversed(source_hashes)
                    if (
                        candidates
                        := sync_repo_with_copybara.find_destination_commits_for_source_commit(
                            destination_dir, source_hash
                        )
                    )
                ),
                None,
            )
            self.assertEqual(
                sync_repo_with_copybara.find_matching_commit_pair(source_dir, destination_dir),
                old_pair,
            )

    def test_branch_exists(self):
        """Perform a test to check that the branch exists in a repository."""
        test_name = "branch_exists_test"
        branch = "v0.0"

        with repo_temp_directory() as tmpdir:
            remote_repo_dir = os.path.join(tmpdir, "remote_repo")
            os.mkdir(remote_repo_dir)
            self.create_mock_repo_commits(remote_repo_dir, 1)
            self.create_repo_branch(remote_repo_dir, branch)

            copybara_config = sync_repo_with_copybara.CopybaraConfig(
                source=None,
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=remote_repo_dir,
                    branch=branch,
                ),
            )
            result = sync_repo_with_copybara.check_destination_branch_exists(copybara_config)
            self.assertTrue(result, f"{test_name}: SUCCESS!")

    def test_branch_not_exists(self):
        """Perform a test to check that the branch does not exist in a repository."""
        test_name = "branch_not_exists_test"
        branch = "..invalid-therefore-impossible-to-create-branch-name"

        with repo_temp_directory() as tmpdir:
            remote_repo_dir = os.path.join(tmpdir, "remote_repo")
            os.mkdir(remote_repo_dir)
            self.create_mock_repo_commits(remote_repo_dir, 1)

            copybara_config = sync_repo_with_copybara.CopybaraConfig(
                source=None,
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=remote_repo_dir,
                    branch=branch,
                ),
            )
            result = sync_repo_with_copybara.check_destination_branch_exists(copybara_config)
            self.assertFalse(result, f"{test_name}: SUCCESS!")

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_branch_exists_remote_requires_exact_branch_match(self, mock_run_command):
        mock_run_command.return_value = "\n".join(
            [
                "08995ea824ba2492ba1e496a2fb58e80ea2d22c3\trefs/heads/markbenvenuto/master",
                "b4dbdfd07f20ec4e0f4873bff4059073c9da62c4\trefs/heads/sql/master",
            ]
        )

        self.assertFalse(
            sync_repo_with_copybara.branch_exists_remote("https://example.com/source.git", "master")
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_get_remote_branch_head_prefers_exact_branch_match(self, mock_run_command):
        mock_run_command.return_value = "\n".join(
            [
                "08995ea824ba2492ba1e496a2fb58e80ea2d22c3\trefs/heads/markbenvenuto/master",
                "78efcf74c13378efe35e4e49fdf7cf0c9206af56\trefs/heads/master",
                "b4dbdfd07f20ec4e0f4873bff4059073c9da62c4\trefs/heads/sql/master",
            ]
        )

        self.assertEqual(
            sync_repo_with_copybara.get_remote_branch_head(
                "https://example.com/source.git", "master"
            ),
            "78efcf74c13378efe35e4e49fdf7cf0c9206af56",
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.time.sleep")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_get_remote_branch_head_retries_transient_git_remote_failure(
        self, mock_run_command, mock_sleep
    ):
        mock_run_command.side_effect = [
            subprocess.CalledProcessError(
                128,
                "git ls-remote --heads https://example.com/source.git master",
                output="fatal: repository not found",
            ),
            "78efcf74c13378efe35e4e49fdf7cf0c9206af56\trefs/heads/master",
        ]

        self.assertEqual(
            sync_repo_with_copybara.get_remote_branch_head(
                "https://example.com/source.git", "master"
            ),
            "78efcf74c13378efe35e4e49fdf7cf0c9206af56",
        )
        self.assertEqual(mock_run_command.call_count, 2)
        mock_sleep.assert_called_once_with(
            sync_repo_with_copybara.GIT_REMOTE_COMMAND_RETRY_DELAY_SECONDS
        )

    def skip_if_git_does_not_support_filtered_fetch_into_plain_repo(self):
        if not git_supports_filtered_fetch_into_plain_repo():
            self.skipTest(
                "Host Git does not support git fetch --filter=blob:none into a plain repository"
            )

    def test_resolve_branch_target_ref_accepts_commit_in_branch_history(self):
        self.skip_if_git_does_not_support_filtered_fetch_into_plain_repo()

        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            os.mkdir(source_dir)
            private_hashes = self.create_mock_repo_commits(source_dir, 3)

            self.assertEqual(
                sync_repo_with_copybara.resolve_branch_target_ref(
                    source_dir, "master", private_hashes[1]
                ),
                private_hashes[1],
            )

    def test_resolve_branch_target_ref_accepts_tag_in_branch_history(self):
        self.skip_if_git_does_not_support_filtered_fetch_into_plain_repo()

        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            os.mkdir(source_dir)
            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            os.chdir(source_dir)
            sync_repo_with_copybara.run_command(f"git tag target-tag {private_hashes[1]}")

            self.assertEqual(
                sync_repo_with_copybara.resolve_branch_target_ref(
                    source_dir, "master", "target-tag"
                ),
                private_hashes[1],
            )
            self.assertEqual(
                sync_repo_with_copybara.resolve_branch_target_ref(
                    source_dir, "master", "refs/tags/target-tag"
                ),
                private_hashes[1],
            )

    def test_resolve_branch_target_ref_rejects_tag_outside_branch_history(self):
        self.skip_if_git_does_not_support_filtered_fetch_into_plain_repo()

        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            os.mkdir(source_dir)
            self.create_mock_repo_commits(source_dir, 2)
            os.chdir(source_dir)
            sync_repo_with_copybara.run_command("git checkout --orphan unrelated")
            Path(source_dir, "unrelated.txt").write_text("unrelated")
            sync_repo_with_copybara.run_command("git add unrelated.txt")
            sync_repo_with_copybara.run_command('git commit -m "unrelated"')
            sync_repo_with_copybara.run_command("git tag unrelated-tag")
            sync_repo_with_copybara.run_command("git checkout master")

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.resolve_branch_target_ref(
                    source_dir, "master", "unrelated-tag"
                )

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_optional_remote_tag_commit")
    def test_resolve_target_ref_redacts_remote_url_when_tag_is_missing(self, mock_tag_commit):
        mock_tag_commit.return_value = None
        stdout = io.StringIO()
        remote_url = "https://x-access-token:secret-token@github.com/10gen/mongo.git"

        with redirect_stdout(stdout), self.assertRaises(SystemExit):
            sync_repo_with_copybara.resolve_target_ref_from_fetched_branch(
                Path("/unused"), remote_url, "refs/tags/missing-tag"
            )

        self.assertNotIn("secret-token", stdout.getvalue())
        self.assertIn("https://x-access-token:<REDACTED>@github.com", stdout.getvalue())

    def test_validate_destination_not_past_target_passes_when_destination_is_behind_or_at_target(
        self,
    ):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            behind_destination_dir = os.path.join(tmpdir, "behind_destination")
            at_destination_dir = os.path.join(tmpdir, "at_destination")
            os.mkdir(source_dir)
            os.mkdir(behind_destination_dir)
            os.mkdir(at_destination_dir)

            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            self.create_mock_repo_commits(behind_destination_dir, 1, [private_hashes[0]])
            self.create_mock_repo_commits(
                at_destination_dir,
                2,
                [private_hashes[0], private_hashes[1]],
            )

            sync_repo_with_copybara.validate_destination_not_past_target(
                self.make_target_sync(
                    source_dir,
                    behind_destination_dir,
                    "target-tag",
                    private_hashes[1],
                )
            )
            sync_repo_with_copybara.validate_destination_not_past_target(
                self.make_target_sync(
                    source_dir,
                    at_destination_dir,
                    "target-tag",
                    private_hashes[1],
                )
            )

    def test_validate_destination_not_past_target_fails_when_destination_is_past_target(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(source_dir)
            os.mkdir(destination_dir)

            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            self.create_mock_repo_commits(
                destination_dir,
                2,
                [private_hashes[0], private_hashes[2]],
            )

            with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as raised:
                sync_repo_with_copybara.validate_destination_not_past_target(
                    self.make_target_sync(
                        source_dir,
                        destination_dir,
                        "target-tag",
                        private_hashes[1],
                    )
                )

            self.assertIn("already synced past target_ref target-tag", str(raised.exception))

    def test_fast_forward_destination_to_existing_match_reuses_synced_sibling_branch(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_work_dir = os.path.join(tmpdir, "destination_work")
            destination_remote_dir = os.path.join(tmpdir, "destination.git")
            os.mkdir(source_dir)
            os.mkdir(destination_work_dir)

            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            os.chdir(source_dir)
            sync_repo_with_copybara.run_command("git branch v8.3")

            os.chdir(destination_work_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")
            with open("test.txt", "w") as file:
                file.write("public base")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "public base" -m "GitOrigin-RevId: {private_hashes[0]}"'
            )
            public_base = sync_repo_with_copybara.run_command('git log --pretty=format:"%H" -1')
            sync_repo_with_copybara.run_command("git branch v8.3")

            sync_repo_with_copybara.run_command("git checkout -b v8.3.0")
            with open("test.txt", "w") as file:
                file.write("already synced on sibling branch")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "already synced" -m "GitOrigin-RevId: {private_hashes[1]}"'
            )
            already_synced_public = sync_repo_with_copybara.run_command(
                'git log --pretty=format:"%H" -1'
            )

            sync_repo_with_copybara.run_command(
                f"git clone --bare {destination_work_dir} {destination_remote_dir}"
            )
            self.assertEqual(
                sync_repo_with_copybara.run_command(
                    f"git --git-dir={destination_remote_dir} rev-parse refs/heads/v8.3"
                ).strip(),
                public_base,
            )

            sync_repo_with_copybara.fast_forward_destination_to_existing_match(
                self.make_branch_sync(
                    source_dir,
                    destination_remote_dir,
                    private_hashes[2],
                    branch="v8.3",
                )
            )

            self.assertEqual(
                sync_repo_with_copybara.run_command(
                    f"git --git-dir={destination_remote_dir} rev-parse refs/heads/v8.3"
                ).strip(),
                already_synced_public,
            )

    def test_fast_forward_destination_to_existing_match_uses_branch_match_when_duplicated(
        self,
    ):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_work_dir = os.path.join(tmpdir, "destination_work")
            destination_remote_dir = os.path.join(tmpdir, "destination.git")
            os.mkdir(source_dir)
            os.mkdir(destination_work_dir)

            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            os.chdir(source_dir)
            sync_repo_with_copybara.run_command("git branch v8.3")

            os.chdir(destination_work_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")
            with open("test.txt", "w") as file:
                file.write("public base")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "public base" -m "GitOrigin-RevId: {private_hashes[0]}"'
            )
            sync_repo_with_copybara.run_command("git checkout -b v8.3")
            with open("test.txt", "w") as file:
                file.write("already synced on v8.3")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "already synced" -m "GitOrigin-RevId: {private_hashes[2]}"'
            )
            already_synced_public = sync_repo_with_copybara.run_command(
                'git log --pretty=format:"%H" -1'
            )

            sync_repo_with_copybara.run_command("git checkout --orphan duplicate")
            with open("test.txt", "w") as file:
                file.write("duplicate synced elsewhere")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "duplicate" -m "GitOrigin-RevId: {private_hashes[2]}"'
            )

            sync_repo_with_copybara.run_command(
                f"git clone --bare {destination_work_dir} {destination_remote_dir}"
            )

            sync_repo_with_copybara.fast_forward_destination_to_existing_match(
                self.make_branch_sync(
                    source_dir,
                    destination_remote_dir,
                    private_hashes[2],
                    branch="v8.3",
                )
            )

            self.assertEqual(
                sync_repo_with_copybara.run_command(
                    f"git --git-dir={destination_remote_dir} rev-parse refs/heads/v8.3"
                ).strip(),
                already_synced_public,
            )

    def test_find_destination_branch_match_for_source_commit_uses_branch_usable_duplicate(self):
        with repo_temp_directory() as tmpdir:
            destination_work_dir = os.path.join(tmpdir, "destination_work")
            destination_remote_dir = os.path.join(tmpdir, "destination.git")
            destination_lookup_dir = os.path.join(tmpdir, "destination_lookup")
            os.mkdir(destination_work_dir)

            source_commit = "a" * 40
            os.chdir(destination_work_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")
            with open("test.txt", "w") as file:
                file.write("public base")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command('git commit -m "public base"')
            sync_repo_with_copybara.run_command("git checkout -b v8.3")
            with open("test.txt", "w") as file:
                file.write("already synced on v8.3")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "already synced" -m "GitOrigin-RevId: {source_commit}"'
            )
            expected_public = sync_repo_with_copybara.run_command('git log --pretty=format:"%H" -1')

            sync_repo_with_copybara.run_command("git checkout --orphan duplicate")
            with open("test.txt", "w") as file:
                file.write("duplicate synced elsewhere")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "duplicate" -m "GitOrigin-RevId: {source_commit}"'
            )

            sync_repo_with_copybara.run_command(
                f"git clone --bare {destination_work_dir} {destination_remote_dir}"
            )
            sync_repo_with_copybara.run_command(
                f"git clone --no-checkout {destination_remote_dir} {destination_lookup_dir}"
            )

            matching_commit = (
                sync_repo_with_copybara.find_destination_branch_match_for_source_commit(
                    self.make_branch_sync(
                        "/source",
                        destination_remote_dir,
                        source_commit,
                        branch="v8.3",
                    ),
                    Path(destination_lookup_dir),
                    source_commit,
                )
            )

            self.assertEqual(
                matching_commit,
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=source_commit,
                    destination_commit=expected_public,
                ),
            )

    def test_fast_forward_destination_to_existing_match_uses_older_branch_start_point(self):
        with repo_temp_directory() as tmpdir:
            source_dir = os.path.join(tmpdir, "source")
            destination_work_dir = os.path.join(tmpdir, "destination_work")
            destination_remote_dir = os.path.join(tmpdir, "destination.git")
            os.mkdir(source_dir)
            os.mkdir(destination_work_dir)

            private_hashes = self.create_mock_repo_commits(source_dir, 3)
            os.chdir(source_dir)
            sync_repo_with_copybara.run_command("git branch v8.3")

            os.chdir(destination_work_dir)
            initialize_git_repo_on_master()
            sync_repo_with_copybara.run_command('git config --local user.email "test@example.com"')
            sync_repo_with_copybara.run_command('git config --local user.name "Test User"')
            sync_repo_with_copybara.run_command("git config --local commit.gpgsign false")
            with open("test.txt", "w") as file:
                file.write("public base")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "public base" -m "GitOrigin-RevId: {private_hashes[0]}"'
            )
            public_base = sync_repo_with_copybara.run_command('git log --pretty=format:"%H" -1')
            sync_repo_with_copybara.run_command("git branch v8.3")

            sync_repo_with_copybara.run_command("git checkout --orphan v8.3.0")
            with open("test.txt", "w") as file:
                file.write("already synced on divergent sibling branch")
            sync_repo_with_copybara.run_command("git add test.txt")
            sync_repo_with_copybara.run_command(
                f'git commit -m "already synced" -m "GitOrigin-RevId: {private_hashes[1]}"'
            )

            sync_repo_with_copybara.run_command(
                f"git clone --bare {destination_work_dir} {destination_remote_dir}"
            )

            sync_repo_with_copybara.fast_forward_destination_to_existing_match(
                self.make_branch_sync(
                    source_dir,
                    destination_remote_dir,
                    private_hashes[2],
                    branch="v8.3",
                )
            )
            self.assertEqual(
                sync_repo_with_copybara.run_command(
                    f"git --git-dir={destination_remote_dir} rev-parse refs/heads/v8.3"
                ).strip(),
                public_base,
            )

    def test_s3_commit_lock_key_is_global_across_branches_for_same_destination(self):
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync_v83 = replace(
            self.make_branch_sync("/source", "/destination", "commit1", branch="v8.3"),
            s3_lock_config=lock_config,
        )
        sync_v830 = replace(
            self.make_branch_sync("/source", "/destination", "commit1", branch="v8.3.0"),
            s3_lock_config=lock_config,
        )
        self.assertEqual(
            sync_repo_with_copybara.build_s3_commit_lock_key(sync_v83, "commit1"),
            sync_repo_with_copybara.build_s3_commit_lock_key(sync_v830, "commit1"),
        )

        destination = sync_v83.copybara_config.destination._replace(
            repo_name=sync_repo_with_copybara.TEST_REPO_NAME
        )
        sync_test_destination = replace(
            sync_v83,
            copybara_config=sync_v83.copybara_config._replace(destination=destination),
        )
        self.assertNotEqual(
            sync_repo_with_copybara.build_s3_commit_lock_key(sync_v83, "commit1"),
            sync_repo_with_copybara.build_s3_commit_lock_key(sync_test_destination, "commit1"),
        )

    def test_s3_commit_lock_key_uses_shared_repo_namespace(self):
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync_v83 = replace(
            self.make_branch_sync("/source", "/destination", "commit1", branch="v8.3"),
            s3_lock_config=lock_config,
        )
        sync_v830 = replace(
            self.make_branch_sync("/source", "/destination", "commit1", branch="v8.3.0"),
            s3_lock_config=lock_config,
        )

        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync_v83, "commit1")

        self.assertIn("/repo/", key)
        self.assertNotIn("copybara_test_branch", key)
        self.assertEqual(
            key,
            sync_repo_with_copybara.build_s3_commit_lock_key(sync_v830, "commit1"),
        )

    def test_find_destination_commit_for_source_commit_returns_newest_duplicate(self):
        with repo_temp_directory() as tmpdir:
            destination_dir = os.path.join(tmpdir, "destination")
            os.mkdir(destination_dir)
            source_commit = "a" * 40
            public_hashes = self.create_mock_repo_commits(
                destination_dir, 2, [source_commit, source_commit]
            )

            self.assertEqual(
                sync_repo_with_copybara.find_destination_commit_for_source_commit(
                    destination_dir,
                    source_commit,
                ),
                sync_repo_with_copybara.MatchingCommit(
                    source_commit=source_commit,
                    destination_commit=public_hashes[-1],
                ),
            )

    def test_try_acquire_s3_commit_lock_uses_create_if_absent(self):
        s3_client = FakeS3Client()
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")

        held_lock = sync_repo_with_copybara.try_acquire_s3_commit_lock(
            sync,
            s3_client,
            key,
            "owner1",
            "commit1",
        )

        self.assertIsNotNone(held_lock)
        self.assertEqual(s3_client.put_calls[-1]["IfNoneMatch"], "*")
        self.assertNotIn("IfMatch", s3_client.put_calls[-1])

    def test_try_acquire_s3_commit_lock_can_take_over_with_etag(self):
        s3_client = FakeS3Client()
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")
        stale_record = sync_repo_with_copybara.make_s3_commit_lock_record(
            sync,
            "commit1",
            state="active",
            owner_id="old-owner",
        )
        stale_record["expires_at"] = "2000-01-01T00:00:00Z"
        s3_client.objects[(lock_config.bucket, key)] = {
            "body": json.dumps(stale_record),
            "etag": '"old-etag"',
        }

        held_lock = sync_repo_with_copybara.try_acquire_s3_commit_lock(
            sync,
            s3_client,
            key,
            "new-owner",
            "commit1",
            if_match='"old-etag"',
        )

        self.assertIsNotNone(held_lock)
        self.assertEqual(s3_client.put_calls[-1]["IfMatch"], '"old-etag"')
        self.assertNotIn("IfNoneMatch", s3_client.put_calls[-1])

    def test_renew_s3_commit_lock_uses_current_etag(self):
        s3_client = FakeS3Client()
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")
        held_lock = sync_repo_with_copybara.try_acquire_s3_commit_lock(
            sync,
            s3_client,
            key,
            "owner1",
            "commit1",
        )
        original_etag = held_lock.etag

        sync_repo_with_copybara.renew_s3_commit_lock(held_lock)

        self.assertEqual(s3_client.put_calls[-1]["IfMatch"], original_etag)
        self.assertNotEqual(held_lock.etag, original_etag)
        record = json.loads(s3_client.objects[(lock_config.bucket, key)]["body"])
        self.assertEqual(record["state"], "active")
        self.assertEqual(record["owner_id"], "owner1")

    def test_held_s3_commit_lock_raises_on_heartbeat_failure(self):
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket")
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        held_lock = sync_repo_with_copybara.HeldS3CommitLock(
            sync=sync,
            config=lock_config,
            s3_client=FakeS3Client(),
            key="lock.json",
            owner_id="owner1",
            source_commit="commit1",
            etag='"etag"',
            record={},
            heartbeat_error=RuntimeError("lock changed"),
        )

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as raised:
            held_lock.raise_if_heartbeat_failed("start Copybara migrate")

        self.assertIn("lock changed", str(raised.exception))

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_branch_to_matching_commit"
    )
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.find_destination_branch_match_for_source_commit"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.clone_destination_repo_for_commit_lookup")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_s3_client")
    def test_acquire_s3_commit_lock_or_skip_reuses_commit_synced_by_lock_holder(
        self,
        mock_get_s3_client,
        mock_clone_destination,
        mock_find_destination_branch_match,
        mock_fast_forward_destination,
    ):
        s3_client = FakeS3Client()
        mock_get_s3_client.return_value = s3_client
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(
            bucket="test-bucket",
            poll_seconds=1,
        )
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")
        active_record = sync_repo_with_copybara.make_s3_commit_lock_record(
            sync,
            "commit1",
            state="active",
            owner_id="other-owner",
        )
        s3_client.objects[(lock_config.bucket, key)] = {
            "body": json.dumps(active_record),
            "etag": '"active-etag"',
        }
        matching_commit = sync_repo_with_copybara.MatchingCommit(
            source_commit="commit1",
            destination_commit="public1",
        )
        mock_find_destination_branch_match.return_value = matching_commit

        self.assertIsNone(sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(sync, "commit1"))

        mock_clone_destination.assert_called_once()
        mock_find_destination_branch_match.assert_called_once()
        mock_fast_forward_destination.assert_called_once()
        self.assertEqual(mock_fast_forward_destination.call_args.args[2], matching_commit)

    @patch("buildscripts.copybara.sync_repo_with_copybara.time.sleep")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_branch_to_matching_commit"
    )
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.find_destination_branch_match_for_source_commit"
    )
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.refresh_destination_repo_for_commit_lookup"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.clone_destination_repo_for_commit_lookup")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_s3_client")
    def test_acquire_s3_commit_lock_or_skip_waits_for_released_migrated_commit(
        self,
        mock_get_s3_client,
        mock_clone_destination,
        mock_refresh_destination,
        mock_find_destination_branch_match,
        mock_fast_forward_destination,
        mock_sleep,
    ):
        s3_client = FakeS3Client()
        mock_get_s3_client.return_value = s3_client
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(
            bucket="test-bucket",
            ttl_seconds=60,
            poll_seconds=1,
        )
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")
        released_record = sync_repo_with_copybara.make_s3_commit_lock_record(
            sync,
            "commit1",
            state="released",
            owner_id="other-owner",
            result="migrated",
        )
        s3_client.objects[(lock_config.bucket, key)] = {
            "body": json.dumps(released_record),
            "etag": '"released-etag"',
        }
        matching_commit = sync_repo_with_copybara.MatchingCommit(
            source_commit="commit1",
            destination_commit="public1",
        )
        mock_find_destination_branch_match.side_effect = [
            None,
            None,
            matching_commit,
        ]

        self.assertIsNone(sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(sync, "commit1"))

        mock_clone_destination.assert_called_once()
        self.assertEqual(mock_refresh_destination.call_count, 2)
        mock_sleep.assert_called_once_with(1)
        mock_fast_forward_destination.assert_called_once()
        self.assertEqual(mock_fast_forward_destination.call_args.args[2], matching_commit)

    @patch("buildscripts.copybara.sync_repo_with_copybara.time.sleep")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.find_destination_branch_match_for_source_commit"
    )
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.refresh_destination_repo_for_commit_lookup"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.clone_destination_repo_for_commit_lookup")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_s3_client")
    def test_acquire_s3_commit_lock_or_skip_takes_over_expired_released_migrated_lock(
        self,
        mock_get_s3_client,
        mock_clone_destination,
        mock_refresh_destination,
        mock_find_destination_branch_match,
        mock_sleep,
    ):
        s3_client = FakeS3Client()
        mock_get_s3_client.return_value = s3_client
        lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(
            bucket="test-bucket",
            ttl_seconds=60,
            poll_seconds=1,
        )
        sync = replace(
            self.make_branch_sync("/source", "/destination", "commit1"),
            s3_lock_config=lock_config,
        )
        key = sync_repo_with_copybara.build_s3_commit_lock_key(sync, "commit1")
        released_record = sync_repo_with_copybara.make_s3_commit_lock_record(
            sync,
            "commit1",
            state="released",
            owner_id="other-owner",
            result="migrated",
        )
        stale_released_at = sync_repo_with_copybara.format_s3_lock_timestamp(
            sync_repo_with_copybara.current_utc_datetime() - datetime.timedelta(minutes=20)
        )
        released_record["released_at"] = stale_released_at
        released_record["updated_at"] = stale_released_at
        s3_client.objects[(lock_config.bucket, key)] = {
            "body": json.dumps(released_record),
            "etag": '"released-etag"',
        }
        mock_find_destination_branch_match.return_value = None

        held_lock = sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(sync, "commit1")

        self.assertIsNotNone(held_lock)
        mock_clone_destination.assert_called_once()
        mock_refresh_destination.assert_called_once()
        mock_sleep.assert_not_called()
        record = json.loads(s3_client.objects[(lock_config.bucket, key)]["body"])
        self.assertEqual(record["state"], "active")
        self.assertNotEqual(record["owner_id"], "other-owner")

    @patch("buildscripts.copybara.sync_repo_with_copybara.release_s3_commit_lock")
    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_exact_match")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_destination_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_releases_s3_commit_lock_after_migrate(
        self,
        mock_list_pending_source_commits,
        _mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        _mock_reset_preview_dir,
        mock_run_branch_dry_run,
        _mock_run_branch_migrate,
        mock_get_destination_head,
        _mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
        mock_release_s3_commit_lock,
    ):
        sync = replace(
            self.make_branch_sync("/source", "/destination", "headsha", branch="v8.2"),
            last_rev="privatebase123",
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )
        mock_get_destination_head.return_value = "public-before"
        held_lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)
        mock_acquire_s3_commit_lock.return_value = held_lock

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=1,
                migrated_commits=1,
            ),
        )
        held_lock.start_heartbeat.assert_called_once()
        mock_get_destination_head.assert_called_once()
        mock_release_s3_commit_lock.assert_called_once_with(held_lock, "migrated")

    @patch("buildscripts.copybara.sync_repo_with_copybara.release_s3_commit_lock")
    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_exact_match")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_destination_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_releases_s3_commit_lock_as_noop_after_migrate_noop(
        self,
        mock_list_pending_source_commits,
        _mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        _mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        mock_get_destination_head,
        _mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
        mock_release_s3_commit_lock,
    ):
        sync = replace(
            self.make_branch_sync("/source", "/destination", "headsha", branch="v8.2"),
            last_rev="privatebase123",
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )
        mock_run_branch_migrate.return_value = sync_repo_with_copybara.BranchMigrateResult(
            branch="v8.2",
            noop=True,
        )
        mock_get_destination_head.return_value = "public-before"
        held_lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)
        mock_acquire_s3_commit_lock.return_value = held_lock

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=1,
                noop_commits=1,
            ),
        )
        mock_get_destination_head.assert_called_once()
        mock_release_s3_commit_lock.assert_called_once_with(held_lock, "noop")

    @patch("buildscripts.copybara.sync_repo_with_copybara.release_s3_commit_lock")
    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_exact_match")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_destination_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_releases_s3_commit_lock_as_noop_when_migrate_creates_no_commit(
        self,
        mock_list_pending_source_commits,
        _mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        _mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        mock_get_destination_head,
        mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
        mock_release_s3_commit_lock,
    ):
        sync = replace(
            self.make_branch_sync("/source", "/destination", "headsha", branch="v8.2"),
            last_rev="privatebase123",
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )
        mock_run_branch_migrate.return_value = sync_repo_with_copybara.BranchMigrateResult(
            branch="v8.2"
        )
        mock_get_destination_head.side_effect = ["public-before", "public-before"]
        mock_fast_forward_destination.return_value = False
        held_lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)
        mock_acquire_s3_commit_lock.return_value = held_lock

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=1,
                noop_commits=1,
            ),
        )
        mock_fast_forward_destination.assert_called_once()
        self.assertEqual(mock_get_destination_head.call_count, 2)
        mock_release_s3_commit_lock.assert_called_once_with(held_lock, "noop")

    @patch("buildscripts.copybara.sync_repo_with_copybara.release_s3_commit_lock")
    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_exact_match")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_destination_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_aborts_before_migrate_after_s3_heartbeat_failure(
        self,
        mock_list_pending_source_commits,
        _mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        _mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_get_destination_head,
        _mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
        mock_release_s3_commit_lock,
    ):
        sync = replace(
            self.make_branch_sync("/source", "/destination", "headsha", branch="v8.2"),
            last_rev="privatebase123",
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )
        held_lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)
        held_lock.raise_if_heartbeat_failed.side_effect = sync_repo_with_copybara.BranchSyncError(
            branch="v8.2",
            stage="s3 lock",
            message="lock changed",
        )
        mock_acquire_s3_commit_lock.return_value = held_lock

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        held_lock.start_heartbeat.assert_called_once()
        held_lock.raise_if_heartbeat_failed.assert_called_once_with("start Copybara migrate")
        mock_run_branch_migrate.assert_not_called()
        mock_release_s3_commit_lock.assert_called_once_with(held_lock, "failed")

    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_skips_commit_synced_while_waiting_for_s3_lock(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
    ):
        sync = replace(
            self.make_branch_sync("/source", "/destination", "headsha", branch="v8.2"),
            last_rev="privatebase123",
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_acquire_s3_commit_lock.return_value = None

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=1,
                noop_commits=1,
            ),
        )
        mock_rewrite_copybara_config.assert_not_called()
        mock_reset_preview_dir.assert_not_called()
        mock_run_branch_dry_run.assert_not_called()
        mock_run_branch_migrate.assert_not_called()

    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    def test_run_branch_commit_sync_skips_fast_forward_for_test_workflow(
        self,
        mock_fast_forward_destination,
        mock_list_pending_source_commits,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="copybara_test_branch_patch123_v8.2",
            config_sha="local",
            workflow_name="test_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            last_rev="privatebase123",
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch="copybara_test_branch_patch123_v8.2",
                    ref="copybara_test_branch_patch123_v8.2",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_NAME,
                    branch="copybara_test_branch_patch123_v8.2",
                ),
            ),
        )
        mock_list_pending_source_commits.return_value = []

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(result, sync_repo_with_copybara.BranchCommitSyncResult(branch="v8.2"))
        mock_fast_forward_destination.assert_not_called()
        mock_list_pending_source_commits.assert_called_once_with(sync)

    @patch("buildscripts.copybara.sync_repo_with_copybara.release_s3_commit_lock")
    @patch("buildscripts.copybara.sync_repo_with_copybara.acquire_s3_commit_lock_or_skip")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_exact_match")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_destination_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_uses_s3_commit_lock_for_test_workflow(
        self,
        mock_list_pending_source_commits,
        _mock_rewrite_copybara_config,
        mock_prepare_local_source_mirror,
        _mock_reset_preview_dir,
        mock_run_branch_dry_run,
        _mock_run_branch_migrate,
        mock_get_destination_head,
        mock_fast_forward_destination,
        mock_acquire_s3_commit_lock,
        mock_release_s3_commit_lock,
    ):
        test_lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(
            bucket="test-bucket",
        )
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="copybara_test_branch_patch123_v8.2",
            config_sha="local",
            workflow_name="test_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            last_rev="privatebase123",
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch="copybara_test_branch_patch123_v8.2",
                    ref="copybara_test_branch_patch123_v8.2",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                    branch="copybara_test_branch_patch123_v8.2",
                ),
            ),
            s3_lock_config=test_lock_config,
        )
        mock_prepare_local_source_mirror.return_value = sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )
        mock_get_destination_head.return_value = "public-before"
        held_lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)
        mock_acquire_s3_commit_lock.return_value = held_lock

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=1,
                migrated_commits=1,
            ),
        )
        mock_fast_forward_destination.assert_called_once()
        acquired_sync, acquired_commit = mock_acquire_s3_commit_lock.call_args.args
        self.assertEqual(acquired_commit, "commit1")
        self.assertEqual(acquired_sync.last_rev, "privatebase123")
        self.assertEqual(acquired_sync.s3_lock_config, test_lock_config)
        held_lock.start_heartbeat.assert_called_once()
        mock_release_s3_commit_lock.assert_called_once_with(held_lock, "migrated")

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_check_destination_branch_exists_requires_exact_branch_match(self, mock_run_command):
        mock_run_command.return_value = "\n".join(
            [
                "08995ea824ba2492ba1e496a2fb58e80ea2d22c3\trefs/heads/markbenvenuto/master",
                "b4dbdfd07f20ec4e0f4873bff4059073c9da62c4\trefs/heads/sql/master",
            ]
        )

        self.assertFalse(
            sync_repo_with_copybara.check_destination_branch_exists(
                sync_repo_with_copybara.CopybaraConfig(
                    destination=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url="https://example.com/destination.git",
                        branch="master",
                    )
                )
            )
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_check_destination_branch_exists_accepts_exact_branch_match(self, mock_run_command):
        mock_run_command.return_value = "\n".join(
            [
                "78efcf74c13378efe35e4e49fdf7cf0c9206af56\trefs/heads/master",
                "b4dbdfd07f20ec4e0f4873bff4059073c9da62c4\trefs/heads/sql/master",
            ]
        )

        self.assertTrue(
            sync_repo_with_copybara.check_destination_branch_exists(
                sync_repo_with_copybara.CopybaraConfig(
                    destination=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url="https://example.com/destination.git",
                        branch="master",
                    )
                )
            )
        )

    def test_only_mongodb_mongo_repo(self):
        """Perform a test that the repository is only the MongoDB official repository."""
        test_name = "only_mongodb_mongo_repo_test"

        # Define the content for the Git configuration file
        config_content = "blalla\n"
        config_content += "url = git@github.com:mongodb/mongo.git "

        with repo_temp_directory() as tmpdir:
            mongodb_mongo_dir = os.path.join(tmpdir, "mock_mongodb_mongo_repo")
            # Create Git configuration file
            self.create_mock_repo_git_config(mongodb_mongo_dir, config_content)
            os.chdir(mongodb_mongo_dir)

            try:
                # Check if the repository is only the MongoDB official repository
                result = sync_repo_with_copybara.has_only_destination_repo_remote("mongodb/mongo")
            except Exception as err:
                print(f"{test_name}: FAIL!\n Exception occurred: {err}\n {traceback.format_exc()}")
                self.fail(f"{test_name}: FAIL!")
                return

            self.assertTrue(result, f"{test_name}: SUCCESS!")

    def test_not_only_mongodb_mongo_repo(self):
        """Perform a test that the repository is not only the MongoDB official repository."""
        test_name = "not_only_mongodb_mongo_repo_test"

        # Define the content for the Git configuration file
        config_content = "blalla\n"
        config_content += "url = git@github.com:mongodb/mongo.git "
        config_content += "url = git@github.com:10gen/mongo.git "

        with repo_temp_directory() as tmpdir:
            mongodb_mongo_dir = os.path.join(tmpdir, "mock_mongodb_mongo_repo")

            # Create Git configuration file with provided content
            self.create_mock_repo_git_config(mongodb_mongo_dir, config_content)

            try:
                # Call function to push branch to public repository, expecting an exception
                sync_repo_with_copybara.push_branch_to_destination_repo(
                    mongodb_mongo_dir,
                    copybara_config=sync_repo_with_copybara.CopybaraConfig(
                        source=sync_repo_with_copybara.CopybaraRepoConfig(
                            git_url="",
                            repo_name="",
                            branch="",
                        ),
                        destination=sync_repo_with_copybara.CopybaraRepoConfig(
                            git_url="",
                            repo_name="",
                            branch="",
                        ),
                    ),
                    branching_off_commit="",
                )
            except Exception as err:
                if (
                    str(err)
                    == f"{mongodb_mongo_dir} git repo has not only the destination repo remote"
                ):
                    return

            self.fail(f"{test_name}: FAIL!")

    def test_new_branch_commits_not_match_branching_off_commit(self):
        """Perform a test that the new branch commits do not match the branching off commit."""
        test_name = "new_branch_commits_not_match_branching_off_commit_test"

        # Define the content for the Git configuration file
        config_content = "blalla\n"
        config_content += "url = git@github.com:mongodb/mongo.git "

        # Define a invalid branching off commit
        invalid_branching_off_commit = "123456789"

        with repo_temp_directory() as tmpdir:
            mongodb_mongo_dir = os.path.join(tmpdir, "mock_mongodb_mongo_repo")

            # Create Git configuration file with provided content
            self.create_mock_repo_git_config(mongodb_mongo_dir, config_content)
            os.chdir(mongodb_mongo_dir)

            # Create some mock commits in the repository
            self.create_mock_repo_commits(mongodb_mongo_dir, 2)
            try:
                # Call function to push branch to public repository, expecting an exception
                sync_repo_with_copybara.push_branch_to_destination_repo(
                    mongodb_mongo_dir,
                    sync_repo_with_copybara.CopybaraConfig(
                        source=sync_repo_with_copybara.CopybaraRepoConfig(
                            git_url="",
                            repo_name="",
                            branch="",
                        ),
                        destination=sync_repo_with_copybara.CopybaraRepoConfig(
                            git_url="",
                            repo_name="",
                            branch="",
                        ),
                    ),
                    invalid_branching_off_commit,
                )
            except Exception as err:
                if (
                    str(err)
                    == "The new branch top commit does not match the branching_off_commit. Aborting push."
                ):
                    return

            self.fail(f"{test_name}: FAIL!")


class TestS3LockTokenRefresh(CopybaraTestCase):
    def setUp(self):
        self.initial_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "initial-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "initial-public-token",
        }
        self.fresh_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "fresh-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "fresh-public-token",
        }
        self.sync = replace(
            TestBranchFunctions.make_branch_sync(
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.SOURCE_REPO_URL,
                    self.initial_tokens[sync_repo_with_copybara.SOURCE_REPO_URL],
                ),
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                    self.initial_tokens[sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL],
                ),
                "commit1",
            ),
            last_rev="base",
            expansions={"version_id": "task-version"},
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(bucket="test-bucket"),
        )
        module = "buildscripts.copybara.sync_repo_with_copybara."
        self.mocks = {}
        for name in (
            "try_acquire_s3_commit_lock",
            "clone_destination_repo_for_commit_lookup",
            "refresh_destination_repo_for_commit_lookup",
            "find_destination_branch_match_for_source_commit",
            "fast_forward_destination_branch_to_matching_commit",
            "get_copybara_tokens",
            "rewrite_copybara_config",
            "time.sleep",
        ):
            self.mocks[name] = self.enterContext(patch(module + name))
        self.mocks["try_acquire_s3_commit_lock"].return_value = None
        self.mocks["get_copybara_tokens"].return_value = self.fresh_tokens
        self.match = sync_repo_with_copybara.MatchingCommit("commit1", "public1")
        self.mocks["find_destination_branch_match_for_source_commit"].return_value = self.match
        self.s3_client = FakeS3Client()
        key = sync_repo_with_copybara.build_s3_commit_lock_key(self.sync, "commit1")
        record = sync_repo_with_copybara.make_s3_commit_lock_record(
            self.sync, "commit1", state="active", owner_id="other-task"
        )
        self.s3_client.objects[(self.sync.s3_lock_config.bucket, key)] = {
            "body": json.dumps(record),
            "etag": '"active-etag"',
        }
        self.enterContext(patch(module + "get_s3_client", return_value=self.s3_client))

    @staticmethod
    def auth_error():
        return subprocess.CalledProcessError(
            128, "git push", output="remote: Invalid username or token."
        )

    def assert_fresh_sync(self, sync):
        self.assertEqual(
            sync.copybara_config.destination.git_url,
            sync_repo_with_copybara.auth_github_url(
                sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                self.fresh_tokens[sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL],
            ),
        )

    def test_refreshes_tokens_and_reclones_after_git_auth_failure(self):
        for operation in (
            "clone_destination_repo_for_commit_lookup",
            "refresh_destination_repo_for_commit_lookup",
            "fast_forward_destination_branch_to_matching_commit",
        ):
            with self.subTest(operation=operation):
                for mock in self.mocks.values():
                    mock.reset_mock(side_effect=True)
                self.mocks[operation].side_effect = [self.auth_error(), None]
                lookup = self.mocks["find_destination_branch_match_for_source_commit"]
                lookup.side_effect = (
                    [None, self.match] if operation.startswith("refresh_") else None
                )
                callback = MagicMock()

                result = sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(
                    self.sync, "commit1", on_auth_refresh=callback
                )

                self.assertIsNone(result)
                self.mocks["get_copybara_tokens"].assert_called_once_with(self.sync.expansions)
                callback.assert_called_once_with(self.fresh_tokens)
                clone_calls = self.mocks["clone_destination_repo_for_commit_lookup"].call_args_list
                self.assertEqual(len(clone_calls), 2)
                self.assertNotEqual(clone_calls[0].args[1], clone_calls[1].args[1])
                self.assert_fresh_sync(clone_calls[1].args[0])
                push = self.mocks["fast_forward_destination_branch_to_matching_commit"]
                self.assert_fresh_sync(push.call_args.args[0])
                self.assertEqual(push.call_args.args[2], self.match)

    def test_auth_retry_is_bounded(self):
        push = self.mocks["fast_forward_destination_branch_to_matching_commit"]
        push.side_effect = self.auth_error()
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as raised:
            sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(self.sync, "commit1")
        self.assertEqual(raised.exception.stage, "s3 lock")
        self.assertIn("Invalid username or token", raised.exception.output_logs)
        self.assertEqual(push.call_count, sync_repo_with_copybara.MAX_COPYBARA_AUTH_RETRIES + 1)
        self.assertEqual(
            self.mocks["get_copybara_tokens"].call_count,
            sync_repo_with_copybara.MAX_COPYBARA_AUTH_RETRIES,
        )

    def test_does_not_retry_non_auth_failure_or_without_expansions(self):
        for sync, error in (
            (self.sync, subprocess.CalledProcessError(128, "git push", output="connection reset")),
            (replace(self.sync, expansions=None), self.auth_error()),
        ):
            with self.subTest(expansions=sync.expansions, output=error.output):
                push = self.mocks["fast_forward_destination_branch_to_matching_commit"]
                push.reset_mock()
                push.side_effect = error
                with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
                    sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(sync, "commit1")
                push.assert_called_once()
                self.mocks["get_copybara_tokens"].assert_not_called()

    def test_refreshes_tokens_during_prolonged_lock_wait(self):
        elapsed = 0.0

        def wait(_seconds):
            nonlocal elapsed
            elapsed += sync_repo_with_copybara.COPYBARA_TOKEN_REFRESH_INTERVAL_SECONDS

        self.enterContext(
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.time.monotonic",
                side_effect=lambda: elapsed,
            )
        )
        self.mocks["time.sleep"].side_effect = wait
        self.mocks["find_destination_branch_match_for_source_commit"].side_effect = [
            None,
            self.match,
        ]
        callback = MagicMock()

        self.assertIsNone(
            sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(
                self.sync, "commit1", on_auth_refresh=callback
            )
        )

        callback.assert_called_once_with(self.fresh_tokens)
        clone = self.mocks["clone_destination_repo_for_commit_lookup"]
        self.assertEqual(clone.call_count, 2)
        self.assert_fresh_sync(clone.call_args.args[0])

    def test_lock_wait_preserves_the_callers_token_age(self):
        elapsed = float(sync_repo_with_copybara.COPYBARA_TOKEN_REFRESH_INTERVAL_SECONDS)
        self.enterContext(
            patch(
                "buildscripts.copybara.sync_repo_with_copybara.time.monotonic", return_value=elapsed
            )
        )
        callback = MagicMock()

        self.assertIsNone(
            sync_repo_with_copybara.acquire_s3_commit_lock_or_skip(
                self.sync, "commit1", on_auth_refresh=callback, tokens_refreshed_at=0.0
            )
        )

        callback.assert_called_once_with(self.fresh_tokens)
        clone = self.mocks["clone_destination_repo_for_commit_lookup"]
        clone.assert_called_once()
        self.assert_fresh_sync(clone.call_args.args[0])

    def test_commit_loop_reuses_tokens_when_lock_acquired_after_refresh(self):
        module = "buildscripts.copybara.sync_repo_with_copybara."
        self.enterContext(patch(module + "prepare_local_source_mirror", return_value=self.sync))
        self.enterContext(
            patch(
                module + "list_pending_source_commits", return_value=[make_source_commit("commit1")]
            )
        )
        self.enterContext(patch(module + "reset_preview_dir"))
        dry_run = self.enterContext(
            patch(
                module + "run_branch_dry_run",
                return_value=sync_repo_with_copybara.BranchDryRunResult(
                    branch=self.sync.branch, noop=True
                ),
            )
        )
        lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)

        def acquire(sync, commit, on_auth_refresh=None, **_kwargs):
            self.assertEqual(commit, "commit1")
            on_auth_refresh(self.fresh_tokens)
            return lock

        self.enterContext(patch(module + "acquire_s3_commit_lock_or_skip", side_effect=acquire))
        release = self.enterContext(patch(module + "release_s3_commit_lock"))

        result = sync_repo_with_copybara.run_branch_commit_sync(self.sync, self.initial_tokens)

        self.assertEqual(result.noop_commits, 1)
        self.assert_fresh_sync(dry_run.call_args.args[0])
        release.assert_called_once_with(lock, "noop")

    def test_commit_loop_reuses_tokens_refreshed_while_skipping_commit(self):
        module = "buildscripts.copybara.sync_repo_with_copybara."
        self.enterContext(patch(module + "prepare_local_source_mirror", return_value=self.sync))
        self.enterContext(
            patch(
                module + "list_pending_source_commits",
                return_value=[make_source_commit("commit1"), make_source_commit("commit2")],
            )
        )
        self.enterContext(patch(module + "reset_preview_dir"))
        dry_run = self.enterContext(
            patch(
                module + "run_branch_dry_run",
                return_value=sync_repo_with_copybara.BranchDryRunResult(
                    branch=self.sync.branch, noop=True
                ),
            )
        )
        lock = MagicMock(spec=sync_repo_with_copybara.HeldS3CommitLock)

        def acquire(sync, commit, on_auth_refresh=None, **_kwargs):
            if commit == "commit1":
                on_auth_refresh(self.fresh_tokens)
                return None
            self.assert_fresh_sync(sync)
            return lock

        self.enterContext(patch(module + "acquire_s3_commit_lock_or_skip", side_effect=acquire))
        release = self.enterContext(patch(module + "release_s3_commit_lock"))

        result = sync_repo_with_copybara.run_branch_commit_sync(self.sync, self.initial_tokens)

        self.assertEqual(result.noop_commits, 2)
        self.assert_fresh_sync(dry_run.call_args.args[0])
        release.assert_called_once_with(lock, "noop")


class TestReleaseTagHelpers(CopybaraTestCase):
    def test_parse_release_tag_request_maps_public_branch(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_release_tag_request("r8.2.7"),
            sync_repo_with_copybara.ReleaseTagRequest(
                release_tag="r8.2.7",
                public_branch="v8.2.7",
            ),
        )

    def test_parse_release_tag_request_preserves_suffix_in_public_branch(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_release_tag_request("r8.2.7-hotfix"),
            sync_repo_with_copybara.ReleaseTagRequest(
                release_tag="r8.2.7-hotfix",
                public_branch="v8.2.7-hotfix",
            ),
        )

    def test_parse_release_tag_request_rejects_invalid_format(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.parse_release_tag_request("r8.2")

    def test_prepared_copybara_workflow_name_prefers_release_tag(self):
        self.assertEqual(
            sync_repo_with_copybara.get_prepared_copybara_workflow_name(
                "prod", "v8.2.7-hotfix", "r8.2.7-hotfix"
            ),
            "prod_r8.2.7-hotfix",
        )

    def test_prepared_copybara_workflow_name_uses_branch_without_release_tag(self):
        self.assertEqual(
            sync_repo_with_copybara.get_prepared_copybara_workflow_name("prod", "v8.2"),
            "prod_v8.2",
        )

    def test_parse_remote_tag_commit_prefers_exact_peeled_match(self):
        output = "\n".join(
            [
                "1111111111111111111111111111111111111111\trefs/tags/r8.2.70",
                "2222222222222222222222222222222222222222\trefs/tags/r8.2.7",
                "3333333333333333333333333333333333333333\trefs/tags/r8.2.7^{}",
            ]
        )

        self.assertEqual(
            sync_repo_with_copybara.parse_remote_tag_commit(output, "r8.2.7"),
            "3333333333333333333333333333333333333333",
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_tag_exists_remote_requires_exact_tag_match(self, mock_run_command):
        mock_run_command.return_value = (
            "1111111111111111111111111111111111111111\trefs/tags/r8.2.70\n"
            "2222222222222222222222222222222222222222\trefs/tags/r8.2.7-hotfix"
        )

        self.assertFalse(
            sync_repo_with_copybara.tag_exists_remote("https://example.com/public.git", "r8.2.7")
        )

    def test_resolve_requested_release_tag_branches_creates_synthetic_fragment(self):
        with repo_temp_directory() as tmpdir:
            branch_to_fragment = {"master": Path("master.sky")}

            requested_branches, release_requests = (
                sync_repo_with_copybara.resolve_requested_release_tag_branches(
                    requested_branches="master, r8.2.7",
                    branch_to_fragment=branch_to_fragment,
                    bundle_dir=Path(tmpdir),
                )
            )

            self.assertEqual(requested_branches, "master,v8.2.7")
            self.assertEqual(
                release_requests,
                {
                    "v8.2.7": sync_repo_with_copybara.ReleaseTagRequest(
                        release_tag="r8.2.7",
                        public_branch="v8.2.7",
                    )
                },
            )
            synthetic_fragment = branch_to_fragment["v8.2.7"]
            self.assertTrue(synthetic_fragment.is_file())
            self.assertIn('sync_tag("r8.2.7")', synthetic_fragment.read_text())

    def test_resolve_requested_release_tag_branches_preserves_suffix(self):
        with repo_temp_directory() as tmpdir:
            branch_to_fragment = {"master": Path("master.sky")}

            requested_branches, release_requests = (
                sync_repo_with_copybara.resolve_requested_release_tag_branches(
                    requested_branches="r8.2.7-hotfix",
                    branch_to_fragment=branch_to_fragment,
                    bundle_dir=Path(tmpdir),
                )
            )

            self.assertEqual(requested_branches, "v8.2.7-hotfix")
            self.assertEqual(
                release_requests,
                {
                    "v8.2.7-hotfix": sync_repo_with_copybara.ReleaseTagRequest(
                        release_tag="r8.2.7-hotfix",
                        public_branch="v8.2.7-hotfix",
                    )
                },
            )
            self.assertIn(
                'sync_tag("r8.2.7-hotfix")',
                branch_to_fragment["v8.2.7-hotfix"].read_text(),
            )

    def test_add_test_sync_tag_request_creates_version_scoped_test_tag_fragment(self):
        with repo_temp_directory() as tmpdir:
            branch_to_fragment = {"master": Path("master.sky")}

            release_request = sync_repo_with_copybara.add_test_sync_tag_request(
                branch_to_fragment=branch_to_fragment,
                bundle_dir=Path(tmpdir),
                test_branch_prefix="copybara_test_branch_patch123",
            )

            self.assertEqual(release_request.release_tag, "r0.0.0-copybara-test-tag-patch123")
            self.assertEqual(release_request.public_branch, "v0.0.0-copybara-test-tag-patch123")
            synthetic_fragment = branch_to_fragment[release_request.public_branch]
            self.assertTrue(synthetic_fragment.is_file())
            self.assertIn(
                'sync_tag("r0.0.0-copybara-test-tag-patch123")',
                synthetic_fragment.read_text(),
            )

    def test_extract_release_tags_from_fragment_reads_sync_tag(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "release_tag.sky"
            fragment_path.write_text('sync_tag("r8.2.7-hotfix")\n')

            self.assertEqual(
                sync_repo_with_copybara.extract_release_tags_from_fragment(fragment_path),
                ["r8.2.7-hotfix"],
            )

    def test_extract_branch_calls_from_fragment_reads_evergreen_activate(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "branch.sky"
            fragment_path.write_text(
                'sync_branch("master")\nsync_branch("v8.2", evergreen_activate = True)\n'
            )

            self.assertEqual(
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path),
                [
                    sync_repo_with_copybara.CopybaraFragmentCall("master"),
                    sync_repo_with_copybara.CopybaraFragmentCall("v8.2", evergreen_activate=True),
                ],
            )

    def test_extract_branch_calls_from_fragment_reads_target_ref(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "branch.sky"
            fragment_path.write_text(
                'sync_branch("v8.2", target_ref = "r8.2.7", evergreen_activate = True)\n'
            )

            self.assertEqual(
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path),
                [
                    sync_repo_with_copybara.CopybaraFragmentCall(
                        "v8.2",
                        evergreen_activate=True,
                        target_ref="r8.2.7",
                    )
                ],
            )
            self.assertEqual(
                sync_repo_with_copybara.get_sync_branch_target_ref(fragment_path, "v8.2"),
                "r8.2.7",
            )

    def test_extract_branch_calls_rejects_invalid_target_ref(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "branch.sky"

            fragment_path.write_text('sync_branch("v8.2", target_ref = "")\n')
            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path)

            fragment_path.write_text(
                'sync_branch("v8.2", target_ref = "first", target_ref = "second")\n'
            )
            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path)

            fragment_path.write_text('sync_branch("v8.2", target_ref = target_tag)\n')
            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path)

    def test_extract_release_tag_calls_from_fragment_reads_evergreen_activate(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "release_tag.sky"
            fragment_path.write_text(
                'sync_tag("r8.2.7")\nsync_tag("r8.2.7-hotfix", evergreen_activate = True)\n'
            )

            self.assertEqual(
                sync_repo_with_copybara.extract_release_tag_calls_from_fragment(fragment_path),
                [
                    sync_repo_with_copybara.CopybaraFragmentCall("r8.2.7"),
                    sync_repo_with_copybara.CopybaraFragmentCall(
                        "r8.2.7-hotfix", evergreen_activate=True
                    ),
                ],
            )

    def test_extract_calls_reject_invalid_evergreen_activate(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "branch.sky"
            fragment_path.write_text('sync_branch("master", evergreen_activate = true)\n')

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_branch_calls_from_fragment(fragment_path)

    def test_extract_branches_from_fragment_rejects_release_tag_as_branch(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "bad_branch.sky"
            fragment_path.write_text('sync_branch("r8.2.7")\n')

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_branches_from_fragment(fragment_path)

    def test_extract_release_tags_from_fragment_rejects_branch_as_release_tag(self):
        with repo_temp_directory() as tmpdir:
            fragment_path = Path(tmpdir) / "bad_tag.sky"
            fragment_path.write_text('sync_tag("v8.2")\n')

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_release_tags_from_fragment(fragment_path)


def write_base_copybara_config(
    path: Path,
    common_patterns: list[str] | None = None,
    common_includes: list[str] | None = None,
    source_url: str = sync_repo_with_copybara.SOURCE_REPO_URL,
    prod_url: str = sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
    test_url: str = sync_repo_with_copybara.TEST_REPO_URL,
) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    if common_patterns is None:
        common_patterns = list(DEFAULT_COMMON_EXCLUDED_PATTERNS)
    if common_includes is None:
        common_includes = ["**"]

    include_entries = "\n".join(f'    "{pattern}",' for pattern in common_includes)
    exclude_entries = "\n".join(f'    "{pattern}",' for pattern in common_patterns)
    path.write_text(
        f'source_url = "{source_url}"\n'
        f'prod_url = "{prod_url}"\n'
        f'test_url = "{test_url}"\n'
        f'test_branch_prefix = "{sync_repo_with_copybara.DEFAULT_TEST_BRANCH_PREFIX}"\n'
        f'test_workflow_base_branch = ""\n'
        f'test_workflow_source_branch = ""\n'
        f"source_refs = {{}}\n"
        f"\n"
        f"common_files_to_include = [\n"
        f"{include_entries}\n"
        f"]\n"
        f"\n"
        f"common_files_to_exclude = [\n"
        f"{exclude_entries}\n"
        f"]\n"
        f"\n"
        f"def make_workflow(\n"
        f"    workflow_name,\n"
        f"    destination_url,\n"
        f"    source_ref,\n"
        f"    destination_ref,\n"
        f"):\n"
        f"    pass\n"
        f"\n"
        f"def sync_branch(branch_name, evergreen_activate = False, target_ref = None):\n"
        f"    source_ref = source_refs.get(branch_name, branch_name)\n"
        f'    make_workflow("prod_" + branch_name, prod_url, source_ref, branch_name)\n'
        f"    make_workflow(\n"
        f'        "test_" + branch_name,\n'
        f"        test_url,\n"
        f"        source_ref,\n"
        f'        test_branch_prefix + "_" + branch_name,\n'
        f"    )\n"
    )


class TestSkyExclusionChecks(CopybaraTestCase):
    def test_extract_sky_excluded_patterns(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)

            patterns = sync_repo_with_copybara.extract_sky_excluded_patterns(str(sky_path))

            self.assertIn("src/mongo/db/modules/**", patterns)
            self.assertIn("AGENTS.md", patterns)

    def test_extract_sky_excluded_patterns_prefers_adjacent_path_rules(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            sky_path.write_text('common_files_to_exclude = ["ignored/**"]\n')
            write_copybara_path_rules(
                sky_path.with_name("copybara_path_rules.json"),
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=["src/authoritative/**"],
            )

            patterns = sync_repo_with_copybara.extract_sky_excluded_patterns(str(sky_path))

            self.assertEqual(patterns, {"src/authoritative/**"})

    def test_get_preview_excluded_patterns_includes_common_exclusions(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_patterns=DEFAULT_COMMON_EXCLUDED_PATTERNS + ["docs/private-notes/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_branch("master")\n')

            patterns = sync_repo_with_copybara.get_preview_excluded_patterns(
                str(sky_path), "master"
            )

            self.assertIn("docs/private-notes/**", patterns)
            self.assertIn("AGENTS.md", patterns)

    def test_get_preview_excluded_patterns_includes_branch_specific_additions(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text()
                + '\nrelease_files_to_exclude = [\n    "docs/private-notes/**",\n]\n'
                + 'sync_branch("v8.2", release_files_to_exclude)\n'
            )

            patterns = sync_repo_with_copybara.get_preview_excluded_patterns(str(sky_path), "v8.2")

            self.assertIn("docs/private-notes/**", patterns)
            self.assertIn("AGENTS.md", patterns)

    def test_get_preview_excluded_patterns_ignores_evergreen_activate(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text()
                + '\nrelease_files_to_exclude = [\n    "docs/private-notes/**",\n]\n'
                + 'sync_branch("v8.2", release_files_to_exclude, evergreen_activate = True)\n'
            )

            patterns = sync_repo_with_copybara.get_preview_excluded_patterns(str(sky_path), "v8.2")

            self.assertIn("docs/private-notes/**", patterns)
            self.assertIn("AGENTS.md", patterns)

    def test_get_preview_excluded_patterns_ignores_target_ref(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text()
                + '\nrelease_files_to_exclude = [\n    "docs/private-notes/**",\n]\n'
                + 'sync_branch("v8.2", release_files_to_exclude, target_ref = "r8.2.7")\n'
            )

            patterns = sync_repo_with_copybara.get_preview_excluded_patterns(str(sky_path), "v8.2")

            self.assertIn("docs/private-notes/**", patterns)
            self.assertIn("AGENTS.md", patterns)

    def test_get_preview_excluded_patterns_deduplicates_common_and_branch_exclusions(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_patterns=["AGENTS.md", "internal/"],
            )
            sky_path.write_text(
                sky_path.read_text()
                + '\nrelease_files_to_exclude = [\n    "internal/",\n    "private/**",\n]\n'
                + 'sync_branch("v8.2", release_files_to_exclude)\n'
            )

            patterns = sync_repo_with_copybara.get_preview_excluded_patterns(str(sky_path), "v8.2")

            self.assertEqual(patterns, ["AGENTS.md", "internal/", "private/**"])

    def test_extract_branch_public_patterns_defaults_to_all_files(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(sky_path.read_text() + '\nsync_branch("master")\n')

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(
                str(sky_path), "master"
            )

            self.assertEqual(patterns, {"**"})

    def test_extract_branch_public_patterns_from_common_list(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_includes=["README.md", "docs/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_branch("master")\n')

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(
                str(sky_path), "master"
            )

            self.assertEqual(patterns, {"README.md", "docs/**"})

    def test_extract_branch_public_patterns_supports_sync_tag(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_includes=["README.md", "docs/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_tag("r8.2.7")\n')

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(
                str(sky_path), "v8.2.7"
            )

            self.assertEqual(patterns, {"README.md", "docs/**"})

    def test_extract_branch_public_patterns_ignores_branch_exclusions_only(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_patterns=["AGENTS.md", "internal/**"],
                common_includes=["src/", "buildscripts/", "jstests/**"],
            )
            sky_path.write_text(
                sky_path.read_text()
                + '\nrelease_exclusions = [\n    "private/**",\n    "secrets/**",\n]\n'
                + 'sync_branch("v8.2", release_exclusions)\n'
            )

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(str(sky_path), "v8.2")

            self.assertEqual(patterns, {"src/", "buildscripts/", "jstests/**"})

    def test_extract_branch_public_patterns_prefers_adjacent_path_rules(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            sky_path.write_text(
                'common_files_to_include = ["ignored/**"]\n' + '\nsync_branch("master")\n'
            )
            write_copybara_path_rules(
                sky_path.with_name("copybara_path_rules.json"),
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
                common_includes=["README.md", "docs/**"],
            )

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(
                str(sky_path), "master"
            )

            self.assertEqual(patterns, {"README.md", "docs/**"})

    def test_extract_branch_public_patterns_from_named_list(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text()
                + '\nmaster_public_files = [\n    "README.md",\n    "docs/**",\n]\n'
                + 'sync_branch("master", [], master_public_files, evergreen_activate = True)\n'
            )

            patterns = sync_repo_with_copybara.extract_branch_public_patterns(
                str(sky_path), "master"
            )

            self.assertEqual(patterns, {"README.md", "docs/**"})

    def test_check_branch_top_level_paths_are_labeled_passes(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_includes=["README.md", "docs/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_branch("master")\n')

            sync_repo_with_copybara.check_branch_top_level_paths_are_labeled(
                str(sky_path),
                "master",
                {"README.md", "docs", "privmod", "sbom.private.json"},
            )

    def test_check_branch_top_level_paths_are_labeled_supports_sync_tag(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_includes=["README.md", "docs/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_tag("r8.2.7")\n')

            sync_repo_with_copybara.check_branch_top_level_paths_are_labeled(
                str(sky_path),
                "v8.2.7",
                {"README.md", "docs", "privmod", "sbom.private.json"},
            )

    def test_check_branch_top_level_paths_are_labeled_fails_for_unlabeled_path(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                sky_path,
                common_includes=["README.md", "docs/**"],
            )
            sky_path.write_text(sky_path.read_text() + '\nsync_branch("master")\n')

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.check_branch_top_level_paths_are_labeled(
                    str(sky_path),
                    "master",
                    {"README.md", "docs", "src"},
                )


class TestCopybaraConfigHelpers(CopybaraTestCase):
    def test_build_copybara_config_uses_test_branch_prefix(self):
        config = sync_repo_with_copybara.build_copybara_config(
            workflow="test",
            branch="v8.2",
            source_ref="deadbeef123",
            test_branch_prefix="copybara_test_branch_patch123",
        )

        self.assertEqual(config.source.branch, "v8.2")
        self.assertEqual(config.source.ref, "deadbeef123")
        self.assertEqual(config.destination.branch, "copybara_test_branch_patch123_v8.2")
        self.assertEqual(config.destination.repo_name, sync_repo_with_copybara.TEST_REPO_NAME)

    def test_get_installation_access_token_stringifies_app_id_for_jwt_issuer(self):
        mock_github_integration = MagicMock()
        mock_integration = mock_github_integration.return_value
        mock_integration.get_access_token.return_value = MagicMock(token="github-token")

        mock_github_module = MagicMock(GithubIntegration=mock_github_integration)
        with patch.dict(sys.modules, {"github": mock_github_module}):
            token = sync_repo_with_copybara.get_installation_access_token(101, "private-key", 202)

        self.assertEqual(token, "github-token")
        mock_github_integration.assert_called_once_with("101", "private-key")
        mock_integration.get_access_token.assert_called_once_with(202)

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_installation_access_token")
    def test_get_copybara_tokens_uses_master_sync_public_app_expansion(
        self, mock_get_installation_access_token
    ):
        expansions = {
            "app_id_copybara_syncer_master_sync": "101",
            "private_key_copybara_syncer": "public-private-key",
            "installation_id_copybara_syncer": "202",
            "app_id_copybara_syncer_10gen": "303",
            "private_key_copybara_syncer_10gen": "private-private-key",
            "installation_id_copybara_syncer_10gen": "404",
        }
        mock_get_installation_access_token.side_effect = ["public-token", "private-token"]

        tokens = sync_repo_with_copybara.get_copybara_tokens(expansions)

        self.assertEqual(
            mock_get_installation_access_token.call_args_list,
            [
                call(101, "public-private-key", 202),
                call(303, "private-private-key", 404),
            ],
        )
        self.assertEqual(
            tokens,
            {
                sync_repo_with_copybara.SOURCE_REPO_URL: "private-token",
                sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "public-token",
                sync_repo_with_copybara.TEST_REPO_URL: "private-token",
            },
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_list_copybara_fragment_paths_excludes_base_config(self, mock_run_command):
        mock_run_command.return_value = "\n".join(
            [
                sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH.as_posix(),
                sync_repo_with_copybara.COPYBARA_PATH_RULES_MODULE_PATH.as_posix(),
                "buildscripts/copybara/master.sky",
                "buildscripts/copybara/v8_2.sky",
            ]
        )

        fragment_paths = sync_repo_with_copybara.list_copybara_fragment_paths(
            Path("/tmp/fetch"),
            sync_repo_with_copybara.COPYBARA_CONFIG_FETCH_REF,
        )

        self.assertEqual(
            fragment_paths,
            ["buildscripts/copybara/master.sky", "buildscripts/copybara/v8_2.sky"],
        )

    def test_discover_copybara_branches_reads_fragments(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            write_base_copybara_config(get_repo_base_copybara_config_path(root))
            write_copybara_path_rules(
                get_repo_copybara_path_rules_path(root),
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            write_copybara_path_rules_module(
                get_repo_copybara_path_rules_module_path(root),
                get_repo_copybara_path_rules_path(root),
            )
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            (fragment_dir / "master.sky").write_text('sync_branch("master")\n')
            (fragment_dir / "v8_2.sky").write_text(
                'sync_branch("v8.2")\nsync_branch("v8.2.6-hotfix")\n'
            )
            (fragment_dir / "v8_2_7_tag.sky").write_text('sync_tag("r8.2.7")\n')

            branch_to_fragment = sync_repo_with_copybara.discover_copybara_branches(tmpdir)

            self.assertEqual(branch_to_fragment["master"], fragment_dir / "master.sky")
            self.assertEqual(branch_to_fragment["v8.2"], fragment_dir / "v8_2.sky")
            self.assertEqual(branch_to_fragment["v8.2.6-hotfix"], fragment_dir / "v8_2.sky")
            self.assertNotIn("v8.2.7", branch_to_fragment)

    def test_discover_copybara_branches_skips_disabled_fragments(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            write_base_copybara_config(get_repo_base_copybara_config_path(root))
            write_copybara_path_rules(
                get_repo_copybara_path_rules_path(root),
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            write_copybara_path_rules_module(
                get_repo_copybara_path_rules_module_path(root),
                get_repo_copybara_path_rules_path(root),
            )
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            (fragment_dir / "master.sky").write_text('sync_branch("master")\n')
            (fragment_dir / "v8_0.sky").write_text(
                '"""Copybara branch definitions for v8.0."""\n\n#sync_branch("v8.0")\n'
            )

            branch_to_fragment = sync_repo_with_copybara.discover_copybara_branches(tmpdir)

            self.assertEqual(branch_to_fragment, {"master": fragment_dir / "master.sky"})

    def test_discover_copybara_branches_ignores_fragments_without_sync_call(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            write_base_copybara_config(get_repo_base_copybara_config_path(root))
            write_copybara_path_rules(
                get_repo_copybara_path_rules_path(root),
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            write_copybara_path_rules_module(
                get_repo_copybara_path_rules_module_path(root),
                get_repo_copybara_path_rules_path(root),
            )
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            (fragment_dir / "master.sky").write_text('sync_branch("master")\n')
            (fragment_dir / "typo.sky").write_text('sync_brach("v8.0")\n')

            branch_to_fragment = sync_repo_with_copybara.discover_copybara_branches(tmpdir)

            self.assertEqual(branch_to_fragment, {"master": fragment_dir / "master.sky"})

    def test_resolve_requested_branches_preserves_user_order(self):
        branch_to_fragment = {
            "master": Path("master.sky"),
            "v8.0": Path("v8_0.sky"),
            "v8.2": Path("v8_2.sky"),
        }

        selected = sync_repo_with_copybara.resolve_requested_branches(
            "v8.2, master, v8.2", branch_to_fragment
        )

        self.assertEqual(selected, ["v8.2", "master"])

    def test_prepare_branch_sync_for_test_workflow_generates_branch_specific_config(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base_config_path = get_repo_base_copybara_config_path(root)
            write_base_copybara_config(base_config_path)
            path_rules_path = get_repo_copybara_path_rules_path(root)
            write_copybara_path_rules(
                path_rules_path,
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            path_rules_module_path = get_repo_copybara_path_rules_module_path(root)
            write_copybara_path_rules_module(path_rules_module_path, path_rules_path)
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            fragment_path = fragment_dir / "v8_2.sky"
            fragment_path.write_text('sync_branch("v8.2")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="configsha123",
                bundle_dir=root,
                base_config_path=base_config_path,
                path_rules_path=path_rules_path,
                path_rules_module_path=path_rules_module_path,
                branch_to_fragment={"v8.2": fragment_path},
            )
            test_baseline = sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="feedface123",
                destination_base_revision="publicdeadbeef456",
                public_branch="v8.2",
            )
            test_lock_config = sync_repo_with_copybara.CopybaraS3LockConfig(
                bucket="test-bucket",
            )

            stdout = io.StringIO()
            with redirect_stdout(stdout):
                prepared = sync_repo_with_copybara.prepare_branch_sync(
                    current_dir=tmpdir,
                    workflow="test",
                    branch="v8.2",
                    source_ref="deadbeef123",
                    config_bundle=config_bundle,
                    fragment_path=fragment_path,
                    tokens_map={
                        sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                        sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                    },
                    test_branch_prefix="copybara_test_branch_patch123",
                    test_baseline=test_baseline,
                    s3_lock_config=test_lock_config,
                )
            log_output = stdout.getvalue()

            self.assertTrue(prepared.config_file.with_name("copybara_path_rules.json").is_file())
            self.assertTrue(
                prepared.config_file.with_name("copybara_path_rules.bara.sky").is_file()
            )

            generated_config = prepared.config_file.read_text()
            expected_test_branch = "copybara_test_branch_patch123_v8.2"

            self.assertIn('sync_branch("v8.2")', generated_config)
            self.assertIn('test_branch_prefix = "copybara_test_branch_patch123"', generated_config)
            self.assertIn(f'source_refs = {{"v8.2": "{expected_test_branch}"}}', generated_config)
            self.assertEqual(prepared.source_ref, expected_test_branch)
            self.assertEqual(prepared.config_sha, "configsha123")
            self.assertEqual(prepared.workflow_name, "test_v8.2")
            self.assertEqual(prepared.copybara_config.source.branch, expected_test_branch)
            self.assertEqual(prepared.copybara_config.source.ref, expected_test_branch)
            self.assertEqual(prepared.copybara_config.destination.branch, expected_test_branch)
            self.assertEqual(prepared.last_rev, "feedface123")
            self.assertEqual(prepared.test_baseline, test_baseline)
            self.assertEqual(prepared.s3_lock_config, test_lock_config)
            self.assertEqual(
                prepared.dry_run_args,
                ("--init-history", "--last-rev=feedface123"),
            )
            self.assertIn(f"{prepared.config_file.parent}:/usr/src/app", prepared.docker_command)
            self.assertEqual(
                prepared.copybara_output_dir, prepared.config_file.parent / "copybara-output"
            )
            self.assertEqual(
                prepared.source_mirror_dir,
                prepared.config_file.parent
                / "copybara-output"
                / sync_repo_with_copybara.COPYBARA_SOURCE_MIRROR_DIR_NAME,
            )
            self.assertTrue(
                (prepared.preview_dir / sync_repo_with_copybara.COPYBARA_WORKDIR_NAME).is_dir()
            )
            self.assertIn(
                f"{prepared.preview_dir}:{sync_repo_with_copybara.COPYBARA_PREVIEW_CONTAINER_PATH}",
                prepared.docker_command,
            )
            self.assertIn(
                f"{prepared.copybara_output_dir}:{sync_repo_with_copybara.COPYBARA_OUTPUT_CONTAINER_PATH}",
                prepared.docker_command,
            )
            self.assertIn("--entrypoint", prepared.docker_command)
            self.assertIn("/bin/sh", prepared.docker_command)
            self.assertIn(sync_repo_with_copybara.COPYBARA_DOCKER_IMAGE, prepared.docker_command)
            self.assertIn("-c", prepared.docker_command)
            self.assertIn(
                sync_repo_with_copybara.shell_quote(
                    sync_repo_with_copybara.COPYBARA_CONTAINER_ENTRYPOINT_SCRIPT
                ),
                prepared.docker_command,
            )
            self.assertIn("copybara-wrapper", prepared.docker_command)
            self.assertIn(
                sync_repo_with_copybara.COPYBARA_CONTAINER_GIT_CONFIG_PATH,
                sync_repo_with_copybara.COPYBARA_CONTAINER_ENTRYPOINT_SCRIPT,
            )
            self.assertIn(
                sync_repo_with_copybara.COPYBARA_SOURCE_MIRROR_CONTAINER_PATH,
                sync_repo_with_copybara.COPYBARA_CONTAINER_ENTRYPOINT_SCRIPT,
            )
            self.assertIn(
                "/usr/local/bin/copybara",
                sync_repo_with_copybara.COPYBARA_CONTAINER_ENTRYPOINT_SCRIPT,
            )
            self.assertIn(
                f"--work-dir={sync_repo_with_copybara.COPYBARA_WORKDIR_CONTAINER_PATH}",
                prepared.docker_command,
            )
            self.assertIn(
                f"--output-root={sync_repo_with_copybara.COPYBARA_OUTPUT_CONTAINER_PATH}",
                prepared.docker_command,
            )
            copybara_args = prepared.docker_command[prepared.docker_command.index("migrate") :]
            self.assertNotIn("-v", copybara_args)
            self.assertNotIn(
                f"{prepared.config_file}:/usr/src/app/copy.bara.sky", prepared.docker_command
            )
            self.assertIn("[v8.2] BEGIN generated Copybara config:", log_output)
            self.assertIn("[v8.2] BEGIN generated Copybara path rules module:", log_output)
            self.assertIn(
                'source_url = "https://x-access-token:<REDACTED>@github.com/10gen/mongo.git"',
                log_output,
            )
            self.assertIn("common_files_to_exclude = [", log_output)
            self.assertIn('"src/mongo/db/modules/**"', log_output)
            self.assertNotIn("source-token", log_output)
            self.assertNotIn("prod-token", log_output)
            self.assertNotIn("test-token", log_output)

    def test_prepare_branch_sync_for_test_workflow_uses_test_branch_for_sync_tag(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base_config_path = get_repo_base_copybara_config_path(root)
            write_base_copybara_config(base_config_path)
            path_rules_path = get_repo_copybara_path_rules_path(root)
            write_copybara_path_rules(
                path_rules_path,
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            path_rules_module_path = get_repo_copybara_path_rules_module_path(root)
            write_copybara_path_rules_module(path_rules_module_path, path_rules_path)
            release_tag = "r0.0.0-copybara-test-tag-patch123"
            release_request = sync_repo_with_copybara.get_release_tag_request(release_tag)
            fragment_path = sync_repo_with_copybara.write_synthetic_release_tag_fragment(
                root, release_request
            )
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="configsha123",
                bundle_dir=root,
                base_config_path=base_config_path,
                path_rules_path=path_rules_path,
                path_rules_module_path=path_rules_module_path,
                branch_to_fragment={release_request.public_branch: fragment_path},
            )
            test_baseline = sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="feedface123",
                destination_base_revision="publicdeadbeef456",
                public_branch="master",
            )
            expected_test_branch = "copybara_test_branch_patch123_v0.0.0-copybara-test-tag-patch123"

            prepared = sync_repo_with_copybara.prepare_branch_sync(
                current_dir=tmpdir,
                workflow="test",
                branch=release_request.public_branch,
                source_ref=expected_test_branch,
                config_bundle=config_bundle,
                fragment_path=fragment_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                test_branch_prefix="copybara_test_branch_patch123",
                test_baseline=test_baseline,
                release_tag=release_tag,
            )

            generated_config = prepared.config_file.read_text()
            self.assertIn(f'sync_tag("{release_tag}")', generated_config)
            self.assertIn(
                f'source_refs = {{"v0.0.0-copybara-test-tag-patch123": "{expected_test_branch}"}}',
                generated_config,
            )
            self.assertEqual(prepared.workflow_name, f"test_{release_tag}")
            self.assertEqual(prepared.source_ref, expected_test_branch)
            self.assertEqual(prepared.copybara_config.source.branch, expected_test_branch)
            self.assertEqual(prepared.copybara_config.source.ref, expected_test_branch)
            self.assertEqual(prepared.copybara_config.destination.branch, expected_test_branch)

    @patch("buildscripts.copybara.sync_repo_with_copybara.check_destination_branch_exists")
    def test_prepare_branch_sync_for_prod_workflow_uses_configured_prod_destination(
        self, mock_check_destination_branch_exists
    ):
        mock_check_destination_branch_exists.return_value = True

        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base_config_path = get_repo_base_copybara_config_path(root)
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            path_rules_path = get_repo_copybara_path_rules_path(root)
            write_copybara_path_rules(
                path_rules_path,
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            path_rules_module_path = get_repo_copybara_path_rules_module_path(root)
            write_copybara_path_rules_module(path_rules_module_path, path_rules_path)
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            fragment_path = fragment_dir / "v8_2.sky"
            fragment_path.write_text('sync_branch("v8.2")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="configsha123",
                bundle_dir=root,
                base_config_path=base_config_path,
                path_rules_path=path_rules_path,
                path_rules_module_path=path_rules_module_path,
                branch_to_fragment={"v8.2": fragment_path},
            )

            prepared = sync_repo_with_copybara.prepare_branch_sync(
                current_dir=tmpdir,
                workflow="prod",
                branch="v8.2",
                source_ref="deadbeef123",
                config_bundle=config_bundle,
                fragment_path=fragment_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                test_branch_prefix="copybara_test_branch_patch123",
            )

        self.assertEqual(
            prepared.copybara_config.destination.git_url,
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git",
        )
        self.assertEqual(
            prepared.copybara_config.destination.repo_name,
            sync_repo_with_copybara.TEST_REPO_NAME,
        )
        mock_check_destination_branch_exists.assert_called_once_with(prepared.copybara_config)

    @patch("buildscripts.copybara.sync_repo_with_copybara.check_destination_branch_exists")
    def test_prepare_branch_sync_can_run_prod_workflow_against_test_destination(
        self, mock_check_destination_branch_exists
    ):
        mock_check_destination_branch_exists.return_value = True

        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base_config_path = get_repo_base_copybara_config_path(root)
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                test_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            path_rules_path = get_repo_copybara_path_rules_path(root)
            write_copybara_path_rules(
                path_rules_path,
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            path_rules_module_path = get_repo_copybara_path_rules_module_path(root)
            write_copybara_path_rules_module(path_rules_module_path, path_rules_path)
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            fragment_path = fragment_dir / "v8_2.sky"
            fragment_path.write_text('sync_branch("v8.2")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="configsha123",
                bundle_dir=root,
                base_config_path=base_config_path,
                path_rules_path=path_rules_path,
                path_rules_module_path=path_rules_module_path,
                branch_to_fragment={"v8.2": fragment_path},
            )

            prepared = sync_repo_with_copybara.prepare_branch_sync(
                current_dir=tmpdir,
                workflow="prod",
                branch="v8.2",
                source_ref="deadbeef123",
                config_bundle=config_bundle,
                fragment_path=fragment_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                test_branch_prefix="copybara_test_branch_patch123",
                prod_url_override=sync_repo_with_copybara.TEST_REPO_URL,
            )
            generated_config = prepared.config_file.read_text()

        self.assertEqual(prepared.workflow_name, "prod_v8.2")
        self.assertEqual(prepared.copybara_config.destination.branch, "v8.2")
        self.assertEqual(
            prepared.copybara_config.destination.git_url,
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git",
        )
        self.assertEqual(prepared.copybara_config.destination.repo_name, "10gen/mongo-copybara")
        self.assertIn(
            'prod_url = "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git"',
            generated_config,
        )
        mock_check_destination_branch_exists.assert_called_once_with(prepared.copybara_config)


class TestCopybaraConfigAndTestWorkflowHelpers(CopybaraTestCase):
    def test_get_test_workflow_base_branch_override_reads_sky_variable(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text().replace(
                    'test_workflow_base_branch = ""',
                    'test_workflow_base_branch = "  v8.2  "',
                )
            )

            self.assertEqual(
                sync_repo_with_copybara.get_test_workflow_base_branch_override(sky_path),
                "v8.2",
            )

    def test_get_test_workflow_base_branch_override_defaults_to_none(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)

            self.assertIsNone(
                sync_repo_with_copybara.get_test_workflow_base_branch_override(sky_path)
            )

    def test_resolve_test_workflow_requested_branches_prefers_base_branch_override(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text().replace(
                    'test_workflow_base_branch = ""',
                    'test_workflow_base_branch = "v8.2"',
                )
            )

            requested, override = sync_repo_with_copybara.resolve_test_workflow_requested_branches(
                "master",
                sky_path,
            )

            self.assertEqual(requested, "v8.2")
            self.assertEqual(override, "v8.2")

    def test_resolve_test_workflow_requested_branches_defaults_to_requested_branches(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)

            requested, override = sync_repo_with_copybara.resolve_test_workflow_requested_branches(
                "master",
                sky_path,
            )

            self.assertEqual(requested, "master")
            self.assertIsNone(override)

    def test_get_test_workflow_source_branch_override_reads_sky_variable(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            sky_path.write_text(
                sky_path.read_text().replace(
                    'test_workflow_source_branch = ""',
                    'test_workflow_source_branch = "  daniel.moody/8.3_test_branch  "',
                )
            )

            self.assertEqual(
                sync_repo_with_copybara.get_test_workflow_source_branch_override(sky_path),
                "daniel.moody/8.3_test_branch",
            )

    def test_get_test_workflow_source_branch_override_defaults_to_none(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)

            self.assertIsNone(
                sync_repo_with_copybara.get_test_workflow_source_branch_override(sky_path)
            )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_list_untracked_paths_skips_untracked_directories(self, mock_run_command):
        with repo_temp_directory() as tmpdir:
            repo_dir = Path(tmpdir)
            (repo_dir / "new.txt").write_text("new")
            (repo_dir / "copybara").mkdir()
            mock_run_command.return_value = "new.txt\0copybara\0"

            untracked_paths = sync_repo_with_copybara.list_untracked_paths(repo_dir)

        self.assertEqual(untracked_paths, [Path("new.txt")])
        mock_run_command.assert_called_once_with(
            f"git -C {sync_repo_with_copybara.shell_quote(repo_dir)} "
            "ls-files --others --exclude-standard -z",
            merge_stderr=False,
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_list_untracked_paths_keeps_symlinked_directories(self, mock_run_command):
        if sys.platform == "win32":
            self.skipTest("symlink permissions vary on Windows")

        with repo_temp_directory() as tmpdir:
            repo_dir = Path(tmpdir)
            (repo_dir / "target_dir").mkdir()
            os.symlink("target_dir", repo_dir / "linked_dir")
            mock_run_command.return_value = "linked_dir\0"

            untracked_paths = sync_repo_with_copybara.list_untracked_paths(repo_dir)

        self.assertEqual(untracked_paths, [Path("linked_dir")])

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_list_changed_paths_between_refs_reads_machine_output_from_stdout_only(
        self, mock_run_command
    ):
        mock_run_command.side_effect = ["tracked.txt\0nested/file.cpp\0", "deleted.txt\0"]

        changed_paths, deleted_paths = sync_repo_with_copybara.list_changed_paths_between_refs(
            "/repo",
            "patchbase456",
        )

        self.assertEqual(changed_paths, [Path("tracked.txt"), Path("nested/file.cpp")])
        self.assertEqual(deleted_paths, [Path("deleted.txt")])
        self.assertEqual(mock_run_command.call_count, 2)
        for command_call in mock_run_command.call_args_list:
            self.assertEqual(command_call.kwargs, {"merge_stderr": False})

    def test_filter_untracked_paths_for_test_source_skips_task_generated_paths(self):
        filtered_paths = sync_repo_with_copybara.filter_untracked_paths_for_test_source(
            [
                Path(".evergreen.yml"),
                Path("tmp_copybara/config_bundle/copy.bara.sky"),
                Path("new.txt"),
                Path("buildscripts/new_copybara_fragment.sky"),
            ]
        )

        self.assertEqual(
            filtered_paths,
            [
                Path("new.txt"),
                Path("buildscripts/new_copybara_fragment.sky"),
            ],
        )

    def test_copy_paths_into_repo_skips_directories(self):
        with (
            repo_temp_directory() as source_tmpdir,
            repo_temp_directory() as dest_tmpdir,
        ):
            source_dir = Path(source_tmpdir)
            destination_dir = Path(dest_tmpdir)

            (source_dir / "tracked.txt").write_text("tracked")
            (source_dir / "copybara").mkdir()
            (source_dir / "copybara" / "README.md").write_text("nested repo contents")

            sync_repo_with_copybara.copy_paths_into_repo(
                source_dir,
                destination_dir,
                [Path("copybara"), Path("tracked.txt")],
            )

            self.assertFalse((destination_dir / "copybara").exists())
            self.assertEqual((destination_dir / "tracked.txt").read_text(), "tracked")

    def test_copy_paths_into_repo_preserves_symlinks(self):
        if sys.platform == "win32":
            self.skipTest("symlink permissions vary on Windows")

        with (
            repo_temp_directory() as source_tmpdir,
            repo_temp_directory() as dest_tmpdir,
        ):
            source_dir = Path(source_tmpdir)
            destination_dir = Path(dest_tmpdir)

            (source_dir / "target.txt").write_text("target")
            os.symlink("target.txt", source_dir / "linked.txt")
            (destination_dir / "linked.txt").write_text("stale")

            sync_repo_with_copybara.copy_paths_into_repo(
                source_dir,
                destination_dir,
                [Path("linked.txt")],
            )

            self.assertTrue((destination_dir / "linked.txt").is_symlink())
            self.assertEqual(os.readlink(destination_dir / "linked.txt"), "target.txt")

    def test_remove_paths_from_repo_removes_symlinks(self):
        if sys.platform == "win32":
            self.skipTest("symlink permissions vary on Windows")

        with repo_temp_directory() as tmpdir:
            repo_dir = Path(tmpdir)
            (repo_dir / "target.txt").write_text("target")
            os.symlink("target.txt", repo_dir / "linked.txt")

            sync_repo_with_copybara.remove_paths_from_repo(repo_dir, [Path("linked.txt")])

            self.assertFalse((repo_dir / "linked.txt").exists())
            self.assertFalse((repo_dir / "linked.txt").is_symlink())

    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch("buildscripts.copybara.sync_repo_with_copybara.find_matching_commit_pair")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    def test_resolve_test_workflow_baseline_uses_public_branch_when_present(
        self,
        mock_branch_exists_remote,
        mock_run_command,
        mock_find_matching_commit_pair,
        mock_mkdtemp,
    ):
        mock_branch_exists_remote.return_value = True
        public_baseline_dir = Path("/tmp/public-baseline")
        mock_mkdtemp.return_value = str(public_baseline_dir)
        mock_find_matching_commit_pair.return_value = sync_repo_with_copybara.MatchingCommit(
            source_commit="private123",
            destination_commit="public456",
        )

        baseline = sync_repo_with_copybara.resolve_test_workflow_baseline(
            current_dir="/repo",
            branch="v8.2",
            patch_base_revision="deadbeef123",
            public_repo_url="https://example.com/public.git",
        )

        self.assertEqual(
            baseline,
            sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="private123",
                destination_base_revision="public456",
                public_branch="v8.2",
            ),
        )
        mock_run_command.assert_called_once_with(
            expected_single_branch_clone_command(
                "v8.2",
                "https://example.com/public.git",
                public_baseline_dir,
            )
        )
        mock_find_matching_commit_pair.assert_called_once_with(
            "/repo",
            str(public_baseline_dir),
            source_ref="deadbeef123",
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch("buildscripts.copybara.sync_repo_with_copybara.find_matching_commit_pair")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    def test_resolve_test_workflow_baseline_uses_source_branch_override(
        self,
        mock_branch_exists_remote,
        mock_run_command,
        mock_find_matching_commit_pair,
        mock_mkdtemp,
    ):
        mock_branch_exists_remote.return_value = True
        public_baseline_dir = Path("/tmp/public-baseline")
        private_source_dir = Path("/tmp/private-source")
        mock_mkdtemp.side_effect = [str(public_baseline_dir), str(private_source_dir)]
        mock_find_matching_commit_pair.return_value = sync_repo_with_copybara.MatchingCommit(
            source_commit="private123",
            destination_commit="public456",
        )

        baseline = sync_repo_with_copybara.resolve_test_workflow_baseline(
            current_dir="/repo",
            branch="v8.2",
            patch_base_revision="deadbeef123",
            public_repo_url="https://example.com/public.git",
            source_repo_url="https://example.com/source.git",
            test_source_branch="daniel.moody/8.3_test_branch",
        )

        self.assertEqual(
            baseline,
            sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="private123",
                destination_base_revision="public456",
                public_branch="v8.2",
            ),
        )
        self.assertEqual(
            mock_run_command.call_args_list[0].args[0],
            expected_single_branch_clone_command(
                "daniel.moody/8.3_test_branch",
                "https://example.com/source.git",
                private_source_dir,
            ),
        )
        self.assertEqual(
            mock_run_command.call_args_list[1].args[0],
            expected_single_branch_clone_command(
                "v8.2",
                "https://example.com/public.git",
                public_baseline_dir,
            ),
        )
        mock_find_matching_commit_pair.assert_called_once_with(
            str(private_source_dir),
            str(public_baseline_dir),
            source_ref="HEAD",
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch("buildscripts.copybara.sync_repo_with_copybara.find_matching_commit_pair")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    def test_resolve_test_workflow_baseline_falls_back_to_public_default_branch(
        self,
        mock_branch_exists_remote,
        mock_run_command,
        mock_find_matching_commit_pair,
        mock_mkdtemp,
    ):
        mock_branch_exists_remote.return_value = False
        public_baseline_dir = Path("/tmp/public-baseline")
        mock_mkdtemp.return_value = str(public_baseline_dir)
        mock_find_matching_commit_pair.return_value = sync_repo_with_copybara.MatchingCommit(
            source_commit="private123",
            destination_commit="public456",
        )

        baseline = sync_repo_with_copybara.resolve_test_workflow_baseline(
            current_dir="/repo",
            branch="v8.2-hotfix",
            patch_base_revision="deadbeef123",
            public_repo_url="https://example.com/public.git",
        )

        self.assertEqual(baseline.public_branch, sync_repo_with_copybara.COPYBARA_CONFIG_REF)
        mock_run_command.assert_called_once_with(
            expected_single_branch_clone_command(
                sync_repo_with_copybara.COPYBARA_CONFIG_REF,
                "https://example.com/public.git",
                public_baseline_dir,
            )
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_clone_source_repo_for_commit_discovery_clones_test_tag_source_branch(
        self, mock_run_command
    ):
        test_branch = "copybara_test_branch_patch123_v0.0.0-copybara-test-tag-patch123"
        source_url = "https://example.com/source.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v0.0.0-copybara-test-tag-patch123",
            source_ref=test_branch,
            config_sha="local",
            workflow_name="test_r0.0.0-copybara-test-tag-patch123",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=test_branch,
                    ref=test_branch,
                )
            ),
            release_tag="r0.0.0-copybara-test-tag-patch123",
        )

        sync_repo_with_copybara.clone_source_repo_for_commit_discovery(
            sync,
            Path("/tmp/source"),
        )

        mock_run_command.assert_called_once_with(
            expected_single_branch_clone_command(test_branch, source_url, Path("/tmp/source"))
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_clone_source_repo_for_commit_discovery_keeps_prod_tag_full_clone(
        self, mock_run_command
    ):
        source_url = "https://example.com/source.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2.7",
            source_ref="tagsha123",
            config_sha="local",
            workflow_name="prod_r8.2.7",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch="v8.2.7",
                    ref="tagsha123",
                )
            ),
            release_tag="r8.2.7",
        )

        sync_repo_with_copybara.clone_source_repo_for_commit_discovery(
            sync,
            Path("/tmp/source"),
        )

        mock_run_command.assert_called_once_with(
            "git clone --filter=blob:none --no-checkout "
            f"{sync_repo_with_copybara.shell_quote(source_url)} "
            f"{sync_repo_with_copybara.shell_quote(Path('/tmp/source'))}"
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_clone_source_repo_for_commit_discovery_uses_local_source_mirror_branch(
        self, mock_run_command
    ):
        source_url = "/tmp/source-mirror.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.0",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.0",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_source_url="file:///tmp/copybara-output/source-mirror.git",
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch="v8.0",
                    ref="headsha",
                )
            ),
        )

        sync_repo_with_copybara.clone_source_repo_for_commit_discovery(
            sync,
            Path("/tmp/source"),
        )

        mock_run_command.assert_called_once_with(
            expected_single_branch_clone_command(
                "copybara_sync_source_v8_0", source_url, Path("/tmp/source")
            )
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.remove_paths_from_repo")
    @patch("buildscripts.copybara.sync_repo_with_copybara.copy_paths_into_repo")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_untracked_paths")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_changed_paths_between_refs")
    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_create_patched_test_source_repo_rebuilds_on_copybara_base_from_patch_base(
        self,
        mock_run_command,
        mock_mkdtemp,
        mock_list_changed_paths_between_refs,
        mock_list_untracked_paths,
        mock_copy_paths_into_repo,
        mock_remove_paths_from_repo,
    ):
        patched_source_dir = Path("/tmp/patched-source")
        mock_mkdtemp.return_value = str(patched_source_dir)
        mock_list_changed_paths_between_refs.return_value = (
            [Path("tracked.txt")],
            [Path("deleted.txt")],
        )
        mock_list_untracked_paths.return_value = [
            Path(".copybara_release_fragments/v0_0_0.sky"),
            Path(".evergreen.yml"),
            Path("tmp_copybara/config_bundle/copy.bara.sky"),
            Path("new.txt"),
        ]
        mock_run_command.side_effect = ["", "", "", "M tracked.txt\n", ""]

        result = sync_repo_with_copybara.create_patched_test_source_repo(
            "/repo",
            "copybarabase123",
            "patchbase456",
            "patch123",
        )

        self.assertEqual(result, patched_source_dir)
        mock_list_changed_paths_between_refs.assert_called_once_with("/repo", "patchbase456")
        mock_list_untracked_paths.assert_called_once_with("/repo")
        mock_copy_paths_into_repo.assert_called_once_with(
            "/repo",
            patched_source_dir,
            [Path("new.txt"), Path("tracked.txt")],
        )
        mock_remove_paths_from_repo.assert_called_once_with(
            patched_source_dir,
            [Path("deleted.txt")],
        )
        self.assertEqual(
            mock_run_command.call_args_list[0].args[0],
            f"git clone --shared --no-checkout {sync_repo_with_copybara.shell_quote('/repo')} "
            f"{sync_repo_with_copybara.shell_quote(patched_source_dir)}",
        )
        self.assertEqual(
            mock_run_command.call_args_list[1].args[0],
            "git -C "
            f"{sync_repo_with_copybara.shell_quote(patched_source_dir)} "
            f"checkout --detach {sync_repo_with_copybara.shell_quote('copybarabase123')}",
        )
        for command_call in mock_run_command.call_args_list:
            self.assertNotIn(" apply ", command_call.args[0])

    def test_create_patched_test_source_repo_collapses_patch_diff_onto_copybara_base(self):
        os.chdir(Path(__file__).resolve().parents[2])
        with repo_temp_directory() as tmpdir:
            repo_dir = Path(tmpdir) / "repo"
            repo_dir.mkdir()
            # Quote host paths so the commands also work through cmd.exe on Windows, where
            # tempfile directories may contain spaces.
            repo_dir_arg = sync_repo_with_copybara.shell_quote(repo_dir)
            sync_repo_with_copybara.run_command(f"git -C {repo_dir_arg} init")
            sync_repo_with_copybara.run_command(
                f'git -C {repo_dir_arg} config --local user.email "test@example.com"'
            )
            sync_repo_with_copybara.run_command(
                f'git -C {repo_dir_arg} config --local user.name "Test User"'
            )
            sync_repo_with_copybara.run_command(
                f"git -C {repo_dir_arg} config --local commit.gpgsign false"
            )

            tracked_file = repo_dir / "tracked.txt"
            tracked_file.write_text("base\n")
            sync_repo_with_copybara.run_command(f"git -C {repo_dir_arg} add tracked.txt")
            sync_repo_with_copybara.run_command(f'git -C {repo_dir_arg} commit -m "copybara base"')
            copybara_base_revision = sync_repo_with_copybara.run_command(
                f"git -C {repo_dir_arg} rev-parse HEAD"
            ).strip()

            tracked_file.write_text("intermediate\n")
            (repo_dir / "upstream_only.txt").write_text("upstream only\n")
            sync_repo_with_copybara.run_command(
                f"git -C {repo_dir_arg} add tracked.txt upstream_only.txt"
            )
            sync_repo_with_copybara.run_command(f'git -C {repo_dir_arg} commit -m "patch base"')
            patch_base_revision = sync_repo_with_copybara.run_command(
                f"git -C {repo_dir_arg} rev-parse HEAD"
            ).strip()

            tracked_file.write_text("current workspace\n")
            (repo_dir / "new.txt").write_text("new file\n")

            patched_repo_dir = sync_repo_with_copybara.create_patched_test_source_repo(
                str(repo_dir),
                copybara_base_revision,
                patch_base_revision,
                "patch123",
            )
            try:
                patched_repo_dir_arg = sync_repo_with_copybara.shell_quote(patched_repo_dir)
                self.assertEqual(
                    (patched_repo_dir / "tracked.txt").read_text(), "current workspace\n"
                )
                self.assertEqual((patched_repo_dir / "new.txt").read_text(), "new file\n")
                self.assertFalse((patched_repo_dir / "upstream_only.txt").exists())
                self.assertEqual(
                    sync_repo_with_copybara.run_command(
                        f"git -C {patched_repo_dir_arg} rev-list --count "
                        f"{copybara_base_revision}..HEAD"
                    ).strip(),
                    "1",
                )
                self.assertEqual(
                    sync_repo_with_copybara.run_command(
                        f"git -C {patched_repo_dir_arg} rev-parse HEAD~1"
                    ).strip(),
                    copybara_base_revision,
                )
                self.assertEqual(
                    sync_repo_with_copybara.run_command(
                        f"git -C {patched_repo_dir_arg} log -1 --pretty=%s"
                    ).strip(),
                    "Evergreen patch for version_id patch123",
                )
            finally:
                shutil.rmtree(patched_repo_dir, ignore_errors=True)

    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_create_test_source_repo_from_branch_clones_existing_branch(
        self,
        mock_run_command,
        mock_mkdtemp,
    ):
        source_branch_dir = Path("/tmp/source-branch")
        mock_mkdtemp.return_value = str(source_branch_dir)

        result = sync_repo_with_copybara.create_test_source_repo_from_branch(
            "https://example.com/source.git",
            "daniel.moody/8.3_test_branch",
        )

        self.assertEqual(result, source_branch_dir)
        mock_run_command.assert_called_once_with(
            expected_single_branch_clone_command(
                "daniel.moody/8.3_test_branch",
                "https://example.com/source.git",
                source_branch_dir,
            )
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.push_test_destination_branch")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_patched_test_source_repo")
    @patch("buildscripts.copybara.sync_repo_with_copybara.is_current_repo_origin")
    def test_push_test_branches_pushes_clean_destination_and_patched_source(
        self,
        mock_is_current_repo_origin,
        mock_create_patched_test_source_repo,
        mock_branch_exists_remote,
        mock_push_test_destination_branch,
        mock_run_command,
    ):
        mock_is_current_repo_origin.return_value = True
        patched_source_dir = Path("/tmp/patched-source")
        mock_create_patched_test_source_repo.return_value = patched_source_dir
        mock_branch_exists_remote.return_value = True

        test_branch = "copybara_test_branch_patch123_v8.2"
        source_url = "https://example.com/source.git"
        destination_url = "https://example.com/destination.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref=test_branch,
            config_sha="local",
            workflow_name="test_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=test_branch,
                    ref=test_branch,
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_url,
                    repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                    branch=test_branch,
                ),
            ),
            last_rev="privatebase123",
            test_baseline=sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="privatebase123",
                destination_base_revision="publicbase456",
                public_branch="v8.2",
            ),
        )

        sync_repo_with_copybara.push_test_branches(
            "/repo",
            [sync],
            "patch123",
            patch_base_revision="patchbase456",
            public_repo_url="https://example.com/public.git",
            source_repo_url=source_url,
        )

        mock_create_patched_test_source_repo.assert_called_once_with(
            "/repo",
            "privatebase123",
            "patchbase456",
            "patch123",
        )
        mock_push_test_destination_branch.assert_called_once_with(
            public_repo_url="https://example.com/public.git",
            public_branch="v8.2",
            destination_url=destination_url,
            destination_branch=test_branch,
            destination_base_revision="publicbase456",
        )
        mock_run_command.assert_has_calls(
            [
                call(
                    "git push "
                    f"{sync_repo_with_copybara.shell_quote(source_url)} --delete "
                    f"{sync_repo_with_copybara.shell_quote(test_branch)}"
                ),
                call(
                    "git push "
                    f"{sync_repo_with_copybara.shell_quote(destination_url)} --delete "
                    f"{sync_repo_with_copybara.shell_quote(test_branch)}"
                ),
                call(
                    f"git -C {sync_repo_with_copybara.shell_quote(patched_source_dir)} push "
                    f"{sync_repo_with_copybara.shell_quote(source_url)} "
                    f"{sync_repo_with_copybara.shell_quote(f'HEAD:refs/heads/{test_branch}')}"
                ),
            ]
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.push_test_destination_branch")
    @patch("buildscripts.copybara.sync_repo_with_copybara.tag_exists_remote")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_test_source_repo_from_branch")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_patched_test_source_repo")
    @patch("buildscripts.copybara.sync_repo_with_copybara.is_current_repo_origin")
    def test_push_test_branches_uses_source_branch_override(
        self,
        mock_is_current_repo_origin,
        mock_create_patched_test_source_repo,
        mock_create_test_source_repo_from_branch,
        mock_branch_exists_remote,
        mock_tag_exists_remote,
        mock_push_test_destination_branch,
        mock_run_command,
    ):
        mock_is_current_repo_origin.return_value = True
        source_branch_dir = Path("/tmp/source-branch")
        mock_create_test_source_repo_from_branch.return_value = source_branch_dir
        mock_branch_exists_remote.return_value = True
        mock_tag_exists_remote.return_value = False

        test_branch = "copybara_test_branch_patch123_v8.2"
        source_url = "https://example.com/source.git"
        destination_url = "https://example.com/destination.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref=test_branch,
            config_sha="local",
            workflow_name="test_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=test_branch,
                    ref=test_branch,
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_url,
                    repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                    branch=test_branch,
                ),
            ),
            last_rev="privatebase123",
            test_baseline=sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="privatebase123",
                destination_base_revision="publicbase456",
                public_branch="v8.2",
            ),
        )

        sync_repo_with_copybara.push_test_branches(
            "/repo",
            [sync],
            "patch123",
            patch_base_revision="patchbase456",
            public_repo_url="https://example.com/public.git",
            source_repo_url=source_url,
            test_source_branch="daniel.moody/8.3_test_branch",
        )

        mock_create_patched_test_source_repo.assert_not_called()
        mock_create_test_source_repo_from_branch.assert_called_once_with(
            source_url,
            "daniel.moody/8.3_test_branch",
        )
        mock_push_test_destination_branch.assert_called_once()
        self.assertEqual(
            mock_run_command.call_args_list[-1].args[0],
            f"git -C {sync_repo_with_copybara.shell_quote(source_branch_dir)} push "
            f"{sync_repo_with_copybara.shell_quote(source_url)} "
            f"{sync_repo_with_copybara.shell_quote(f'HEAD:refs/heads/{test_branch}')}",
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.push_test_destination_branch")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_patched_test_source_repo")
    @patch("buildscripts.copybara.sync_repo_with_copybara.is_current_repo_origin")
    def test_push_test_branches_uses_test_branch_for_sync_tag(
        self,
        mock_is_current_repo_origin,
        mock_create_patched_test_source_repo,
        mock_branch_exists_remote,
        mock_push_test_destination_branch,
        mock_run_command,
    ):
        mock_is_current_repo_origin.return_value = True
        patched_source_dir = Path("/tmp/patched-source")
        mock_create_patched_test_source_repo.return_value = patched_source_dir
        mock_branch_exists_remote.return_value = True

        release_tag = "r0.0.0-copybara-test-tag-patch123"
        test_branch = "copybara_test_branch_patch123_v0.0.0-copybara-test-tag-patch123"
        source_url = "https://example.com/source.git"
        destination_url = "https://example.com/destination.git"
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v0.0.0-copybara-test-tag-patch123",
            source_ref=test_branch,
            config_sha="local",
            workflow_name=f"test_{release_tag}",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=source_url,
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch=test_branch,
                    ref=test_branch,
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_url,
                    repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                    branch=test_branch,
                ),
            ),
            last_rev="privatebase123",
            test_baseline=sync_repo_with_copybara.TestWorkflowBaseline(
                source_last_rev="privatebase123",
                destination_base_revision="publicbase456",
                public_branch="master",
            ),
            release_tag=release_tag,
        )

        sync_repo_with_copybara.push_test_branches(
            "/repo",
            [sync],
            "patch123",
            patch_base_revision="patchbase456",
            public_repo_url="https://example.com/public.git",
            source_repo_url=source_url,
        )

        mock_push_test_destination_branch.assert_called_once_with(
            public_repo_url="https://example.com/public.git",
            public_branch="master",
            destination_url=destination_url,
            destination_branch=test_branch,
            destination_base_revision="publicbase456",
        )
        mock_run_command.assert_has_calls(
            [
                call(
                    "git push "
                    f"{sync_repo_with_copybara.shell_quote(source_url)} --delete "
                    f"{sync_repo_with_copybara.shell_quote(test_branch)}"
                ),
                call(
                    "git push "
                    f"{sync_repo_with_copybara.shell_quote(destination_url)} --delete "
                    f"{sync_repo_with_copybara.shell_quote(test_branch)}"
                ),
                call(
                    f"git -C {sync_repo_with_copybara.shell_quote(patched_source_dir)} push "
                    f"{sync_repo_with_copybara.shell_quote(source_url)} "
                    f"{sync_repo_with_copybara.shell_quote(f'HEAD:refs/heads/{test_branch}')}"
                ),
            ]
        )


class TestTestReleaseTagPublishing(CopybaraTestCase):
    @patch("buildscripts.copybara.sync_repo_with_copybara.shutil.rmtree")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp",
        return_value="/tmp/copybara-test-tag-destination",
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.delete_remote_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_publish_test_release_tag_pushes_destination_branch_head(
        self,
        mock_run_command,
        mock_delete_remote_tag,
        mock_mkdtemp,
        mock_rmtree,
    ):
        mock_run_command.side_effect = ["", "destsha123\n", ""]
        release_tag = "r0.0.0-copybara-test-tag-patch123"
        destination_branch = "copybara_test_branch_patch123_v0.0.0-copybara-test-tag-patch123"
        destination_url = sync_repo_with_copybara.TEST_REPO_URL
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v0.0.0-copybara-test-tag-patch123",
            source_ref=destination_branch,
            config_sha="local",
            workflow_name=f"test_{release_tag}",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=destination_url,
                    repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                    branch=destination_branch,
                ),
            ),
            release_tag=release_tag,
        )
        tokens = {
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        authenticated_destination_url = sync_repo_with_copybara.auth_github_url(
            destination_url, "test-token"
        )

        sync_repo_with_copybara.publish_test_release_tag(sync, tokens)

        mock_mkdtemp.assert_called_once_with(prefix="copybara_test_tag_destination_")
        mock_delete_remote_tag.assert_called_once_with(authenticated_destination_url, release_tag)
        destination_repo_dir = Path("/tmp/copybara-test-tag-destination")
        mock_run_command.assert_has_calls(
            [
                call(
                    " ".join(
                        [
                            "git",
                            "clone",
                            "--filter=blob:none",
                            "--no-checkout",
                            "--single-branch",
                            "-b",
                            sync_repo_with_copybara.shell_quote(destination_branch),
                            sync_repo_with_copybara.shell_quote(authenticated_destination_url),
                            sync_repo_with_copybara.shell_quote(destination_repo_dir),
                        ]
                    )
                ),
                call(
                    f"git -C {sync_repo_with_copybara.shell_quote(destination_repo_dir)} "
                    "rev-parse HEAD"
                ),
                call(
                    " ".join(
                        [
                            "git",
                            "-C",
                            sync_repo_with_copybara.shell_quote(destination_repo_dir),
                            "push",
                            sync_repo_with_copybara.shell_quote(authenticated_destination_url),
                            sync_repo_with_copybara.shell_quote(f"HEAD:refs/tags/{release_tag}"),
                        ]
                    )
                ),
            ]
        )
        mock_rmtree.assert_called_once_with(destination_repo_dir, ignore_errors=True)


class TestCopybaraSlackNotifications(CopybaraTestCase):
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_failure_messages_notify_automation_and_copybara_channels(self, mock_get_api):
        sync_repo_with_copybara.send_failure_message_to_slack(
            {"task_id": "failed-task"}, "migration failed"
        )
        calls = mock_get_api.return_value.send_slack_message.call_args_list
        self.assertEqual(
            [invocation.kwargs["target"] for invocation in calls],
            ["#devprod-build-automation", "#devprod-server-copybara"],
        )
        self.assertEqual(calls[0].kwargs["msg"], calls[1].kwargs["msg"])
        self.assertIn("migration failed", calls[1].kwargs["msg"])
        self.assertIn("https://spruce.mongodb.com/task/failed-task", calls[1].kwargs["msg"])

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_failure_message_attempts_copybara_channel_when_automation_send_fails(
        self, mock_get_api
    ):
        mock_get_api.return_value.send_slack_message.side_effect = [
            RuntimeError("unavailable"),
            None,
        ]
        with redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, "unavailable"):
            sync_repo_with_copybara.send_failure_message_to_slack({}, "migration failed")
        self.assertEqual(
            [
                invocation.kwargs["target"]
                for invocation in mock_get_api.return_value.send_slack_message.call_args_list
            ],
            ["#devprod-build-automation", "#devprod-server-copybara"],
        )


class TestBlockedBranches(CopybaraTestCase):
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_unblocked_branches_do_not_notify(self, mock_get_api):
        for expansions in ({}, {"copybara_blocked_branches": ""}):
            with self.subTest(expansions=expansions):
                self.assertEqual(
                    sync_repo_with_copybara.skip_blocked_branches(["master", "v8.2"], expansions),
                    ["master", "v8.2"],
                )
        mock_get_api.assert_not_called()

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_exact_branch_names_are_blocked_and_notify_channel_by_default(self, mock_get_api):
        expansions = {
            "copybara_blocked_branches": " v8.2, master, v8.2, ,",
            "task_id": "blocked-task",
        }
        self.assertEqual(
            sync_repo_with_copybara.skip_blocked_branches(
                ["master", "v8.2", "v8.2-hotfix", "v8.3"], expansions
            ),
            ["v8.2-hotfix", "v8.3"],
        )
        calls = mock_get_api.return_value.send_slack_message.call_args_list
        self.assertEqual(
            [invocation.kwargs["target"] for invocation in calls],
            ["#devprod-build-triager", "#devprod-server-copybara"],
        )
        kwargs = calls[0].kwargs
        self.assertEqual(kwargs["msg"], calls[1].kwargs["msg"])
        self.assertIn("master, v8.2", kwargs["msg"])
        self.assertIn("https://spruce.mongodb.com/task/blocked-task", kwargs["msg"])
        self.assertIn("copybara_blocked_branches", kwargs["msg"])

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_release_tag_cannot_bypass_block_on_its_public_branch(self, mock_get_api):
        self.assertEqual(
            sync_repo_with_copybara.skip_blocked_branches(
                ["r8.2.12", "r8.2.12-hotfix", "r8.2.13"],
                {"copybara_blocked_branches": "v8.2.12,v8.2.12-hotfix"},
            ),
            ["r8.2.13"],
        )
        self.assertEqual(mock_get_api.return_value.send_slack_message.call_count, 2)

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_notifies_each_configured_recipient_in_order_without_duplicates(self, mock_get_api):
        sync_repo_with_copybara.skip_blocked_branches(
            ["master"],
            {
                "copybara_blocked_branches": "master",
                "copybara_blocked_branch_slack_users": (
                    " U015DB374TZ, #devprod-build-triager, #devprod-server-copybara,"
                    " U015DB374TZ, #devprod-server-copybara, ,"
                ),
            },
        )
        self.assertEqual(
            [
                invocation.kwargs["target"]
                for invocation in mock_get_api.return_value.send_slack_message.call_args_list
            ],
            ["U015DB374TZ", "#devprod-build-triager", "#devprod-server-copybara"],
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_notification_failure_still_skips_and_attempts_remaining_recipients(self, mock_get_api):
        mock_get_api.return_value.send_slack_message.side_effect = [
            RuntimeError("unavailable"),
            None,
            None,
        ]
        with redirect_stdout(io.StringIO()) as output:
            self.assertEqual(
                sync_repo_with_copybara.skip_blocked_branches(
                    ["master"],
                    {
                        "copybara_blocked_branches": "master",
                        "copybara_blocked_branch_slack_users": "U015DB374TZ,USECOND",
                    },
                ),
                [],
            )
        self.assertEqual(mock_get_api.return_value.send_slack_message.call_count, 3)
        self.assertEqual(
            mock_get_api.return_value.send_slack_message.call_args.kwargs["target"],
            "#devprod-server-copybara",
        )
        self.assertIn("WARNING", output.getvalue())

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    def test_api_initialization_failure_still_skips(self, mock_get_api):
        mock_get_api.side_effect = RuntimeError("unavailable")
        with redirect_stdout(io.StringIO()) as output:
            self.assertEqual(
                sync_repo_with_copybara.skip_blocked_branches(
                    ["master"], {"copybara_blocked_branches": "master"}
                ),
                [],
            )
        self.assertIn("WARNING", output.getvalue())

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    def test_main_returns_success_before_sync_setup_when_all_requests_are_blocked(
        self, mock_read_config, mock_image, mock_tokens, mock_get_api
    ):
        mock_read_config.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
            "copybara_blocked_branches": "master,v8.2.12",
        }
        argv = ["sync_repo_with_copybara.py", "--workflow=prod", "--branches=master,r8.2.12"]
        with patch.object(sys, "argv", argv):
            self.assertIsNone(sync_repo_with_copybara.main())
        mock_tokens.assert_not_called()
        mock_image.assert_not_called()
        self.assertEqual(mock_get_api.return_value.send_slack_message.call_count, 2)

    def test_main_skips_synthetic_test_tag_blocked_by_tag_or_public_branch_name(self):
        module = "buildscripts.copybara.sync_repo_with_copybara"
        release_tag = "r0.0.0-copybara-test-tag-patch123"
        public_branch = "v0.0.0-copybara-test-tag-patch123"
        for blocked_name in (release_tag, public_branch):
            for block_master in (False, True):
                with (
                    self.subTest(blocked_name=blocked_name, block_master=block_master),
                    repo_temp_directory() as tmpdir,
                    patch(f"{module}.read_config_file") as mock_read_config,
                    patch(f"{module}.get_copybara_tokens") as mock_tokens,
                    patch(f"{module}.get_local_copybara_config_bundle") as mock_bundle,
                    patch(f"{module}.ensure_generated_copybara_evergreen_is_current"),
                    patch(f"{module}.pull_copybara_image") as mock_image,
                    patch(f"{module}.create_mongodb_bot_gitconfig"),
                    patch(f"{module}.get_test_workflow_base_revision", return_value="base-sha"),
                    patch(f"{module}.resolve_test_workflow_baseline") as mock_baseline,
                    patch(f"{module}.prepare_branch_sync") as mock_prepare,
                    patch(f"{module}.push_test_branches") as mock_push,
                    patch(f"{module}.run_branch_commit_sync") as mock_sync,
                    patch(f"{module}.publish_test_release_tag") as mock_publish,
                    patch(f"{module}.get_evergreen_api") as mock_get_api,
                    patch.object(
                        sys,
                        "argv",
                        [
                            "sync_repo_with_copybara.py",
                            "--workflow=test",
                            "--branches=master",
                            "--test-sync-tag",
                        ],
                    ),
                ):
                    mock_read_config.return_value = {
                        "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
                        "version_id": "patch123",
                        "copybara_blocked_branches": blocked_name
                        + (",master" if block_master else ""),
                    }
                    mock_tokens.return_value = {
                        sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "public-token",
                        sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                    }
                    base_config_path = Path(tmpdir) / "copy.bara.sky"
                    write_base_copybara_config(base_config_path)
                    mock_bundle.return_value = sync_repo_with_copybara.CopybaraConfigBundle(
                        config_sha="local",
                        bundle_dir=Path(tmpdir),
                        base_config_path=base_config_path,
                        path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                        path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                        branch_to_fragment={"master": Path(tmpdir) / "master.sky"},
                    )
                    mock_prepare.side_effect = lambda **kwargs: MagicMock(
                        branch=kwargs["branch"], release_tag=kwargs["release_tag"]
                    )
                    mock_sync.side_effect = lambda sync, tokens: (
                        sync_repo_with_copybara.BranchCommitSyncResult(branch=sync.branch)
                    )

                    self.assertIsNone(sync_repo_with_copybara.main())

                    mock_publish.assert_not_called()
                    self.assertEqual(mock_get_api.return_value.send_slack_message.call_count, 2)
                    self.assertIn(
                        release_tag,
                        mock_get_api.return_value.send_slack_message.call_args.kwargs["msg"],
                    )
                    if block_master:
                        mock_image.assert_not_called()
                        mock_prepare.assert_not_called()
                        mock_push.assert_not_called()
                        mock_sync.assert_not_called()
                        mock_baseline.assert_not_called()
                    else:
                        mock_prepare.assert_called_once()
                        self.assertEqual(mock_prepare.call_args.kwargs["branch"], "master")
                        mock_sync.assert_called_once()
                        mock_push.assert_called_once()
                        self.assertEqual(len(mock_push.call_args.kwargs["prepared_syncs"]), 1)

    def test_main_syncs_only_allowed_branches_for_explicit_default_and_test_requests(self):
        module = "buildscripts.copybara.sync_repo_with_copybara"
        cases = [
            ["--workflow=prod", "--prod-destination=test", "--branches=master,v8.2"],
            ["--workflow=prod", "--prod-destination=test"],
            ["--workflow=test", "--branches=master,v8.2"],
            ["--workflow=test"],
        ]
        for args in cases:
            with (
                self.subTest(args=args),
                patch(f"{module}.read_config_file") as mock_read_config,
                patch(f"{module}.get_copybara_tokens") as mock_tokens,
                patch(f"{module}.get_local_copybara_config_bundle") as mock_bundle,
                patch(f"{module}.get_configured_copybara_urls") as mock_urls,
                patch(f"{module}.ensure_generated_copybara_evergreen_is_current"),
                patch(f"{module}.pull_copybara_image") as mock_pull_image,
                patch(f"{module}.create_mongodb_bot_gitconfig"),
                patch(f"{module}.get_remote_branch_head", return_value="source-sha") as mock_head,
                patch(f"{module}.get_sync_branch_target_ref", return_value=None),
                patch(f"{module}.get_test_workflow_base_revision", return_value="base-sha"),
                patch(f"{module}.get_test_workflow_source_branch_override", return_value=None),
                patch(f"{module}.resolve_test_workflow_requested_branches") as mock_requests,
                patch(f"{module}.resolve_test_workflow_baseline") as mock_baseline,
                patch(f"{module}.prepare_branch_sync") as mock_prepare,
                patch(f"{module}.push_test_branches"),
                patch(f"{module}.run_branch_commit_sync") as mock_sync,
                patch(f"{module}.get_evergreen_api") as mock_get_api,
                patch.object(sys, "argv", ["sync_repo_with_copybara.py", *args]),
            ):
                mock_read_config.return_value = {
                    "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
                    "copybara_blocked_branches": "v8.2",
                }
                mock_tokens.return_value = {
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "public-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                }
                mock_bundle.return_value.branch_to_fragment = {
                    "master": Path("master.sky"),
                    "v8.2": Path("v8_2.sky"),
                }
                mock_urls.return_value = sync_repo_with_copybara.ConfiguredCopybaraUrls(
                    source_url=sync_repo_with_copybara.SOURCE_REPO_URL,
                    prod_url=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                    test_url=sync_repo_with_copybara.TEST_REPO_URL,
                )
                # A test base-branch override selects v8.2 even without --branches.
                mock_requests.return_value = ("master,v8.2", "v8.2")
                mock_prepare.return_value = MagicMock(branch="master", release_tag=None)
                mock_sync.return_value = sync_repo_with_copybara.BranchCommitSyncResult(
                    branch="master", discovered_commits=0, migrated_commits=0
                )

                sync_repo_with_copybara.main()

                mock_pull_image.assert_called_once_with()
                mock_prepare.assert_called_once()
                self.assertEqual(mock_prepare.call_args.kwargs["branch"], "master")
                mock_sync.assert_called_once()
                self.assertEqual(mock_get_api.return_value.send_slack_message.call_count, 2)
                if args[0] == "--workflow=test":
                    mock_baseline.assert_called_once()
                    self.assertEqual(mock_baseline.call_args.kwargs["branch"], "master")
                else:
                    mock_head.assert_called_once()
                    self.assertEqual(mock_head.call_args.args[1], "master")


class TestMainWorkflow(CopybaraTestCase):
    def test_main_skips_config_head_mismatch_only_on_waterfall(self):
        runner = sync_repo_with_copybara
        for requester in ("commit", "ad_hoc"):
            with self.subTest(requester=requester), repo_temp_directory() as tmpdir:
                expansions = {
                    "project": runner.EXPECTED_EVERGREEN_PROJECT,
                    "requester": requester,
                    "task_id": "copybara-task",
                }
                argv = ["sync_repo_with_copybara.py", "--workflow=prod", "--branches=master"]
                with (
                    patch.object(sys, "argv", argv),
                    patch.object(runner.os, "getcwd", return_value=tmpdir),
                    patch.object(runner, "read_config_file", return_value=expansions),
                    patch.object(
                        runner,
                        "get_copybara_tokens",
                        return_value={
                            runner.SOURCE_REPO_URL: "source-token",
                            runner.PUBLIC_GITHUB_APP_REPO_URL: "public-token",
                        },
                    ),
                    patch.object(runner, "get_remote_branch_head", return_value="old-head"),
                    patch.object(runner, "run_git_remote_command"),
                    patch.object(runner, "run_command", side_effect=["", "new-head\n"]),
                    patch.object(runner, "pull_copybara_image") as mock_pull_image,
                    patch.object(runner, "get_evergreen_api") as mock_get_api,
                    redirect_stdout(io.StringIO()) as output,
                ):
                    if requester == "commit":
                        send_slack = mock_get_api.return_value.send_slack_message
                        send_slack.side_effect = [RuntimeError("unavailable"), None]
                        self.assertIsNone(runner.main())
                        self.assertEqual(
                            [send.kwargs["target"] for send in send_slack.call_args_list],
                            ["#devprod-build-automation", "#devprod-server-copybara"],
                        )
                        for send in send_slack.call_args_list:
                            message = send.kwargs["msg"]
                            self.assertIn("Copybara sync skipped", message)
                            self.assertIn(
                                "resolved new-head, expected latest master HEAD old-head", message
                            )
                            self.assertIn("https://spruce.mongodb.com/task/copybara-task", message)
                        self.assertIn(
                            "Could not send Copybara Slack notification", output.getvalue()
                        )
                    else:
                        with self.assertRaises(SystemExit) as failure:
                            runner.main()
                        self.assertEqual(failure.exception.code, 1)
                        mock_get_api.assert_not_called()
                    mock_pull_image.assert_not_called()

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_pulls_published_copybara_image(self, mock_run_command):
        sync_repo_with_copybara.pull_copybara_image()

        mock_run_command.assert_called_once_with(
            f"docker pull {sync_repo_with_copybara.COPYBARA_DOCKER_IMAGE}"
        )
        self.assertRegex(
            sync_repo_with_copybara.COPYBARA_DOCKER_IMAGE,
            r"\Apublic\.ecr\.aws/w3i8j1a8/devprod-build@sha256:[0-9a-f]{64}\Z",
        )

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.handle_failure")
    @patch("buildscripts.copybara.sync_repo_with_copybara.publish_test_release_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.push_test_branches")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_test_workflow_baseline")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_test_workflow_source_branch_override")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_test_workflow_requested_branches")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_local_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_test_workflow_base_revision")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_runs_test_migration_after_successful_dry_run(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_get_test_workflow_base_revision,
        mock_get_local_copybara_config_bundle,
        mock_resolve_test_workflow_requested_branches,
        mock_get_test_workflow_source_branch_override,
        mock_resolve_test_workflow_baseline,
        mock_prepare_branch_sync,
        mock_push_test_branches,
        mock_run_branch_commit_sync,
        mock_publish_test_release_tag,
        mock_handle_failure,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
            "version_id": "patch123",
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.side_effect = [tokens, tokens]
        mock_get_test_workflow_base_revision.return_value = "base123"
        mock_resolve_test_workflow_requested_branches.return_value = ("v8.2", "v8.2")
        mock_get_test_workflow_source_branch_override.return_value = "daniel.moody/v8.2_test_branch"
        test_baseline = sync_repo_with_copybara.TestWorkflowBaseline(
            source_last_rev="private123",
            destination_base_revision="public456",
            public_branch="v8.2",
        )
        mock_resolve_test_workflow_baseline.return_value = test_baseline

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            fragment_path = Path(tmpdir) / "v8_2.sky"
            write_base_copybara_config(base_config_path)
            fragment_path.write_text('sync_branch("v8.2", target_ref = "r8.2.7")\n')
            mock_get_local_copybara_config_bundle.return_value = (
                sync_repo_with_copybara.CopybaraConfigBundle(
                    config_sha="local",
                    bundle_dir=Path(tmpdir),
                    base_config_path=base_config_path,
                    path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                    path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                    branch_to_fragment={"v8.2": fragment_path},
                )
            )
            prepared_sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="v8.2",
                source_ref="copybara_test_branch_patch123_v8.2",
                config_sha="local",
                workflow_name="test_v8.2",
                config_file=Path(tmpdir) / "generated.sky",
                preview_dir=Path(tmpdir) / "preview",
                docker_command=("echo",),
                copybara_config=sync_repo_with_copybara.CopybaraConfig(
                    source=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url="https://example.com/source.git",
                        repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                        branch="copybara_test_branch_patch123_v8.2",
                        ref="copybara_test_branch_patch123_v8.2",
                    ),
                    destination=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url="https://example.com/destination.git",
                        repo_name=sync_repo_with_copybara.TEST_REPO_NAME,
                        branch="copybara_test_branch_patch123_v8.2",
                    ),
                ),
                last_rev="private123",
                test_baseline=test_baseline,
            )
            mock_prepare_branch_sync.return_value = prepared_sync
            mock_run_branch_commit_sync.return_value = (
                sync_repo_with_copybara.BranchCommitSyncResult(
                    branch="v8.2",
                    discovered_commits=1,
                    migrated_commits=1,
                )
            )

            argv = ["buildscripts/copybara/sync_repo_with_copybara.py", "--workflow=test"]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()

        mock_prepare_branch_sync.assert_called_once_with(
            current_dir="/repo",
            workflow="test",
            branch="v8.2",
            source_ref="private123",
            config_bundle=mock_get_local_copybara_config_bundle.return_value,
            fragment_path=fragment_path,
            tokens_map=tokens,
            test_branch_prefix="copybara_test_branch_patch123",
            test_baseline=test_baseline,
            expansions=mock_read_config_file.return_value,
            release_tag=None,
            release_source_commit=None,
            target_ref=None,
            target_source_commit=None,
            s3_lock_config=sync_repo_with_copybara.CopybaraS3LockConfig(
                bucket=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_BUCKET,
                prefix=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_PREFIX,
                ttl_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_TTL_SECONDS,
                poll_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_POLL_SECONDS,
            ),
        )
        mock_push_test_branches.assert_called_once()
        self.assertEqual(
            mock_push_test_branches.call_args.kwargs["patch_base_revision"],
            "base123",
        )
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_run_branch_commit_sync.assert_called_once_with(prepared_sync, tokens)
        mock_publish_test_release_tag.assert_not_called()
        mock_handle_failure.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.handle_failure")
    @patch("buildscripts.copybara.sync_repo_with_copybara.publish_test_release_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.push_test_branches")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_test_workflow_baseline")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_test_workflow_source_branch_override")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_test_workflow_requested_branches")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_local_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_test_workflow_base_revision")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_adds_synthetic_test_tag_when_requested(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_get_test_workflow_base_revision,
        mock_get_local_copybara_config_bundle,
        mock_resolve_test_workflow_requested_branches,
        mock_get_test_workflow_source_branch_override,
        mock_resolve_test_workflow_baseline,
        mock_prepare_branch_sync,
        mock_push_test_branches,
        mock_run_branch_commit_sync,
        mock_publish_test_release_tag,
        mock_handle_failure,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
            "version_id": "patch123",
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = tokens
        mock_get_test_workflow_base_revision.return_value = "base123"
        mock_resolve_test_workflow_requested_branches.return_value = ("master", None)
        mock_get_test_workflow_source_branch_override.return_value = None
        test_baseline = sync_repo_with_copybara.TestWorkflowBaseline(
            source_last_rev="private123",
            destination_base_revision="public456",
            public_branch="master",
        )
        mock_resolve_test_workflow_baseline.return_value = test_baseline

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            fragment_path = Path(tmpdir) / "master.sky"
            write_base_copybara_config(base_config_path)
            fragment_path.write_text('sync_branch("master")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="local",
                bundle_dir=Path(tmpdir),
                base_config_path=base_config_path,
                path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                branch_to_fragment={"master": fragment_path},
            )
            mock_get_local_copybara_config_bundle.return_value = config_bundle

            def prepare_side_effect(**kwargs):
                return sync_repo_with_copybara.PreparedBranchSync(
                    branch=kwargs["branch"],
                    source_ref=kwargs["source_ref"],
                    config_sha="local",
                    workflow_name=sync_repo_with_copybara.get_prepared_copybara_workflow_name(
                        kwargs["workflow"],
                        kwargs["branch"],
                        kwargs["release_tag"],
                    ),
                    config_file=Path(tmpdir) / f"{kwargs['branch']}.sky",
                    preview_dir=Path(tmpdir) / "preview",
                    docker_command=("echo",),
                    release_tag=kwargs["release_tag"],
                )

            mock_prepare_branch_sync.side_effect = prepare_side_effect
            mock_run_branch_commit_sync.side_effect = lambda sync, tokens: (
                sync_repo_with_copybara.BranchCommitSyncResult(branch=sync.branch)
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=test",
                "--branches=master",
                "--test-sync-tag",
            ]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()
            tag_fragment_contents = (
                mock_prepare_branch_sync.call_args_list[1].kwargs["fragment_path"].read_text()
            )

        release_tag = "r0.0.0-copybara-test-tag-patch123"
        public_branch = "v0.0.0-copybara-test-tag-patch123"
        self.assertEqual(mock_prepare_branch_sync.call_count, 2)
        branch_prepare_call = mock_prepare_branch_sync.call_args_list[0].kwargs
        tag_prepare_call = mock_prepare_branch_sync.call_args_list[1].kwargs
        self.assertEqual(branch_prepare_call["branch"], "master")
        self.assertIsNone(branch_prepare_call["release_tag"])
        self.assertEqual(tag_prepare_call["branch"], public_branch)
        self.assertEqual(
            tag_prepare_call["source_ref"],
            f"copybara_test_branch_patch123_{public_branch}",
        )
        self.assertEqual(tag_prepare_call["release_tag"], release_tag)
        self.assertIn(f'sync_tag("{release_tag}")', tag_fragment_contents)
        mock_push_test_branches.assert_called_once()
        self.assertEqual(
            mock_push_test_branches.call_args.kwargs["patch_base_revision"],
            "base123",
        )
        self.assertEqual(len(mock_push_test_branches.call_args.kwargs["prepared_syncs"]), 2)
        self.assertEqual(mock_run_branch_commit_sync.call_count, 2)
        mock_publish_test_release_tag.assert_called_once()
        published_sync, published_tokens = mock_publish_test_release_tag.call_args.args
        self.assertEqual(published_sync.release_tag, release_tag)
        self.assertEqual(published_tokens, tokens)
        mock_handle_failure.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.handle_failure")
    @patch("buildscripts.copybara.sync_repo_with_copybara.publish_release_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.activate_new_hotfix_tasks")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_commit")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_local_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_runs_prod_release_tag_request_against_test_repo(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_get_local_copybara_config_bundle,
        mock_fetch_remote_copybara_config_bundle,
        mock_get_remote_tag_origin,
        mock_get_remote_tag_commit,
        mock_activate_new_hotfix_tasks,
        mock_prepare_branch_sync,
        mock_run_branch_commit_sync,
        mock_publish_release_tag,
        mock_handle_failure,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.side_effect = [tokens, tokens]
        mock_get_remote_tag_origin.return_value = None
        mock_get_remote_tag_commit.return_value = "tagsha123"

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                test_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="configsha123",
                bundle_dir=Path(tmpdir),
                base_config_path=base_config_path,
                path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                branch_to_fragment={"master": fragment_path},
            )
            mock_get_local_copybara_config_bundle.return_value = config_bundle

            def prepare_side_effect(**kwargs):
                return sync_repo_with_copybara.PreparedBranchSync(
                    branch=kwargs["branch"],
                    source_ref=kwargs["source_ref"],
                    config_sha="configsha123",
                    workflow_name=sync_repo_with_copybara.get_prepared_copybara_workflow_name(
                        kwargs["workflow"],
                        kwargs["branch"],
                        kwargs["release_tag"],
                    ),
                    config_file=Path(tmpdir) / f"{kwargs['branch']}.sky",
                    preview_dir=Path(tmpdir) / "preview",
                    docker_command=("echo",),
                    release_tag=kwargs["release_tag"],
                )

            mock_prepare_branch_sync.side_effect = prepare_side_effect
            mock_run_branch_commit_sync.return_value = (
                sync_repo_with_copybara.BranchCommitSyncResult(branch="v8.2.7")
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--prod-destination=test",
                "--branches=r8.2.7",
            ]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()
            tag_fragment_contents = mock_prepare_branch_sync.call_args.kwargs[
                "fragment_path"
            ].read_text()

        prepare_call = mock_prepare_branch_sync.call_args.kwargs
        authenticated_test_url = (
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git"
        )
        self.assertEqual(prepare_call["branch"], "v8.2.7")
        self.assertEqual(prepare_call["workflow"], "prod")
        self.assertEqual(prepare_call["source_ref"], "tagsha123")
        self.assertEqual(prepare_call["release_tag"], "r8.2.7")
        self.assertEqual(prepare_call["release_source_commit"], "tagsha123")
        self.assertEqual(prepare_call["prod_url_override"], authenticated_test_url)
        self.assertEqual(
            prepare_call["s3_lock_config"],
            sync_repo_with_copybara.CopybaraS3LockConfig(
                bucket=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_BUCKET,
                prefix=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_PREFIX,
                ttl_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_TTL_SECONDS,
                poll_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_POLL_SECONDS,
            ),
        )
        self.assertIn('sync_tag("r8.2.7")', tag_fragment_contents)
        mock_get_local_copybara_config_bundle.assert_called_once_with("/repo")
        mock_fetch_remote_copybara_config_bundle.assert_not_called()
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_get_remote_tag_origin.assert_called_once_with(authenticated_test_url, "r8.2.7")
        mock_activate_new_hotfix_tasks.assert_not_called()
        mock_run_branch_commit_sync.assert_called_once()
        mock_publish_release_tag.assert_called_once()
        published_sync, published_tokens = mock_publish_release_tag.call_args.args
        self.assertEqual(published_sync.release_tag, "r8.2.7")
        self.assertEqual(published_tokens, tokens)
        mock_handle_failure.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.handle_failure")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.activate_new_hotfix_tasks")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_local_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_runs_prod_branch_request_against_test_repo_with_local_config(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_get_local_copybara_config_bundle,
        mock_fetch_remote_copybara_config_bundle,
        mock_get_remote_branch_head,
        mock_activate_new_hotfix_tasks,
        mock_prepare_branch_sync,
        mock_run_branch_commit_sync,
        mock_handle_failure,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = tokens
        mock_get_remote_branch_head.return_value = "mastersha123"

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                test_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="local",
                bundle_dir=Path(tmpdir),
                base_config_path=base_config_path,
                path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                branch_to_fragment={"master": fragment_path},
            )
            mock_get_local_copybara_config_bundle.return_value = config_bundle
            prepared_sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="master",
                source_ref="mastersha123",
                config_sha="local",
                workflow_name="prod_master",
                config_file=Path(tmpdir) / "generated.sky",
                preview_dir=Path(tmpdir) / "preview",
                docker_command=("echo",),
            )
            mock_prepare_branch_sync.return_value = prepared_sync
            mock_run_branch_commit_sync.return_value = (
                sync_repo_with_copybara.BranchCommitSyncResult(branch="master")
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--prod-destination=test",
                "--branches=master",
            ]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()

        authenticated_source_url = "https://x-access-token:source-token@github.com/10gen/mongo.git"
        authenticated_test_url = (
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git"
        )
        prepare_call = mock_prepare_branch_sync.call_args.kwargs
        self.assertEqual(prepare_call["branch"], "master")
        self.assertEqual(prepare_call["workflow"], "prod")
        self.assertEqual(prepare_call["source_ref"], "mastersha123")
        self.assertEqual(prepare_call["config_bundle"], config_bundle)
        self.assertEqual(prepare_call["prod_url_override"], authenticated_test_url)
        self.assertEqual(
            prepare_call["s3_lock_config"],
            sync_repo_with_copybara.CopybaraS3LockConfig(
                bucket=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_BUCKET,
                prefix=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_PREFIX,
                ttl_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_TTL_SECONDS,
                poll_seconds=sync_repo_with_copybara.DEFAULT_COPYBARA_S3_LOCK_POLL_SECONDS,
            ),
        )
        mock_get_local_copybara_config_bundle.assert_called_once_with("/repo")
        mock_fetch_remote_copybara_config_bundle.assert_not_called()
        mock_get_remote_branch_head.assert_called_once_with(authenticated_source_url, "master")
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_activate_new_hotfix_tasks.assert_not_called()
        mock_run_branch_commit_sync.assert_called_once_with(prepared_sync, tokens)
        mock_handle_failure.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.handle_failure")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.activate_new_hotfix_tasks")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_branch_target_ref")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_local_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_uses_sync_branch_target_ref_for_prod_branch_request(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_get_local_copybara_config_bundle,
        mock_fetch_remote_copybara_config_bundle,
        mock_resolve_branch_target_ref,
        mock_get_remote_branch_head,
        mock_activate_new_hotfix_tasks,
        mock_prepare_branch_sync,
        mock_run_branch_commit_sync,
        mock_handle_failure,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = tokens
        mock_resolve_branch_target_ref.return_value = "targetsha123"

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                test_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master", target_ref = "r8.2.7")\n')
            config_bundle = sync_repo_with_copybara.CopybaraConfigBundle(
                config_sha="local",
                bundle_dir=Path(tmpdir),
                base_config_path=base_config_path,
                path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                branch_to_fragment={"master": fragment_path},
            )
            mock_get_local_copybara_config_bundle.return_value = config_bundle
            prepared_sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="master",
                source_ref="targetsha123",
                config_sha="local",
                workflow_name="prod_master",
                config_file=Path(tmpdir) / "generated.sky",
                preview_dir=Path(tmpdir) / "preview",
                docker_command=("echo",),
                target_ref="r8.2.7",
                target_source_commit="targetsha123",
            )
            mock_prepare_branch_sync.return_value = prepared_sync
            mock_run_branch_commit_sync.return_value = (
                sync_repo_with_copybara.BranchCommitSyncResult(branch="master")
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--prod-destination=test",
                "--branches=master",
            ]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()

        authenticated_source_url = "https://x-access-token:source-token@github.com/10gen/mongo.git"
        authenticated_test_url = (
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git"
        )
        prepare_call = mock_prepare_branch_sync.call_args.kwargs
        self.assertEqual(prepare_call["source_ref"], "targetsha123")
        self.assertEqual(prepare_call["target_ref"], "r8.2.7")
        self.assertEqual(prepare_call["target_source_commit"], "targetsha123")
        self.assertEqual(prepare_call["prod_url_override"], authenticated_test_url)
        mock_resolve_branch_target_ref.assert_called_once_with(
            authenticated_source_url, "master", "r8.2.7"
        )
        mock_get_remote_branch_head.assert_not_called()
        mock_get_local_copybara_config_bundle.assert_called_once_with("/repo")
        mock_fetch_remote_copybara_config_bundle.assert_not_called()
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_activate_new_hotfix_tasks.assert_not_called()
        mock_run_branch_commit_sync.assert_called_once_with(prepared_sync, tokens)
        mock_handle_failure.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.publish_release_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.activate_new_hotfix_tasks")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_commit")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_runs_prod_release_tag_sync_and_publishes_tag(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_fetch_remote_copybara_config_bundle,
        mock_get_remote_tag_origin,
        mock_get_remote_tag_commit,
        mock_activate_new_hotfix_tasks,
        mock_prepare_branch_sync,
        mock_run_branch_commit_sync,
        mock_publish_release_tag,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.side_effect = [tokens, tokens]
        mock_get_remote_tag_origin.return_value = None
        mock_get_remote_tag_commit.return_value = "tagsha123"
        synthetic_fragment_contents = ""

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master")\n')
            mock_fetch_remote_copybara_config_bundle.return_value = (
                sync_repo_with_copybara.CopybaraConfigBundle(
                    config_sha="configsha123",
                    bundle_dir=Path(tmpdir),
                    base_config_path=base_config_path,
                    path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                    path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                    branch_to_fragment={"master": fragment_path},
                )
            )
            prepared_sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="v8.2.7",
                source_ref="tagsha123",
                config_sha="configsha123",
                workflow_name="prod_r8.2.7",
                config_file=Path("/tmp/generated.sky"),
                preview_dir=Path("/tmp/preview"),
                docker_command=("echo",),
                release_tag="r8.2.7",
                release_source_commit="tagsha123",
            )
            mock_prepare_branch_sync.return_value = prepared_sync
            mock_run_branch_commit_sync.return_value = (
                sync_repo_with_copybara.BranchCommitSyncResult(branch="v8.2.7")
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--branches=r8.2.7",
            ]
            with patch.object(sys, "argv", argv):
                sync_repo_with_copybara.main()
            synthetic_fragment_contents = mock_prepare_branch_sync.call_args.kwargs[
                "fragment_path"
            ].read_text()

        prepare_call = mock_prepare_branch_sync.call_args.kwargs
        self.assertEqual(prepare_call["branch"], "v8.2.7")
        self.assertEqual(prepare_call["source_ref"], "tagsha123")
        self.assertEqual(prepare_call["release_tag"], "r8.2.7")
        self.assertEqual(prepare_call["release_source_commit"], "tagsha123")
        self.assertIn('sync_tag("r8.2.7")', synthetic_fragment_contents)
        mock_fetch_remote_copybara_config_bundle.assert_called_once_with(
            "/repo",
            "https://x-access-token:source-token@github.com/10gen/mongo.git",
            enforce_current_python_helpers=True,
        )
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_run_branch_commit_sync.assert_called_once_with(prepared_sync, tokens)
        mock_publish_release_tag.assert_called_once_with(prepared_sync, tokens)
        mock_activate_new_hotfix_tasks.assert_called_once()
        mock_get_remote_tag_origin.assert_called_once_with(
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git",
            "r8.2.7",
        )

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.resolve_release_tag_destination")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_commit")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_rejects_existing_public_release_tag_with_different_origin(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_fetch_remote_copybara_config_bundle,
        mock_get_remote_tag_commit,
        mock_get_remote_tag_origin,
        mock_resolve_release_tag_destination,
        mock_prepare_branch_sync,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = tokens
        mock_get_remote_tag_commit.return_value = "tagsha123"
        mock_get_remote_tag_origin.return_value = sync_repo_with_copybara.RemoteTagOrigin(
            destination_commit="publicsha123",
            git_origin_rev_id="othersha456",
        )

        with repo_temp_directory() as tmpdir:
            mock_resolve_release_tag_destination.return_value.__enter__.return_value = (
                Path(tmpdir),
                "expected-public-sha",
            )
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master")\n')
            mock_fetch_remote_copybara_config_bundle.return_value = (
                sync_repo_with_copybara.CopybaraConfigBundle(
                    config_sha="configsha123",
                    bundle_dir=Path(tmpdir),
                    base_config_path=base_config_path,
                    path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                    path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                    branch_to_fragment={"master": fragment_path},
                )
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--branches=r8.2.7",
            ]
            with patch.object(sys, "argv", argv):
                with self.assertRaises(SystemExit):
                    sync_repo_with_copybara.main()

        mock_prepare_branch_sync.assert_not_called()
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_get_remote_tag_origin.assert_called_once_with(
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git",
            "r8.2.7",
        )

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.publish_release_tag")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_commit_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_branch_sync")
    @patch("buildscripts.copybara.sync_repo_with_copybara.activate_new_hotfix_tasks")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_commit")
    @patch("buildscripts.copybara.sync_repo_with_copybara.fetch_remote_copybara_config_bundle")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.create_mongodb_bot_gitconfig")
    @patch("buildscripts.copybara.sync_repo_with_copybara.pull_copybara_image")
    @patch("buildscripts.copybara.sync_repo_with_copybara.read_config_file")
    @patch("buildscripts.copybara.sync_repo_with_copybara.os.getcwd")
    def test_main_skips_existing_public_release_tag_with_matching_origin(
        self,
        mock_getcwd,
        mock_read_config_file,
        mock_pull_copybara_image,
        mock_create_mongodb_bot_gitconfig,
        mock_get_copybara_tokens,
        mock_fetch_remote_copybara_config_bundle,
        mock_get_remote_tag_commit,
        mock_get_remote_tag_origin,
        mock_activate_new_hotfix_tasks,
        mock_prepare_branch_sync,
        mock_run_branch_commit_sync,
        mock_publish_release_tag,
        mock_ensure_generated_copybara_evergreen_is_current,
    ):
        mock_read_config_file.return_value = {
            "project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT,
        }
        mock_getcwd.return_value = "/repo"
        tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = tokens
        mock_get_remote_tag_commit.return_value = "tagsha123"
        mock_get_remote_tag_origin.return_value = sync_repo_with_copybara.RemoteTagOrigin(
            destination_commit="publicsha123",
            git_origin_rev_id="tagsha123",
        )

        with repo_temp_directory() as tmpdir:
            base_config_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                base_config_path,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )
            fragment_path = Path(tmpdir) / "master.sky"
            fragment_path.write_text('sync_branch("master")\n')
            mock_fetch_remote_copybara_config_bundle.return_value = (
                sync_repo_with_copybara.CopybaraConfigBundle(
                    config_sha="configsha123",
                    bundle_dir=Path(tmpdir),
                    base_config_path=base_config_path,
                    path_rules_path=Path(tmpdir) / "copybara_path_rules.json",
                    path_rules_module_path=Path(tmpdir) / "copybara_path_rules.bara.sky",
                    branch_to_fragment={"master": fragment_path},
                )
            )

            argv = [
                "buildscripts/copybara/sync_repo_with_copybara.py",
                "--workflow=prod",
                "--branches=r8.2.7",
            ]
            stdout = io.StringIO()
            with patch.object(sys, "argv", argv), redirect_stdout(stdout):
                sync_repo_with_copybara.main()

        self.assertIn("already synced", stdout.getvalue())
        mock_prepare_branch_sync.assert_not_called()
        mock_run_branch_commit_sync.assert_not_called()
        mock_publish_release_tag.assert_not_called()
        mock_activate_new_hotfix_tasks.assert_not_called()
        mock_ensure_generated_copybara_evergreen_is_current.assert_called_once_with(Path(tmpdir))
        mock_get_remote_tag_origin.assert_called_once_with(
            "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git",
            "r8.2.7",
        )

    def test_rewrite_copybara_config_refreshes_existing_tokens_and_prefix(self):
        with repo_temp_directory() as tmpdir:
            config_path = Path(tmpdir) / "copy.bara.sky"
            config_path.write_text(
                'source_url = "https://x-access-token:old@github.com/10gen/mongo.git"\n'
                'prod_url = "https://github.com/mongodb/mongo.git"\n'
                'test_url = "https://x-access-token:old@github.com/10gen/mongo-copybara.git"\n'
                'test_branch_prefix = "copybara_test_branch"\n'
                "\n"
                "def make_workflow(workflow_name, destination_url, source_ref, destination_ref, branch_excluded_files):\n"
                "    pass\n"
                "\n"
                "def sync_branch(branch_name, branch_excluded_files = []):\n"
                '    make_workflow("prod_" + branch_name, prod_url, branch_name, branch_name, branch_excluded_files)\n'
                "    make_workflow(\n"
                '        "test_" + branch_name,\n'
                "        test_url,\n"
                "        branch_name,\n"
                '        test_branch_prefix + "_" + branch_name,\n'
                "        branch_excluded_files,\n"
                "    )\n"
            )

            sync_repo_with_copybara.rewrite_copybara_config(
                config_file=config_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "new-source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "new-prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "new-test-token",
                },
                test_branch_prefix="copybara_test_branch_patch456",
                source_refs={"v8.2": "deadbeef123"},
            )

            rewritten = config_path.read_text()
            self.assertIn(
                "https://x-access-token:new-source-token@github.com/10gen/mongo.git",
                rewritten,
            )
            self.assertIn(
                "https://x-access-token:new-prod-token@github.com/mongodb/mongo.git",
                rewritten,
            )
            self.assertIn(
                "https://x-access-token:new-test-token@github.com/10gen/mongo-copybara.git",
                rewritten,
            )
            self.assertIn('test_branch_prefix = "copybara_test_branch_patch456"', rewritten)
            self.assertIn('source_refs = {"v8.2": "deadbeef123"}', rewritten)
            self.assertIn("source_ref = source_refs.get(branch_name, branch_name)", rewritten)

    def test_rewrite_copybara_config_can_switch_source_url_to_local_mirror(self):
        with repo_temp_directory() as tmpdir:
            config_path = Path(tmpdir) / "copy.bara.sky"
            config_path.write_text(
                'source_url = "https://github.com/10gen/mongo.git"\n'
                'prod_url = "https://github.com/mongodb/mongo.git"\n'
                'test_url = "https://github.com/10gen/mongo-copybara.git"\n'
                'test_branch_prefix = "copybara_test_branch"\n'
                "source_refs = {}\n"
                "\n"
                "def make_workflow(workflow_name, destination_url, source_ref, destination_ref):\n"
                "    pass\n"
                "\n"
                "def sync_branch(branch_name, evergreen_activate = False):\n"
                "    source_ref = source_refs.get(branch_name, branch_name)\n"
                '    make_workflow("prod_" + branch_name, prod_url, source_ref, branch_name)\n'
                "    make_workflow(\n"
                '        "test_" + branch_name,\n'
                "        test_url,\n"
                "        source_ref,\n"
                '        test_branch_prefix + "_" + branch_name,\n'
                "    )\n"
            )

            sync_repo_with_copybara.rewrite_copybara_config(
                config_file=config_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                source_url_override="file:///tmp/copybara-output/source-mirror.git",
            )

            rewritten = config_path.read_text()
            self.assertIn(
                'source_url = "file:///tmp/copybara-output/source-mirror.git"',
                rewritten,
            )
            self.assertNotIn("x-access-token:source-token@github.com/10gen/mongo.git", rewritten)

    def test_rewrite_copybara_config_can_switch_prod_url_to_test_repo(self):
        with repo_temp_directory() as tmpdir:
            config_path = Path(tmpdir) / "copy.bara.sky"
            config_path.write_text(
                'source_url = "https://github.com/10gen/mongo.git"\n'
                'prod_url = "https://github.com/mongodb/mongo.git"\n'
                'test_url = "https://github.com/10gen/mongo-copybara.git"\n'
                'test_branch_prefix = "copybara_test_branch"\n'
                "source_refs = {}\n"
                "\n"
                "def make_workflow(workflow_name, destination_url, source_ref, destination_ref):\n"
                "    pass\n"
                "\n"
                "def sync_branch(branch_name, evergreen_activate = False):\n"
                "    source_ref = source_refs.get(branch_name, branch_name)\n"
                '    make_workflow("prod_" + branch_name, prod_url, source_ref, branch_name)\n'
                "    make_workflow(\n"
                '        "test_" + branch_name,\n'
                "        test_url,\n"
                "        source_ref,\n"
                '        test_branch_prefix + "_" + branch_name,\n'
                "    )\n"
            )

            sync_repo_with_copybara.rewrite_copybara_config(
                config_file=config_path,
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                prod_url_override=sync_repo_with_copybara.TEST_REPO_URL,
            )

            rewritten = config_path.read_text()
            self.assertIn(
                'prod_url = "https://x-access-token:test-token@github.com/10gen/mongo-copybara.git"',
                rewritten,
            )
            self.assertNotIn(
                'prod_url = "https://x-access-token:prod-token@github.com/mongodb/mongo.git"',
                rewritten,
            )

    @patch("buildscripts.copybara.sync_repo_with_copybara.validate_preview_exclusions")
    @patch("buildscripts.copybara.sync_repo_with_copybara.validate_sync_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_run_branch_dry_run_refreshes_tokens_on_auth_failure(
        self,
        mock_run_command,
        mock_get_copybara_tokens,
        mock_rewrite_copybara_config,
        mock_validate_sync_config,
        mock_validate_preview_exclusions,
    ):
        with repo_temp_directory() as tmpdir:
            preview_dir = Path(tmpdir) / "preview"
            preview_dir.mkdir()
            stale_file = preview_dir / "stale.txt"
            stale_file.write_text("stale")
            sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="v8.2",
                source_ref="deadbeef123",
                config_sha="local",
                workflow_name="prod_v8.2",
                config_file=Path(tmpdir) / "copy.bara.sky",
                preview_dir=preview_dir,
                docker_command=("echo", "copybara"),
                expansions={"version_id": "patch123"},
            )
            auth_error = subprocess.CalledProcessError(
                128,
                "copybara",
                output=(
                    "remote: Invalid username or token. Password authentication is not supported "
                    "for Git operations.\n"
                    "fatal: Authentication failed for 'https://github.com/10gen/mongo-copybara.git/'"
                ),
            )
            mock_run_command.side_effect = [auth_error, ""]
            refreshed_tokens = {
                sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                sync_repo_with_copybara.TEST_REPO_URL: "test-token",
            }
            mock_get_copybara_tokens.return_value = refreshed_tokens

            result = sync_repo_with_copybara.run_branch_dry_run(sync)

            self.assertEqual(result, sync_repo_with_copybara.BranchDryRunResult(branch="v8.2"))
            self.assertFalse(stale_file.exists())
            self.assertEqual(mock_run_command.call_count, 2)
            self.assertTrue(
                all(
                    call_args.kwargs["log_output"] is False
                    and call_args.kwargs["log_command"] is False
                    for call_args in mock_run_command.call_args_list
                )
            )
            mock_get_copybara_tokens.assert_called_once_with(sync.expansions)
            mock_rewrite_copybara_config.assert_called_once_with(sync.config_file, refreshed_tokens)
            mock_validate_sync_config.assert_called()
            mock_validate_preview_exclusions.assert_called_once_with(sync)

    @patch("buildscripts.copybara.sync_repo_with_copybara.validate_preview_exclusions")
    @patch("buildscripts.copybara.sync_repo_with_copybara.validate_sync_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_run_branch_dry_run_refreshes_tokens_on_validation_auth_failure(
        self,
        mock_run_command,
        mock_get_copybara_tokens,
        mock_rewrite_copybara_config,
        mock_validate_sync_config,
        mock_validate_preview_exclusions,
    ):
        root = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, root, ignore_errors=True)
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="deadbeef123",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=root / "copy.bara.sky",
            preview_dir=root / "preview",
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.SOURCE_REPO_URL,
                        "old-source-token",
                    ),
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="deadbeef123",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                        "old-prod-token",
                    ),
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        auth_output = (
            "remote: Invalid username or token. Password authentication is not supported "
            "for Git operations.\n"
            "fatal: Authentication failed for 'https://github.com/10gen/mongo.git/'"
        )
        auth_error = sync_repo_with_copybara.BranchSyncError(
            branch="v8.2",
            stage="config validation",
            message="Copybara exited with code 128",
            output_logs=auth_output,
        )
        refreshed_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "fresh-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "fresh-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "fresh-test-token",
        }
        mock_get_copybara_tokens.return_value = refreshed_tokens
        seen_source_urls = []

        def validate_side_effect(validation_sync):
            seen_source_urls.append(validation_sync.copybara_config.source.git_url)
            if len(seen_source_urls) == 1:
                raise auth_error

        mock_validate_sync_config.side_effect = validate_side_effect
        mock_run_command.return_value = ""

        result = sync_repo_with_copybara.run_branch_dry_run(sync)

        self.assertEqual(result, sync_repo_with_copybara.BranchDryRunResult(branch="v8.2"))
        self.assertEqual(
            seen_source_urls,
            [
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.SOURCE_REPO_URL,
                    "old-source-token",
                ),
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.SOURCE_REPO_URL,
                    "fresh-source-token",
                ),
            ],
        )
        mock_get_copybara_tokens.assert_called_once_with(sync.expansions)
        mock_rewrite_copybara_config.assert_called_once_with(sync.config_file, refreshed_tokens)
        mock_run_command.assert_called_once()
        self.assertIs(mock_run_command.call_args.kwargs["log_output"], False)
        self.assertIs(mock_run_command.call_args.kwargs["log_command"], False)
        mock_validate_preview_exclusions.assert_called_once()

    def test_get_filesystem_free_space_uses_existing_parent(self):
        class DiskUsage:
            total = 4096
            free = 2048

        with repo_temp_directory() as tmpdir:
            probe_path = Path(tmpdir) / "missing" / "child"
            with patch(
                "buildscripts.copybara.sync_repo_with_copybara.shutil.disk_usage",
                return_value=DiskUsage(),
            ) as mock_disk_usage:
                free_space = sync_repo_with_copybara.get_filesystem_free_space(probe_path)

            self.assertEqual(free_space, "2.0 KiB available of 4.0 KiB")
            mock_disk_usage.assert_called_once_with(Path(tmpdir))

    def test_reset_preview_dir_uses_container_cleanup_when_host_cleanup_fails(self):
        tmpdir = Path(tempfile.mkdtemp())
        try:
            preview_dir = tmpdir / "preview"
            preview_dir.mkdir()
            stale_file = preview_dir / "stale.txt"
            stale_file.write_text("stale")
            sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="v8.2",
                source_ref="deadbeef123",
                config_sha="local",
                workflow_name="prod_v8.2",
                config_file=tmpdir / "copy.bara.sky",
                preview_dir=preview_dir,
                docker_command=("echo", "copybara"),
            )

            with (
                patch("buildscripts.copybara.sync_repo_with_copybara.shutil.rmtree") as mock_rmtree,
                patch(
                    "buildscripts.copybara.sync_repo_with_copybara.run_command"
                ) as mock_run_command,
            ):
                mock_rmtree.side_effect = OSError("permission denied")

                def container_cleanup_side_effect(command):
                    self.assertIn(sync_repo_with_copybara.shell_quote("--entrypoint"), command)
                    self.assertIn(sync_repo_with_copybara.shell_quote("/bin/sh"), command)
                    self.assertIn(sync_repo_with_copybara.COPYBARA_DOCKER_IMAGE, command)
                    stale_file.unlink()
                    return ""

                mock_run_command.side_effect = container_cleanup_side_effect

                sync_repo_with_copybara.reset_preview_dir(sync, reason="unit test")

                self.assertFalse(stale_file.exists())
                self.assertTrue(
                    (preview_dir / sync_repo_with_copybara.COPYBARA_WORKDIR_NAME).is_dir()
                )
                mock_rmtree.assert_called_once_with(preview_dir)
                mock_run_command.assert_called_once()
        finally:
            shutil.rmtree(tmpdir, ignore_errors=True)

    @unittest.skipUnless(
        get_current_evergreen_build_variant() == "copybara-test-sync-between-repos",
        "Requires Docker on the Copybara test sync worker",
    )
    def test_published_container_cleans_bind_mounted_preview(self):
        with tempfile.TemporaryDirectory(prefix="copybara-preview-") as tmpdir:
            preview_dir = Path(tmpdir)
            checkout_dir = preview_dir / "checkout"
            checkout_dir.mkdir()
            (checkout_dir / "stale.txt").write_text("stale")

            sync_repo_with_copybara.pull_copybara_image()
            sync_repo_with_copybara.run_container_preview_cleanup(preview_dir)

            self.assertEqual(list(preview_dir.iterdir()), [])

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_git_remote_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_prepare_local_source_mirror_fetches_source_and_returns_local_sync(
        self, mock_run_command, mock_run_git_remote_command
    ):
        with repo_temp_directory() as tmpdir:
            tmpdir_path = Path(tmpdir)
            source_mirror_dir = (
                tmpdir_path
                / "copybara-output"
                / sync_repo_with_copybara.COPYBARA_SOURCE_MIRROR_DIR_NAME
            )
            sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="v8.2",
                source_ref="headsha",
                config_sha="local",
                workflow_name="prod_v8.2",
                config_file=tmpdir_path / "copy.bara.sky",
                preview_dir=tmpdir_path / "preview",
                docker_command=("echo", "copybara"),
                copybara_output_dir=tmpdir_path / "copybara-output",
                source_mirror_dir=source_mirror_dir,
                copybara_config=sync_repo_with_copybara.CopybaraConfig(
                    source=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url=sync_repo_with_copybara.auth_github_url(
                            sync_repo_with_copybara.SOURCE_REPO_URL,
                            "source-token",
                        ),
                        repo_name="10gen/mongo",
                        branch="v8.2",
                        ref="headsha",
                    ),
                    destination=sync_repo_with_copybara.CopybaraRepoConfig(
                        git_url="https://example.com/destination.git",
                        repo_name="mongodb/mongo",
                        branch="v8.2",
                    ),
                ),
            )

            local_sync = sync_repo_with_copybara.prepare_local_source_mirror(sync)

            self.assertEqual(
                local_sync.copybara_config.source.git_url, source_mirror_dir.as_posix()
            )
            self.assertEqual(local_sync.source_ref, "copybara_sync_source_v8_2")
            self.assertEqual(local_sync.copybara_config.source.ref, "copybara_sync_source_v8_2")
            self.assertEqual(
                local_sync.copybara_source_url,
                sync_repo_with_copybara.get_copybara_source_mirror_url(),
            )
            self.assertEqual(local_sync.copybara_config.source.repo_name, "10gen/mongo")
            self.assertTrue(source_mirror_dir.parent.is_dir())
            self.assertIn(
                f"git init --bare {sync_repo_with_copybara.shell_quote(source_mirror_dir)}",
                mock_run_command.call_args_list[0].args[0],
            )
            fetch_command = mock_run_git_remote_command.call_args.args[0]
            self.assertIn(sync_repo_with_copybara.shell_quote(source_mirror_dir), fetch_command)
            self.assertIn("--tags", fetch_command)
            self.assertIn("+headsha:refs/heads/copybara_sync_source_v8_2", fetch_command)
            self.assertNotIn("+refs/heads/v8.2:refs/heads/v8.2", fetch_command)
            self.assertIn(
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.SOURCE_REPO_URL,
                    "source-token",
                ),
                fetch_command,
            )
            symbolic_ref_command = mock_run_command.call_args_list[1].args[0]
            self.assertIn("symbolic-ref", symbolic_ref_command)
            self.assertIn("HEAD", symbolic_ref_command)
            self.assertIn("refs/heads/copybara_sync_source_v8_2", symbolic_ref_command)

    def test_get_copybara_source_mirror_url_uses_container_path_semantics(self):
        self.assertEqual(
            sync_repo_with_copybara.get_copybara_source_mirror_url(),
            "file:///tmp/copybara-output/source-mirror.git",
        )

    def test_advertise_source_mirror_commits_makes_ancestor_shas_resolvable(self):
        with repo_temp_directory() as tmpdir:
            tmpdir_path = Path(tmpdir)
            source_dir = tmpdir_path / "source"
            mirror_dir = tmpdir_path / "source mirror.git"
            source_dir.mkdir()

            check_git_probe_command(["init"], source_dir)
            check_git_probe_command(["symbolic-ref", "HEAD", "refs/heads/master"], source_dir)
            check_git_probe_command(
                ["config", "--local", "user.email", "test@example.com"], source_dir
            )
            check_git_probe_command(["config", "--local", "user.name", "Test User"], source_dir)
            check_git_probe_command(["config", "--local", "commit.gpgsign", "false"], source_dir)

            (source_dir / "test.txt").write_text("baseline")
            check_git_probe_command(["add", "test.txt"], source_dir)
            check_git_probe_command(["commit", "-m", "baseline"], source_dir)
            baseline_sha = run_git_probe_command(["rev-parse", "HEAD"], source_dir).stdout.strip()

            (source_dir / "test.txt").write_text("pending")
            check_git_probe_command(["commit", "-am", "pending"], source_dir)
            pending_sha = run_git_probe_command(["rev-parse", "HEAD"], source_dir).stdout.strip()

            check_git_probe_command(
                ["clone", "--bare", str(source_dir), str(mirror_dir)], tmpdir_path
            )
            mirror_url = mirror_dir.as_uri()
            self.assertEqual(
                run_git_probe_command(["ls-remote", mirror_url, baseline_sha], tmpdir_path).stdout,
                "",
            )

            sync = sync_repo_with_copybara.PreparedBranchSync(
                branch="master",
                source_ref="copybara_sync_source_master",
                config_sha="local",
                workflow_name="prod_master",
                config_file=tmpdir_path / "copy.bara.sky",
                preview_dir=tmpdir_path / "preview",
                docker_command=("echo", "copybara"),
                source_mirror_dir=mirror_dir,
                copybara_source_url=mirror_url,
            )

            sync_repo_with_copybara.advertise_source_mirror_commits(
                sync,
                [baseline_sha, pending_sha],
            )

            for source_sha in (baseline_sha, pending_sha):
                advertised = run_git_probe_command(
                    ["ls-remote", mirror_url, source_sha], tmpdir_path
                )
                self.assertEqual(advertised.returncode, 0)
                self.assertEqual(
                    advertised.stdout.strip(),
                    f"{source_sha}\trefs/heads/copybara_sync_resolvable/{source_sha}",
                )

    @patch("buildscripts.copybara.sync_repo_with_copybara.advertise_source_mirror_commits")
    @patch("buildscripts.copybara.sync_repo_with_copybara.find_destination_branch_start_point")
    @patch("buildscripts.copybara.sync_repo_with_copybara.clone_source_repo_for_commit_discovery")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_list_pending_source_commits_advertises_baseline_and_pending_commits(
        self,
        mock_run_command,
        _mock_clone_source_repo,
        mock_find_destination_branch_start_point,
        mock_advertise_source_mirror_commits,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="master",
            source_ref="copybara_sync_source_master",
            config_sha="local",
            workflow_name="prod_master",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            source_mirror_dir=Path("/tmp/source-mirror.git"),
            copybara_source_url="file:///tmp/source-mirror.git",
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="/tmp/source-mirror.git",
                    repo_name="10gen/mongo",
                    branch="copybara_sync_source_master",
                    ref="copybara_sync_source_master",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name="mongodb/mongo",
                    branch="master",
                ),
            ),
        )
        baseline_sha = "a" * 40
        pending_sha = "b" * 40
        mock_find_destination_branch_start_point.return_value = (
            sync_repo_with_copybara.MatchingCommit(
                source_commit=baseline_sha,
                destination_commit="c" * 40,
            )
        )
        mock_run_command.side_effect = [
            "",
            f"{pending_sha}\0Test User <test@example.com>\0"
            f"2026-05-01T00:00:00+00:00\0"
            f"2026-05-01T00:00:00+00:00\0Subject for {pending_sha}\0",
        ]

        pending_commits = sync_repo_with_copybara.list_pending_source_commits(sync)

        self.assertEqual(pending_commits, [make_source_commit(pending_sha)])
        mock_advertise_source_mirror_commits.assert_called_once_with(
            sync,
            [baseline_sha, pending_sha],
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_run_branch_migrate_refreshes_tokens_on_auth_failure(
        self,
        mock_run_command,
        mock_get_copybara_tokens,
        mock_rewrite_copybara_config,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="deadbeef123",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
        )
        auth_error = subprocess.CalledProcessError(
            128,
            "copybara",
            output=(
                "remote: Invalid username or token. Password authentication is not supported "
                "for Git operations.\n"
                "fatal: Authentication failed for 'https://github.com/10gen/mongo-copybara.git/'"
            ),
        )
        mock_run_command.side_effect = [auth_error, ""]
        refreshed_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "test-token",
        }
        mock_get_copybara_tokens.return_value = refreshed_tokens

        sync_repo_with_copybara.run_branch_migrate(sync)

        self.assertEqual(mock_run_command.call_count, 2)
        self.assertTrue(
            all(
                call_args.kwargs["log_output"] is False and call_args.kwargs["log_command"] is False
                for call_args in mock_run_command.call_args_list
            )
        )
        mock_get_copybara_tokens.assert_called_once_with(sync.expansions)
        mock_rewrite_copybara_config.assert_called_once_with(sync.config_file, refreshed_tokens)

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_run_branch_migrate_returns_noop_for_acceptable_noop_output(self, mock_run_command):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="deadbeef123",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
        )
        mock_run_command.side_effect = subprocess.CalledProcessError(
            1,
            "copybara",
            output="No new changes to import for resolved ref",
        )

        self.assertEqual(
            sync_repo_with_copybara.run_branch_migrate(sync),
            sync_repo_with_copybara.BranchMigrateResult(branch="v8.2", noop=True),
        )

    def make_release_tag_sync(self) -> sync_repo_with_copybara.PreparedBranchSync:
        return sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2.7",
            source_ref="tagsha123",
            config_sha="local",
            workflow_name="prod_r8.2.7",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo",),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="tagsha123",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name="10gen/mongo-copybara",
                    branch="v8.2.7",
                ),
            ),
            release_tag="r8.2.7",
            release_source_commit="tagsha123",
        )

    def make_local_release_tag_sync(
        self, root: Path, *, intervening_public_change: bool = False
    ) -> tuple[sync_repo_with_copybara.PreparedBranchSync, str]:
        sync = self.make_release_tag_sync()
        source = root / "private"
        destination = root / "public"
        for repo, branch in ((source, "master"), (destination, sync.branch)):
            repo.mkdir()
            self.release_tag_git(repo, "init", "--initial-branch", branch)
            self.release_tag_git(repo, "config", "user.name", "Copybara Test")
            self.release_tag_git(repo, "config", "user.email", "copybara@example.com")
            self.release_tag_git(repo, "config", "commit.gpgSign", "false")
            (repo / "README.md").write_text("public contents\n")
            self.release_tag_git(repo, "add", "README.md")

        self.release_tag_git(source, "commit", "-m", "Source baseline")
        source_base = self.release_tag_git(source, "rev-parse", "HEAD")
        self.release_tag_git(
            destination, "commit", "-m", "Public baseline", "-m", f"GitOrigin-RevId: {source_base}"
        )
        public_commit = self.release_tag_git(destination, "rev-parse", "HEAD")

        if intervening_public_change:
            (source / "README.md").write_text("public change\n")
            self.release_tag_git(source, "commit", "-am", "Change a public file")
            self.release_tag_git(source, "revert", "--no-edit", "HEAD")

        private_path = source / "etc/evergreen_yml_components/release.yml"
        private_path.parent.mkdir(parents=True)
        private_path.write_text("private build configuration\n")
        self.release_tag_git(source, "add", ".")
        self.release_tag_git(source, "commit", "-m", "Update private release configuration")
        release_source = self.release_tag_git(source, "rev-parse", "HEAD")
        self.release_tag_git(source, "tag", "--no-sign", "r8.2.7", release_source)

        # The release must remain pinned even if the public branch has advanced.
        (source / "README.md").write_text("later release contents\n")
        self.release_tag_git(source, "commit", "-am", "Later source commit")
        later_source = self.release_tag_git(source, "rev-parse", "HEAD")
        (destination / "README.md").write_text("later release contents\n")
        self.release_tag_git(
            destination,
            "commit",
            "-am",
            "Later public commit",
            "-m",
            f"GitOrigin-RevId: {later_source}",
        )

        config_file = root / "copy.bara.sky"
        write_base_copybara_config(config_file)
        return (
            replace(
                sync,
                config_file=config_file,
                source_ref=release_source,
                release_source_commit=release_source,
                copybara_config=sync.copybara_config._replace(
                    source=sync.copybara_config.source._replace(git_url=str(source)),
                    destination=sync.copybara_config.destination._replace(git_url=str(destination)),
                ),
            ),
            public_commit,
        )

    @staticmethod
    def release_tag_git(repo: Path, *args: str) -> str:
        return subprocess.run(
            ["git", *args], cwd=repo, check=True, capture_output=True, text=True
        ).stdout.strip()

    def test_publish_release_tag_at_latest_public_ancestor_and_retry(self):
        with repo_temp_directory() as tmpdir:
            sync, public_commit = self.make_local_release_tag_sync(Path(tmpdir))
            destination = Path(sync.copybara_config.destination.git_url)
            with patch.dict(
                os.environ,
                {
                    "GIT_COMMITTER_NAME": "Copybara Test",
                    "GIT_COMMITTER_EMAIL": "copybara@example.com",
                },
            ):
                sync_repo_with_copybara.publish_release_tag(sync, {})
                tag_object = self.release_tag_git(destination, "rev-parse", "refs/tags/r8.2.7")
                sync_repo_with_copybara.publish_release_tag(sync, {})

            self.assertEqual(self.release_tag_git(destination, "cat-file", "-t", tag_object), "tag")
            self.assertEqual(
                self.release_tag_git(destination, "rev-parse", "r8.2.7^{}"), public_commit
            )
            self.assertEqual(
                self.release_tag_git(destination, "rev-parse", "refs/tags/r8.2.7"), tag_object
            )

    def test_publish_release_tag_rejects_unsynced_public_changes_even_if_reverted(self):
        with repo_temp_directory() as tmpdir:
            sync, _ = self.make_local_release_tag_sync(Path(tmpdir), intervening_public_change=True)
            destination = Path(sync.copybara_config.destination.git_url)

            with self.assertRaisesRegex(sync_repo_with_copybara.BranchSyncError, "README.md"):
                sync_repo_with_copybara.publish_release_tag(sync, {})

            self.assertEqual(self.release_tag_git(destination, "tag", "--list"), "")

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_migrate_initializes_production_legacy_history(self, mock_run_command):
        sync = replace(
            self.make_release_tag_sync(),
            last_rev="baseline",
            dry_run_args=("--init-history", "--last-rev=baseline"),
        )

        sync_repo_with_copybara.run_branch_migrate(sync)
        self.assertEqual(
            mock_run_command.call_args.args[0], "echo --init-history --last-rev=baseline"
        )

        sync_repo_with_copybara.run_branch_migrate(replace(sync, workflow_name="test_r8.2.7"))
        self.assertEqual(mock_run_command.call_args.args[0], "echo")

    def test_legacy_initialization_stops_after_first_successful_migration(self):
        sync = self.make_release_tag_sync()
        module = sync_repo_with_copybara
        with (
            patch.object(module, "validate_destination_not_past_target"),
            patch.object(
                module,
                "fast_forward_destination_to_existing_match",
                return_value=module.MatchingCommit("baseline", "baseline"),
            ),
            patch.object(module, "prepare_local_source_mirror", side_effect=lambda sync: sync),
            patch.object(
                module,
                "list_pending_source_commits",
                return_value=[make_source_commit(f"commit{i}") for i in range(1, 4)],
            ),
            patch.object(module, "rewrite_copybara_config"),
            patch.object(module, "reset_preview_dir"),
            patch.object(
                module,
                "run_branch_dry_run",
                side_effect=[
                    module.BranchDryRunResult(sync.branch, noop=True),
                    module.BranchDryRunResult(sync.branch),
                    module.BranchDryRunResult(sync.branch),
                ],
            ) as dry_run,
            patch.object(
                module, "run_branch_migrate", return_value=module.BranchMigrateResult(sync.branch)
            ) as migrate,
        ):
            result = module.run_branch_commit_sync(sync, {})

        self.assertEqual(result.migrated_commits, 2)
        self.assertEqual(result.noop_commits, 1)
        self.assertEqual(dry_run.call_args_list[1].args[0].last_rev, "baseline")
        for step in (dry_run, migrate):
            first_sync = step.call_args_list[0].args[0]
            self.assertEqual(first_sync.last_rev, "baseline")
            self.assertEqual(first_sync.dry_run_args, ("--init-history", "--last-rev=baseline"))
            final_sync = step.call_args_list[-1].args[0]
            self.assertIsNone(final_sync.last_rev)
            self.assertEqual(final_sync.dry_run_args, ())

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.resolve_release_tag_destination_commit_from_repos"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    def test_publish_release_tag_skips_existing_tag_with_matching_origin(
        self,
        mock_get_remote_tag_origin,
        mock_resolve_release_tag_destination_commit_from_repos,
        mock_run_command,
    ):
        sync = self.make_release_tag_sync()
        mock_get_remote_tag_origin.return_value = sync_repo_with_copybara.RemoteTagOrigin(
            destination_commit="publicsha123",
            git_origin_rev_id="tagsha123",
        )

        stdout = io.StringIO()
        with redirect_stdout(stdout):
            sync_repo_with_copybara.publish_release_tag(sync, {})

        self.assertIn("already synced", stdout.getvalue())
        mock_resolve_release_tag_destination_commit_from_repos.assert_not_called()
        mock_run_command.assert_not_called()

    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.resolve_release_tag_destination_commit_from_repos"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    def test_publish_release_tag_rejects_existing_tag_with_different_origin(
        self,
        mock_get_remote_tag_origin,
        mock_resolve_release_tag_destination_commit_from_repos,
        mock_run_command,
    ):
        sync = self.make_release_tag_sync()
        mock_get_remote_tag_origin.return_value = sync_repo_with_copybara.RemoteTagOrigin(
            destination_commit="publicsha123",
            git_origin_rev_id="othersha456",
        )
        mock_resolve_release_tag_destination_commit_from_repos.return_value = "expected-public-sha"

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as raised:
            sync_repo_with_copybara.publish_release_tag(sync, {})

        self.assertIn(
            "expected public commit for source tagsha123 is expected-public-sha",
            str(raised.exception),
        )
        mock_resolve_release_tag_destination_commit_from_repos.assert_called_once()
        self.assertEqual(mock_run_command.call_count, 2)

    @patch("buildscripts.copybara.sync_repo_with_copybara.shutil.rmtree")
    @patch("buildscripts.copybara.sync_repo_with_copybara.tempfile.mkdtemp")
    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.resolve_release_tag_destination_commit_from_repos"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_tag_origin")
    def test_publish_release_tag_pushes_when_tag_is_absent(
        self,
        mock_get_remote_tag_origin,
        mock_run_command,
        mock_resolve_release_tag_destination_commit_from_repos,
        mock_mkdtemp,
        mock_rmtree,
    ):
        sync = self.make_release_tag_sync()
        mock_get_remote_tag_origin.return_value = None
        mock_resolve_release_tag_destination_commit_from_repos.return_value = "publicsha123"
        source_repo_dir = Path("/tmp/copybara-release-tag-source")
        destination_repo_dir = Path("/tmp/copybara-release-tag-destination")
        mock_mkdtemp.side_effect = [str(source_repo_dir), str(destination_repo_dir)]

        sync_repo_with_copybara.publish_release_tag(sync, {})

        mock_run_command.assert_has_calls(
            [
                call(
                    "git clone --filter=blob:none --no-checkout "
                    f"{sync_repo_with_copybara.shell_quote('https://example.com/source.git')} "
                    f"{sync_repo_with_copybara.shell_quote(source_repo_dir)}"
                ),
                call(
                    " ".join(
                        [
                            "git",
                            "clone",
                            "--filter=blob:none",
                            "--no-checkout",
                            "--single-branch",
                            "--no-tags",
                            "-b",
                            sync_repo_with_copybara.shell_quote("v8.2.7"),
                            sync_repo_with_copybara.shell_quote(
                                "https://example.com/destination.git"
                            ),
                            sync_repo_with_copybara.shell_quote(destination_repo_dir),
                        ]
                    )
                ),
                call(
                    " ".join(
                        [
                            "git",
                            "-C",
                            sync_repo_with_copybara.shell_quote(destination_repo_dir),
                            "-c",
                            sync_repo_with_copybara.shell_quote("tag.gpgSign=false"),
                            "tag",
                            "--annotate",
                            sync_repo_with_copybara.shell_quote("r8.2.7"),
                            "--message",
                            sync_repo_with_copybara.shell_quote("r8.2.7"),
                            sync_repo_with_copybara.shell_quote("publicsha123"),
                        ]
                    )
                ),
                call(
                    " ".join(
                        [
                            "git",
                            "-C",
                            sync_repo_with_copybara.shell_quote(destination_repo_dir),
                            "push",
                            sync_repo_with_copybara.shell_quote(
                                "https://example.com/destination.git"
                            ),
                            sync_repo_with_copybara.shell_quote(
                                "refs/tags/r8.2.7:refs/tags/r8.2.7"
                            ),
                        ]
                    )
                ),
            ]
        )
        mock_resolve_release_tag_destination_commit_from_repos.assert_called_once_with(
            sync_repo_with_copybara.ReleaseTagRequest("r8.2.7", "v8.2.7"),
            sync.release_source_commit,
            sync.config_file,
            source_repo_dir,
            destination_repo_dir,
        )
        mock_rmtree.assert_has_calls(
            [
                call(source_repo_dir, ignore_errors=True),
                call(destination_repo_dir, ignore_errors=True),
            ]
        )

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.prepare_local_source_mirror")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_uses_local_source_mirror(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_prepare_local_source_mirror,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.SOURCE_REPO_URL,
                        "initial-source-token",
                    ),
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                        "initial-prod-token",
                    ),
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        local_sync = sync_repo_with_copybara.PreparedBranchSync(
            branch=sync.branch,
            source_ref=sync.source_ref,
            config_sha=sync.config_sha,
            workflow_name=sync.workflow_name,
            config_file=sync.config_file,
            preview_dir=sync.preview_dir,
            docker_command=sync.docker_command,
            expansions=sync.expansions,
            copybara_source_url="file:///tmp/copybara-output/source-mirror.git",
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="/tmp/source-mirror.git",
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync.copybara_config.destination,
            ),
        )
        initial_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "initial-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "initial-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "initial-test-token",
        }
        mock_prepare_local_source_mirror.return_value = local_sync
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )

        sync_repo_with_copybara.run_branch_commit_sync(sync, initial_tokens)

        mock_prepare_local_source_mirror.assert_called_once_with(sync)
        mock_list_pending_source_commits.assert_called_once_with(local_sync)
        self.assertEqual(
            mock_rewrite_copybara_config.call_args.kwargs["source_url_override"],
            "file:///tmp/copybara-output/source-mirror.git",
        )
        self.assertEqual(
            mock_run_branch_dry_run.call_args.args[0].copybara_config.source.git_url,
            "/tmp/source-mirror.git",
        )
        mock_get_copybara_tokens.assert_not_called()
        self.assertEqual(mock_reset_preview_dir.call_count, 2)
        mock_run_branch_migrate.assert_called_once()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_reuses_tokens_across_pending_commits(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.SOURCE_REPO_URL,
                        "initial-source-token",
                    ),
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                        "initial-prod-token",
                    ),
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        initial_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "initial-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "initial-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "initial-test-token",
        }
        mock_list_pending_source_commits.return_value = [
            make_source_commit("commit1"),
            make_source_commit("commit2"),
        ]

        def dry_run_side_effect(commit_sync, on_auth_refresh=None):
            self.assertIsNotNone(on_auth_refresh)
            self.assertEqual(commit_sync.source_ref, commit_sync.copybara_config.source.ref)
            self.assertEqual(
                commit_sync.copybara_config.source.git_url,
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.SOURCE_REPO_URL,
                    "initial-source-token",
                ),
            )
            self.assertEqual(
                commit_sync.copybara_config.destination.git_url,
                sync_repo_with_copybara.auth_github_url(
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                    "initial-prod-token",
                ),
            )
            return sync_repo_with_copybara.BranchDryRunResult(branch=commit_sync.branch)

        mock_run_branch_dry_run.side_effect = dry_run_side_effect

        stdout = io.StringIO()
        with redirect_stdout(stdout):
            result = sync_repo_with_copybara.run_branch_commit_sync(sync, initial_tokens)

        self.assertIn(
            "[v8.2] Commit 1/2 source: commit1 | 2026-05-01T00:00:00+00:00 | "
            "Test User <test@example.com> | Subject for commit1",
            stdout.getvalue(),
        )
        self.assertIn(
            "[v8.2] Commit 2/2 source: commit2 | 2026-05-01T00:00:00+00:00 | "
            "Test User <test@example.com> | Subject for commit2",
            stdout.getvalue(),
        )
        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=2,
                migrated_commits=2,
                noop_commits=0,
            ),
        )
        self.assertEqual(
            [call_args.args[0].source_ref for call_args in mock_run_branch_dry_run.call_args_list],
            ["commit1", "commit2"],
        )
        self.assertEqual(
            [call_args.args[0].source_ref for call_args in mock_run_branch_migrate.call_args_list],
            ["commit1", "commit2"],
        )
        self.assertEqual(
            [
                call_args.kwargs["source_refs"]
                for call_args in mock_rewrite_copybara_config.call_args_list
            ],
            [
                {"v8.2": "commit1"},
                {"v8.2": "commit2"},
            ],
        )
        self.assertEqual(
            [call_args.args[1] for call_args in mock_rewrite_copybara_config.call_args_list],
            [initial_tokens, initial_tokens],
        )
        mock_get_copybara_tokens.assert_not_called()
        self.assertEqual(mock_reset_preview_dir.call_count, 4)

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.should_refresh_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_refreshes_tokens_when_stale(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_should_refresh_copybara_tokens,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.SOURCE_REPO_URL,
                        "initial-source-token",
                    ),
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                        "initial-prod-token",
                    ),
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        initial_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "initial-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "initial-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "initial-test-token",
        }
        fresh_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "fresh-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "fresh-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "fresh-test-token",
        }
        mock_list_pending_source_commits.return_value = [
            make_source_commit("commit1"),
            make_source_commit("commit2"),
        ]
        mock_should_refresh_copybara_tokens.side_effect = [False, True]
        mock_get_copybara_tokens.return_value = fresh_tokens
        mock_run_branch_dry_run.return_value = sync_repo_with_copybara.BranchDryRunResult(
            branch="v8.2"
        )

        sync_repo_with_copybara.run_branch_commit_sync(sync, initial_tokens)

        mock_get_copybara_tokens.assert_called_once_with(sync.expansions)
        self.assertEqual(
            [call_args.args[1] for call_args in mock_rewrite_copybara_config.call_args_list],
            [initial_tokens, fresh_tokens],
        )
        self.assertEqual(
            mock_run_branch_dry_run.call_args_list[1].args[0].copybara_config.source.git_url,
            sync_repo_with_copybara.auth_github_url(
                sync_repo_with_copybara.SOURCE_REPO_URL,
                "fresh-source-token",
            ),
        )
        self.assertEqual(mock_reset_preview_dir.call_count, 4)
        self.assertEqual(mock_run_branch_migrate.call_count, 2)

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_reuses_auth_retry_tokens(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.SOURCE_REPO_URL,
                        "initial-source-token",
                    ),
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url=sync_repo_with_copybara.auth_github_url(
                        sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL,
                        "initial-prod-token",
                    ),
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        initial_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "initial-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "initial-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "initial-test-token",
        }
        refreshed_tokens = {
            sync_repo_with_copybara.SOURCE_REPO_URL: "refreshed-source-token",
            sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "refreshed-prod-token",
            sync_repo_with_copybara.TEST_REPO_URL: "refreshed-test-token",
        }
        mock_list_pending_source_commits.return_value = [
            make_source_commit("commit1"),
            make_source_commit("commit2"),
        ]

        def dry_run_side_effect(commit_sync, on_auth_refresh=None):
            if commit_sync.source_ref == "commit1":
                on_auth_refresh(refreshed_tokens)
            return sync_repo_with_copybara.BranchDryRunResult(branch=commit_sync.branch)

        mock_run_branch_dry_run.side_effect = dry_run_side_effect

        sync_repo_with_copybara.run_branch_commit_sync(sync, initial_tokens)

        mock_get_copybara_tokens.assert_not_called()
        self.assertEqual(
            mock_run_branch_migrate.call_args_list[0].args[0].copybara_config.source.git_url,
            sync_repo_with_copybara.auth_github_url(
                sync_repo_with_copybara.SOURCE_REPO_URL,
                "refreshed-source-token",
            ),
        )
        self.assertEqual(
            [call_args.args[1] for call_args in mock_rewrite_copybara_config.call_args_list],
            [initial_tokens, refreshed_tokens],
        )

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_cleans_after_failed_dry_run(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        failure = sync_repo_with_copybara.BranchSyncError("v8.2", "dry-run", "boom")
        mock_list_pending_source_commits.return_value = [make_source_commit("commit1")]
        mock_get_copybara_tokens.return_value = {"source": "fresh-token"}
        mock_run_branch_dry_run.side_effect = failure

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as raised:
            sync_repo_with_copybara.run_branch_commit_sync(sync, {"source": "initial-token"})

        self.assertIs(raised.exception, failure)
        self.assertEqual(mock_reset_preview_dir.call_count, 2)
        self.assertEqual(
            [call_args.kwargs["reason"] for call_args in mock_reset_preview_dir.call_args_list],
            ["commit 1 dry-run", "commit 1 completion"],
        )
        mock_run_branch_migrate.assert_not_called()

    @patch(
        "buildscripts.copybara.sync_repo_with_copybara.fast_forward_destination_to_existing_match"
    )
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_migrate")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_branch_dry_run")
    @patch("buildscripts.copybara.sync_repo_with_copybara.reset_preview_dir")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_copybara_tokens")
    @patch("buildscripts.copybara.sync_repo_with_copybara.rewrite_copybara_config")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_pending_source_commits")
    def test_run_branch_commit_sync_skips_noop_commit_and_continues(
        self,
        mock_list_pending_source_commits,
        mock_rewrite_copybara_config,
        mock_get_copybara_tokens,
        mock_reset_preview_dir,
        mock_run_branch_dry_run,
        mock_run_branch_migrate,
        _mock_fast_forward_destination,
    ):
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="headsha",
            config_sha="local",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/copy.bara.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            expansions={"version_id": "patch123"},
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name="10gen/mongo",
                    branch="v8.2",
                    ref="headsha",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name="mongodb/mongo",
                    branch="v8.2",
                ),
            ),
        )
        mock_list_pending_source_commits.return_value = [
            make_source_commit("commit1"),
            make_source_commit("commit2"),
        ]
        mock_get_copybara_tokens.return_value = {"source": "fresh-token"}
        mock_run_branch_dry_run.side_effect = [
            sync_repo_with_copybara.BranchDryRunResult(branch="v8.2", noop=True),
            sync_repo_with_copybara.BranchDryRunResult(branch="v8.2"),
        ]

        result = sync_repo_with_copybara.run_branch_commit_sync(sync, {"source": "initial-token"})

        self.assertEqual(
            result,
            sync_repo_with_copybara.BranchCommitSyncResult(
                branch="v8.2",
                discovered_commits=2,
                migrated_commits=1,
                noop_commits=1,
            ),
        )
        mock_run_branch_migrate.assert_called_once()
        self.assertEqual(mock_run_branch_migrate.call_args.args[0].source_ref, "commit2")
        mock_get_copybara_tokens.assert_not_called()
        self.assertEqual(mock_reset_preview_dir.call_count, 4)

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_fetch_remote_copybara_config_bundle_reads_latest_master_bundle(
        self, mock_run_command, mock_get_remote_branch_head
    ):
        mock_get_remote_branch_head.return_value = "configsha123"
        local_runner_contents = Path(sync_repo_with_copybara.__file__).resolve().read_text()
        local_path_rules_contents = (
            Path(sync_repo_with_copybara.__file__).resolve().with_name("path_rules.py").read_text()
        )
        local_release_tag_template_contents = (
            Path(sync_repo_with_copybara.__file__)
            .resolve()
            .with_name(sync_repo_with_copybara.COPYBARA_RELEASE_TAG_HELPERS_TEMPLATE_PATH.name)
            .read_text()
        )
        template_text = (
            "rendered_from_template = True\n"
            "common_files_to_include = [\n"
            "{{COMMON_FILES_TO_INCLUDE}}\n"
            "]\n"
            "\n"
            "common_files_to_exclude = [\n"
            "{{COMMON_FILES_TO_EXCLUDE}}\n"
            "]\n"
        )

        def run_command_side_effect(command, **kwargs):
            if command.startswith("git init "):
                return ""
            if "fetch --depth 1" in command:
                return ""
            if expected_copybara_config_rev_parse_fragment() in command:
                return "configsha123\n"
            if sync_repo_with_copybara.COPYBARA_SYNC_RUNNER_PATH.as_posix() in command:
                return local_runner_contents
            if sync_repo_with_copybara.COPYBARA_PATH_RULES_HELPER_PATH.as_posix() in command:
                return local_path_rules_contents
            if (
                sync_repo_with_copybara.COPYBARA_RELEASE_TAG_HELPERS_TEMPLATE_PATH.as_posix()
                in command
            ):
                return local_release_tag_template_contents
            if "ls-tree -r --name-only" in command:
                return "\n".join(
                    [
                        sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH.as_posix(),
                        "buildscripts/copybara/master.sky",
                        "buildscripts/copybara/v8_2.sky",
                    ]
                )
            if sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH.as_posix() in command:
                return (
                    'source_url = "https://github.com/10gen/mongo.git"\n'
                    'prod_url = "https://github.com/mongodb/mongo.git"\n'
                    'test_url = "https://github.com/10gen/mongo-copybara.git"\n'
                    'test_branch_prefix = "copybara_test_branch"\n'
                    "source_refs = {}\n"
                    "\n"
                    "def make_workflow(workflow_name, destination_url, source_ref, destination_ref, branch_excluded_files):\n"
                    "    pass\n"
                    "\n"
                    "def sync_branch(branch_name, branch_excluded_files = []):\n"
                    '    make_workflow("prod_" + branch_name, prod_url, branch_name, branch_name, branch_excluded_files)\n'
                    "    make_workflow(\n"
                    '        "test_" + branch_name,\n'
                    "        test_url,\n"
                    "        branch_name,\n"
                    '        test_branch_prefix + "_" + branch_name,\n'
                    "        branch_excluded_files,\n"
                    "    )\n"
                )
            if sync_repo_with_copybara.COPYBARA_PATH_RULES_PATH.as_posix() in command:
                return json.dumps(
                    {
                        "common_files_to_include": ["**"],
                        "common_files_to_exclude": ["src/mongo/db/modules/**"],
                    }
                )
            if sync_repo_with_copybara.COPYBARA_PATH_RULES_TEMPLATE_PATH.as_posix() in command:
                return template_text
            if (
                sync_repo_with_copybara.COPYBARA_GENERATED_EVERGREEN_CONFIG_PATH.as_posix()
                in command
            ):
                return "generated Copybara Evergreen YAML\n"
            if "buildscripts/copybara/master.sky" in command:
                return 'sync_branch("master")\n'
            if "buildscripts/copybara/v8_2.sky" in command:
                return 'sync_branch("v8.2")\n'
            raise AssertionError(f"Unexpected command: {command}")

        mock_run_command.side_effect = run_command_side_effect

        with repo_temp_directory() as tmpdir:
            bundle = sync_repo_with_copybara.fetch_remote_copybara_config_bundle(
                tmpdir,
                "https://x-access-token:token@github.com/10gen/mongo.git",
            )

            self.assertEqual(bundle.config_sha, "configsha123")
            self.assertEqual(
                bundle.base_config_path.read_text().splitlines()[0],
                'source_url = "https://github.com/10gen/mongo.git"',
            )
            self.assertEqual(
                bundle.path_rules_path.read_text(),
                json.dumps(
                    {
                        "common_files_to_include": ["**"],
                        "common_files_to_exclude": ["src/mongo/db/modules/**"],
                    }
                ),
            )
            self.assertIn(
                "rendered_from_template = True",
                bundle.path_rules_module_path.read_text(),
            )
            generated_evergreen_config_path = (
                bundle.bundle_dir / sync_repo_with_copybara.COPYBARA_GENERATED_EVERGREEN_CONFIG_PATH
            )
            self.assertEqual(
                generated_evergreen_config_path.read_text(),
                "generated Copybara Evergreen YAML\n",
            )
            self.assertIn('"src/mongo/db/modules/**"', bundle.path_rules_module_path.read_text())
            self.assertIn("master", bundle.branch_to_fragment)
            self.assertIn("v8.2", bundle.branch_to_fragment)

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_fetch_remote_copybara_config_bundle_fails_for_stale_checked_out_runner(
        self, mock_run_command, mock_get_remote_branch_head
    ):
        mock_get_remote_branch_head.return_value = "configsha123"

        def run_command_side_effect(command, **kwargs):
            if command.startswith("git init "):
                return ""
            if "fetch --depth 1" in command:
                return ""
            if expected_copybara_config_rev_parse_fragment() in command:
                return "configsha123\n"
            if sync_repo_with_copybara.COPYBARA_SYNC_RUNNER_PATH.as_posix() in command:
                return "# stale runner from old build\n"
            raise AssertionError(f"Unexpected command: {command}")

        mock_run_command.side_effect = run_command_side_effect

        with repo_temp_directory() as tmpdir:
            stdout = io.StringIO()
            with redirect_stdout(stdout):
                with self.assertRaises(SystemExit):
                    sync_repo_with_copybara.fetch_remote_copybara_config_bundle(
                        tmpdir,
                        "https://x-access-token:token@github.com/10gen/mongo.git",
                    )

        log_output = stdout.getvalue()
        self.assertIn("latest master-owned", log_output)
        self.assertIn(sync_repo_with_copybara.COPYBARA_SYNC_RUNNER_PATH.as_posix(), log_output)
        self.assertIn("Start a new master build", log_output)

    def test_fetch_remote_copybara_config_bundle_can_skip_checked_out_helper_check(self):
        def run_command_side_effect(command, **kwargs):
            if command.startswith("git init "):
                return ""
            if "fetch --depth 1" in command:
                return ""
            if expected_copybara_config_rev_parse_fragment() in command:
                return "configsha123\n"
            raise AssertionError(f"Unexpected command: {command}")

        def read_git_file_side_effect(fetch_repo_dir, git_ref, repo_path):
            repo_path = Path(repo_path)
            if repo_path == sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH:
                return (
                    'source_url = "https://github.com/10gen/mongo.git"\n'
                    'prod_url = "https://github.com/mongodb/mongo.git"\n'
                    'test_url = "https://github.com/10gen/mongo-copybara.git"\n'
                    'test_branch_prefix = "copybara_test_branch"\n'
                    "source_refs = {}\n"
                )
            if repo_path == sync_repo_with_copybara.COPYBARA_PATH_RULES_PATH:
                return json.dumps(
                    {
                        "common_files_to_include": ["**"],
                        "common_files_to_exclude": ["src/mongo/db/modules/**"],
                    }
                )
            if repo_path == sync_repo_with_copybara.COPYBARA_PATH_RULES_TEMPLATE_PATH:
                return "{{COMMON_FILES_TO_INCLUDE}}\n{{COMMON_FILES_TO_EXCLUDE}}\n"
            if repo_path == sync_repo_with_copybara.COPYBARA_GENERATED_EVERGREEN_CONFIG_PATH:
                return "generated Copybara Evergreen YAML\n"
            if repo_path == Path("buildscripts/copybara/master.sky"):
                return 'sync_branch("master")\n'
            raise AssertionError(f"Unexpected repo path: {repo_path}")

        with repo_temp_directory() as tmpdir:
            fragment_path = (
                Path(tmpdir)
                / "tmp_copybara"
                / "config_bundle"
                / "configsha123"
                / "buildscripts"
                / "copybara"
                / "master.sky"
            )
            with (
                patch.object(sync_repo_with_copybara, "get_remote_branch_head") as mock_head,
                patch.object(sync_repo_with_copybara, "run_command") as mock_run_command,
                patch.object(
                    sync_repo_with_copybara, "ensure_current_copybara_python_helpers_match_master"
                ) as mock_ensure_helpers,
                patch.object(sync_repo_with_copybara, "read_git_file") as mock_read_git_file,
                patch.object(sync_repo_with_copybara, "list_copybara_fragment_paths") as mock_list,
                patch.object(sync_repo_with_copybara, "write_generated_copybara_path_rules_module"),
                patch.object(
                    sync_repo_with_copybara, "discover_copybara_branches"
                ) as mock_discover,
            ):
                mock_head.return_value = "configsha123"
                mock_run_command.side_effect = run_command_side_effect
                mock_read_git_file.side_effect = read_git_file_side_effect
                mock_list.return_value = ["buildscripts/copybara/master.sky"]
                mock_discover.return_value = {"master": fragment_path}

                bundle = sync_repo_with_copybara.fetch_remote_copybara_config_bundle(
                    tmpdir,
                    "https://x-access-token:token@github.com/10gen/mongo.git",
                    enforce_current_python_helpers=False,
                )

        self.assertEqual(bundle.config_sha, "configsha123")
        self.assertEqual(bundle.branch_to_fragment, {"master": fragment_path})
        mock_ensure_helpers.assert_not_called()

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_fetch_remote_copybara_config_bundle_fails_for_stale_checked_out_path_rules(
        self, mock_run_command, mock_get_remote_branch_head
    ):
        mock_get_remote_branch_head.return_value = "configsha123"
        local_runner_contents = Path(sync_repo_with_copybara.__file__).resolve().read_text()

        def run_command_side_effect(command, **kwargs):
            if command.startswith("git init "):
                return ""
            if "fetch --depth 1" in command:
                return ""
            if expected_copybara_config_rev_parse_fragment() in command:
                return "configsha123\n"
            if sync_repo_with_copybara.COPYBARA_SYNC_RUNNER_PATH.as_posix() in command:
                return local_runner_contents
            if sync_repo_with_copybara.COPYBARA_PATH_RULES_HELPER_PATH.as_posix() in command:
                return "# stale path rules helper from old build\n"
            raise AssertionError(f"Unexpected command: {command}")

        mock_run_command.side_effect = run_command_side_effect

        with repo_temp_directory() as tmpdir:
            stdout = io.StringIO()
            with redirect_stdout(stdout):
                with self.assertRaises(SystemExit):
                    sync_repo_with_copybara.fetch_remote_copybara_config_bundle(
                        tmpdir,
                        "https://x-access-token:token@github.com/10gen/mongo.git",
                    )

        log_output = stdout.getvalue()
        self.assertIn("latest master-owned", log_output)
        self.assertIn(
            sync_repo_with_copybara.COPYBARA_PATH_RULES_HELPER_PATH.as_posix(), log_output
        )
        self.assertIn("path rules helper", log_output)
        self.assertIn("Start a new master build", log_output)

    @patch("buildscripts.copybara.sync_repo_with_copybara.get_remote_branch_head")
    @patch("buildscripts.copybara.sync_repo_with_copybara.run_command")
    def test_fetch_remote_copybara_config_bundle_fails_for_stale_release_tag_template(
        self, mock_run_command, mock_get_remote_branch_head
    ):
        mock_get_remote_branch_head.return_value = "configsha123"
        local_runner_contents = Path(sync_repo_with_copybara.__file__).resolve().read_text()
        local_path_rules_contents = (
            Path(sync_repo_with_copybara.__file__).resolve().with_name("path_rules.py").read_text()
        )

        def run_command_side_effect(command, **kwargs):
            if command.startswith("git init "):
                return ""
            if "fetch --depth 1" in command:
                return ""
            if expected_copybara_config_rev_parse_fragment() in command:
                return "configsha123\n"
            if sync_repo_with_copybara.COPYBARA_SYNC_RUNNER_PATH.as_posix() in command:
                return local_runner_contents
            if sync_repo_with_copybara.COPYBARA_PATH_RULES_HELPER_PATH.as_posix() in command:
                return local_path_rules_contents
            if (
                sync_repo_with_copybara.COPYBARA_RELEASE_TAG_HELPERS_TEMPLATE_PATH.as_posix()
                in command
            ):
                return "# stale release tag helper template from old build\n"
            raise AssertionError(f"Unexpected command: {command}")

        mock_run_command.side_effect = run_command_side_effect

        with repo_temp_directory() as tmpdir:
            stdout = io.StringIO()
            with redirect_stdout(stdout):
                with self.assertRaises(SystemExit):
                    sync_repo_with_copybara.fetch_remote_copybara_config_bundle(
                        tmpdir,
                        "https://x-access-token:token@github.com/10gen/mongo.git",
                    )

        log_output = stdout.getvalue()
        self.assertIn("latest master-owned", log_output)
        self.assertIn(
            sync_repo_with_copybara.COPYBARA_RELEASE_TAG_HELPERS_TEMPLATE_PATH.as_posix(),
            log_output,
        )
        self.assertIn("release tag helper template", log_output)
        self.assertIn("Start a new master build", log_output)

    def test_get_local_copybara_config_bundle_renders_checked_out_path_rules_module(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base_config_path = get_repo_base_copybara_config_path(root)
            write_base_copybara_config(base_config_path)
            path_rules_path = get_repo_copybara_path_rules_path(root)
            write_copybara_path_rules(
                path_rules_path,
                common_includes=DEFAULT_TEST_COPYBARA_PATH_RULES_INCLUDES,
                common_excludes=DEFAULT_TEST_COPYBARA_PATH_RULES_EXCLUDES,
            )
            path_rules_template_path = get_repo_copybara_path_rules_template_path(root)
            write_copybara_path_rules_template(path_rules_template_path)
            path_rules_module_path = get_repo_copybara_path_rules_module_path(root)
            fragment_dir = root / "buildscripts" / "copybara"
            fragment_dir.mkdir(parents=True, exist_ok=True)
            (fragment_dir / "master.sky").write_text('sync_branch("master")\n')
            (fragment_dir / "v8_2.sky").write_text('sync_branch("v8.2")\n')

            bundle = sync_repo_with_copybara.get_local_copybara_config_bundle(tmpdir)

            self.assertEqual(bundle.config_sha, "local")
            self.assertEqual(bundle.base_config_path, base_config_path)
            self.assertEqual(bundle.path_rules_path, path_rules_path)
            self.assertEqual(bundle.path_rules_module_path, path_rules_module_path)
            self.assertEqual(
                path_rules_module_path.read_text(),
                render_copybara_path_rules_module_from_files(
                    path_rules_template_path,
                    path_rules_path,
                ),
            )
            self.assertEqual(bundle.branch_to_fragment["master"], fragment_dir / "master.sky")
            self.assertEqual(bundle.branch_to_fragment["v8.2"], fragment_dir / "v8_2.sky")


class TestGenerateCopybaraEvergreen(CopybaraTestCase):
    @staticmethod
    def write_fragment(root: Path, filename: str, contents: str) -> None:
        fragment_path = root / sync_repo_with_copybara.COPYBARA_CONFIG_DIRECTORY / filename
        fragment_path.parent.mkdir(parents=True, exist_ok=True)
        fragment_path.write_text(contents)

    def test_render_expected_copybara_evergreen_uses_branch_and_tag_fragments(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            self.write_fragment(
                root,
                "master.sky",
                'sync_branch("master", evergreen_activate = True)\n',
            )
            self.write_fragment(
                root,
                "v8_2.sky",
                'sync_branch("v8.2")\n'
                'sync_branch("v8.2.7-hotfix")\n'
                'sync_tag("r8.2.7-hotfix", evergreen_activate = True)\n',
            )

            generated = generate_evergreen.render_expected_copybara_evergreen(root)

            self.assertIn(
                "# This file is generated by buildscripts/copybara/generate_evergreen.py.",
                generated,
            )
            self.assertIn("  - name: sync_copybara_master", generated)
            self.assertIn("  - name: sync_copybara_v8_2", generated)
            self.assertIn("  - name: sync_copybara_v8_2_7_hotfix", generated)
            self.assertIn('          copybara_branches: "v8.2.7-hotfix"', generated)
            self.assertIn("  - name: sync_copybara_r8_2_7_hotfix", generated)
            self.assertIn('          copybara_branches: "r8.2.7-hotfix"', generated)
            self.assertIn("  - name: test_copybara_sync", generated)
            self.assertIn("    patch_only: true", generated)
            self.assertIn('      - func: "test copybara sync"', generated)
            self.assertIn("  - name: test_copybara_master", generated)
            self.assertIn("  - name: test_copybara_v8_2", generated)
            self.assertIn("  - name: test_copybara_v8_2_7_hotfix", generated)
            self.assertIn("  - name: test_copybara_r8_2_7_hotfix", generated)
            self.assertIn('      - func: "run copybara test sync task"', generated)
            self.assertIn(
                "  - name: test_copybara_v8_2\n"
                "    tags:\n"
                "      [\n"
                '        "assigned_to_jira_team_devprod_test_infrastructure",\n'
                '        "auxiliary",\n'
                '        "non_release_critical",\n'
                "      ]\n"
                "    patchable: true",
                generated,
            )
            self.assertNotIn("sync_copybara_task_template", generated)
            self.assertLess(
                generated.index("sync_copybara_master"),
                generated.index("sync_copybara_v8_2"),
            )
            self.assertLess(
                generated.index("sync_copybara_v8_2_7_hotfix"),
                generated.index("sync_copybara_r8_2_7_hotfix"),
            )
            self.assertIn(
                "      - name: sync_copybara_master\n        priority: 50\n        activate: true",
                generated,
            )
            self.assertIn(
                "      - name: sync_copybara_v8_2\n        priority: 50\n        activate: false",
                generated,
            )

            sync_variant = generated[
                generated.index("  - name: copybara-sync-between-repos") : generated.index(
                    "  - name: copybara-test-sync-between-repos"
                )
            ]
            self.assertNotIn("test_copybara_v8_2", sync_variant)

            test_variant = generated[
                generated.index("  - name: copybara-test-sync-between-repos") :
            ]
            self.assertIn(
                "  - name: copybara-test-sync-between-repos\n"
                '    display_name: "* Copybara Test Sync Between Repos"\n'
                '    tags: ["suggested", "non_release_variant"]\n'
                "    activate: false\n"
                "    patchable: true",
                test_variant,
            )
            self.assertIn(
                "      - name: test_copybara_sync\n        priority: 50\n        activate: false",
                test_variant,
            )
            self.assertIn(
                "      - name: test_copybara_v8_2\n        priority: 50\n        activate: false",
                test_variant,
            )
            self.assertIn(
                "      - name: sync_copybara_r8_2_7_hotfix\n"
                "        priority: 50\n"
                "        activate: true",
                generated,
            )
            self.assertIn(
                "      - name: test_copybara_r8_2_7_hotfix\n"
                "        priority: 50\n"
                "        activate: false",
                test_variant,
            )

    def test_check_generated_copybara_evergreen_detects_stale_file(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            self.write_fragment(root, "master.sky", 'sync_branch("master")\n')
            generated_path = root / generate_evergreen.COPYBARA_EVERGREEN_GENERATED_CONFIG_PATH
            generated_path.parent.mkdir(parents=True, exist_ok=True)
            generated_path.write_text("stale\n")

            stdout = io.StringIO()
            with redirect_stdout(stdout):
                is_current = generate_evergreen.check_generated_copybara_evergreen(root)

            self.assertFalse(is_current)
            self.assertIn("Generated Copybara Evergreen config is stale", stdout.getvalue())

    def test_check_generated_copybara_evergreen_accepts_current_file(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            self.write_fragment(root, "master.sky", 'sync_branch("master")\n')
            generated_path = root / generate_evergreen.COPYBARA_EVERGREEN_GENERATED_CONFIG_PATH
            generated_path.parent.mkdir(parents=True, exist_ok=True)
            generated_path.write_text(generate_evergreen.render_expected_copybara_evergreen(root))

            self.assertTrue(generate_evergreen.check_generated_copybara_evergreen(root))

    @patch("buildscripts.copybara.generate_evergreen.check_generated_copybara_evergreen")
    def test_sync_precheck_accepts_current_generated_evergreen(self, mock_check_generated):
        mock_check_generated.return_value = True

        stdout = io.StringIO()
        with redirect_stdout(stdout):
            sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current("/repo")

        mock_check_generated.assert_called_once_with(Path("/repo"))
        self.assertIn("Generated Copybara Evergreen config is current", stdout.getvalue())

    @patch("buildscripts.copybara.generate_evergreen.check_generated_copybara_evergreen")
    def test_sync_precheck_rejects_stale_generated_evergreen(self, mock_check_generated):
        mock_check_generated.return_value = False

        with self.assertRaises(SystemExit) as context:
            sync_repo_with_copybara.ensure_generated_copybara_evergreen_is_current("/repo")

        self.assertEqual(context.exception.code, 1)
        mock_check_generated.assert_called_once_with(Path("/repo"))


class TestValidateSyncConfig(CopybaraTestCase):
    @patch("buildscripts.copybara.sync_repo_with_copybara.check_branch_top_level_paths_are_labeled")
    @patch("buildscripts.copybara.sync_repo_with_copybara.list_top_level_paths_for_remote_ref")
    def test_uses_pinned_source_ref_for_top_level_validation(
        self,
        mock_list_top_level_paths_for_remote_ref,
        mock_check_branch_top_level_paths_are_labeled,
    ):
        mock_list_top_level_paths_for_remote_ref.return_value = {"README.md", "src"}
        sync = sync_repo_with_copybara.PreparedBranchSync(
            branch="v8.2",
            source_ref="deadbeef123",
            config_sha="configsha123",
            workflow_name="prod_v8.2",
            config_file=Path("/tmp/generated.sky"),
            preview_dir=Path("/tmp/preview"),
            docker_command=("echo", "copybara"),
            copybara_config=sync_repo_with_copybara.CopybaraConfig(
                source=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/source.git",
                    repo_name=sync_repo_with_copybara.SOURCE_REPO_NAME,
                    branch="v8.2",
                    ref="deadbeef123",
                ),
                destination=sync_repo_with_copybara.CopybaraRepoConfig(
                    git_url="https://example.com/destination.git",
                    repo_name=sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_NAME,
                    branch="v8.2",
                ),
            ),
        )

        sync_repo_with_copybara.validate_sync_config(sync)

        mock_list_top_level_paths_for_remote_ref.assert_called_once_with(
            "https://example.com/source.git",
            "deadbeef123",
        )
        mock_check_branch_top_level_paths_are_labeled.assert_called_once_with(
            str(sync.config_file),
            "v8.2",
            {"README.md", "src"},
        )


class TestEnsureCopybaraSourceRefSupport(CopybaraTestCase):
    """Verify that ensure_copybara_source_ref_support correctly injects or preserves source_refs."""

    def _make_config_without_source_refs(self) -> str:
        return textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"
            test_branch_prefix = "copybara_test_branch"

            def sync_branch(branch_name):
                make_workflow("prod_" + branch_name, prod_url, branch_name, branch_name)
                make_workflow(
                    "test_" + branch_name,
                    test_url,
                    branch_name,
                    test_branch_prefix + "_" + branch_name,
                )
            """)

    def _make_config_with_source_refs(self) -> str:
        return textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"
            test_branch_prefix = "copybara_test_branch"
            source_refs = {}

            def sync_branch(branch_name):
                source_ref = source_refs.get(branch_name, branch_name)
                make_workflow(
                    "prod_" + branch_name,
                    prod_url,
                    source_ref,
                    branch_name,
                )
                make_workflow(
                    "test_" + branch_name,
                    test_url,
                    source_ref,
                    test_branch_prefix + "_" + branch_name,
                )
            """)

    def _make_legacy_config_with_source_refs(self) -> str:
        return textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"
            test_branch_prefix = "copybara_test_branch"
            source_refs = {}

            def sync_branch(branch_name, branch_excluded_files = [], branch_public_files = ["**"]):
                source_ref = source_refs.get(branch_name, branch_name)
                make_workflow(
                    "prod_" + branch_name,
                    prod_url,
                    source_ref,
                    branch_name,
                    branch_excluded_files,
                    branch_public_files,
                )
                make_workflow(
                    "test_" + branch_name,
                    test_url,
                    source_ref,
                    test_branch_prefix + "_" + branch_name,
                    branch_excluded_files,
                    branch_public_files,
                )
            """)

    def test_injects_source_refs_when_missing(self):
        contents = self._make_config_without_source_refs()
        result = sync_repo_with_copybara.ensure_copybara_source_ref_support(
            contents, Path("test.sky")
        )
        self.assertIn("source_refs = {}", result)
        self.assertIn("source_ref = source_refs.get(branch_name, branch_name)", result)
        self.assertIn("def sync_tag(tag_name, evergreen_activate = False):", result)
        self.assertIn(
            'make_workflow("prod_" + branch_name, prod_url, source_ref, branch_name)',
            result,
        )
        self.assertIn(
            'make_workflow("prod_" + tag_name, prod_url, source_ref, branch_name)',
            result,
        )
        self.assertNotIn("for char in version_part:", result)
        self.assertIn("for char_index in range(len(version_part)):", result)
        self.assertIn("char = version_part[char_index]", result)

    def test_preserves_existing_source_refs(self):
        contents = self._make_config_with_source_refs()
        result = sync_repo_with_copybara.ensure_copybara_source_ref_support(
            contents, Path("test.sky")
        )
        self.assertIn("source_refs = {}", result)
        self.assertIn("source_ref = source_refs.get(branch_name, branch_name)", result)
        self.assertIn(
            "def sync_branch(branch_name, evergreen_activate = False, target_ref = None):",
            result,
        )

    def test_preserves_legacy_source_refs_with_public_files(self):
        contents = self._make_legacy_config_with_source_refs()
        result = sync_repo_with_copybara.ensure_copybara_source_ref_support(
            contents, Path("test.sky")
        )
        self.assertIn("source_refs = {}", result)
        self.assertIn("source_ref = source_refs.get(branch_name, branch_name)", result)
        self.assertIn('branch_public_files = ["**"],', result)
        self.assertIn("evergreen_activate = False", result)
        self.assertIn("branch_public_files,\n    )", result)

    def test_updates_existing_source_ref_helper_without_duplicating_sync_tag(self):
        contents = textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"
            test_branch_prefix = "copybara_test_branch"
            source_refs = {}

            def sync_branch(branch_name, evergreen_activate = False):
                source_ref = source_refs.get(branch_name, target_ref or branch_name)
                make_workflow("prod_" + branch_name, prod_url, source_ref, branch_name)
                make_workflow(
                    "test_" + branch_name,
                    test_url,
                    source_ref,
                    test_branch_prefix + "_" + branch_name,
                )

            def sync_tag(tag_name, evergreen_activate = False):
                branch_name = public_branch_for_release_tag(tag_name)
                source_ref = source_refs.get(branch_name, "refs/tags/" + tag_name)
                make_workflow("prod_" + tag_name, prod_url, source_ref, branch_name)
                make_workflow(
                    "test_" + tag_name,
                    test_url,
                    source_ref,
                    test_branch_prefix + "_" + branch_name,
                )
            """)

        result = sync_repo_with_copybara.ensure_copybara_source_ref_support(
            contents, Path("test.sky")
        )

        self.assertEqual(result.count("def sync_tag("), 1)
        self.assertIn(
            "def sync_branch(branch_name, evergreen_activate = False, target_ref = None):",
            result,
        )
        self.assertIn("source_ref = source_refs.get(branch_name, branch_name)", result)
        self.assertNotIn("target_ref or branch_name", result)

    def test_exits_when_sync_branch_not_found(self):
        contents = textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"
            test_branch_prefix = "copybara_test_branch"
            source_refs = {}
            """)
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.ensure_copybara_source_ref_support(contents, Path("test.sky"))

    def test_exits_when_test_branch_prefix_not_found(self):
        contents = textwrap.dedent("""\
            source_url = "https://github.com/10gen/mongo.git"

            def sync_branch(branch_name, branch_excluded_files = []):
                pass
            """)
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.ensure_copybara_source_ref_support(contents, Path("test.sky"))


class TestValidatePreviewExclusions(CopybaraTestCase):
    """Verify dry-run output validation catches forbidden files."""

    def _make_sync_with_preview(
        self,
        files: list[str],
        branch: str = "master",
        branch_excluded_patterns: list[str] | None = None,
        private_block_files: tuple[str, ...] = (),
    ) -> sync_repo_with_copybara.PreparedBranchSync:
        tmpdir = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, tmpdir)
        root = Path(tmpdir)

        config_path = root / "copy.bara.sky"
        write_base_copybara_config(config_path, common_includes=["README.md"])
        branch_excluded_patterns = branch_excluded_patterns or []
        if branch_excluded_patterns:
            exclude_entries = "\n".join(f'    "{pattern}",' for pattern in branch_excluded_patterns)
            config_path.write_text(
                config_path.read_text()
                + "\nbranch_files_to_exclude = [\n"
                + f"{exclude_entries}\n"
                + "]\n"
                + f'sync_branch("{branch}", branch_files_to_exclude)\n'
            )
        else:
            config_path.write_text(config_path.read_text() + f'\nsync_branch("{branch}")\n')

        preview_dir = root / "preview" / "checkout"
        preview_dir.mkdir(parents=True)
        for file_path in files:
            full_path = preview_dir / file_path
            full_path.parent.mkdir(parents=True, exist_ok=True)
            full_path.write_text("content")

        return sync_repo_with_copybara.PreparedBranchSync(
            branch=branch,
            source_ref="abc123",
            config_sha="sha123",
            workflow_name=f"prod_{branch}",
            config_file=config_path,
            preview_dir=root / "preview",
            docker_command=("echo",),
            private_block_files=private_block_files,
        )

    def test_passes_when_no_excluded_files_present(self):
        sync = self._make_sync_with_preview(
            [
                "src/mongo/db/catalog/collection.cpp",
                "README.md",
                "jstests/core/basic.js",
            ]
        )
        sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_modules_directory_present(self):
        sync = self._make_sync_with_preview(
            [
                "src/mongo/db/modules/enterprise/something.cpp",
            ]
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as ctx:
            sync_repo_with_copybara.validate_preview_exclusions(sync)
        self.assertIn("preview validation", ctx.exception.stage)

    def test_fails_when_agents_md_present(self):
        sync = self._make_sync_with_preview(["AGENTS.md"])
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_private_third_party_present(self):
        sync = self._make_sync_with_preview(
            [
                "src/third_party/private/secret.h",
            ]
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_cursor_directory_present(self):
        sync = self._make_sync_with_preview(
            [
                ".cursor/rules/my_rule.md",
            ]
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_github_codeowners_present(self):
        sync = self._make_sync_with_preview(
            [
                ".github/CODEOWNERS",
            ]
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_private_module_present(self):
        sync = self._make_sync_with_preview(
            [
                "privmod/config.yaml",
            ]
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_private_block_marker_survives_in_listed_file(self):
        sync = self._make_sync_with_preview(["README.md"], private_block_files=(".bazelignore",))
        (sync.preview_dir / "checkout" / ".bazelignore").write_text(
            f"keep\n{PRIVATE_BLOCK_BEGIN}\nsecret\n"
        )

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as ctx:
            sync_repo_with_copybara.validate_preview_exclusions(sync)
        self.assertIn("preview validation", ctx.exception.stage)

    def test_passes_when_private_blocks_were_removed_from_listed_file(self):
        sync = self._make_sync_with_preview(["README.md"], private_block_files=(".bazelignore",))
        (sync.preview_dir / "checkout" / ".bazelignore").write_text("keep\nnode_modules\n")

        sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_private_block_marker_is_in_an_unlisted_file(self):
        # copy.bara.sky only removes regions from listed files, so this one would be published.
        sync = self._make_sync_with_preview(["README.md"], private_block_files=(".bazelignore",))
        (sync.preview_dir / "checkout" / "README.md").write_text(
            f"keep\n  {PRIVATE_BLOCK_BEGIN}\nsecret\n  {PRIVATE_BLOCK_END}\n"
        )

        output = io.StringIO()
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as ctx:
            with redirect_stdout(output):
                sync_repo_with_copybara.validate_preview_exclusions(sync)
        self.assertIn("preview validation", ctx.exception.stage)
        self.assertIn("private_block_files", output.getvalue())

    def test_a_private_block_marker_that_does_not_start_its_line_is_ignored(self):
        sync = self._make_sync_with_preview(["README.md"], private_block_files=(".bazelignore",))
        (sync.preview_dir / "checkout" / "README.md").write_text(
            f"Explains the {PRIVATE_BLOCK_BEGIN} convention.\n"
        )

        sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_a_previewed_file_cannot_be_read(self):
        # A file that cannot be checked for markers must not count as clean.
        sync = self._make_sync_with_preview(["README.md"], private_block_files=(".bazelignore",))

        output = io.StringIO()
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as ctx:
            with (
                patch.object(Path, "read_bytes", side_effect=OSError("unreadable")),
                redirect_stdout(output),
            ):
                sync_repo_with_copybara.validate_preview_exclusions(sync)
        self.assertIn("preview validation", ctx.exception.stage)
        self.assertIn("README.md", output.getvalue())
        self.assertIn("unreadable", output.getvalue())

    def test_fails_when_module_bazel_includes_file_missing_from_preview(self):
        sync = self._make_sync_with_preview(["README.md"])
        module_path = sync.preview_dir / "checkout" / "MODULE.bazel"
        module_path.write_text(
            'module(name = "mongo")\n\ninclude("//privmod/bazel:privmod.MODULE.bazel")\n'
        )

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError) as ctx:
            sync_repo_with_copybara.validate_preview_exclusions(sync)
        self.assertIn("preview validation", ctx.exception.stage)

    def test_passes_when_module_bazel_includes_file_in_preview(self):
        sync = self._make_sync_with_preview(["README.md", "bazel/rust.MODULE.bazel"])
        module_path = sync.preview_dir / "checkout" / "MODULE.bazel"
        module_path.write_text(
            'module(name = "mongo")\n\ninclude("//bazel:rust.MODULE.bazel")\n'
            '# include("//privmod/bazel:privmod.MODULE.bazel")\n'
        )

        sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_ignores_include_in_module_bazel_outside_checkout_root(self):
        sync = self._make_sync_with_preview(["README.md"])
        nested_module_path = sync.preview_dir / "checkout" / "buildscripts/tool/MODULE.bazel"
        nested_module_path.parent.mkdir(parents=True)
        nested_module_path.write_text('include("//missing:part.MODULE.bazel")\n')

        sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_branch_specific_excluded_file_present(self):
        sync = self._make_sync_with_preview(
            ["docs/private-notes/secret.md"],
            branch="v8.2",
            branch_excluded_patterns=["docs/private-notes/**"],
        )
        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_private_commercial_header_present(self):
        sync = self._make_sync_with_preview([])
        public_header_path = sync.preview_dir / "checkout" / "src/mongo/util/public_header.h"
        public_header_path.parent.mkdir(parents=True, exist_ok=True)
        public_header_path.write_text(
            textwrap.dedent("""\
            /**
             *    Copyright (C) 2025-present MongoDB, Inc. and subject to applicable commercial license.
             */
            """)
        )

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_excluded_broken_symlink_present(self):
        if sys.platform == "win32":
            self.skipTest("symlink permissions vary on Windows")

        sync = self._make_sync_with_preview([])
        excluded_symlink = sync.preview_dir / "checkout" / "AGENTS.md"
        os.symlink("missing-target", excluded_symlink)

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)

    def test_fails_when_excluded_symlinked_directory_present(self):
        if sys.platform == "win32":
            self.skipTest("symlink permissions vary on Windows")

        sync = self._make_sync_with_preview([])
        excluded_symlink_dir = sync.preview_dir / "checkout" / "src/mongo/db/modules"
        excluded_symlink_dir.parent.mkdir(parents=True, exist_ok=True)
        os.symlink("missing-target", excluded_symlink_dir)

        with self.assertRaises(sync_repo_with_copybara.BranchSyncError):
            sync_repo_with_copybara.validate_preview_exclusions(sync)


class TestShellQuote(CopybaraTestCase):
    """Verify shell quoting used by string commands."""

    def test_windows_shell_quote_uses_cmd_compatible_quotes(self):
        with patch.object(sync_repo_with_copybara.os, "name", "nt"):
            self.assertEqual(
                '"C:\\data\\mci\\tmp\\repo"',
                sync_repo_with_copybara.shell_quote(r"C:\data\mci\tmp\repo"),
            )
            self.assertEqual(
                '"refs/tags/r8.2.7^{}"',
                sync_repo_with_copybara.shell_quote("refs/tags/r8.2.7^{}"),
            )

    def test_posix_shell_quote_uses_shlex(self):
        with patch.object(sync_repo_with_copybara.os, "name", "posix"):
            self.assertEqual(
                "'/tmp/path with spaces/repo'",
                sync_repo_with_copybara.shell_quote("/tmp/path with spaces/repo"),
            )


class TestRedactSecrets(CopybaraTestCase):
    """Verify token redaction in log output."""

    def test_redacts_known_tokens(self):
        original_secrets = list(sync_repo_with_copybara.REDACTED_STRINGS)
        try:
            sync_repo_with_copybara.REDACTED_STRINGS.clear()
            sync_repo_with_copybara.REDACTED_STRINGS.append("ghp_SuperSecretToken123")

            result = sync_repo_with_copybara.redact_secrets(
                "Using token ghp_SuperSecretToken123 for auth"
            )
            self.assertNotIn("ghp_SuperSecretToken123", result)
            self.assertIn("<REDACTED>", result)
        finally:
            sync_repo_with_copybara.REDACTED_STRINGS.clear()
            sync_repo_with_copybara.REDACTED_STRINGS.extend(original_secrets)

    def test_redacts_github_url_credentials(self):
        url = "https://x-access-token:ghs_abc123xyz@github.com/10gen/mongo.git"
        result = sync_repo_with_copybara.redact_secrets(url)
        self.assertNotIn("ghs_abc123xyz", result)
        self.assertIn("https://x-access-token:<REDACTED>@github.com", result)

    def test_redacts_unknown_github_url_credentials(self):
        """Credentials not in REDACTED_STRINGS are still caught by the regex fallback."""
        url = "https://x-access-token:unknown_ambient_token@github.com/mongodb/mongo.git"
        result = sync_repo_with_copybara.redact_secrets(url)
        self.assertNotIn("unknown_ambient_token", result)

    def test_preserves_non_sensitive_text(self):
        text = "Running copybara for branch master"
        result = sync_repo_with_copybara.redact_secrets(text)
        self.assertEqual(text, result)

    def test_handles_empty_redacted_strings_list(self):
        original_secrets = list(sync_repo_with_copybara.REDACTED_STRINGS)
        try:
            sync_repo_with_copybara.REDACTED_STRINGS.clear()
            result = sync_repo_with_copybara.redact_secrets("no secrets here")
            self.assertEqual("no secrets here", result)
        finally:
            sync_repo_with_copybara.REDACTED_STRINGS.clear()
            sync_repo_with_copybara.REDACTED_STRINGS.extend(original_secrets)

    def test_read_git_file_returns_unredacted_source_text(self):
        source_text = (
            'url = repo_url.replace("https://github.com", '
            'f"https://x-access-token:{token}@github.com", 1)\n'
        )

        with repo_temp_directory() as tmpdir:
            repo_dir = Path(tmpdir)
            git_env = {**os.environ, "GIT_CONFIG_GLOBAL": os.devnull}
            subprocess.run(
                ["git", "init"],
                cwd=repo_dir,
                check=True,
                capture_output=True,
                env=git_env,
            )
            subprocess.run(
                ["git", "config", "--local", "user.email", "test@example.com"],
                cwd=repo_dir,
                check=True,
                capture_output=True,
                env=git_env,
            )
            subprocess.run(
                ["git", "config", "--local", "user.name", "Test User"],
                cwd=repo_dir,
                check=True,
                capture_output=True,
                env=git_env,
            )
            source_path = repo_dir / "helper.py"
            source_path.write_text(source_text)
            subprocess.run(
                ["git", "add", "helper.py"],
                cwd=repo_dir,
                check=True,
                capture_output=True,
                env=git_env,
            )
            subprocess.run(
                ["git", "commit", "-m", "add helper"],
                cwd=repo_dir,
                check=True,
                capture_output=True,
                env=git_env,
            )

            stdout = io.StringIO()
            os.chdir(Path(__file__).resolve().parents[2])
            with redirect_stdout(stdout):
                result = sync_repo_with_copybara.read_git_file(repo_dir, "HEAD", "helper.py")

        self.assertEqual(source_text, result)
        self.assertIn("https://x-access-token:<REDACTED>@github.com", stdout.getvalue())
        self.assertNotIn("https://x-access-token:{token}@github.com", stdout.getvalue())


class TestExtractSkyExcludedPatternsRejectsDuplicates(CopybaraTestCase):
    """Verify that duplicate common_files_to_exclude definitions are rejected."""

    def test_rejects_multiple_common_files_to_exclude_definitions(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            sky_path.write_text(
                textwrap.dedent("""\
                common_files_to_exclude = [
                    "src/mongo/db/modules/**",
                ]

                common_files_to_exclude = [
                    "harmless_file.txt",
                ]
                """)
            )

            with self.assertRaises(SystemExit):
                sync_repo_with_copybara.extract_sky_excluded_patterns(str(sky_path))

    def test_accepts_single_definition(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(sky_path)
            patterns = sync_repo_with_copybara.extract_sky_excluded_patterns(str(sky_path))
            self.assertIsInstance(patterns, set)
            self.assertTrue(len(patterns) > 0)

    def test_ignores_commented_out_definitions(self):
        with repo_temp_directory() as tmpdir:
            sky_path = Path(tmpdir) / "copy.bara.sky"
            sky_path.write_text(
                textwrap.dedent("""\
                # common_files_to_exclude = ["should_be_ignored/**"]
                common_files_to_exclude = [
                    "src/mongo/db/modules/**",
                ]
                """)
            )

            patterns = sync_repo_with_copybara.extract_sky_excluded_patterns(str(sky_path))
            self.assertNotIn("should_be_ignored/**", patterns)
            self.assertIn("src/mongo/db/modules/**", patterns)


class TestMatchesExcludedPattern(CopybaraTestCase):
    """Verify path matching logic for excluded patterns."""

    def test_directory_pattern_matches_files_in_subtree(self):
        self.assertTrue(
            sync_repo_with_copybara.matches_excluded_pattern(
                "src/mongo/db/modules/enterprise/foo.cpp", "src/mongo/db/modules/"
            )
        )

    def test_directory_pattern_matches_directory_itself(self):
        self.assertTrue(
            sync_repo_with_copybara.matches_excluded_pattern(
                "src/mongo/db/modules", "src/mongo/db/modules/"
            )
        )

    def test_directory_pattern_with_glob_suffix(self):
        self.assertTrue(
            sync_repo_with_copybara.matches_excluded_pattern(
                "src/third_party/private/secret.h", "src/third_party/private/**"
            )
        )

    def test_directory_pattern_does_not_match_unrelated_path(self):
        self.assertFalse(
            sync_repo_with_copybara.matches_excluded_pattern(
                "src/mongo/db/storage/wiredtiger.cpp", "src/mongo/db/modules/"
            )
        )

    def test_exact_file_pattern_matches_exact_path(self):
        self.assertTrue(sync_repo_with_copybara.matches_excluded_pattern("AGENTS.md", "AGENTS.md"))

    def test_exact_file_pattern_does_not_match_different_file(self):
        self.assertFalse(sync_repo_with_copybara.matches_excluded_pattern("README.md", "AGENTS.md"))

    def test_exact_file_pattern_does_not_match_subdirectory_file(self):
        self.assertFalse(
            sync_repo_with_copybara.matches_excluded_pattern("docs/AGENTS.md", "AGENTS.md")
        )

    def test_directory_pattern_does_not_match_prefix_overlap(self):
        """privmod/ should not match privmod_extra/."""
        self.assertFalse(
            sync_repo_with_copybara.matches_excluded_pattern("privmod_extra/file.txt", "privmod/")
        )


class TestCanonicalizeExcludedPattern(CopybaraTestCase):
    """Verify pattern normalization for preview exclusion matching."""

    def test_trailing_slash_becomes_directory_pattern(self):
        self.assertEqual(
            sync_repo_with_copybara.canonicalize_excluded_pattern("privmod/"),
            "privmod/",
        )

    def test_glob_suffix_becomes_directory_pattern(self):
        self.assertEqual(
            sync_repo_with_copybara.canonicalize_excluded_pattern("privmod/**"),
            "privmod/",
        )

    def test_exact_file_stays_exact(self):
        self.assertEqual(
            sync_repo_with_copybara.canonicalize_excluded_pattern("AGENTS.md"),
            "AGENTS.md",
        )

    def test_rejects_wildcard_patterns(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.canonicalize_excluded_pattern("*.py")

    def test_rejects_empty_pattern(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.canonicalize_excluded_pattern("")

    def test_rejects_slash_only_pattern(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.canonicalize_excluded_pattern("/")


class TestAssembleCopybaraConfig(CopybaraTestCase):
    """Verify that base config and fragments are correctly concatenated."""

    def test_combines_base_and_single_fragment(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base = root / "base.sky"
            base.write_text('# base config\nsource_url = "foo"\n')

            fragment = root / "master.sky"
            fragment.write_text('sync_branch("master")\n')

            output = root / "assembled.sky"
            sync_repo_with_copybara.assemble_copybara_config(base, [fragment], output)

            assembled = output.read_text()
            self.assertIn("# base config", assembled)
            self.assertIn('sync_branch("master")', assembled)
            self.assertIn(f"# BEGIN {fragment.as_posix()}", assembled)
            self.assertIn(f"# END {fragment.as_posix()}", assembled)

    def test_combines_base_and_multiple_fragments(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base = root / "base.sky"
            base.write_text("# base\n")

            frag_a = root / "a.sky"
            frag_a.write_text('sync_branch("a")\n')
            frag_b = root / "b.sky"
            frag_b.write_text('sync_branch("b")\n')

            output = root / "out.sky"
            sync_repo_with_copybara.assemble_copybara_config(base, [frag_a, frag_b], output)

            assembled = output.read_text()
            self.assertIn('sync_branch("a")', assembled)
            self.assertIn('sync_branch("b")', assembled)
            idx_a = assembled.index('sync_branch("a")')
            idx_b = assembled.index('sync_branch("b")')
            self.assertLess(idx_a, idx_b)

    def test_output_ends_with_newline(self):
        with repo_temp_directory() as tmpdir:
            root = Path(tmpdir)
            base = root / "base.sky"
            base.write_text("# base\n")
            fragment = root / "f.sky"
            fragment.write_text('sync_branch("x")\n')
            output = root / "out.sky"
            sync_repo_with_copybara.assemble_copybara_config(base, [fragment], output)
            self.assertTrue(output.read_text().endswith("\n"))


class TestParseBranchList(CopybaraTestCase):
    """Verify edge-case handling for comma-separated branch parsing."""

    def test_returns_empty_for_none(self):
        self.assertEqual(sync_repo_with_copybara.parse_branch_list(None), [])

    def test_returns_empty_for_blank_string(self):
        self.assertEqual(sync_repo_with_copybara.parse_branch_list(""), [])

    def test_single_branch(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_branch_list("master"),
            ["master"],
        )

    def test_deduplicates_preserving_order(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_branch_list("v8.2, master, v8.2"),
            ["v8.2", "master"],
        )

    def test_strips_whitespace(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_branch_list("  master , v8.0 , v8.2 "),
            ["master", "v8.0", "v8.2"],
        )

    def test_skips_empty_entries_from_trailing_comma(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_branch_list("master,v8.0,"),
            ["master", "v8.0"],
        )

    def test_skips_empty_entries_from_double_comma(self):
        self.assertEqual(
            sync_repo_with_copybara.parse_branch_list("master,,v8.0"),
            ["master", "v8.0"],
        )


class TestRealCopybaraSkyConfiguration(CopybaraTestCase):
    """Integration tests for the checked-in Copybara config files."""

    REAL_COPYBARA_ROOT = Path(__file__).resolve().parents[2]
    REAL_SKY_PATH = REAL_COPYBARA_ROOT / sync_repo_with_copybara.COPYBARA_BASE_CONFIG_PATH
    REAL_TEMPLATE_PATH = (
        REAL_COPYBARA_ROOT / "buildscripts" / "copybara" / "copybara_path_rules.bara.sky.template"
    )
    REAL_PATH_RULES_PATH = REAL_COPYBARA_ROOT / sync_repo_with_copybara.COPYBARA_PATH_RULES_PATH
    REAL_MODULE_PATH = REAL_COPYBARA_ROOT / "MODULE.bazel"
    REAL_PATH_RULES_MODULE_PATH = (
        REAL_COPYBARA_ROOT / sync_repo_with_copybara.COPYBARA_PATH_RULES_MODULE_PATH
    )
    REAL_RELEASE_TAG_HELPERS_TEMPLATE_PATH = (
        REAL_COPYBARA_ROOT / sync_repo_with_copybara.COPYBARA_RELEASE_TAG_HELPERS_TEMPLATE_PATH
    )
    REAL_GENERATED_EVERGREEN_PATH = (
        REAL_COPYBARA_ROOT / generate_evergreen.COPYBARA_EVERGREEN_GENERATED_CONFIG_PATH
    )
    REAL_EVERGREEN_COMPONENT_PATH = (
        REAL_COPYBARA_ROOT / "etc" / "evergreen_yml_components" / "copybara" / "copybara.yml"
    )

    @unittest.skipUnless(
        REAL_PATH_RULES_MODULE_PATH.is_file()
        and REAL_TEMPLATE_PATH.is_file()
        and REAL_PATH_RULES_PATH.is_file(),
        "checked-in Copybara source-of-truth files not found at expected paths",
    )
    def test_real_path_rules_module_matches_rendered_source_of_truth(self):
        rendered = render_copybara_path_rules_module_from_files(
            self.REAL_TEMPLATE_PATH,
            self.REAL_PATH_RULES_PATH,
        )
        self.assertEqual(self.REAL_PATH_RULES_MODULE_PATH.read_text(), rendered)

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file(),
        "checked-in copy.bara.sky not found at expected path",
    )
    def test_real_base_config_loads_generated_path_rules_module(self):
        contents = self.REAL_SKY_PATH.read_text()
        self.assertIn('load("copybara_path_rules"', contents)
        self.assertIn('"common_files_to_include"', contents)
        self.assertIn('"common_files_to_exclude"', contents)
        self.assertIn('"private_block_files"', contents)

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file(),
        "checked-in copy.bara.sky not found at expected path",
    )
    def test_real_base_config_does_not_iterate_release_tag_string(self):
        contents = self.REAL_SKY_PATH.read_text()
        self.assertNotIn("for char in version_part:", contents)
        self.assertIn("for char_index in range(len(version_part)):", contents)
        self.assertIn("char = version_part[char_index]", contents)

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file() and REAL_RELEASE_TAG_HELPERS_TEMPLATE_PATH.is_file(),
        "checked-in copy.bara.sky or release tag helper template not found at expected path",
    )
    def test_real_base_config_uses_release_tag_helper_template_source(self):
        contents = self.REAL_SKY_PATH.read_text()
        template = self.REAL_RELEASE_TAG_HELPERS_TEMPLATE_PATH.read_text().strip()
        self.assertIn(template, contents)

    def _real_private_module_files_pattern(self) -> re.Pattern[str]:
        """Return the regex copy.bara.sky uses to remove the private block of MODULE.bazel."""
        assignment = re.search(
            r"^private_module_files_regex = (?P<literal>\".*\")$",
            self.REAL_SKY_PATH.read_text(),
            re.MULTILINE,
        )
        self.assertIsNotNone(assignment, "private_module_files_regex not found in copy.bara.sky")
        # Copybara applies the regex to the whole file (multiline = True), where `.` does not
        # match a newline, which is how Python applies it here.
        return re.compile(ast.literal_eval(assignment.group("literal")))

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file(),
        "checked-in copy.bara.sky not found at expected path",
    )
    def test_real_base_config_removes_private_module_files_block(self):
        contents = self.REAL_SKY_PATH.read_text()
        self.assertIn('"private_module_files": private_module_files_regex', contents)
        self.assertIn('paths = glob(["MODULE.bazel"])', contents)
        # Copybara refuses to load a core.transform() that removes text without a reversal.
        self.assertIn("reversal = [],", contents)

        pattern = self._real_private_module_files_pattern()
        module_text = textwrap.dedent("""\
            use_repo(crate, "crates")

            # BEGIN PRIVATE MODULE FILES
            # A comment.
            include("//privmod/bazel:privmod.MODULE.bazel")
            include("//release-container:release.MODULE.bazel")
            # END PRIVATE MODULE FILES
            #################### END RUST DEPS ####################

            include("//bazel:public.MODULE.bazel")
            """)
        self.assertEqual(
            pattern.sub("", module_text),
            textwrap.dedent("""\
                use_repo(crate, "crates")
                #################### END RUST DEPS ####################

                include("//bazel:public.MODULE.bazel")
                """),
        )

        unmarked_text = 'use_repo(crate, "crates")\n\nbazel_dep(name = "rules_cc")\n'
        self.assertEqual(pattern.sub("", unmarked_text), unmarked_text)

    def _real_private_block_pattern(self) -> re.Pattern[str]:
        """Return the regex copy.bara.sky uses to remove COPYBARA PRIVATE BLOCK regions."""
        assignment = re.search(
            r"^private_block_regex = (?P<literal>\".*\")$",
            self.REAL_SKY_PATH.read_text(),
            re.MULTILINE,
        )
        self.assertIsNotNone(assignment, "private_block_regex not found in copy.bara.sky")
        # core.replace(..., multiline = True) makes ^ match at every line start.
        return re.compile(ast.literal_eval(assignment.group("literal")), re.MULTILINE)

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file(),
        "checked-in copy.bara.sky not found at expected path",
    )
    def test_real_base_config_removes_private_blocks(self):
        contents = self.REAL_SKY_PATH.read_text()
        self.assertIn('"private_block": private_block_regex', contents)
        self.assertIn("paths = glob(private_block_files)", contents)

        pattern = self._real_private_block_pattern()
        text = textwrap.dedent(f"""\
            keep
            {PRIVATE_BLOCK_BEGIN}

            # Comment about the private thing.
            private/thing
            {PRIVATE_BLOCK_END}
            keep too
            def f():
                {PRIVATE_BLOCK_BEGIN}
                import private
                {PRIVATE_BLOCK_END}
                return 1
            """)
        self.assertEqual(
            pattern.sub("", text),
            textwrap.dedent("""\
                keep
                keep too
                def f():
                    return 1
                """),
        )
        # An unterminated region is left alone; the preview validation reports the marker.
        unterminated = f"keep\n{PRIVATE_BLOCK_BEGIN}\nprivate\n"
        self.assertEqual(pattern.sub("", unterminated), unterminated)
        unmarked = "keep\nprivate_block_files\n"
        self.assertEqual(pattern.sub("", unmarked), unmarked)

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file() and REAL_PATH_RULES_PATH.is_file(),
        "checked-in copy.bara.sky or path rules JSON not found at expected paths",
    )
    def test_real_private_block_files_are_clean_once_blocks_are_removed(self):
        rules = sync_repo_with_copybara.load_copybara_path_rules(self.REAL_PATH_RULES_PATH)
        includes, excludes = forbidden_text_check.compile_path_rules(rules)
        pattern = self._real_private_block_pattern()
        repo_root = self.REAL_PATH_RULES_PATH.parents[2]

        self.assertTrue(rules.private_block_files)
        for path in rules.private_block_files:
            with self.subTest(path=path):
                self.assertTrue(
                    forbidden_text_check.is_synced_path(path, includes, excludes),
                    f"{path} is listed in private_block_files but is not synced",
                )
                original = (repo_root / path).read_text()
                begins = len(
                    re.findall(r"^[ \t]*# BEGIN COPYBARA PRIVATE BLOCK", original, re.MULTILINE)
                )
                self.assertGreater(
                    begins, 0, f"{path} has no COPYBARA PRIVATE BLOCK region; unlist it"
                )
                public_text = pattern.sub("", original)
                self.assertNotRegex(public_text, r"COPYBARA PRIVATE BLOCK")
                for forbidden in forbidden_text_check.FORBIDDEN_TEXTS:
                    self.assertNotIn(forbidden, public_text.lower())

    @unittest.skipUnless(
        REAL_PATH_RULES_PATH.is_file() and shutil.which("git"),
        "checked-in Copybara path rules JSON or git not found",
    )
    def test_every_synced_file_with_a_private_block_is_listed(self):
        repo_root = self.REAL_PATH_RULES_PATH.parents[2]
        result = subprocess.run(
            [
                "git",
                "-C",
                str(repo_root),
                "grep",
                "-I",
                "-l",
                "-E",
                r"^[ \t]*# BEGIN COPYBARA PRIVATE BLOCK",
            ],
            capture_output=True,
            text=True,
        )
        if result.returncode not in (0, 1):
            self.skipTest(f"git grep is unavailable here: {result.stderr.strip()}")
        rules = sync_repo_with_copybara.load_copybara_path_rules(self.REAL_PATH_RULES_PATH)
        includes, excludes = forbidden_text_check.compile_path_rules(rules)
        for path in result.stdout.split():
            if not forbidden_text_check.is_synced_path(path, includes, excludes):
                continue
            with self.subTest(path=path):
                self.assertIn(
                    path,
                    rules.private_block_files,
                    f"{path} has a COPYBARA PRIVATE BLOCK region but is not listed in "
                    "private_block_files in copybara_path_rules.json, so Copybara would "
                    "publish it unchanged.",
                )

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file() and REAL_PATH_RULES_PATH.is_file() and REAL_MODULE_PATH.is_file(),
        "checked-in copy.bara.sky, path rules JSON or MODULE.bazel not found at expected paths",
    )
    def test_real_module_bazel_only_includes_synced_files_once_private_block_is_removed(self):
        rules = sync_repo_with_copybara.load_copybara_path_rules(self.REAL_PATH_RULES_PATH)
        includes, excludes = forbidden_text_check.compile_path_rules(rules)
        public_module_text = self._real_private_module_files_pattern().sub(
            "", self.REAL_MODULE_PATH.read_text()
        )

        self.assertNotIn("PRIVATE MODULE FILES", public_module_text)
        for match in sync_repo_with_copybara.MODULE_INCLUDE_PATTERN.finditer(public_module_text):
            included_path = f"{match.group('package')}/{match.group('name')}".lstrip("/")
            with self.subTest(included_path=included_path):
                self.assertTrue(
                    forbidden_text_check.is_synced_path(included_path, includes, excludes),
                    f"MODULE.bazel include()s {included_path}, which Copybara does not sync. "
                    "Move the include() call between the PRIVATE MODULE FILES markers.",
                )

    @unittest.skipUnless(
        REAL_PATH_RULES_PATH.is_file(),
        "checked-in Copybara path rules JSON not found at expected path",
    )
    def test_real_path_rules_json_lists_are_sorted(self):
        payload = json.loads(self.REAL_PATH_RULES_PATH.read_text())

        for field_name in ("common_files_to_include", "common_files_to_exclude"):
            with self.subTest(field_name=field_name):
                self.assertEqual(
                    payload[field_name],
                    sorted(payload[field_name]),
                    f"{field_name} in copybara_path_rules.json must remain sorted.",
                )

    def test_real_path_rules_exclude_historical_private_artifacts(self):
        rules = sync_repo_with_copybara.load_copybara_path_rules(self.REAL_PATH_RULES_PATH)

        for path in ("build_events_full.json", "employees", "employees/data.json"):
            with self.subTest(path=path):
                self.assertTrue(
                    any(
                        sync_repo_with_copybara.matches_excluded_pattern(path, pattern)
                        for pattern in rules.common_files_to_exclude
                    ),
                    f"Historical private path {path} must be excluded from public syncs.",
                )

    @unittest.skipUnless(
        REAL_SKY_PATH.is_file() and REAL_PATH_RULES_PATH.is_file(),
        "checked-in Copybara config files not found at expected paths",
    )
    def test_real_path_rules_label_tracked_and_synthetic_top_level_paths(self):
        try:
            output = subprocess.check_output(
                ["git", "-C", str(self.REAL_COPYBARA_ROOT), "ls-files", "-z"]
            )
        except (FileNotFoundError, subprocess.CalledProcessError) as err:
            self.skipTest(f"could not list tracked files: {err}")

        top_level_paths = {Path(path.decode()).parts[0] for path in output.split(b"\0") if path}
        top_level_paths.add(".copybara_release_fragments")
        top_level_paths.update({"copybara.sky", "copybara.staging.sky"})
        # These tracked paths were removed from master but still occur in older source commits.
        top_level_paths.update({"build_events_full.json", "employees"})

        with repo_temp_directory() as tmpdir:
            config_path = Path(tmpdir) / "copy.bara.sky"
            master_fragment_path = (
                self.REAL_COPYBARA_ROOT / "buildscripts" / "copybara" / "master.sky"
            )
            config_path.write_text(
                self.REAL_SKY_PATH.read_text() + "\n" + master_fragment_path.read_text()
            )
            shutil.copy2(
                self.REAL_PATH_RULES_PATH,
                config_path.with_name(sync_repo_with_copybara.PATH_RULES_FILENAME),
            )

            sync_repo_with_copybara.check_branch_top_level_paths_are_labeled(
                str(config_path), "master", top_level_paths
            )

    @unittest.skipUnless(
        REAL_GENERATED_EVERGREEN_PATH.is_file(),
        "checked-in generated Copybara Evergreen config not found at expected path",
    )
    def test_real_generated_evergreen_matches_copybara_fragments(self):
        self.assertEqual(
            self.REAL_GENERATED_EVERGREEN_PATH.read_text(),
            generate_evergreen.render_expected_copybara_evergreen(self.REAL_COPYBARA_ROOT),
        )

    @unittest.skipUnless(
        REAL_EVERGREEN_COMPONENT_PATH.is_file() and REAL_GENERATED_EVERGREEN_PATH.is_file(),
        "checked-in Copybara Evergreen components not found at expected paths",
    )
    def test_real_copybara_test_task_exercises_sync_tag_path(self):
        component_contents = self.REAL_EVERGREEN_COMPONENT_PATH.read_text()
        generated_contents = self.REAL_GENERATED_EVERGREEN_PATH.read_text()
        self.assertIn("--branches=${copybara_branches|master}", component_contents)
        self.assertIn("--test-sync-tag", component_contents)
        self.assertIn("--prod-destination=test", component_contents)
        self.assertIn("copybara_branches: ${copybara_branches|master}", generated_contents)


class TestEvergreenProjectGuardVariantSelection(CopybaraTestCase):
    def test_runs_when_build_variant_is_unknown(self):
        with (
            patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
            patch(f"{__name__}.EVERGREEN_EXPANSIONS_PATHS", (Path("/does/not/exist"),)),
            patch.dict(os.environ, {}, clear=True),
        ):
            self.assertFalse(skip_copybara_project_guard_tests_on_non_copybara_variant())

    def test_runs_on_copybara_build_variant(self):
        with (
            patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
            patch(f"{__name__}.EVERGREEN_EXPANSIONS_PATHS", (Path("/does/not/exist"),)),
            patch.dict(
                os.environ,
                {"TEST_BUILD_VARIANT": "copybara-sync-between-repos"},
                clear=True,
            ),
        ):
            self.assertFalse(skip_copybara_project_guard_tests_on_non_copybara_variant())

    def test_skips_on_non_copybara_build_variant_from_environment(self):
        with (
            patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
            patch(f"{__name__}.EVERGREEN_EXPANSIONS_PATHS", (Path("/does/not/exist"),)),
            patch.dict(os.environ, {"TEST_BUILD_VARIANT": "ubuntu2004"}, clear=True),
        ):
            self.assertTrue(skip_copybara_project_guard_tests_on_non_copybara_variant())

    def test_skips_on_non_copybara_build_variant_from_expansions_file(self):
        with repo_temp_directory() as tmpdir:
            expansions_path = Path(tmpdir) / "expansions.yml"
            expansions_path.write_text("build_variant: ubuntu2004\n")

            with (
                patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
                patch(f"{__name__}.EVERGREEN_EXPANSIONS_PATHS", (expansions_path,)),
                patch.dict(os.environ, {}, clear=True),
            ):
                self.assertTrue(skip_copybara_project_guard_tests_on_non_copybara_variant())

    def test_uses_later_expansions_file_when_first_file_cannot_be_parsed(self):
        with repo_temp_directory() as tmpdir:
            bad_expansions_path = Path(tmpdir) / "bad-expansions.yml"
            good_expansions_path = Path(tmpdir) / "expansions.yml"
            bad_expansions_path.write_text("[\n")
            good_expansions_path.write_text("build_variant: ubuntu2004\n")

            with (
                patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
                patch(
                    f"{__name__}.EVERGREEN_EXPANSIONS_PATHS",
                    (bad_expansions_path, good_expansions_path),
                ),
                patch.dict(os.environ, {}, clear=True),
            ):
                self.assertTrue(skip_copybara_project_guard_tests_on_non_copybara_variant())

    def test_uses_later_expansions_file_when_first_file_is_not_a_mapping(self):
        with repo_temp_directory() as tmpdir:
            list_expansions_path = Path(tmpdir) / "list-expansions.yml"
            good_expansions_path = Path(tmpdir) / "expansions.yml"
            list_expansions_path.write_text("- build_variant\n")
            good_expansions_path.write_text("build_variant: ubuntu2004\n")

            with (
                patch(f"{__name__}.EVERGREEN_BUILD_VARIANT_ENV_KEYS", ("TEST_BUILD_VARIANT",)),
                patch(
                    f"{__name__}.EVERGREEN_EXPANSIONS_PATHS",
                    (list_expansions_path, good_expansions_path),
                ),
                patch.dict(os.environ, {}, clear=True),
            ):
                self.assertTrue(skip_copybara_project_guard_tests_on_non_copybara_variant())


@unittest.skipIf(
    skip_copybara_project_guard_tests_on_non_copybara_variant(),
    "Copybara Evergreen project guard is only relevant on Copybara build variants",
)
class TestEvergreenProjectGuard(CopybaraTestCase):
    def test_passes_for_expected_master_project(self):
        sync_repo_with_copybara.ensure_expected_evergreen_project(
            {"project": sync_repo_with_copybara.EXPECTED_EVERGREEN_PROJECT}
        )

    def test_fails_for_missing_project(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.ensure_expected_evergreen_project({})

    def test_fails_for_non_master_project(self):
        with self.assertRaises(SystemExit):
            sync_repo_with_copybara.ensure_expected_evergreen_project(
                {"project": "mongodb-mongo-master-nightly"}
            )


class TestHotfixTaskActivation(CopybaraTestCase):
    def test_get_hotfix_branches_for_release(self):
        hotfix_branches = sync_repo_with_copybara.get_hotfix_branches_for_release(
            "v8.2",
            ["master", "v8.2", "v8.2-hotfix", "v8.2.6-hotfix", "v8.0.10-hotfix"],
        )

        self.assertEqual(hotfix_branches, ["v8.2-hotfix", "v8.2.6-hotfix"])

    @patch("buildscripts.copybara.sync_repo_with_copybara.retry_operation")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    @patch("buildscripts.copybara.sync_repo_with_copybara.check_destination_branch_exists")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    def test_activate_new_hotfix_tasks_activates_unsynced_hotfix_task(
        self,
        mock_branch_exists_remote,
        mock_check_destination_branch_exists,
        mock_get_api,
        mock_retry_operation,
    ):
        mock_branch_exists_remote.return_value = True
        mock_check_destination_branch_exists.return_value = False

        inactive_task = MagicMock()
        inactive_task.display_name = "sync_copybara_v8_2_6_hotfix"
        inactive_task.activated = False
        inactive_task.task_id = "task_1"

        mock_api = mock_get_api.return_value
        mock_api.tasks_by_build.return_value = [inactive_task]

        with repo_temp_directory() as tmpdir:
            config_file = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                config_file,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )

            sync_repo_with_copybara.activate_new_hotfix_tasks(
                selected_branches=["v8.2"],
                configured_branches=["master", "v8.2", "v8.2.6-hotfix"],
                expansions={"build_id": "build_1"},
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                config_file=config_file,
            )

        mock_retry_operation.assert_called_once_with(
            mock_api.configure_task,
            "task_1",
            activated=True,
            tries=3,
            delay_seconds=5,
            backoff_factor=2,
        )
        self.assertEqual(
            mock_check_destination_branch_exists.call_args.args[0].destination.repo_name,
            sync_repo_with_copybara.TEST_REPO_NAME,
        )

    @patch("buildscripts.copybara.sync_repo_with_copybara.retry_operation")
    @patch("buildscripts.copybara.sync_repo_with_copybara.get_evergreen_api")
    @patch("buildscripts.copybara.sync_repo_with_copybara.check_destination_branch_exists")
    @patch("buildscripts.copybara.sync_repo_with_copybara.branch_exists_remote")
    def test_activate_new_hotfix_tasks_skips_existing_public_branch(
        self,
        mock_branch_exists_remote,
        mock_check_destination_branch_exists,
        mock_get_api,
        mock_retry_operation,
    ):
        mock_branch_exists_remote.return_value = True
        mock_check_destination_branch_exists.return_value = True
        mock_get_api.return_value.tasks_by_build.return_value = []

        with repo_temp_directory() as tmpdir:
            config_file = Path(tmpdir) / "copy.bara.sky"
            write_base_copybara_config(
                config_file,
                prod_url=sync_repo_with_copybara.TEST_REPO_URL,
            )

            sync_repo_with_copybara.activate_new_hotfix_tasks(
                selected_branches=["v8.2"],
                configured_branches=["master", "v8.2", "v8.2.6-hotfix"],
                expansions={"build_id": "build_1"},
                tokens_map={
                    sync_repo_with_copybara.SOURCE_REPO_URL: "source-token",
                    sync_repo_with_copybara.PUBLIC_GITHUB_APP_REPO_URL: "prod-token",
                    sync_repo_with_copybara.TEST_REPO_URL: "test-token",
                },
                config_file=config_file,
            )

        mock_retry_operation.assert_not_called()


if __name__ == "__main__":
    unittest.main()
