#!/usr/bin/env python3
"""Run the test suite so that a busy machine does not produce false failures.

  tools/run_tests.py [build-dir] [-j N] [-R regex]

1. every test without the label "timing" in parallel (-j N, default: CPU count - 2),
2. the "timing" tests (real time, other processes) one by one,
3. what failed once more, one by one: a test that passes then counts as flaky (shown, exit code stays 0),
   one that fails again is a real failure (exit code 1).
Results: <build-dir>/Testing/Temporary/LastTest*.log as usual; a summary at the end.
"""
import argparse, os, re, shutil, subprocess, sys

MIN_FREE_GB = 10  # tests write renders and caches; a full disk shows up as confusing failures


def ctest(build, args):
    env = dict(os.environ, QT_QPA_PLATFORM='offscreen', SDL_AUDIODRIVER='dummy')
    env.setdefault('LANG', 'de_DE.UTF-8')
    p = subprocess.run(['ctest', '--test-dir', build, '--timeout', '900'] + args, env=env, text=True,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    sys.stdout.write(p.stdout)
    sys.stdout.flush()
    # CTest also reports platform-specific statuses such as "Exit code 0xc0000409".
    # Read only its failure section so that skipped tests never join the retries.
    _, failures, summary = p.stdout.rpartition('The following tests FAILED:')
    if not failures:
        summary = ''  # a clean run: its list of skipped tests looks the same
    failed = re.findall(r'^\s*\d+ - (.+?) \(', summary, re.MULTILINE)
    if p.returncode != 0 and not failed:
        raise RuntimeError(f'ctest failed with exit code {p.returncode}; no test-failure summary was produced')
    # Recent CTest versions omit ", 0 tests failed" on a clean run.
    total = re.search(r'\b\d+% tests? passed(?:, (\d+) tests? failed)? out of (\d+)\b', p.stdout)
    if (failed and not total) or (total and int(total.group(1) or 0) != len(failed)):
        raise RuntimeError('ctest produced an incomplete test-failure summary')
    return failed, int(total.group(2)) if total else 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('build', nargs='?', default='build')
    ap.add_argument('-j', type=int, default=max(1, (os.cpu_count() or 4) - 2))
    ap.add_argument('-R', default='')
    ap.add_argument('--min-free-gb', type=float, default=MIN_FREE_GB)
    a = ap.parse_args()
    free = shutil.disk_usage(a.build if os.path.isdir(a.build) else '.').free / 1e9
    if free < a.min_free_gb:
        print('run_tests: only %.1f GB free on the disk of %s (need %g) - free space first' % (free, a.build, a.min_free_gb))
        return 2
    select = ['-R', a.R] if a.R else []
    failed, normal_count = ctest(a.build, ['-j', str(a.j), '-LE', 'timing'] + select)
    timing, timing_count = ctest(a.build, ['-L', 'timing'] + select)
    if normal_count + timing_count == 0:
        raise RuntimeError('no tests were run; check the build directory and the -R selection')
    failed += timing
    flaky, real = [], []
    for name in failed:
        again, retry_count = ctest(a.build, ['-R', '^' + re.escape(name) + '$'])
        if retry_count == 0:
            raise RuntimeError(f'ctest did not run the retry of {name}')
        (real if again else flaky).append(name)
    print('\n==== run_tests: ' + ('all passed' if not failed else '%d failed in the first run' % len(failed)))
    if flaky:
        print('flaky (failed under load, passed alone): ' + ', '.join(flaky))
    if real:
        print('FAILED (also alone): ' + ', '.join(real))
    return 1 if real else 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (OSError, RuntimeError) as error:
        print(f'run_tests: {error}', file=sys.stderr)
        sys.exit(1)
