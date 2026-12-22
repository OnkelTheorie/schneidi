#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Exercise the test runner's process/error handling without running media tests."""
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

RUNNER = Path(__file__).resolve().parents[1] / 'tools' / 'run_tests.py'
PASS = {'code': 0, 'output': '100% tests passed, 0 tests failed out of 1\n'}
EMPTY = {'code': 0, 'output': 'No tests were found!!!\n'}
FAIL = {'code': 8, 'output': '0% tests passed, 1 tests failed out of 1\n'
                            'The following tests FAILED:\n  1 - test_example (Failed)\n'}
ERROR = {'code': 1, 'output': 'Failed to change working directory: No such file or directory\n'}


class TestRunner(unittest.TestCase):
    def run_runner(self, answers):
        with tempfile.TemporaryDirectory() as folder:
            argv = [str(RUNNER), folder, '--min-free-gb', '0', '-j', '1']
            replies = [subprocess.CompletedProcess(['ctest'], a['code'], stdout=a['output']) for a in answers]
            stdout, stderr = StringIO(), StringIO()
            with patch.object(sys, 'argv', argv), patch('subprocess.run', side_effect=replies) as ctest:
                with redirect_stdout(stdout), redirect_stderr(stderr), self.assertRaises(SystemExit) as result:
                    runpy.run_path(str(RUNNER), run_name='__main__')
            self.assertEqual(ctest.call_count, len(replies))
            return subprocess.CompletedProcess(argv, result.exception.code, stdout.getvalue(), stderr.getvalue())

    def test_real_ctest_with_missing_build_directory(self):
        with tempfile.TemporaryDirectory() as folder:
            missing = Path(folder) / 'missing'
            result = subprocess.run([sys.executable, str(RUNNER), str(missing), '--min-free-gb', '0'],
                                    capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn('ctest failed with exit code', result.stderr)

    def test_ctest_startup_failure_fails_the_runner(self):
        result = self.run_runner([ERROR])
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('all passed', result.stdout)

    def test_no_matching_tests_is_not_success(self):
        result = self.run_runner([EMPTY, EMPTY])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('no tests were run', result.stderr)

    def test_empty_timing_phase_is_allowed(self):
        self.assertEqual(self.run_runner([PASS, EMPTY]).returncode, 0)

    def test_clean_run_without_a_failure_count(self):
        clean = {'code': 0, 'output': '100% tests passed out of 1\n'}
        self.assertEqual(self.run_runner([clean, EMPTY]).returncode, 0)

    def test_skipped_tests_of_a_clean_run_are_no_failures(self):
        skipped = {'code': 0, 'output': '100% tests passed, 0 tests failed out of 2\n\n'
                                       'The following tests did not run:\n\t  2 - test_speed (Skipped)\n'}
        self.assertEqual(self.run_runner([PASS, skipped]).returncode, 0)

    def test_timing_only_selection_is_allowed(self):
        self.assertEqual(self.run_runner([EMPTY, PASS]).returncode, 0)

    def test_mixed_windows_crash_is_retried_alongside_a_normal_failure(self):
        mixed = {'code': 8, 'output': '0% tests passed, 2 tests failed out of 3\n'
                                      'The following tests did not run:\n  1 - optional (Skipped)\n'
                                      'The following tests FAILED:\n  2 - test_example (Failed)\n'
                                      '  3 - test_crash (Exit code 0xc0000409)\n'}
        crash = {'code': 8, 'output': '0% tests passed, 1 tests failed out of 1\n'
                                      'The following tests FAILED:\n  3 - test_crash (Exit code 0xc0000409)\n'}
        result = self.run_runner([mixed, EMPTY, PASS, crash])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('FAILED (also alone): test_crash', result.stdout)

    def test_truncated_failure_list_is_not_success(self):
        incomplete = {'code': 8, 'output': '0% tests passed, 2 tests failed out of 2\n'
                                           'The following tests FAILED:\n  1 - test_example (Failed)\n'}
        result = self.run_runner([incomplete])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('incomplete', result.stderr)

    def test_passing_retry_is_flaky(self):
        result = self.run_runner([FAIL, EMPTY, PASS])
        self.assertEqual(result.returncode, 0)
        self.assertIn('flaky', result.stdout)

    def test_failing_retry_stays_failed(self):
        self.assertNotEqual(self.run_runner([FAIL, EMPTY, FAIL]).returncode, 0)

    def test_retry_process_error_is_not_flaky(self):
        result = self.run_runner([FAIL, EMPTY, ERROR])
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('flaky (', result.stdout)

    def test_missing_retry_is_not_flaky(self):
        self.assertNotEqual(self.run_runner([FAIL, EMPTY, EMPTY]).returncode, 0)


if __name__ == '__main__':
    unittest.main()
