"""Pins trusted CI routing to the configured self-hosted runner for each OS."""

import json
import os
import re
import shutil
import subprocess
import tempfile
import textwrap
import unittest
from pathlib import Path

from python.runfiles import runfiles

from test_executable_fixtures import ExecutableFixtureDirectory

DONNER = {"id": 161747980, "full_name": "jwmcglynn/donner-svg"}


def _workflow_text(path):
    resolver = runfiles.Create()
    resolved = resolver.Rlocation("donner/%s" % path)
    with open(resolved, encoding="utf-8") as handle:
        return handle.read()


class CiRunnerRoutingTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = _workflow_text(".github/workflows/main.yml")
        cls.trust_action = _workflow_text(".github/actions/pr-trust/action.yml")
        # The trust and routing scripts call python3 and gh; both resolve to fixtures here.
        cls.executables = ExecutableFixtureDirectory()
        cls.addClassCleanup(cls.executables.cleanup)
        cls.executables.write_python3()
        cls.executables.write("gh", "#!/bin/sh\nprintf 'jwmcglynn\\n'\n")

    def _job_body(self, job):
        marker = "\n  %s:\n" % job
        self.assertIn(marker, self.text, "job %s not found" % job)
        rest = self.text.split(marker, 1)[1]
        end = re.search(r"^  [A-Za-z0-9_-]+:\s*$", rest, re.MULTILINE)
        return rest[: end.start()] if end else rest

    def _routing_script(self):
        route = self.trust_action.split("    - id: route\n", 1)[1]
        return textwrap.dedent(route.split("      run: |\n", 1)[1])

    def _trust_script(self):
        self.assertIn('run: bash "$GITHUB_ACTION_PATH/classify.sh"', self.trust_action)
        return _workflow_text(".github/actions/pr-trust/classify.sh")

    @staticmethod
    def _outputs(path):
        return dict(line.split("=", 1) for line in path.read_text().splitlines())

    def _route(self, *, event_name="pull_request", event=None,
               actor="jwmcglynn", triggering_actor="jwmcglynn",
               linux_enabled="true", unified_enabled="true", trust_value=None, repository_id="161747980"):
        if event is None:
            event = {
                "sender": {"login": "jwmcglynn"},
                "pull_request": {
                    "user": {"login": "jwmcglynn"},
                    "head": {"repo": DONNER},
                    "base": {"repo": DONNER, "ref": "main"},
                },
            }
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            event_path = root / "event.json"
            output_path = root / "output"
            event_path.write_text(json.dumps(event), encoding="utf-8")
            env = dict(os.environ, ACTOR=actor, TRIGGERING_ACTOR=triggering_actor,
                       EVENT_NAME=event_name, REF="refs/heads/main",
                       REPOSITORY_ID=repository_id, SHA="a" * 40,
                       SELFHOSTED_LINUX_RUNNER=linux_enabled,
                       UNIFIED_RE_SELECTED=unified_enabled,
                       GITHUB_EVENT_PATH=str(event_path), GITHUB_OUTPUT=str(output_path),
                       RUNNER_TEMP=directory, GH_TOKEN="test",
                       PATH=f"{self.executables.path}:{os.environ['PATH']}")
            # The gatekeeper classifies trust with the shared action, then routes on its output.
            trust_path = root / "trust"
            result = subprocess.run(["bash", "-c", self._trust_script()],
                                    env=dict(env, GITHUB_OUTPUT=str(trust_path)),
                                    text=True, capture_output=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            trust = self._outputs(trust_path)
            routing_env = dict(env, TRUSTED_PR=trust["trusted_pr"] if trust_value is None else trust_value)
            result = subprocess.run(["bash", "-c", self._routing_script()], env=routing_env,
                                    text=True, capture_output=True, check=False)
            self.assertEqual(result.returncode, 0, result.stderr)
            return {**trust, **self._outputs(output_path)}

    def test_operator_pr_uses_self_hosted_lanes_when_enabled(self):
        route = self._route()
        self.assertEqual(route["use_self_hosted_linux"], "true")
        self.assertEqual(route["unified_macos"], "true")

    def test_trust_follows_the_repository_id_and_not_its_name(self):
        def event(head, base):
            return {"sender": {"login": "jwmcglynn"}, "pull_request": {
                "user": {"login": "jwmcglynn"}, "head": {"repo": head}, "base": {"repo": base}}}

        for name in ("jwmcglynn/donner", "jwmcglynn/donner-svg"):
            ours = {"id": 161747980, "full_name": name}
            self.assertEqual(self._route(event=event(ours, ours))["trusted_pr"], "true", name)
            # A fork, an API object without a real integer ID, and a deleted head repository.
            for other in ({"id": 1, "full_name": name}, {"id": None, "full_name": name},
                          {"id": "161747980"}, {"id": "161747980\x1f161747980"},
                          {"full_name": name}, None):
                for case in (event(other, ours), event(ours, other), event(other, other)):
                    with self.subTest(case=case):
                        self.assertEqual(self._route(event=case)["trusted_pr"], "false")
            shifted = event({"id": 1}, {"id": 1})
            shifted["pull_request"]["user"]["login"] = "jwmcglynn\x1f161747980\x1f161747980"
            self.assertEqual(self._route(event=shifted)["trusted_pr"], "false")
            for repository_id in ("", "1", name):
                with self.subTest(repository_id=repository_id):
                    self.assertEqual(self._route(event=event(ours, ours),
                                                 repository_id=repository_id)["trusted_pr"], "false")

    def test_opt_in_cannot_replace_the_trusted_actor_or_available_linux_runner(self):
        def event(author="jwmcglynn", repo=161747980):
            return {"sender": {"login": author}, "pull_request": {
                "user": {"login": author}, "head": {"repo": {"id": repo, "full_name": "jwmcglynn/donner"}},
                "base": {"repo": DONNER, "ref": "main"},
                "labels": [{"name": "ci:native-platform-canary"}]}}
        cases = ({"event": event(), "trust_value": ""}, {"event": event(), "trust_value": "false"},
                 {"event": event(), "actor": "other"}, {"event": event(), "triggering_actor": "other"},
                 {"event": event("other")}, {"event": event("renovate[bot]")},
                 {"event": event(repo=1)}, {"event": event(), "event_name": "push"},
                 {"event": event(), "linux_enabled": ""})
        for case in cases:
            with self.subTest(case=case):
                outputs = self._route(unified_enabled="true", **case)
                self.assertEqual(("false", "false"), (outputs["use_self_hosted_linux"], outputs["unified_macos"]))

    def test_unified_canary_default_comes_from_the_base_trust_action(self):
        gate = self._job_body("gatekeeper")
        local = self._job_body("linux-self-hosted")
        self.assertIn("ref: refs/heads/main", gate)
        self.assertIn("unified_re_default: ${{ steps.pr_trust.outputs.unified_re_default }}", gate)
        output = self.trust_action.split("  unified_re_default:\n", 1)[1].split("  renovate_pr:", 1)[0]
        self.assertIn("value: ${{ steps.classify.outputs.trusted_pr }}", output)
        self.assertIn("needs.gatekeeper.outputs.use_self_hosted_linux == 'true'", local.split("steps:", 1)[0])

    def test_unified_canary_supplies_the_coordinator_compiler_to_repository_rules(self):
        job = self._job_body("linux-self-hosted")
        step = job.split("      - name: Test Linux and macOS with native platform transitions", 1)[1]
        step = step.split("      - name:", 1)[0]
        self.assertIn('coordinator_cc=$(command -v "${CC:-clang}")', step)
        self.assertIn('--repo_env=CC="$coordinator_cc"', step)
        self.assertNotIn("--action_env=CC", step)
        self.assertIn("env -u DONNER_CI_XCODE_IDENTITY", step)
        self.assertIn("needs.determine-targets.outputs.affected == '//tools/ci:no_affected_targets' && 10", step)
        self.assertIn("--aspects=//tools/ci:linux_test_venue.bzl%linux_test_venue", step)
        self.assertIn("--noexperimental_merged_skyframe_analysis_execution", step)
        self.assertIn("--strategy=TestRunner=remote,local --remote_local_fallback=false", step)
        self.assertIn("RUN_METAL: ${{ needs.determine-targets.outputs.metal_affected == 'true' || "
                      "needs.determine-targets.outputs.fallback == 'true' }}", step)
        self.assertIn('--target_pattern_file="$patterns"', step)
        self.assertIn('--invocation_policy="$policy"', step)
        self.assertIn('--experimental_google_legacy_api', step)
        self.assertLess(step.index("ci_remote_gpu_targets.py --check-results"),
                        step.index("verify_unified_tests.py --ordinary"))

    def test_operator_stacked_pr_uses_self_hosted_lanes(self):
        event = {
            "sender": {"login": "jwmcglynn"},
            "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER,
                         "ref": "feature/dependency"},
            },
        }
        route = self._route(event=event)
        self.assertEqual(route["use_self_hosted_linux"], "true")
        self.assertEqual(route["unified_macos"], "true")

    def test_operator_main_push_uses_hosted_lanes(self):
        event = {"sender": {"login": "jwmcglynn"}}
        route = self._route(event_name="push", event=event)
        self.assertEqual(route["use_self_hosted_linux"], "false")
        self.assertEqual(route["unified_macos"], "false")

    def test_operator_fork_pr_stays_hosted(self):
        event = {
            "sender": {"login": "jwmcglynn"},
            "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": {"id": 1, "full_name": "jwmcglynn/fork"}},
                "base": {"repo": DONNER, "ref": "main"},
            },
        }
        self.assertEqual(self._route(event=event)["use_self_hosted_linux"], "false")

    def test_missing_author_and_collaborator_rerun_stay_hosted(self):
        event = {
            "sender": {"login": "jwmcglynn"},
            "pull_request": {
                "user": {},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER, "ref": "main"},
            },
        }
        self.assertEqual(self._route(event=event)["use_self_hosted_linux"], "false")
        self.assertEqual(self._route(triggering_actor="collaborator")[
            "use_self_hosted_linux"], "false")

    def test_disabled_linux_or_unified_switch_uses_hosted_mac(self):
        route = self._route(linux_enabled="false")
        self.assertEqual(route["use_self_hosted_linux"], "false")
        self.assertEqual(route["unified_macos"], "false")
        route = self._route(unified_enabled="false")
        self.assertEqual(route["use_self_hosted_linux"], "true")
        self.assertEqual(route["unified_macos"], "false")

    def test_operator_hosted_macos_label_preserves_linux_routing(self):
        event = {
            "sender": {"login": "jwmcglynn"},
            "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER, "ref": "main"},
                "labels": [{"name": "ci:hosted-macos"}],
            },
        }
        route = self._route(event=event)
        self.assertEqual(route["use_self_hosted_linux"], "true")
        self.assertEqual(route["unified_macos"], "false")

        event["pull_request"]["base"]["ref"] = "feature/dependency"
        self.assertEqual(self._route(event=event)["unified_macos"], "false")

    def test_hosted_macos_label_requires_exact_name_and_trusted_operator(self):
        event = {
            "sender": {"login": "jwmcglynn"},
            "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER, "ref": "main"},
                "labels": [{"name": "ci:hosted-macos-extra"}],
            },
        }
        self.assertEqual(self._route(event=event)["unified_macos"], "true")
        event["pull_request"]["labels"] = [{"name": "ci:hosted-macos"}]
        event["pull_request"]["head"]["repo"] = {"id": 1, "full_name": "jwmcglynn/fork"}
        fork = self._route(event=event)
        self.assertEqual(fork["use_self_hosted_linux"], "false")
        self.assertEqual(fork["unified_macos"], "false")
        event["pull_request"]["head"]["repo"] = DONNER
        collaborator = self._route(event=event, triggering_actor="collaborator")
        self.assertEqual(collaborator["use_self_hosted_linux"], "false")
        self.assertEqual(collaborator["unified_macos"], "false")

    def test_trust_rule_separates_maintainer_renovate_and_fork_pull_requests(self):
        """BuildBuddy write access and self-hosted routing share this one classification."""
        maintainer = self._route()
        self.assertEqual(("true", "false"), (maintainer["trusted_pr"], maintainer["renovate_pr"]))
        renovate = {
            "sender": {"login": "renovate[bot]"},
            "pull_request": {
                "user": {"login": "renovate[bot]"},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER, "ref": "main"},
            },
        }
        route = self._route(event=renovate, actor="renovate[bot]",
                            triggering_actor="renovate[bot]")
        self.assertEqual(("false", "true"), (route["trusted_pr"], route["renovate_pr"]))
        # A maintainer rerun of a Renovate pull request stays Renovate, never trusted.
        rerun = self._route(event=renovate)
        self.assertEqual(("false", "true"), (rerun["trusted_pr"], rerun["renovate_pr"]))
        self.assertEqual("false", rerun["use_self_hosted_linux"])
        fork = dict(renovate, pull_request=dict(
            renovate["pull_request"], head={"repo": {"id": 1, "full_name": "someone/donner"}}))
        route = self._route(event=fork, actor="someone", triggering_actor="someone")
        self.assertEqual(("false", "false"), (route["trusted_pr"], route["renovate_pr"]))
        push = self._route(event_name="push", event={"sender": {"login": "jwmcglynn"}})
        self.assertEqual(("false", "false"), (push["trusted_pr"], push["renovate_pr"]))

    def test_trust_verdicts_are_the_same_under_both_repository_names(self):
        """The hosted Editor WASM build runs on exactly `false`; an empty verdict starts nothing."""
        renovate, dependabot, outsider = "renovate[bot]", "dependabot[bot]", "someone"
        cases = (("jwmcglynn", True, "true", "false"), (renovate, True, "false", "true"),
                 (dependabot, True, "false", "false"), (outsider, True, "false", "false"),
                 ("jwmcglynn", False, "false", "false"), (renovate, False, "false", "false"),
                 (outsider, False, "false", "false"))
        for name in ("donner", "donner-svg"):
            ours = {"id": 161747980, "full_name": "jwmcglynn/" + name}
            fork = {"id": 1, "full_name": "someone/" + name}
            for author, same_repository, trusted, is_renovate in cases:
                with self.subTest(name=name, author=author, same_repository=same_repository):
                    outputs = self._route(actor=author, triggering_actor=author, event={
                        "sender": {"login": author}, "pull_request": {
                            "user": {"login": author},
                            "head": {"repo": ours if same_repository else fork},
                            "base": {"repo": ours, "ref": "main"}}})
                    self.assertEqual((trusted, is_renovate),
                                     (outputs["trusted_pr"], outputs["renovate_pr"]))

    def test_gatekeeper_exports_the_shared_trust_rule(self):
        gatekeeper = self._job_body("gatekeeper")
        self.assertIn("      - id: pr_trust\n        name: Classify pull request trust\n"
                      "        uses: ./.github/actions/pr-trust\n", gatekeeper)
        self.assertIn("      trusted_pr: ${{ steps.pr_trust.outputs.trusted_pr }}\n", gatekeeper)
        self.assertIn("      renovate_pr: ${{ steps.pr_trust.outputs.renovate_pr }}\n", gatekeeper)
        self.assertIn("TRUSTED_PR: ${{ steps.classify.outputs.trusted_pr }}", self.trust_action)
        self.assertIn("        REPOSITORY_ID: ${{ github.repository_id }}\n", self.trust_action)

    def test_change_size_does_not_override_trusted_runner_routing(self):
        """A trusted run follows the runner gate regardless of changed-file count."""
        self.assertNotIn("SELF_HOSTED_MAX_CHANGED_FILES", self.text)
        self.assertNotIn("outputs.large_change", self.text)
        self.assertNotIn("changed_file_count", self.text)

    def test_linux_jobs_are_selected_only_by_the_trusted_runner_gate(self):
        hosted = self._job_body("linux")
        turnstile = self._job_body("linux-self-hosted-turnstile")
        self_hosted = self._job_body("linux-self-hosted")

        admission = hosted.split("    steps:\n", 1)[0]
        self.assertIn("outputs.use_self_hosted_linux != 'true'", admission)
        self.assertIn("outputs.use_self_hosted_linux == 'true'", turnstile)
        self.assertIn("outputs.use_self_hosted_linux == 'true'", self_hosted)

    def test_rerun_admission_is_base_pinned_and_precedes_candidate_checkout(self):
        job = self._job_body("linux-self-hosted")
        remove = job.index("      - name: Remove any earlier rerun admission checkout")
        trusted = job.index("      - name: Checkout trusted rerun admission code")
        verify = job.index("      - name: Revalidate rerun admission")
        candidate = job.index("      - name: Checkout\n")
        self.assertLess(remove, trusted)
        self.assertLess(trusted, verify)
        self.assertLess(verify, candidate)
        # A persistent runner can still hold the directory from a refused rerun. It is removed
        # before the checkout action can read a repository configuration or hook from it.
        self.assertEqual(
            "      - name: Remove any earlier rerun admission checkout\n"
            "        if: github.run_attempt != '1'\n"
            "        shell: bash\n"
            "        run: rm -rf -- \"$GITHUB_WORKSPACE/rerun-admission\"\n\n", job[remove:trusted])
        prefix = job[remove:candidate]
        self.assertIn("if: github.run_attempt != '1'", prefix)
        self.assertIn("ref: refs/heads/main", prefix)
        self.assertIn(".github/actions/pr-trust/classify.sh", prefix)
        self.assertIn(".github/actions/re-turnstile", prefix)
        self.assertIn("tools/ci/github_rate_limit.py", prefix)
        self.assertIn("TURNSTILE_PRIORITY_LABEL: ci:priority", prefix)
        self.assertIn("TURNSTILE_AUTO_PRIORITY_PREFIXES", prefix)
        self.assertNotIn("TURNSTILE_CLASS", prefix)
        # The three steps run on every rerun attempt and are the job's first steps.
        self.assertEqual(3, prefix.count("        if: github.run_attempt != '1'\n"))
        self.assertEqual(3, prefix.count("      - name:"))
        before = job[job.index("    steps:\n") + len("    steps:\n"):remove]
        self.assertFalse([line for line in before.splitlines()
                          if not line.lstrip().startswith("#")], before)
        self.assertEqual(["actions/checkout"], re.findall(r"uses: ([^@\s]+)", prefix))
        self.assertIn("          path: rerun-admission\n", prefix)
        self.assertIn("          persist-credentials: false\n", prefix)
        # The steps read no expression but the job token, and every setting they pass is fixed.
        # The job's own environment is still present: it carries target selection values from
        # prerequisite jobs, under names the verifier and the classifier never read.
        job_env = job[:job.index("    steps:\n")].split("    env:\n", 1)[1]
        for name in re.findall(r"^      ([A-Za-z0-9_]+):", job_env, re.MULTILINE):
            self.assertNotRegex(name, r"^(TURNSTILE_|GITHUB_|PYTHON|ACTOR$|EVENT_NAME$|"
                                      r"REPOSITORY_ID$|TRIGGERING_ACTOR$|PATH$|HOME$)")
        for context in ("needs.", "steps.", "github.event", "github.head_ref", "inputs.",
                        "vars.", "secrets."):
            self.assertNotIn(context, prefix)
        self.assertEqual(["${{ github.token }}"], re.findall(r"\$\{\{.*?\}\}", prefix))
        # The verifier and the classifier it starts resolve modules from the trusted checkout,
        # never from the workspace an earlier job left behind.
        self.assertIn("        working-directory: rerun-admission\n", prefix)
        run_lines = [line.strip() for line in prefix.splitlines()
                     if line.lstrip().startswith("run:")]
        self.assertEqual(
            ["run: rm -rf -- \"$GITHUB_WORKSPACE/rerun-admission\"",
             "run: python3 -I .github/actions/re-turnstile/turnstile.py verify-rerun"], run_lines)

    def test_rerun_admission_checks_the_pool_the_turnstile_admits_to(self):
        wait = self._job_body("linux-self-hosted-turnstile").split(
            "        uses: ./.github/actions/re-turnstile\n", 1)[1]
        verify = self._job_body("linux-self-hosted").split(
            "      - name: Revalidate rerun admission", 1)[1].split("      - name:", 1)[0]

        def setting(text, key):
            found = re.search(r"^ +%s: (?:>-\n((?: {12}.*\n)+)|(.*)\n)" % re.escape(key), text,
                              re.MULTILINE)
            self.assertIsNotNone(found, key)
            return " ".join((found.group(1) or found.group(2)).split())

        for name, variable in (("lane", "TURNSTILE_LANE"), ("pool", "TURNSTILE_POOL"),
                               ("pool-workflows", "TURNSTILE_POOL_WORKFLOWS"),
                               ("capacity", "TURNSTILE_CAPACITY"),
                               ("heavy-capacity", "TURNSTILE_HEAVY_CAPACITY"),
                               ("turnstile-job", "TURNSTILE_JOB"),
                               ("priority-label", "TURNSTILE_PRIORITY_LABEL"),
                               ("auto-priority-prefixes", "TURNSTILE_AUTO_PRIORITY_PREFIXES"),
                               ("token", "TURNSTILE_TOKEN")):
            with self.subTest(name=name):
                self.assertTrue(setting(wait, name))
                self.assertEqual(setting(wait, name), setting(verify, variable))
        # The settings the hosted wait leaves at their defaults stay at them here too.
        self.assertNotIn("TURNSTILE_POOL_UPSTREAM", verify)
        self.assertNotIn("TURNSTILE_PRIORITY:", verify)

    def _run_rerun_admission(self, *, triggering_actor):
        """Runs the rerun admission step as the workflow writes it, in a runner-like workspace.

        The workspace holds exactly what the step's sparse checkout fetches, under the checkout's
        path, beside a module that an earlier job's checkout could have left at its root. A second
        module sits on a module path named by the environment. The Actions API is unreachable, so
        a trusted rerun gets as far as its first request. Returns the step's result and the names
        of the planted modules that ran.
        """
        job = self._job_body("linux-self-hosted")
        checkout, step = job.split("      - name: Checkout trusted rerun admission code\n", 1)[
            1].split("      - name: Checkout\n", 1)[0].split(
                "      - name: Revalidate rerun admission\n", 1)
        sparse = re.search(r"          sparse-checkout: \|\n((?: {12}\S.*\n)+)", checkout)
        self.assertIsNotNone(sparse, checkout)
        path = re.search(r"^          path: (\S+)$", checkout, re.MULTILINE).group(1)
        directory = re.search(r"^        working-directory: (\S+)$", step, re.MULTILINE)
        command = re.search(r"^        run: (.+)$", step, re.MULTILINE).group(1)
        settings = dict(re.findall(r"^          (TURNSTILE_[A-Z_]+): (?!>-)\"?([^\"\n]+)\"?$", step,
                                   re.MULTILINE))
        self.assertEqual("${{ github.token }}", settings.pop("TURNSTILE_TOKEN"))

        resolver = runfiles.Create()
        with tempfile.TemporaryDirectory() as temporary:
            workspace = Path(temporary) / "workspace"
            for entry in sparse.group(1).split():
                source = Path(resolver.Rlocation("donner/" + entry))
                target = workspace / path / entry
                target.parent.mkdir(parents=True, exist_ok=True)
                if source.is_dir():
                    shutil.copytree(source, target)
                else:
                    shutil.copy(source, target)
            module_path = Path(temporary) / "module-path"
            module_path.mkdir()
            markers = {"workspace": Path(temporary) / "workspace-module-ran",
                       "module path": Path(temporary) / "module-path-module-ran"}
            for name, holder in (("workspace", workspace), ("module path", module_path)):
                (holder / "json.py").write_text("open(%r, 'w').close()\n" % str(markers[name]),
                                                   encoding="utf-8")
            event_path = Path(temporary) / "event.json"
            event_path.write_text(json.dumps({"sender": {"login": "jwmcglynn"}, "pull_request": {
                "user": {"login": "jwmcglynn"},
                "head": {"repo": DONNER},
                "base": {"repo": DONNER, "ref": "main"},
            }}), encoding="utf-8")
            env = dict(os.environ, **settings, TURNSTILE_TOKEN="test",
                       GITHUB_ACTOR="jwmcglynn", GITHUB_TRIGGERING_ACTOR=triggering_actor,
                       GITHUB_EVENT_NAME="pull_request", GITHUB_REPOSITORY="jwmcglynn/donner",
                       GITHUB_REPOSITORY_ID="161747980",
                       GITHUB_EVENT_PATH=str(event_path), GITHUB_RUN_ID="7",
                       GITHUB_RUN_ATTEMPT="2", GITHUB_API_URL="http://127.0.0.1:1",
                       PYTHONPATH=str(module_path),
                       PATH=f"{self.executables.path}:{os.environ['PATH']}")
            # A runner's python3 resolves a stdin script's imports from the current directory and
            # from the module path; the test runtime must do the same for the planted modules to
            # mean anything.
            env.pop("PYTHONSAFEPATH", None)
            for name, start in (("workspace", workspace), ("module path", Path(temporary))):
                subprocess.run(["python3", "-"], input="import json\n", env=env, text=True,
                               capture_output=True, check=False, cwd=start)
                self.assertTrue(markers[name].exists(),
                                "the %s module is not importable here" % name)
                markers[name].unlink()
            result = subprocess.run(
                ["bash", "-c", command], env=env, text=True, capture_output=True, check=False,
                cwd=workspace / (directory.group(1) if directory else "."))
            return result, [name for name, marker in markers.items() if marker.exists()]

    def test_rerun_admission_runs_from_its_sparse_checkout_alone(self):
        result, planted_ran = self._run_rerun_admission(triggering_actor="jwmcglynn")
        self.assertEqual([], planted_ran, "a module outside the trusted checkout was imported")
        self.assertEqual((1, ""), (result.returncode, result.stderr), result.stdout)
        # The classifier trusted the rerun, so the verifier went on to the unreachable API.
        self.assertRegex(result.stdout, r"^::error title=Rerun admission refused::Pool admission "
                                        r"could not be confirmed for this rerun, .* Rerun the "
                                        r"whole workflow: .*\n"
                                        r"turnstile: rerun admission metadata unavailable "
                                        r"\(GET http://127\.0\.0\.1:1/repos/jwmcglynn/donner/"
                                        r"actions/runs/7/jobs failed: .*\); refusing\n$")

    def test_rerun_admission_refuses_a_rerun_by_another_actor(self):
        result, planted_ran = self._run_rerun_admission(triggering_actor="collaborator")
        self.assertEqual([], planted_ran, "a module outside the trusted checkout was imported")
        self.assertEqual((1, ""), (result.returncode, result.stderr), result.stdout)
        self.assertRegex(result.stdout, r"^::error title=Rerun admission refused::.*\n"
                                        r"turnstile: targeted rerun is not a trusted operator pull "
                                        r"request; refusing\n$")

    def test_darwin_work_runs_in_the_trusted_linux_job_or_the_hosted_mac_job(self):
        self.assertIn("outputs.unified_macos != 'true'", self._job_body("macos").split("steps:", 1)[0])
        mixed = self._job_body("linux-self-hosted").split("        id: unified", 1)[1].split("        env:", 1)[0]
        self.assertIn("if: needs.gatekeeper.outputs.unified_macos == 'true'", mixed)
        self.assertNotIn("runs-on: [self-hosted, macOS", self.text)
        for retired in ("macos-browser", "macos-self-hosted", "macos-metal", "macos-vm-qualification"):
            self.assertNotIn("\n  " + retired + ":\n", self.text)

    def test_a_label_requires_base_pinned_trust_before_using_the_unified_worker(self):
        self.assertIn("UNIFIED_RE_SELECTED: ${{ inputs.unified_re_canary != 'false' && "
                      "(steps.classify.outputs.trusted_pr == 'true' || "
                      "contains(github.event.pull_request.labels.*.name, 'ci:native-platform-canary')) }}", self.trust_action)
        self.assertIn('if [[ "$use_linux" == "true" && "$UNIFIED_RE_SELECTED" == "true"', self.trust_action)


if __name__ == "__main__":
    unittest.main()
