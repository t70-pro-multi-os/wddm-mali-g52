#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run vcuhost on the made-up daemon and check what it reports.

    check.py --host vcodec/host/vcuhost --root vcodec/tests/fakevpud/root

Works with vcuhost on Linux and vcuhost.exe on Windows. Checks, in order:
TPIDR_EL0 stays per thread; a root without the daemon fails cleanly; the
daemon and its library load with every import provided and their
constructors run; the daemon's hello carries the library's self-test
result (no failures) and the QUERY_CAP answers come back from the shared
memory as the library wrote them.
"""
import argparse
import os
import subprocess
import sys
import tempfile

EXPECTED = [
    'hello: firmware "fake-1.2.3", decoder capability 0x5a, encoder capability 0x0',
    'format H264 type 0 planes 1',
    'format VP90 type 0 planes 1',
    'format NV12 type 2 planes 2',
    'size H264 profile 100 level 41: 16x16 to 1920x1088, step 16/16',
    'size VP90 profile 0 level 0: 64x64 to 4096x2304, step 64/64',
]


def results(log):
    with open(log, errors='replace') as f:
        lines = f.read().splitlines()
    return lines, [l.split('RESULT ', 1)[1] for l in lines if 'RESULT ' in l]


def run(host, args, log, timeout=60):
    r = subprocess.run([host] + args + ['--log', log], timeout=timeout)
    return r.returncode


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', required=True)
    ap.add_argument('--root', required=True)
    a = ap.parse_args()
    host = os.path.abspath(a.host)
    root = os.path.abspath(a.root)
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        def step(name, args, want_rc, want):
            log = os.path.join(tmp, name + '.log')
            rc = run(host, args, log)
            lines, got = results(log) if os.path.exists(log) else ([], [])
            missing = [w for w in want if w not in got]
            ok = rc == want_rc and not missing
            print('%s %s (exit %d)' % ('ok:  ' if ok else 'FAIL:', name, rc))
            if not ok:
                for w in missing:
                    print('    missing: RESULT %s' % w)
                for l in lines[-40:]:
                    print('    | ' + l)
                failed.append(name)

        step('tpidr', ['--tpidr-test'], 0, [])
        empty = os.path.join(tmp, 'empty')
        os.mkdir(empty)
        step('missing-daemon', ['--root', empty, '--fake', '--load-only'], 1, [])
        step('load', ['--root', root, '--fake', '--strict', '--load-only'], 0,
             ['loaded and relocated, 0 imports not provided', 'constructors ran'])
        step('query-cap', ['--root', root, '--fake', '--strict', '--query-cap', '--timeout-ms', '10000',
                           '--log-level', '3'], 0, EXPECTED)
    print('PASS' if not failed else 'FAIL: ' + ', '.join(failed))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
