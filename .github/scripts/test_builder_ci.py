"""Run: python3 -m unittest discover -s .github/scripts -p 'test_*.py'

The shell of the builder's CI with gh, git and date replaced by stubs: nothing here touches the network.
"""

import json
import os
import shutil
import subprocess
import sys
import tempfile
import textwrap
import unittest
from pathlib import Path
from unittest import mock

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))


def run_with_stubs(command: list, stubs: dict, env: dict):
    """Runs a bash command with each stub as a shell function, which bash loads from BASH_ENV."""
    with tempfile.TemporaryDirectory() as tmp:
        functions = Path(tmp) / "stubs.sh"
        functions.write_text(
            "".join(f"{name}() {{\n{body}\n}}\n" for name, body in stubs.items()),
            encoding="utf-8",
        )
        return subprocess.run(
            command,
            env={**os.environ, **env, "BASH_ENV": str(functions)},
            capture_output=True,
            text=True,
            check=False,
        )


class CleanupBuilds(unittest.TestCase):
    def cleanup(self, gh: str, git: str):
        script = str(HERE / "cleanup_builds.sh")
        env = {"GH_TOKEN": "stub", "REPO": "o/r"}
        return run_with_stubs(["bash", script], {"gh": gh, "git": git}, env)

    def test_a_listing_that_fails_is_not_an_empty_listing(self):
        gh = "echo 'gh: Bad credentials (HTTP 401)' >&2; return 1"
        result = self.cleanup(gh, "return 128")
        self.assertEqual(result.returncode, 1, result.stdout)
        for text in ("los issues", "los artifacts", "la release", "la rama"):
            self.assertIn(text, result.stderr)

    def test_a_missing_release_and_branch_are_fine(self):
        not_found = 'echo "gh: Not Found (HTTP 404)" >&2; return 1'
        gh = f'case "$*" in *releases/tags*) {not_found};; esac'
        result = self.cleanup(gh, "return 2")
        self.assertEqual(result.returncode, 0, result.stderr)


@unittest.skipUnless(shutil.which("jq"), "needs jq")
class IssueRateLimit(unittest.TestCase):
    """The step of issue_builder.yml for issue 1; "24 hours ago" is 2026-01-02T00:00:00Z."""

    RECENT = "2026-01-02T10:00:00Z"
    OLD = "2025-12-20T10:00:00Z"

    def limited(self, issues: dict) -> bool:
        """issues: number -> (created_at, [dates of its build-in-progress labels])."""
        workflow = HERE.parent / "workflows" / "issue_builder.yml"
        step = workflow.read_text(encoding="utf-8").split("id: rate-limit")[1]
        script = step.split("run: |\n")[1].split("\n\n      - name:")[0]
        script = textwrap.dedent(script)
        script = script.replace("${{ github.event.issue.number }}", "1")
        script = script.replace("${{ github.repository }}", "o/r")
        with tempfile.TemporaryDirectory() as tmp:
            listing = [{"number": n, "created_at": i[0]} for n, i in issues.items()]
            (Path(tmp) / "issues").write_text(json.dumps(listing))
            for number, (_, labels) in issues.items():
                label = {"event": "labeled", "label": {"name": "build-in-progress"}}
                events = [{**label, "created_at": date} for date in labels]
                events.append({"event": "closed", "created_at": self.RECENT})
                (Path(tmp) / f"events{number}").write_text(json.dumps(events))
            # gh api --paginate <path> --jq <filter>
            gh = f"""[ "$1" = api ] || return 0
case "$3" in
  */events*) n="${{3%/events*}}"; f="events${{n##*/}}" ;;
  *) f=issues ;;
esac
jq -r "$5" "{tmp}/$f\""""
            output = Path(tmp) / "output"
            result = run_with_stubs(
                ["bash", "-e", "-c", script],
                {"gh": gh, "date": "echo 2026-01-02T00:00:00Z"},
                {"ACTOR": "someone", "GITHUB_OUTPUT": str(output)},
            )
            self.assertEqual(result.returncode, 0, result.stderr)
            return "limit_exceeded=true" in output.read_text()

    def test_reopening_one_request_uses_up_the_quota(self):
        self.assertFalse(self.limited({1: (self.OLD, [self.RECENT] * 5)}))
        self.assertTrue(self.limited({1: (self.OLD, [self.RECENT] * 6)}))

    def test_new_requests_count_before_they_are_labelled(self):
        first = {1: (self.RECENT, [])}
        others = {n: (self.RECENT, []) for n in range(2, 8)}
        self.assertTrue(self.limited({**first, **others}))
        others.pop(7)
        self.assertFalse(self.limited({**first, **others}))

    def test_builds_older_than_a_day_do_not_count(self):
        self.assertFalse(self.limited({1: (self.OLD, [self.OLD] * 9)}))


class IssueRequest(unittest.TestCase):
    def test_a_frequency_outside_the_region_is_the_requesters_to_fix(self):
        region = "meshtastic_Config_LoRaConfig_RegionCode_US"
        prefs = {
            "USERPREFS_CONFIG_LORA_REGION": region,
            "USERPREFS_LORACONFIG_USE_PRESET": "false",
            "USERPREFS_LORACONFIG_BANDWIDTH": "62",
            "USERPREFS_LORACONFIG_OVERRIDE_FREQUENCY": "869.618",
        }
        crypto = mock.MagicMock()
        crypto.decrypt_request.return_value = {
            "user_public_key": "",
            "config": {"target": "heltec-v3", "custom_userprefs": prefs},
        }
        cwd = os.getcwd()
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "nexus-targets.txt").write_text("heltec-v3\n")
            output = Path(tmp) / "output"
            env = {
                "GITHUB_OUTPUT": str(output),
                "BUILD_PRIVATE_KEY": "stub",
                "ISSUE_BODY": "```meshtacore-build-config-enc\nAAAA\n```",
            }
            # build_crypto needs the cryptography package, which only the CI job installs.
            with mock.patch.dict(sys.modules, {"build_crypto": crypto}):
                import parse_issue_build
            os.chdir(tmp)
            try:
                with mock.patch.dict(os.environ, env):
                    with mock.patch.object(sys, "argv", ["parse"]):
                        parse_issue_build.main()
            finally:
                os.chdir(cwd)
            result = output.read_text(encoding="utf-8")
        self.assertIn("valid=false", result)
        self.assertIn("no cabe en la región US", result)


if __name__ == "__main__":
    unittest.main()
