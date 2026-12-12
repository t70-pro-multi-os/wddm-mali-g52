#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run vcuhost on the made-up daemon and check what it reports.

    check.py --host vcodec/host/vcuhost --root vcodec/tests/fakevpud/root \
             [--plans DIR]

Works with vcuhost on Linux and vcuhost.exe on Windows. Checks, in order:
TPIDR_EL0 stays per thread; a root without the daemon fails cleanly; the
daemon and its library load with every import provided and their
constructors run; the daemon's hello carries the library's self-test
result (no failures) and the QUERY_CAP answers come back from the shared
memory as the library wrote them; LK's devinfo (--devinfo) reaches the
daemon as /proc/device-tree/chosen/atag,devinfo, and none, an empty file
or bytes that are not LK's devinfo leave no file; --devinfo-driver
without mtkvcu fails cleanly.

With --plans (tests/mtkvdec-host `make plans`): every plan decodes
through the decoder's AP side (vcuhost --decode) and the made-up
decoder, each frame holding the picture and the bytes sent, and the
frames the decoder holds the next picture's references (NAME.hevc.plan
as HEVC: pictures whose surfaces the decoder still has go into spare
frame buffers and are copied, every HEVC test stream has some;
NAME.vp9.plan as VP9: hidden frames decoded but not displayed); a file
that is not a plan, a plan cut short, a picture with references the
decoder does not hold, a picture into a surface the decoder holds (for
HEVC, into one of its own references) and an instance opened for
another codec (the decoder's codec check, H.264 for HEVC and VP9 plans
too) all fail.
"""
import argparse
import os
import re
import struct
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
NO_DEVINFO = 'devinfo: no file'


class Prefix(str):
    """A RESULT line expected to start with this text."""


class Pattern(str):
    """A RESULT line expected to match this regular expression whole."""


def matches(want, got):
    if isinstance(want, Prefix):
        return got.startswith(want)
    if isinstance(want, Pattern):
        return re.fullmatch(want, got) is not None
    return got == want


def plan_pictures(data):
    """The (surface, refs, access unit) of each picture of a plan."""
    assert data[:8] == b'MTKVDEC1'
    n, = struct.unpack_from('<I', data, 8)
    off, pics = 12, []
    for _ in range(n):
        surface, refs, size = struct.unpack_from('<3I', data, off)
        pics.append([surface, refs, data[off + 12:off + 12 + size]])
        off += 12 + size
    return pics


def vp9_shown(frame):
    """Whether a VP9 frame is shown: show_existing_frame or show_frame."""
    profile = (frame[0] >> 5 & 1) | (frame[0] >> 4 & 1) << 1
    pos = 4 + (profile == 3)
    return bool(frame[0] >> (7 - pos) & 1 or frame[0] >> (5 - pos) & 1)


def plan_bytes(pics):
    out = b'MTKVDEC1' + struct.pack('<I', len(pics))
    for surface, refs, au in pics:
        out += struct.pack('<3I', surface, refs, len(au)) + au
    return out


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
    ap.add_argument('--plans')
    a = ap.parse_args()
    host = os.path.abspath(a.host)
    root = os.path.abspath(a.root)
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        def step(name, args, want_rc, want):
            log = os.path.join(tmp, name + '.log')
            rc = run(host, args, log)
            lines, got = results(log) if os.path.exists(log) else ([], [])
            missing = [w for w in want if not any(matches(w, g) for g in got)]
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
        query = ['--root', root, '--fake', '--strict', '--query-cap', '--timeout-ms', '10000',
                 '--log-level', '3']
        step('query-cap', query, 0, EXPECTED + [NO_DEVINFO])

        # LK's devinfo as LK writes it: 220 words, word 3 the codec's eFuse.
        words = [0] * 220
        words[3], words[20], words[30] = 0xC0, 0x08000000, 2
        files = {
            'devinfo': struct.pack('<I220I', 220, *words),
            'devinfo-empty': b'',
            'devinfo-bad': struct.pack('<I220I', 401, *words),
        }
        for name, data in files.items():
            path = os.path.join(tmp, name + '.bin')
            with open(path, 'wb') as f:
                f.write(data)
            files[name] = path
        step('devinfo', query + ['--devinfo', files['devinfo']], 0, EXPECTED + [
            'devinfo: 884 bytes from %s, count 220, word 3 0x000000c0' % files['devinfo'],
            'devinfo: 404 bytes read, count 220, word 3 0x000000c0'])
        step('devinfo-empty', query + ['--devinfo', files['devinfo-empty']], 0, EXPECTED + [
            'devinfo: none from %s, no file' % files['devinfo-empty'], NO_DEVINFO])
        step('devinfo-bad', query + ['--devinfo', files['devinfo-bad']], 0, EXPECTED + [
            "devinfo: 884 bytes from %s are not LK's devinfo, no file" % files['devinfo-bad'], NO_DEVINFO])
        step('devinfo-missing', query + ['--devinfo', os.path.join(tmp, 'none.bin')], 2, [])
        # No mtkvcu on a CI runner: the Windows build finds no device with
        # its interface, the Linux build has none.
        step('devinfo-driver', query + ['--devinfo-driver'], 2, ['devinfo: cannot open mtkvcu (-19)'])

        if a.plans:
            decode = ['--root', root, '--fake', '--strict', '--timeout-ms', '10000', '--decode']
            names = sorted(f for f in os.listdir(a.plans) if f.endswith('.plan'))
            if not names:
                print('FAIL: no plans in %s' % a.plans)
                failed.append('plans')
            for name in names:
                path = os.path.join(a.plans, name)
                with open(path, 'rb') as f:
                    pics = plan_pictures(f.read())
                n = len(pics)
                hevc = name.endswith('.hevc.plan')
                vp9 = name.endswith('.vp9.plan')
                shown = sum(vp9_shown(p[2]) for p in pics) if vp9 else n
                codec = ['--codec', '2'] if hevc else ['--codec', '5'] if vp9 else []
                step('decode ' + name, decode + [path] + codec, 0, [
                    'decode: %d pictures, %d frames shown, %d made-up frames checked, held frames matched '
                    'the references %d times, %d frames back on the free list' % (n, shown, n, n - 1, n),
                    'decode requests: %d core locks, %d interrupt waits, %d frame callbacks' % (n, n, n),
                    Pattern(r'decode spares: ([1-9][0-9]*) pictures into a spare frame buffer, \1 copied '
                            r'into their surfaces') if hevc else
                    'decode spares: 0 pictures into a spare frame buffer, 0 copied into their surfaces'])

            # The checks themselves, on the first stream of P pictures.
            base = os.path.join(a.plans, 'testsrc-176x144-baseline.plan')
            with open(base, 'rb') as f:
                data = f.read()
            pics = plan_pictures(data)

            def bad(name, contents, want):
                path = os.path.join(tmp, name + '.plan')
                with open(path, 'wb') as f:
                    f.write(contents)
                step(name, decode + [path], 1, [w % path if '%s' in w else w for w in want])

            bad('decode-not-a-plan', b'MTKVDEC0' + data[8:], ['decode: %s is not a plan'])
            bad('decode-cut-short', data[:-1], ['decode: %%s ends inside picture %d' % (len(pics) - 1)])
            refs = [list(p) for p in pics]
            refs[2][1] |= 1 << 31
            bad('decode-refs-not-held', plan_bytes(refs), [Prefix(
                'decode failed at picture 1: the decoder holds other frames than the next picture'
                "'s references")])
            held = [list(p) for p in pics]
            held[2][0] = held[1][0]
            bad('decode-surface-held', plan_bytes(held), [Prefix(
                'decode failed at picture 2: the surface is still held by the decoder')])
            step('decode-other-codec', decode + [base, '--codec', '5'], 1, [
                'decode failed: the sequence header gave -5, changes 0x0, 1 codec checks refused'])

            # HEVC and VP9 on an instance opened for H.264, and an HEVC
            # picture into the surface of one of its own references.
            hevc = os.path.join(a.plans, 'testsrc-176x144-main.hevc.plan')
            step('decode-hevc-as-h264', decode + [hevc], 1, [
                'decode failed: the sequence header gave -5, changes 0x0, 1 codec checks refused'])
            step('decode-vp9-as-h264', decode + [os.path.join(a.plans, 'testsrc-176x144-p0.vp9.plan')], 1, [
                'decode failed: the sequence header gave -5, changes 0x0, 1 codec checks refused'])
            with open(hevc, 'rb') as f:
                hpics = plan_pictures(f.read())
            k = next(j for j in range(1, len(hpics)) if hpics[j][1])
            own = [list(p) for p in hpics]
            own[k][0] = (own[k][1] & -own[k][1]).bit_length() - 1
            path = os.path.join(tmp, 'decode-hevc-own-reference.plan')
            with open(path, 'wb') as f:
                f.write(plan_bytes(own))
            step('decode-hevc-own-reference', decode + [path, '--codec', '2'], 1, [Prefix(
                'decode failed at picture %d: the surface is still held by the decoder' % k)])
    print('PASS' if not failed else 'FAIL: ' + ', '.join(failed))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
