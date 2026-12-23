"""Unit tests for buildscripts/evergreen_activate_gen_tasks.py."""

import http.client
import json
import unittest
import urllib.error
from io import BytesIO, StringIO

from mock import patch

import buildscripts.evergreen_activate_gen_tasks as under_test

ENV = {
    "build_id": "build_id",
    "version_id": "version_id",
    "task_name": "auth_gen",
    "evergreen_api_user": "user",
    "evergreen_api_key": "key",
}


class MockResponse(BytesIO):
    """Enough of an http.client.HTTPResponse for urlopen's context manager."""

    def __init__(self, body, link=None):
        super().__init__(json.dumps(body).encode())
        self.headers = {"Link": link}

    def __enter__(self):
        return self

    def __exit__(self, *args):
        return False


def build_task(display_name, task_id):
    return {"display_name": display_name, "task_id": task_id}


class FakeUrlopen:
    """Records requests and replays queued responses, so no network is involved."""

    def __init__(self, pages, patch_error=None):
        self.pages = list(pages)
        self.patch_error = patch_error
        self.requests = []

    def __call__(self, request, *args, **kwargs):
        self.requests.append(request)
        if request.method == "PATCH":
            if self.patch_error:
                raise self.patch_error
            return MockResponse({})
        return self.pages.pop(0)

    @property
    def activated_task_ids(self):
        return [r.full_url.rsplit("/", 1)[-1] for r in self.requests if r.method == "PATCH"]


def run(fake, env_overrides=None):
    expansions = under_test.EvgExpansions.from_environ({**ENV, **(env_overrides or {})})
    api = under_test.SimpleEvergreenApi(expansions)
    with (
        patch.object(under_test.urllib.request, "urlopen", fake),
        patch.object(under_test.time, "sleep"),
    ):
        return under_test.activate_task(expansions, api)


class TestActivateTask(unittest.TestCase):
    def test_task_matching_the_gen_task_name_is_activated(self):
        fake = FakeUrlopen(
            [MockResponse([build_task("auth_gen", "id_gen"), build_task("auth", "id_auth")])]
        )

        run(fake)
        self.assertEqual(fake.activated_task_ids, ["id_auth"])

    def test_no_matching_task_is_not_an_error(self):
        """A patch that did not schedule the task, or a suite with no tests, generates no task."""
        fake = FakeUrlopen([MockResponse([build_task("something_else", "id_0")])])

        run(fake)
        self.assertEqual(fake.activated_task_ids, [])

    def test_failure_to_activate_an_existing_task_fails_the_task(self):
        fake = FakeUrlopen(
            [MockResponse([build_task("auth", "id_auth")])],
            patch_error=urllib.error.HTTPError("url", 403, "Forbidden", {}, None),
        )

        with self.assertRaises(ValueError):
            run(fake)

    def test_activation_failures_are_reported_after_attempting_all_matching_tasks(self):
        for task_name, variant, display_name in (
            ("auth_gen", None, "auth"),
            ("burn_in_tags_gen", "variant-generated-by-burn-in-tags", "burn_in_tests"),
            ("burn_in_tags_gen", "variant", "burn_in_tests_multiversion"),
        ):
            with self.subTest(task_name=task_name, variant=variant):
                pages = []
                if variant:
                    pages.append(version_doc((variant, "b1")))
                pages.append(
                    MockResponse(
                        [
                            build_task(display_name, "id_fail_first"),
                            build_task(display_name, "id_success"),
                            build_task(display_name, "id_fail_last"),
                        ]
                    )
                )
                fake = FakeUrlopen(pages)

                def reject_some_tasks(request, *args, **kwargs):
                    if request.method == "PATCH" and "id_fail_" in request.full_url:
                        raise ValueError("activation rejected")
                    return fake(request, *args, **kwargs)

                wrapper = FakeUrlopenWrapper(reject_some_tasks)
                stderr = StringIO()
                with patch.object(under_test.sys, "stderr", stderr):
                    with self.assertRaisesRegex(ValueError, "Some tasks were unable"):
                        run(wrapper, {"task_name": task_name})

                self.assertEqual(
                    wrapper.activated_task_ids,
                    ["id_fail_first", "id_success", "id_fail_last"],
                )
                self.assertEqual(fake.activated_task_ids, ["id_success"])
                self.assertIn(f"{display_name} (id_fail_first)", stderr.getvalue())
                self.assertIn(f"{display_name} (id_fail_last)", stderr.getvalue())
                self.assertIn("Some tasks were unable to be activated: 2", stderr.getvalue())

    def test_burn_in_tests_gen_activates_burn_in_tests(self):
        fake = FakeUrlopen([MockResponse([build_task("burn_in_tests", "id_burn_in")])])

        run(fake, {"task_name": "burn_in_tests_gen"})
        self.assertEqual(fake.activated_task_ids, ["id_burn_in"])

    def test_every_page_of_tasks_is_searched(self):
        next_link = (
            '<https://evergreen.mongodb.com/api/rest/v2/builds/b/tasks?start_at=p2>; rel="next"'
        )
        fake = FakeUrlopen(
            [
                MockResponse([build_task("noise", "id_0")], link=next_link),
                MockResponse([build_task("auth", "id_auth")]),
            ]
        )

        run(fake)
        self.assertEqual(fake.activated_task_ids, ["id_auth"])

    def test_endless_pagination_is_an_error_rather_than_an_empty_result(self):
        """Truncating the walk would look exactly like the generated task not existing."""
        endless = (
            '<https://evergreen.mongodb.com/api/rest/v2/builds/b/tasks?start_at=x>; rel="next"'
        )
        fake = FakeUrlopen(
            [MockResponse([build_task("noise", "id_0")], link=endless)] * under_test.MAX_PAGES
        )

        with self.assertRaises(RuntimeError):
            run(fake)

    def test_credentials_are_sent_on_every_request(self):
        fake = FakeUrlopen([MockResponse([build_task("auth", "id_auth")])])

        run(fake)

        for request in fake.requests:
            self.assertEqual(request.get_header("Api-user"), "user")
            self.assertEqual(request.get_header("Api-key"), "key")


class TestRetries(unittest.TestCase):
    def test_a_server_error_is_retried_then_succeeds(self):
        attempts = []

        def flaky(request, *args, **kwargs):
            if request.method != "GET":
                return MockResponse({})
            attempts.append(request)
            if len(attempts) == 1:
                raise urllib.error.HTTPError("url", 503, "Service Unavailable", {}, None)
            return MockResponse([build_task("auth", "id_auth")])

        run(FakeUrlopenWrapper(flaky))
        self.assertEqual(len(attempts), 2, "the GET is retried once and then succeeds")

    def test_a_client_error_is_retried_then_raised(self):
        attempts = []

        def unauthorized(request, *args, **kwargs):
            attempts.append(request)
            raise urllib.error.HTTPError("url", 401, "Unauthorized", {}, None)

        with self.assertRaises(urllib.error.HTTPError):
            run(FakeUrlopenWrapper(unauthorized))
        self.assertEqual(len(attempts), under_test.RETRY_ATTEMPTS)

    def test_a_body_cut_off_mid_read_is_retried(self):
        """The failure the previous implementation retried as a ChunkedEncodingError."""
        attempts = []

        def truncated(request, *args, **kwargs):
            if request.method != "GET":
                return MockResponse({})
            attempts.append(request)
            if len(attempts) == 1:
                raise http.client.IncompleteRead(b"half a page")
            return MockResponse([build_task("auth", "id_auth")])

        run(FakeUrlopenWrapper(truncated))
        self.assertEqual(len(attempts), 2)

    def test_persistent_server_errors_give_up_and_raise(self):
        attempts = []

        def always_failing(request, *args, **kwargs):
            attempts.append(request)
            raise urllib.error.URLError("connection reset")

        with self.assertRaises(urllib.error.URLError):
            run(FakeUrlopenWrapper(always_failing))
        self.assertEqual(len(attempts), under_test.RETRY_ATTEMPTS)


class FakeUrlopenWrapper:
    """Adapts a plain callable to the FakeUrlopen interface used by run()."""

    def __init__(self, func):
        self.func = func
        self.requests = []

    def __call__(self, request, *args, **kwargs):
        self.requests.append(request)
        return self.func(request, *args, **kwargs)

    @property
    def activated_task_ids(self):
        return [r.full_url.rsplit("/", 1)[-1] for r in self.requests if r.method == "PATCH"]


def version_doc(*variants):
    """A '/versions/<id>' response listing the given (build_variant, build_id) pairs."""
    return MockResponse(
        {
            "build_variants_status": [
                {"build_variant": name, "build_id": build_id} for name, build_id in variants
            ]
        }
    )


class TestBurnInTags(unittest.TestCase):
    """'burn_in_tags_gen' generates 'burn_in_tests' tasks into other variants of the version."""

    def test_only_generated_variants_require_an_exact_task_name_match(self):
        fake = FakeUrlopen(
            [
                version_doc(
                    ("variant-generated-by-burn-in-tags", "b1"),
                    ("variant", "b2"),
                ),
                MockResponse(
                    [
                        build_task("burn_in_tests", "id_exact"),
                        build_task("burn_in_tests_multiversion", "id_generated_prefix"),
                    ]
                ),
                MockResponse([build_task("burn_in_tests_multiversion", "id_prefix")]),
            ]
        )

        run(fake, {"task_name": "burn_in_tags_gen"})
        self.assertEqual(fake.activated_task_ids, ["id_exact", "id_prefix"])

    def test_burn_in_tests_is_activated_in_every_generated_variant(self):
        fake = FakeUrlopen(
            [
                version_doc(
                    ("variant1-generated-by-burn-in-tags", "b1"),
                    ("variant2-generated-by-burn-in-tags", "b2"),
                ),
                MockResponse([build_task("burn_in_tests", "id_1")]),
                MockResponse([build_task("burn_in_tests", "id_2")]),
            ]
        )

        run(fake, {"task_name": "burn_in_tags_gen"})
        self.assertEqual(fake.activated_task_ids, ["id_1", "id_2"])

    def test_a_variant_with_no_burn_in_task_contributes_nothing(self):
        fake = FakeUrlopen(
            [
                version_doc(
                    ("variant1-non-burn-in", "b1"),
                    ("variant2-generated-by-burn-in-tags", "b2"),
                ),
                MockResponse([build_task("burn_in_tags_gen", "id_1")]),
                MockResponse([build_task("burn_in_tests", "id_2")]),
            ]
        )

        run(fake, {"task_name": "burn_in_tags_gen"})
        self.assertEqual(fake.activated_task_ids, ["id_2"])

    def test_variants_not_generated_by_burn_in_tags_activate_burn_in_tests_by_prefix(self):
        """A variant that burn_in_tags did not generate can hold e.g. 'burn_in_tests_multiversion'."""
        fake = FakeUrlopen(
            [
                version_doc(("variant1-non-burn-in", "b1")),
                MockResponse(
                    [
                        build_task("burn_in_tests_multiversion", "id_multiversion"),
                        build_task("auth", "id_auth"),
                    ]
                ),
            ]
        )

        run(fake, {"task_name": "burn_in_tags_gen"})
        self.assertEqual(fake.activated_task_ids, ["id_multiversion"])

    def test_no_burn_in_task_anywhere_in_the_version_is_not_an_error(self):
        fake = FakeUrlopen(
            [
                version_doc(("variant1-non-burn-in", "b1")),
                MockResponse([build_task("auth", "id_auth")]),
            ]
        )

        run(fake, {"task_name": "burn_in_tags_gen"})
        self.assertEqual(fake.activated_task_ids, [])


def burn_in_build(build_id, jobs, job_name="burn_in:suite_{}", others=(), depends_on=()):
    """The tasks of a variant with burn-in: the display task, its jobs, and any other tasks."""
    display_id = f"{build_id}_display"
    return MockResponse(
        [
            {
                **build_task(job_name.format(i), f"{build_id}_job_{i}"),
                "parent_task_id": display_id,
                "depends_on": [{"id": task_id, "status": "success"} for task_id in depends_on],
            }
            for i in range(jobs)
        ]
        + [build_task(name, f"{build_id}_{name}") for name in others]
        + [build_task("burn_in_tests", display_id)]
    )


class TestBurnInLimits(unittest.TestCase):
    """A patch can limit which burn-in variants 'burn_in_tags_gen' activates, and their cost."""

    def activated(self, builds, **limits):
        """Activate with one build per (variant, jobs) pair; its id is the variant's name."""
        # Builds of variants that are not selected by name are never requested.
        allowed = limits.get("burn_in_tags_variants", "").split()
        fake = FakeUrlopen(
            [version_doc(*((f"{name}-generated-by-burn-in-tags", name) for name, _ in builds))]
            + [burn_in_build(name, jobs) for name, jobs in builds if not allowed or name in allowed]
        )
        run(fake, {"task_name": "burn_in_tags_gen", **limits})
        return fake.activated_task_ids

    def test_only_the_listed_variants_are_activated(self):
        self.assertEqual(
            self.activated([("a", 1), ("b", 1), ("a-long", 1)], burn_in_tags_variants="a  c"),
            ["a_display"],
        )

    def test_the_cheapest_variants_are_activated_up_to_the_cost_limit(self):
        # 200 jobs are estimated at $10: "small" and "medium" fit exactly, "large" does not.
        self.assertEqual(
            self.activated(
                [("large", 120), ("medium", 110), ("small", 90)], burn_in_tags_max_cost_usd="10"
            ),
            ["small_display", "medium_display"],
        )

    def test_a_variant_that_fits_exactly_is_not_lost_to_rounding(self):
        # Neither 0.05 * 3 + 0.05 * 197 nor 0.05 * 3 is exact in floating point.
        for limit, builds in (("10", [("a", 3), ("b", 197)]), ("0.15", [("a", 1), ("b", 2)])):
            with self.subTest(limit=limit):
                self.assertEqual(
                    self.activated(builds, burn_in_tags_max_cost_usd=limit),
                    ["a_display", "b_display"],
                )

    def test_nothing_is_activated_when_no_variant_fits(self):
        self.assertEqual(self.activated([("a", 201)], burn_in_tags_max_cost_usd="10"), [])

    def test_both_limits_apply_together(self):
        self.assertEqual(
            self.activated(
                [("a", 150), ("b", 100), ("c", 1)],
                burn_in_tags_variants="a b",
                burn_in_tags_max_cost_usd="10",
            ),
            ["b_display"],
        )

    def test_empty_parameters_mean_no_limit(self):
        self.assertEqual(
            self.activated(
                [("a", 300), ("b", 300)], burn_in_tags_variants="", burn_in_tags_max_cost_usd=""
            ),
            ["a_display", "b_display"],
        )

    def test_burn_in_on_the_variant_itself_counts_only_its_burn_in_jobs(self):
        """Bazel burn-in is part of the real variant, next to the suites the variant always runs."""

        def activated(limit):
            fake = FakeUrlopen(
                [
                    version_doc(("rbe", "rbe"), ("other", "other")),
                    burn_in_build(
                        "rbe",
                        100,
                        job_name="//jstests/suites:suite_{}",
                        others=[f"//jstests/suites:regular_{i}" for i in range(500)],
                    ),
                ]
            )
            run(
                fake,
                {
                    "task_name": "burn_in_tags_gen",
                    "burn_in_tags_variants": "rbe",
                    "burn_in_tags_max_cost_usd": limit,
                },
            )
            return fake.activated_task_ids

        # 100 bazel jobs are estimated at $2.
        self.assertEqual(activated("2"), ["rbe_display"])
        self.assertEqual(activated("1.99"), [])

    def activated_with_compiles(self, builds, dependencies, limit):
        """Activate with one build per (variant, jobs, dependency ids) entry."""
        by_path = {f"/builds/{name}/tasks": burn_in_build(name, jobs, depends_on=ids)
                   for name, jobs, ids in builds}  # fmt: skip
        by_path["/versions/"] = version_doc(
            *((f"{name}-generated-by-burn-in-tags", name) for name, _, _ in builds)
        )
        for task_id, (display_name, activated) in dependencies.items():
            by_path[f"/tasks/{task_id}"] = MockResponse(
                {**build_task(display_name, task_id), "activated": activated}
            )

        def respond(request, *args, **kwargs):
            if request.method == "PATCH":
                return MockResponse({})
            # Popped, so that asking for the same document twice is an error.
            return by_path.pop(next(path for path in by_path if path in request.full_url))

        fake = FakeUrlopenWrapper(respond)
        run(fake, {"task_name": "burn_in_tags_gen", "burn_in_tags_max_cost_usd": limit})
        return fake.activated_task_ids

    def test_a_compile_that_only_burn_in_needs_counts_against_the_limit(self):
        builds = [("a", 5, ["compile_a", "generator"])]
        for activated, limit, expected in (
            (False, "1", ["a_display"]),
            (False, "0.99", []),
            # Something else in the patch already runs the compile.
            (True, "0.25", ["a_display"]),
        ):
            with self.subTest(activated=activated, limit=limit):
                dependencies = {
                    "compile_a": ("archive_dist_test", activated),
                    "generator": ("version_burn_in_gen", False),
                }
                self.assertEqual(
                    self.activated_with_compiles(builds, dependencies, limit), expected
                )

    def test_a_shared_compile_is_counted_once(self):
        # "a" costs $0.85 with the shared compile. "c" is then $0.25, cheaper than "b", which needs
        # a compile of its own.
        builds = [("a", 2, ["shared"]), ("b", 3, ["own"]), ("c", 5, ["shared"])]
        dependencies = {
            "shared": ("archive_dist_test", False),
            "own": ("archive_dist_test", False),
        }
        self.assertEqual(
            self.activated_with_compiles(builds, dependencies, "1.10"), ["a_display", "c_display"]
        )
        self.assertEqual(
            self.activated_with_compiles(builds, dependencies, "2"),
            ["a_display", "c_display", "b_display"],
        )


class TestEvgExpansions(unittest.TestCase):
    def test_missing_expansions_are_reported(self):
        with self.assertRaises(KeyError) as err:
            under_test.EvgExpansions.from_environ({"build_id": "b"})

        self.assertIn("version_id", str(err.exception))
        self.assertIn("task_name", str(err.exception))
        self.assertIn("evergreen_api_key", str(err.exception))

    def test_upper_cased_names_are_read(self):
        """Python upper-cases every key of os.environ on Windows."""
        expansions = under_test.EvgExpansions.from_environ(
            {name.upper(): value for name, value in ENV.items()}
        )

        self.assertEqual(expansions.build_id, ENV["build_id"])
        self.assertEqual(expansions.version_id, ENV["version_id"])
        self.assertEqual(expansions.task_name, ENV["task_name"])
        self.assertEqual(expansions.api_user, ENV["evergreen_api_user"])
        self.assertEqual(expansions.api_key, ENV["evergreen_api_key"])

    def test_api_server_defaults_but_can_be_overridden(self):
        self.assertEqual(
            under_test.EvgExpansions.from_environ(ENV).api_server, under_test.DEFAULT_API_SERVER
        )
        self.assertEqual(
            under_test.EvgExpansions.from_environ(
                {**ENV, "evergreen_api_server": "https://example.com/api"}
            ).api_server,
            "https://example.com/api",
        )


class TestRemoveGenSuffix(unittest.TestCase):
    def test_suffix_is_removed(self):
        self.assertEqual(under_test.remove_gen_suffix("auth_gen"), "auth")

    def test_name_without_the_suffix_is_unchanged(self):
        self.assertEqual(under_test.remove_gen_suffix("auth"), "auth")

    def test_only_the_trailing_suffix_is_removed(self):
        self.assertEqual(under_test.remove_gen_suffix("gen_auth_gen"), "gen_auth")


class TestNextPageUrl(unittest.TestCase):
    def test_no_link_header_is_the_last_page(self):
        self.assertIsNone(under_test._next_page_url(None))

    def test_next_link_is_returned(self):
        self.assertEqual(
            under_test._next_page_url('<https://x/tasks?p=2>; rel="next"'), "https://x/tasks?p=2"
        )

    def test_next_is_picked_out_of_several_relations(self):
        header = '<https://x/tasks?p=1>; rel="prev", <https://x/tasks?p=3>; rel="next"'

        self.assertEqual(under_test._next_page_url(header), "https://x/tasks?p=3")

    def test_a_last_page_with_only_a_prev_link_stops_the_walk(self):
        self.assertIsNone(under_test._next_page_url('<https://x/tasks?p=1>; rel="prev"'))


if __name__ == "__main__":
    unittest.main()
