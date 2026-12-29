#!/usr/bin/env python3
"""Tests of ci_main_coverage.py: a push to main skips only what a successful pull request run did.

The lookup must never take a cancelled, failed or unfinished run, a fork's,
a push's or a schedule's, another tree's, or a receipt carried from another
run; and outside a push to main it must cover nothing. The workflow tests
keep every job a covered push skips behind the decision, so a job or step
added later cannot run (or be skipped) by accident.
"""
from __future__ import annotations
import hashlib
import io
import json
import os
from pathlib import Path
import re
import tempfile
from typing import Any
import unittest
from unittest.mock import patch
import zipfile

import ci_main_coverage

REPOSITORY: str = 'owner/repository'
TREE: str = 'a' * 40
HEAD: str = 'b' * 40
MERGE: str = 'c' * 40
KIND: str = 'checks'
WORKFLOW: str = '.github/workflows/checks.yml'
JOB: str = 'build (ubuntu-24.04)'
NEEDED: str = 'objects-linux'
WORKFLOWS: Path = Path(__file__).resolve().parents[1] / '.github' / 'workflows'
JOB_START: re.Pattern[str] = re.compile(r'^  [A-Za-z0-9_-]+:\s*$', re.MULTILINE)
STEP_START: re.Pattern[str] = re.compile(r'^      - (?:name|uses):', re.MULTILINE)


def zipped(receipt: dict[str, Any]) -> bytes:
    stream: io.BytesIO = io.BytesIO()
    archive: zipfile.ZipFile
    with zipfile.ZipFile(stream, 'w') as archive:
        archive.writestr(ci_main_coverage.RECEIPT_NAME, json.dumps(receipt))
    data: bytes = stream.getvalue()
    return data


class FakeGitHub(ci_main_coverage.GitHub):
    """One pull request run (id 10) that built the tree in its test merge commit; each test changes a field."""

    def __init__(self) -> None:
        super().__init__(REPOSITORY)
        self.receipt: dict[str, Any] = ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10')
        self.run_record: dict[str, Any] = {
            'path': WORKFLOW, 'event': 'pull_request', 'head_sha': HEAD,
            'status': 'completed', 'conclusion': 'success',
            'repository': {'full_name': REPOSITORY}, 'head_repository': {'full_name': REPOSITORY}}
        self.job_records: list[dict[str, Any]] = [{'name': JOB, 'conclusion': 'success'},
                                                  {'name': 'coverage', 'conclusion': 'success'}]
        # The pull request's head has an older tree; its test merge commit has main's.
        self.trees: dict[str, str] = {HEAD: 'e' * 40, MERGE: TREE}
        self.parents: dict[str, list[str]] = {MERGE: ['f' * 40, HEAD]}
        self.held: dict[str, bool] = {NEEDED: False}
        self.producer: int = 10

    def sealed(self) -> tuple[bytes, str]:
        data: bytes = zipped(self.receipt)
        digest: str = 'sha256:' + hashlib.sha256(data).hexdigest()
        return data, digest

    def artifacts(self, name: str) -> list[dict[str, Any]]:
        data: bytes
        digest: str
        data, digest = self.sealed()
        artifact: dict[str, Any] = {'id': 7, 'name': name, 'expired': False, 'size_in_bytes': len(data),
                                    'digest': digest, 'workflow_run': {'id': self.producer}}
        return [artifact]

    def run(self, run_id: int) -> dict[str, Any]:
        return self.run_record

    def jobs(self, run_id: int) -> list[dict[str, Any]]:
        return self.job_records

    def commit(self, revision: str) -> dict[str, Any]:
        parents: list[dict[str, str]] = []
        parent: str
        for parent in self.parents.get(revision, []):
            parents.append({'sha': parent})
        commit: dict[str, Any] = {'tree': {'sha': self.trees.get(revision, 'd' * 40)}, 'parents': parents}
        return commit

    def download(self, artifact_id: int) -> bytes:
        data: bytes = self.sealed()[0]
        return data

    def run_artifacts(self, run_id: int, name: str) -> list[dict[str, Any]]:
        if name not in self.held:
            return []
        artifact: dict[str, Any] = {'name': name, 'expired': self.held[name]}
        return [artifact]


def covered(github: FakeGitHub, needed: list[str] | None = None, jobs: list[str] | None = None) -> int | None:
    wanted: list[str] = [NEEDED] if needed is None else needed
    named: list[str] = [JOB] if jobs is None else jobs
    receipt: dict[str, Any] | None = ci_main_coverage.covering_receipt(github, KIND, TREE, 20, WORKFLOW, named,
                                                                       wanted)
    if receipt is None:
        return None
    producer: int = int(receipt['run_id'])
    return producer


class CoveringReceiptTests(unittest.TestCase):
    def setUp(self) -> None:
        printing: Any = patch('builtins.print')
        printing.start()
        self.addCleanup(printing.stop)

    def test_takes_the_merged_pull_requests_successful_run_of_this_tree(self) -> None:
        self.assertEqual(covered(FakeGitHub()), 10)

    def test_takes_a_merge_group_run_whose_head_is_this_tree(self) -> None:
        github: FakeGitHub = FakeGitHub()
        github.run_record['event'] = 'merge_group'
        github.trees[HEAD] = TREE
        github.receipt['revision'] = HEAD
        self.assertEqual(covered(github), 10)

    def test_never_takes_a_cancelled_run_even_when_its_jobs_had_passed(self) -> None:
        # A pull request merged while its run was going: the run was
        # cancelled after the named job had already passed.
        github: FakeGitHub = FakeGitHub()
        github.run_record['conclusion'] = 'cancelled'
        self.assertIsNone(covered(github))

    def test_never_takes_a_failed_skipped_or_unfinished_run(self) -> None:
        conclusion: str
        for conclusion in ('failure', 'timed_out', 'skipped', 'neutral', 'action_required', 'stale'):
            github: FakeGitHub = FakeGitHub()
            github.run_record['conclusion'] = conclusion
            self.assertIsNone(covered(github), conclusion)
        going: FakeGitHub = FakeGitHub()
        going.run_record['status'] = 'in_progress'
        going.run_record['conclusion'] = None
        self.assertIsNone(covered(going))

    def test_never_takes_a_push_schedule_or_dispatch_run(self) -> None:
        event: str
        for event in ('push', 'schedule', 'workflow_dispatch', 'pull_request_target'):
            github: FakeGitHub = FakeGitHub()
            github.run_record['event'] = event
            self.assertIsNone(covered(github), event)

    def test_never_takes_a_fork_or_another_workflow(self) -> None:
        fork: FakeGitHub = FakeGitHub()
        fork.run_record['head_repository'] = {'full_name': 'someone/repository'}
        self.assertIsNone(covered(fork))
        other: FakeGitHub = FakeGitHub()
        other.run_record['path'] = '.github/workflows/other.yml'
        self.assertIsNone(covered(other))

    def test_never_takes_this_run_or_a_newer_one(self) -> None:
        github: FakeGitHub = FakeGitHub()
        github.producer = 20
        github.receipt['run_id'] = '20'
        self.assertIsNone(covered(github))

    def test_needs_every_named_job_to_have_succeeded(self) -> None:
        failed: FakeGitHub = FakeGitHub()
        failed.job_records[0]['conclusion'] = 'failure'
        self.assertIsNone(covered(failed))
        skipped: FakeGitHub = FakeGitHub()
        skipped.job_records[0]['conclusion'] = 'skipped'
        self.assertIsNone(covered(skipped))
        missing: FakeGitHub = FakeGitHub()
        missing.job_records = [{'name': 'coverage', 'conclusion': 'success'}]
        self.assertIsNone(covered(missing))
        self.assertEqual(covered(FakeGitHub(), jobs=[]), 10)

    def test_needs_this_tree_checked_out(self) -> None:
        # The test merge commit was made on an older main: another tree.
        github: FakeGitHub = FakeGitHub()
        github.trees[MERGE] = 'd' * 40
        self.assertIsNone(covered(github))
        # A commit with this tree that does not merge the run's head.
        stranger: FakeGitHub = FakeGitHub()
        stranger.parents[MERGE] = ['f' * 40]
        self.assertIsNone(covered(stranger))

    def test_needs_a_full_receipt_of_its_own_work(self) -> None:
        partial: FakeGitHub = FakeGitHub()
        partial.receipt['coverage'] = 'selected'
        self.assertIsNone(covered(partial))
        carried: FakeGitHub = FakeGitHub()
        carried.receipt['carried_from'] = '5'
        self.assertIsNone(covered(carried))
        other_kind: FakeGitHub = FakeGitHub()
        other_kind.receipt['kind'] = 'other'
        self.assertIsNone(covered(other_kind))

    def test_needs_an_intact_receipt(self) -> None:
        github: FakeGitHub = FakeGitHub()
        original: Any = github.artifacts

        def tampered(name: str) -> list[dict[str, Any]]:
            artifacts: list[dict[str, Any]] = original(name)
            artifacts[0]['digest'] = 'sha256:' + '0' * 64
            return artifacts

        github.artifacts = tampered  # type: ignore[method-assign]
        self.assertIsNone(covered(github))

    def test_needs_every_named_artifact_unexpired(self) -> None:
        expired: FakeGitHub = FakeGitHub()
        expired.held[NEEDED] = True
        self.assertIsNone(covered(expired))
        absent: FakeGitHub = FakeGitHub()
        absent.held = {}
        self.assertIsNone(covered(absent))
        self.assertEqual(covered(FakeGitHub(), []), 10)


def outputs_of(output: Path) -> dict[str, str]:
    pairs: dict[str, str] = {}
    line: str
    for line in output.read_text(encoding='utf-8').splitlines():
        name: str
        value: str
        name, _, value = line.partition('=')
        pairs[name] = value
    return pairs


class MainTests(unittest.TestCase):
    def outputs(self, event: str, ref: str) -> dict[str, str]:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            environment: dict[str, str] = {'GITHUB_EVENT_NAME': event, 'GITHUB_REF': ref,
                                           'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '20',
                                           'GITHUB_REPOSITORY': REPOSITORY}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'covering_receipt',
                                  return_value=ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10')):
                    with patch.object(ci_main_coverage, 'git_field', return_value=TREE):
                        ci_main_coverage.main(['lookup', '--kind', KIND, '--workflow', WORKFLOW, '--job', JOB])
            pairs: dict[str, str] = outputs_of(output)
        return pairs

    def test_a_push_to_main_takes_the_covering_run(self) -> None:
        self.assertEqual(self.outputs('push', 'refs/heads/main'), {'covered': 'true', 'producer-run': '10'})

    def test_nothing_else_is_ever_covered(self) -> None:
        event: str
        ref: str
        for event, ref in (('pull_request', 'refs/pull/5/merge'), ('merge_group', 'refs/heads/main'),
                           ('schedule', 'refs/heads/main'), ('workflow_dispatch', 'refs/heads/main'),
                           ('push', 'refs/heads/checkpoint/2026-11-30')):
            self.assertEqual(self.outputs(event, ref), {'covered': 'false', 'producer-run': ''}, event + ' ' + ref)

    def test_a_failed_lookup_runs_in_full(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            environment: dict[str, str] = {'GITHUB_EVENT_NAME': 'push', 'GITHUB_REF': 'refs/heads/main',
                                           'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '20',
                                           'GITHUB_REPOSITORY': REPOSITORY}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'git_field', side_effect=ValueError('no tree')):
                    self.assertEqual(ci_main_coverage.main(['lookup', '--kind', KIND, '--workflow', WORKFLOW]), 0)
            self.assertEqual(outputs_of(output), {'covered': 'false', 'producer-run': ''})

    def test_write_records_the_tree_this_run_checked_out(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            output: Path = Path(directory) / 'output'
            receipt_directory: Path = Path(directory) / 'receipt'
            environment: dict[str, str] = {'GITHUB_OUTPUT': str(output), 'GITHUB_RUN_ID': '10'}
            fields: dict[str, str] = {'%T': TREE, '%H': MERGE}
            with patch.dict(os.environ, environment), patch('builtins.print'):
                with patch.object(ci_main_coverage, 'git_field', side_effect=lambda code, source: fields[code]):
                    ci_main_coverage.main(['write', '--kind', KIND, '--out', str(receipt_directory)])
            receipt: dict[str, Any] = json.loads((receipt_directory / 'receipt.json').read_text(encoding='utf-8'))
            self.assertEqual(receipt, ci_main_coverage.receipt_for(KIND, TREE, MERGE, '10'))
            self.assertTrue(ci_main_coverage.full_receipt(receipt, KIND, TREE, 10))
            self.assertEqual(outputs_of(output), {'artifact': 'tree-' + KIND + '-' + TREE})


def job_text(workflow: str, name: str) -> str:
    """The text of the top-level job `name` in workflow."""
    start: int = workflow.index('\n  ' + name + ':\n')
    following: re.Match[str] | None = JOB_START.search(workflow, start + 2)
    end: int = following.start() if following is not None else len(workflow)
    return workflow[start:end]


def job_names(workflow: str) -> list[str]:
    """The top-level job ids of workflow."""
    jobs: str = workflow[workflow.index('\njobs:\n'):]
    names: list[str] = []
    match: re.Match[str]
    for match in JOB_START.finditer(jobs):
        names.append(match.group(0).strip().rstrip(':'))
    return names


def first_line(step: str) -> str:
    line: str = step.strip().splitlines()[0]
    return line


# The stx workflows that run on a push to main, each with its matrix job's
# name and the runners it lists.
STX_WORKFLOWS: tuple[tuple[str, str], ...] = (('stx-packages', 'packages'), ('stx-skia', 'skia'),
                                              ('stx-vorbis', 'vorbis'))
SKIP: str = "if: ${{ !cancelled() && needs.coverage.outputs.covered != 'true' }}"
# A job that also waits for another job (a macOS leg for its NUC build)
# keeps the decision first: its condition starts with the skip's and adds
# its own after it.
SKIP_AND: str = "if: ${{ !cancelled() && needs.coverage.outputs.covered != 'true' && "
NEEDS: re.Pattern[str] = re.compile(r'^    needs: (?:coverage|\[coverage(?:, [A-Za-z0-9_-]+)+\])$', re.MULTILINE)
JOB_NAME: re.Pattern[str] = re.compile(r'^    name: (.+)$', re.MULTILINE)
# The full row list of a matrix the CI freeze (org variable CI_FREEZE=1)
# switches: the || branch of
# include: ${{ fromJSON(vars.CI_FREEZE == '1' && '[...]' || '[...]') }}.
FREEZE_ROWS: re.Pattern[str] = re.compile(r"fromJSON\(vars\.CI_FREEZE == '1'.*?\|\| '(\[.*?\])'\) \}\}", re.DOTALL)


def single_legs(workflow: str, prefix: str) -> list[str]:
    """The legs outside the matrix: jobs named `<prefix> (<runner>)` outright, as a macOS leg that runs its NUC build."""
    legs: list[str] = []
    name: str
    for name in job_names(workflow)[1:]:
        named: re.Match[str] | None = JOB_NAME.search(job_text(workflow, name))
        if named is None:
            continue
        title: str = named.group(1).strip()
        if title.startswith(prefix + ' (') and '${{' not in title:
            legs.append(title)
    return legs


def matrix_runners(workflow: str) -> list[str]:
    """The runners the matrix rows list: block rows, or the freeze switch's full row list."""
    runners: list[str] = re.findall(r'^          - runner: (\S+)$', workflow, re.MULTILINE)
    switched: re.Match[str] | None = FREEZE_ROWS.search(workflow)
    if not runners and switched is not None:
        rows: list[dict[str, Any]] = json.loads(switched.group(1))
        runners = [str(row['runner']) for row in rows]
    return runners


class WorkflowTests(unittest.TestCase):
    def test_every_job_but_the_decision_waits_for_it(self) -> None:
        kind: str
        for kind, _ in STX_WORKFLOWS:
            workflow: str = (WORKFLOWS / (kind + '.yml')).read_text(encoding='utf-8')
            names: list[str] = job_names(workflow)
            self.assertEqual(names[0], 'coverage', kind)
            name: str
            for name in names[1:]:
                job: str = job_text(workflow, name)
                self.assertIsNotNone(NEEDS.search(job), kind + ' ' + name)
                behind: bool = ('    ' + SKIP + '\n') in job or ('    ' + SKIP_AND) in job
                self.assertTrue(behind, kind + ' ' + name)

    def test_only_a_push_to_main_looks_up_and_only_its_own_workflow(self) -> None:
        kind: str
        for kind, _ in STX_WORKFLOWS:
            job: str = job_text((WORKFLOWS / (kind + '.yml')).read_text(encoding='utf-8'), 'coverage')
            lookup: str = job[job.index('id: lookup'):]
            self.assertIn("github.event_name == 'push' && github.ref == 'refs/heads/main'", lookup.splitlines()[1])
            self.assertIn('lookup --kind ' + kind + ' --workflow .github/workflows/' + kind + '.yml', lookup)
            record: str = job[job.index('id: record'):]
            self.assertIn("github.event_name == 'pull_request' || github.event_name == 'merge_group'",
                          record.splitlines()[1])
            self.assertIn('write --kind ' + kind + ' ', record)

    def test_the_lookup_names_every_matrix_leg(self) -> None:
        kind: str
        prefix: str
        for kind, prefix in STX_WORKFLOWS:
            workflow: str = (WORKFLOWS / (kind + '.yml')).read_text(encoding='utf-8')
            coverage: str = job_text(workflow, 'coverage')
            runners: list[str] = matrix_runners(workflow)
            self.assertGreater(len(runners), 2, kind)
            legs: list[str] = [prefix + ' (' + runner + ')' for runner in runners] + single_legs(workflow, prefix)
            self.assertEqual(len(set(legs)), len(legs), kind)
            leg: str
            for leg in legs:
                self.assertIn('--job "' + leg + '"', coverage, kind)
            self.assertEqual(coverage.count('--job '), len(legs), kind)

    def test_the_differential_backstop_is_untouched(self) -> None:
        workflow: str = (WORKFLOWS / 'codec-differential.yml').read_text(encoding='utf-8')
        self.assertNotIn('ci_main_coverage', workflow)
        self.assertNotIn('push:', workflow)


if __name__ == '__main__':
    unittest.main()
