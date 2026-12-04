"""Check that every core passthrough suite forbids its tests from spawning their own fixtures.

Tests under jstests/core*/ run against the fixture resmoke started. Loading
jstests/libs/override_methods/detect_spawning_own_mongod.js makes a test fail if it starts its own
mongod, mongos, ReplSetTest or ShardingTest instead. Each suite opts in through
'executor.config.shell_options.eval', so a new suite (or a matrix override that replaces 'eval')
can silently drop the check. This test catches that.
"""

import glob
import os
import unittest

from buildscripts.resmokelib.utils import load_yaml_file

DETECT_SPAWNING_OVERRIDE = "jstests/libs/override_methods/detect_spawning_own_mongod.js"
DETECT_SPAWNING_IMPORT = f'await import("{DETECT_SPAWNING_OVERRIDE}");'

# Test directories whose tests must only use the fixture the suite provides.
PASSTHROUGH_TEST_DIRS = ("jstests/core/", "jstests/core_standalone/", "jstests/core_sharding/")

# Hand-written suites, and the generated matrix suites resmoke and Bazel actually run.
# test_generated_matrix_suites.py keeps the generated files in sync with their mappings.
SUITE_GLOBS = (
    "buildscripts/resmokeconfig/suites/*.yml",
    "buildscripts/resmokeconfig/matrix_suites/generated_suites/*.yml",
    "buildscripts/modules/atlas/suites/*.yml",
    "buildscripts/modules/atlas/matrix_suites/generated_suites/*.yml",
)

# Suites that select core tests but legitimately cannot load the override. Keep this list short and
# give a reason for every entry.
ALLOWED_WITHOUT_OVERRIDE = {
    "query_join_optimization_passthrough": (
        "Also runs jstests/sharding/ and jstests/noPassthrough/ tests, which start their own "
        "fixtures."
    ),
}


def _repo_root() -> str:
    # Under 'bazel run' the working directory is the runfiles tree; point at the real checkout.
    return os.environ.get("BUILD_WORKSPACE_DIRECTORY", ".")


def _load_suites() -> dict[str, dict]:
    suites = {}
    root = _repo_root()
    for pattern in SUITE_GLOBS:
        for path in sorted(glob.glob(os.path.join(root, pattern))):
            config = load_yaml_file(path)
            if isinstance(config, dict):
                suites[os.path.splitext(os.path.basename(path))[0]] = config
    return suites


def _selects_passthrough_tests(config: dict) -> bool:
    roots = (config.get("selector") or {}).get("roots") or []
    return any(isinstance(root, str) and root.startswith(PASSTHROUGH_TEST_DIRS) for root in roots)


def _shell_eval(config: dict) -> str:
    executor = config.get("executor") or {}
    shell_options = (executor.get("config") or {}).get("shell_options") or {}
    return shell_options.get("eval") or ""


class TestCorePassthroughSuitesDetectSpawning(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.suites = _load_suites()

    def test_suites_were_found(self):
        # Guard against the globs silently matching nothing, which would make the test vacuous.
        self.assertIn("core", self.suites)
        self.assertIn("replica_sets_jscore_passthrough", self.suites)
        self.assertIn("disagg_repl_jscore_passthrough", self.suites)
        self.assertIn("disagg_repl_jscore_passthrough_secondary_reads", self.suites)

    def test_core_passthrough_suites_load_override(self):
        missing = sorted(
            name
            for name, config in self.suites.items()
            if name not in ALLOWED_WITHOUT_OVERRIDE
            and _selects_passthrough_tests(config)
            and DETECT_SPAWNING_OVERRIDE not in _shell_eval(config)
        )
        if missing:
            self.fail(
                f"{len(missing)} suite(s) select tests under {', '.join(PASSTHROUGH_TEST_DIRS)} "
                f"but do not load {DETECT_SPAWNING_OVERRIDE}:\n  "
                + "\n  ".join(missing)
                + "\n\nAdd the following as the first statement of the suite's "
                f"'executor.config.shell_options.eval':\n  {DETECT_SPAWNING_IMPORT}\n"
                "For a generated matrix suite, add it to the base suite, or to the matrix "
                "override that replaces 'eval', then run "
                "'buildscripts/resmoke.py generate-matrix-suites'."
            )

    def test_allowlist_is_not_stale(self):
        for name, reason in ALLOWED_WITHOUT_OVERRIDE.items():
            with self.subTest(suite=name):
                self.assertIn(name, self.suites, f"Allowlisted suite '{name}' no longer exists.")
                config = self.suites[name]
                self.assertTrue(
                    _selects_passthrough_tests(config),
                    f"Allowlisted suite '{name}' no longer selects core tests; remove it.",
                )
                self.assertNotIn(
                    DETECT_SPAWNING_OVERRIDE,
                    _shell_eval(config),
                    f"Allowlisted suite '{name}' now loads the override; remove it from the list.",
                )


if __name__ == "__main__":
    unittest.main()
