"""Unit tests for buildscripts/resmokelib/utils/evergreen_conn.py."""

import unittest

from mock import MagicMock, patch
from requests import HTTPError

from buildscripts.resmokelib.setup_multiversion.config import SetupMultiversionConfig
from buildscripts.resmokelib.utils import evergreen_conn
from evergreen import RetryingEvergreenApi, Task


class TestGetEvgApi(unittest.TestCase):
    def test_incorrect_evergreen_config(self):
        evergreen_config = "some-random-file-i-hope-does-not-exist"
        self.assertRaises(Exception, evergreen_conn.get_evergreen_api, evergreen_config)

    def test_not_passing_evergreen_config(self):
        evergreen_config = None
        evg_api = evergreen_conn.get_evergreen_api(evergreen_config)
        self.assertIsInstance(evg_api, RetryingEvergreenApi)


class TestGetBuildvariantName(unittest.TestCase):
    def setUp(self):
        raw_yaml = {
            "evergreen_buildvariants": [
                {
                    "name": "macos-any",
                    "edition": "base",
                    "platform": "osx",
                    "architecture": "x86_64",
                },
                {
                    "name": "macos-4.0",
                    "edition": "base",
                    "platform": "osx",
                    "architecture": "x86_64",
                    "versions": ["4.0"],
                },
            ]
        }
        self.config = SetupMultiversionConfig(raw_yaml)

    def test_version_4_0(self):
        edition = "base"
        platform = "osx"
        architecture = "x86_64"
        major_minor_version = "4.0"

        buildvariant_name = evergreen_conn.get_buildvariant_name(
            config=self.config,
            edition=edition,
            platform=platform,
            architecture=architecture,
            major_minor_version=major_minor_version,
        )
        self.assertEqual(buildvariant_name, "macos-4.0")

    def test_any_version(self):
        edition = "base"
        platform = "osx"
        architecture = "x86_64"
        major_minor_version = "any"

        buildvariant_name = evergreen_conn.get_buildvariant_name(
            config=self.config,
            edition=edition,
            platform=platform,
            architecture=architecture,
            major_minor_version=major_minor_version,
        )
        self.assertEqual(buildvariant_name, "macos-any")

    def test_buildvariant_not_found(self):
        edition = "test"
        platform = "test"
        architecture = "test"
        major_minor_version = "any"

        buildvariant_name = evergreen_conn.get_buildvariant_name(
            config=self.config,
            edition=edition,
            platform=platform,
            architecture=architecture,
            major_minor_version=major_minor_version,
        )
        self.assertEqual(buildvariant_name, "")


class TestGetGenericBuildvariantName(unittest.TestCase):
    def setUp(self):
        raw_yaml = {
            "evergreen_buildvariants": [
                {
                    "name": "generic-buildvariant-name",
                    "edition": evergreen_conn.GENERIC_EDITION,
                    "platform": evergreen_conn.GENERIC_PLATFORM,
                    "architecture": evergreen_conn.GENERIC_ARCHITECTURE,
                    "versions": ["3.4", "3.6", "4.0"],
                },
            ]
        }
        self.config = SetupMultiversionConfig(raw_yaml)

    def test_buildvariant_found(self):
        major_minor_version = "4.0"
        generic_buildvariant_name = evergreen_conn.get_generic_buildvariant_name(
            config=self.config, major_minor_version=major_minor_version
        )
        self.assertEqual(generic_buildvariant_name, "generic-buildvariant-name")

    def test_buildvarinat_not_found(self):
        major_minor_version = "4.2"
        self.assertRaises(
            evergreen_conn.EvergreenConnError,
            evergreen_conn.get_generic_buildvariant_name,
            self.config,
            major_minor_version,
        )


class TestGetEvergreenProjectAndVersion(unittest.TestCase):
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_version_by_commit_hash_found(self, mock_evg_api, mock_version):
        commit_hash = "2b0d538db8c0c9b9d7992d4489ba7171c721dfb7"
        expected_evergreen_version_id = "mongodb_mongo_master_" + commit_hash

        def version_by_id_side_effect(ref):
            if ref == expected_evergreen_version_id:
                mock_version.version_id = expected_evergreen_version_id
                return mock_version
            raise HTTPError()

        mock_evg_api.version_by_id.side_effect = version_by_id_side_effect
        evg_version = evergreen_conn.get_evergreen_version(mock_evg_api, commit_hash)
        self.assertEqual(mock_version, evg_version)
        self.assertEqual(mock_version.version_id, expected_evergreen_version_id)

    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_version_by_evergreen_version_id_found(self, mock_evg_api, mock_version):
        evergreen_version_id = "61419efc61837d4ce457132b"

        def version_by_id_side_effect(ref):
            if ref == evergreen_version_id:
                mock_version.version_id = evergreen_version_id
                return mock_version
            raise HTTPError()

        mock_evg_api.version_by_id.side_effect = version_by_id_side_effect
        evg_version = evergreen_conn.get_evergreen_version(mock_evg_api, evergreen_version_id)
        self.assertEqual(mock_version, evg_version)
        self.assertEqual(mock_version.version_id, evergreen_version_id)

    @patch("evergreen.api.EvergreenApi")
    def test_version_not_found(self, mock_evg_api):
        mock_evg_api.version_by_id.side_effect = HTTPError
        evg_version = evergreen_conn.get_evergreen_version(mock_evg_api, "dummy")
        self.assertIsNone(evg_version)


class TestGetCompileArtifactUrls(unittest.TestCase):
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_buildvariant_not_found(self, mock_evg_api, mock_version):
        buildvariant_name = "test"
        mock_version.build_variants_map = {"not-test": "build_id"}
        self.assertRaises(
            evergreen_conn.EvergreenConnError,
            evergreen_conn.get_compile_artifact_urls,
            mock_evg_api,
            mock_version,
            buildvariant_name,
        )

    @patch("evergreen.task.Artifact")
    @patch("evergreen.task.Task")
    @patch("evergreen.task.Task")
    @patch("evergreen.build.Build")
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_urls_found(
        self,
        mock_evg_api,
        mock_version,
        mock_build,
        mock_compile_task,
        mock_push_task,
        mock_artifact,
    ):
        mock_compile_task.project_identifier = "dummy project id"

        expected_urls = {
            "Binaries": "https://mciuploads.s3.amazonaws.com/mongodb-mongo-master/ubuntu1804/90f767adbb1901d007ee4dd8714f53402d893669/binaries/mongo-mongodb_mongo_master_ubuntu1804_90f767adbb1901d007ee4dd8714f53402d893669_20_11_30_03_14_30.tgz",
            "project_identifier": "dummy project id",
        }
        mock_evg_api.build_by_id.return_value = mock_build
        mock_artifact.name = "Binaries"
        mock_artifact.url = expected_urls["Binaries"]
        mock_compile_task.display_name = "compile"
        mock_compile_task.artifacts = [mock_artifact]
        mock_compile_task.status = "success"
        mock_compile_task.get_execution_or_self.return_value = mock_compile_task
        mock_push_task.display_name = "push"
        mock_push_task.status = "success"
        mock_push_task.get_execution_or_self.return_value = mock_push_task
        mock_build.get_tasks.return_value = [mock_compile_task, mock_push_task]

        urls = evergreen_conn.get_compile_artifact_urls(mock_evg_api, mock_version, "test")
        self.assertEqual(urls, expected_urls)

    @patch("evergreen.task.Artifact")
    @patch("evergreen.task.Artifact")
    @patch("evergreen.task.Task")
    @patch("evergreen.task.Task")
    @patch("evergreen.task.Task")
    @patch("evergreen.build.Build")
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_child_urls_found(
        self,
        mock_evg_api,
        mock_version,
        mock_build,
        mock_compile_task,
        mock_push_task,
        mock_child_task,
        mock_compile_artifact,
        mock_child_task_artifact,
    ):
        mock_compile_task.project_identifier = "dummy project id"

        expected_urls = {
            "Binaries": "https://mciuploads.s3.amazonaws.com/mongodb-mongo-master/ubuntu1804/90f767adbb1901d007ee4dd8714f53402d893669/binaries/mongo-mongodb_mongo_master_ubuntu1804_90f767adbb1901d007ee4dd8714f53402d893669_20_11_30_03_14_30.tgz",
            "Symbols": "yeet_skeert",
            "project_identifier": "dummy project id",
        }
        mock_evg_api.build_by_id.return_value = mock_build
        mock_evg_api.task_by_id.return_value = mock_child_task
        mock_compile_artifact.name = "Binaries"
        mock_compile_artifact.url = expected_urls["Binaries"]
        mock_child_task_artifact.name = "Symbols"
        mock_child_task_artifact.url = expected_urls["Symbols"]
        mock_compile_task.display_name = "compile"
        mock_compile_task.artifacts = [mock_compile_artifact]
        mock_compile_task.status = "success"
        mock_compile_task.get_execution_or_self.return_value = mock_compile_task
        mock_push_task.display_name = "push"
        mock_push_task.status = "success"
        mock_push_task.depends_on = [{"id": "fake id"}]
        mock_push_task.get_execution_or_self.return_value = mock_push_task
        mock_child_task.display_name = "archive_dist_test_debug"
        mock_child_task.artifacts = [mock_child_task_artifact]
        mock_child_task.status = "success"
        mock_child_task.get_execution_or_self.return_value = mock_child_task

        mock_build.get_tasks.return_value = [mock_compile_task, mock_push_task]

        urls = evergreen_conn.get_compile_artifact_urls(mock_evg_api, mock_version, "test")
        self.assertEqual(urls, expected_urls)

    @patch("evergreen.task.Task")
    @patch("evergreen.task.Task")
    @patch("evergreen.build.Build")
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_push_task_failed(
        self, mock_evg_api, mock_version, mock_build, mock_compile_task, mock_push_task
    ):
        mock_evg_api.build_by_id.return_value = mock_build
        mock_compile_task.display_name = "compile"
        mock_compile_task.status = "success"
        mock_compile_task.get_execution_or_self.return_value = mock_compile_task
        mock_push_task.display_name = "push"
        mock_push_task.status = "failed"
        mock_push_task.get_execution_or_self.return_value = mock_push_task
        mock_build.get_tasks.return_value = [mock_compile_task, mock_push_task]

        urls = evergreen_conn.get_compile_artifact_urls(mock_evg_api, mock_version, "test")
        self.assertEqual(urls, {})

    @patch("evergreen.task.Task")
    @patch("evergreen.build.Build")
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_no_push_task(self, mock_evg_api, mock_version, mock_build, mock_compile_task):
        mock_evg_api.build_by_id.return_value = mock_build
        mock_compile_task.display_name = "compile"
        mock_compile_task.status = "success"
        mock_build.get_tasks.return_value = [mock_compile_task]

        urls = evergreen_conn.get_compile_artifact_urls(mock_evg_api, mock_version, "test")
        self.assertEqual(urls, {})

    @patch("evergreen.build.Build")
    @patch("evergreen.version.Version")
    @patch("evergreen.api.EvergreenApi")
    def test_no_tasks(self, mock_evg_api, mock_version, mock_build):
        mock_evg_api.build_by_id.return_value = mock_build
        mock_build.get_tasks.return_value = []

        urls = evergreen_conn.get_compile_artifact_urls(mock_evg_api, mock_version, "test")
        self.assertEqual(urls, {})


def _make_task(
    task_id="task_id",
    execution=0,
    status="success",
    display_name="archive_dist_test",
    artifacts=None,
    build_id="build_id",
    project_identifier="dummy project id",
    build_variant: str = "test",
    distro_id: str | None = None,
):
    """Build a real Task so that the attributes used by evergreen_conn follow the client."""
    return Task(
        {
            "task_id": task_id,
            "execution": execution,
            "status": status,
            "display_name": display_name,
            "artifacts": artifacts or [],
            "build_id": build_id,
            "build_variant": build_variant,
            "distro_id": distro_id,
            "project_identifier": project_identifier,
            "depends_on": [],
        },
        MagicMock(),
    )


class TestSuccessfulExecution(unittest.TestCase):
    """A restarted multiversion task must resolve to an execution that actually succeeded."""

    def test_current_execution_is_used_when_successful(self):
        evg_api = MagicMock()
        task = _make_task(execution=1, status="success")

        self.assertIs(evergreen_conn._successful_execution(evg_api, task), task)
        evg_api.task_by_id.assert_not_called()

    def test_earlier_successful_execution_is_used_while_restart_runs(self):
        evg_api = MagicMock()
        running = _make_task(execution=1, status="started")
        succeeded = _make_task(execution=0, status="success")
        evg_api.task_by_id.return_value = succeeded

        resolved = evergreen_conn._successful_execution(evg_api, running)

        self.assertEqual(resolved.execution, 0)
        self.assertEqual(resolved.status, "success")
        evg_api.task_by_id.assert_called_once_with(running.task_id, execution=0)

    def test_newest_successful_execution_is_preferred(self):
        evg_api = MagicMock()
        running = _make_task(execution=2, status="started")

        def task_by_id(task_id, execution):
            return _make_task(execution=execution, status="success")

        evg_api.task_by_id.side_effect = task_by_id

        self.assertEqual(evergreen_conn._successful_execution(evg_api, running).execution, 1)

    def test_failed_and_missing_executions_are_skipped(self):
        evg_api = MagicMock()
        running = _make_task(execution=3, status="started")

        def task_by_id(task_id, execution):
            if execution == 2:
                return _make_task(execution=2, status="failed")
            if execution == 1:
                raise HTTPError()
            return _make_task(execution=0, status="success")

        evg_api.task_by_id.side_effect = task_by_id

        self.assertEqual(evergreen_conn._successful_execution(evg_api, running).execution, 0)
        self.assertEqual(evg_api.task_by_id.call_count, 3)

    def test_task_without_successful_execution_is_returned_unchanged(self):
        evg_api = MagicMock()
        running = _make_task(execution=1, status="started")
        evg_api.task_by_id.return_value = _make_task(execution=0, status="failed")

        self.assertIs(evergreen_conn._successful_execution(evg_api, running), running)


class TestGetCompileArtifactUrlsForRestartedTask(unittest.TestCase):
    def test_urls_are_resolved_from_earlier_successful_execution(self):
        """Regression test: the current execution is mid-restart while the original succeeded."""
        evg_api = MagicMock()
        evg_version = MagicMock()
        evg_version.build_variants_map = {"test": "build_id"}
        evg_build = MagicMock()
        evg_api.build_by_id.return_value = evg_build
        evg_api.tasks_by_build.return_value = []

        binaries_url = "https://mciuploads.s3.amazonaws.com/binaries/mongo-799.tgz"
        running = _make_task(execution=1, status="started")
        succeeded = _make_task(
            execution=0, status="success", artifacts=[{"name": "Binaries", "url": binaries_url}]
        )
        evg_build.get_tasks.return_value = [running]
        evg_api.task_by_id.return_value = succeeded

        urls = evergreen_conn.get_compile_artifact_urls(
            evg_api, evg_version, "test", ignore_failed_push=True
        )

        self.assertEqual(urls, {"Binaries": binaries_url, "project_identifier": "dummy project id"})


class TestGetNativeWindowsVenvUrl(unittest.TestCase):
    def setUp(self) -> None:
        self.evg_api = MagicMock()
        self.evg_version = MagicMock()
        self.evg_version.build_variants_map = {"enterprise-windows": "build_id"}
        self.evg_build = self.evg_api.build_by_id.return_value
        self.compile_task = _make_task(
            build_variant="enterprise-windows",
            artifacts=[
                {"name": "Binaries", "url": "https://example.com/binaries.zip"},
                {"name": "Linux build Python venv", "url": "https://example.com/linux-venv.tgz"},
            ],
        )

    def get_urls(self, *native_tasks: Task) -> dict[str, str | bool]:
        tasks = [self.compile_task, *native_tasks]
        self.evg_build.get_tasks.return_value = tasks
        self.evg_api.tasks_by_build.return_value = tasks
        return evergreen_conn.get_compile_artifact_urls(
            self.evg_api, self.evg_version, "enterprise-windows", ignore_failed_push=True
        )

    def test_cross_build_without_create_venv_still_provides_binaries(self) -> None:
        urls = self.get_urls()

        self.assertIs(urls["requires_native_test_python_venv"], True)
        self.assertNotIn("Native test Python venv", urls)
        self.assertIn("Binaries", urls)

    def test_compile_distro_distinguishes_cross_builds_with_legacy_venv_labels(self) -> None:
        legacy_name = "Python venv (see included venv_readme.txt)"
        legacy_url = "https://example.com/legacy-venv.tgz"
        for variant, distro, requires_native_venv in (
            ("windows", "release-ubuntu2404-xlarge", True),
            ("enterprise-windows", "release-windows-2022-wsl2-xxlarge", False),
            ("enterprise-windows", None, False),
            ("ubuntu2404", "release-ubuntu2404-xlarge", False),
        ):
            with self.subTest(variant=variant, distro=distro):
                self.compile_task = _make_task(
                    build_variant=variant,
                    distro_id=distro,
                    artifacts=[{"name": legacy_name, "url": legacy_url}],
                )
                urls = self.get_urls()

                self.assertIs(
                    urls.get("requires_native_test_python_venv", False), requires_native_venv
                )
                self.assertEqual(urls[legacy_name], legacy_url)

    def test_uses_successful_native_venv_execution_from_compile_build(self) -> None:
        current = _make_task(
            task_id="create_venv_id", display_name="create_venv", execution=1, status="started"
        )
        native_url = "https://example.com/windows-venv.tgz"
        self.evg_api.task_by_id.return_value = _make_task(
            task_id=current.task_id,
            display_name="create_venv",
            artifacts=[{"name": "Native test Python venv", "url": native_url}],
        )

        urls = self.get_urls(current)

        self.assertEqual(urls["Native test Python venv"], native_url)
        self.evg_api.tasks_by_build.assert_called_once_with(self.compile_task.build_id)
        self.evg_api.task_by_id.assert_called_once_with(current.task_id, execution=0)

    def test_ignores_attachment_from_failed_native_venv_task(self) -> None:
        failed = _make_task(
            task_id="create_venv_id",
            display_name="create_venv",
            status="failed",
            artifacts=[
                {"name": "Native test Python venv", "url": "https://example.com/failed.tgz"}
            ],
        )

        urls = self.get_urls(failed)

        self.assertIs(urls["requires_native_test_python_venv"], True)
        self.assertNotIn("Native test Python venv", urls)
        self.assertIn("Binaries", urls)

    def test_successful_create_venv_did_not_publish_an_artifact(self) -> None:
        create_venv = _make_task(task_id="create_venv_id", display_name="create_venv")

        urls = self.get_urls(create_venv)

        self.assertIs(urls["requires_native_test_python_venv"], True)
        self.assertNotIn("Native test Python venv", urls)


if __name__ == "__main__":
    unittest.main()
