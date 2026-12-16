#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run vcuhost on the made-up daemon and check what it reports.

    check.py --host vcodec/host/vcuhost --root vcodec/tests/fakevpud/root \
             [--plans DIR] [--ffmpeg]

Works with vcuhost on Linux and vcuhost.exe on Windows. Checks, in order:
TPIDR_EL0 stays per thread; a root without the daemon fails cleanly; the
daemon and its library load with every import provided and their
constructors run; the daemon's hello carries the library's self-test
result (no failures) and the decoder's and the encoder's QUERY_CAP
answers come back from the shared memory as the library wrote them; LK's devinfo (--devinfo) reaches the
daemon as /proc/device-tree/chosen/atag,devinfo, and none, an empty file
or bytes that are not LK's devinfo leave no file; --devinfo-driver
without mtkvcu fails cleanly.

Then H.264 encodes through the encoder's AP side (vcuhost --encode) and
the made-up encoder, synchronous and asynchronous (one key frame's
picture in a bitstream buffer it asks for), with forced key frames and
changes of bitrate, frame rate, period and QP between frames: each frame
must come back once, in order, encoded from its own pixels with the
configuration it was sent with, and both encoders must give the same
stream; list entries for buffers the AP did not give are not taken; an
unknown profile, a codec the encoder refuses and a bitstream buffer too
small for a frame fail. With --ffmpeg, FFmpeg must decode each stream to
the pictures the encoder was given and report its profile, level, size
and colour description.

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
import shutil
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
    'encoder format NM12 type 2 planes 2',
    'encoder format NV12 type 2 planes 1',
    'encoder format H264 type 1 planes 1',
    'encoder size H264 profile 21 level 12: 2x2 to 1920x1088, step 2/2',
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


def ffprobe(path):
    """FFmpeg's view of a stream's first video stream."""
    out = subprocess.run(['ffprobe', '-v', 'error', '-count_frames', '-select_streams', 'v:0', '-show_entries',
                          'stream=codec_name,profile,level,width,height,nb_read_frames,color_primaries,'
                          'color_transfer,color_space,color_range', '-of', 'default=noprint_wrappers=1', path],
                         capture_output=True, text=True, check=True).stdout
    return dict(l.split('=', 1) for l in out.splitlines() if '=' in l)


def ffmpeg_decode(path):
    return subprocess.run(['ffmpeg', '-v', 'error', '-i', path, '-f', 'rawvideo', '-pix_fmt', 'yuv420p', '-'],
                          capture_output=True, check=True).stdout


def run(host, args, log, timeout=60):
    r = subprocess.run([host] + args + ['--log', log], timeout=timeout)
    return r.returncode


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--host', required=True)
    ap.add_argument('--root', required=True)
    ap.add_argument('--plans')
    ap.add_argument('--ffmpeg', action='store_true', help='decode the encoded streams with FFmpeg')
    a = ap.parse_args()
    if a.ffmpeg and not (shutil.which('ffmpeg') and shutil.which('ffprobe')):
        print('FAIL: --ffmpeg without ffmpeg and ffprobe')
        return 1
    host = os.path.abspath(a.host)
    root = os.path.abspath(a.root)
    failed = []
    with tempfile.TemporaryDirectory() as tmp:
        def step(name, args, want_rc, want, *, log_suffixes=()):
            log = os.path.join(tmp, name + '.log')
            rc = run(host, args, log)
            lines, got = results(log) if os.path.exists(log) else ([], [])
            missing = [w for w in want if not any(matches(w, g) for g in got)]
            missing_lines = [s for s in log_suffixes if not any(l.endswith(s) for l in lines)]
            ok = rc == want_rc and not missing and not missing_lines
            print('%s %s (exit %d)' % ('ok:  ' if ok else 'FAIL:', name, rc))
            if not ok:
                for w in missing:
                    print('    missing: RESULT %s' % w)
                for s in missing_lines:
                    print('    missing log suffix: %s' % s)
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
        step('query-cap', query, 0, EXPECTED + [NO_DEVINFO],
             log_suffixes=(' stdout: fake stdio 23 1.25', ' stderr: fake stdio 47'))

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

        encode = ['--root', root, '--fake', '--strict', '--timeout-ms', '10000']
        streams = {}

        def enc(name, spec, want_rc, want, props=(), probe=None):
            args = list(encode)
            for p in props:
                args += ['--prop', p]
            if want_rc == 0:
                out, expect = (os.path.join(tmp, name + x) for x in ('.264', '.yuv'))
                spec += ',out=%s,expect=%s' % (out, expect)
                streams[name] = (out, expect, probe)
            step(name, args + ['--encode', spec], want_rc, want)

        def requests(frames, puts=0, spares=0, pieces=0, refused=0, unused=0):
            return ('encode requests: %d power on, %d off, %d interrupts, %d put buffer, %d spares taken, '
                    '%d frames in pieces, %d codec checks refused, %d list entries not used' %
                    (frames, frames, frames, puts, spares, pieces, refused, unused))

        enc('encode-sync', 'frames=24', 0, [
            'encode H.264: 24 frames, 3 key, header 32 bytes, 118740 bytes of frames, synchronous',
            requests(24)], probe={'profile': 'High', 'level': '31', 'width': '176', 'height': '144'})
        # One plane at an offset, rows and stride past the picture; key
        # frames forced at 5 and 13; bitrate at 8, frame rate at 12 and
        # the period at 20 (VENC_SET_PARAM_*) changed.
        changes = ('frames=30,size=320x240,planes=1,offset=4096,stride=384,rows=256,force=5,force=13,'
                   'change=8:2:500000,change=12:5:4,change=20:22:40')
        enc('encode-changes', changes, 0, [
            'encode H.264: 30 frames, 8 key, header 33 bytes, 931673 bytes of frames, synchronous',
            requests(30)], probe={'width': '320', 'height': '240'})
        enc('encode-changes-async', changes, 0, [
            'encode H.264: 30 frames, 8 key, header 33 bytes, 931673 bytes of frames, asynchronous',
            requests(30, puts=30, spares=8, pieces=8)], props=['vendor.fakeenc.async=1'])
        enc('encode-small', 'size=8x8,frames=3,profile=0,level=0,color=1:1:1:0', 0, [
            'encode H.264: 3 frames, 1 key, header 34 bytes, 923 bytes of frames, synchronous',
            requests(3)], probe={'profile': 'Baseline', 'level': '10', 'width': '8', 'height': '8',
                                 'color_primaries': 'bt709', 'color_transfer': 'bt709', 'color_space': 'bt709',
                                 'color_range': 'tv'})
        enc('encode-bad-entries', 'frames=6', 0, [
            'encode H.264: 6 frames, 1 key, header 32 bytes, 39247 bytes of frames, synchronous',
            requests(6, unused=2)], props=['vendor.fakeenc.bad=1'])
        enc('encode-bad-profile', 'profile=9', 1, [
            'encode failed: VENC_SET_PARAM_ENC gave -5 (codec checks refused 0)'])
        enc('encode-hevc-refused', 'codec=14,frames=4', 1, [
            'encode failed: VENC_SET_PARAM_ENC gave -5 (codec checks refused 1)'])
        enc('encode-bitstream-too-small', 'bssize=2000,frames=3', 1, [
            'encode: AP_IPIMSG_ENC_ENCODE failed (frame 0: -5, 1)'])

        def same_stream(name, other):
            with open(streams[name][0], 'rb') as f, open(streams[other][0], 'rb') as g:
                ok = f.read() == g.read()
            print('%s %s: the same stream as %s' % ('ok:  ' if ok else 'FAIL:', name, other))
            if not ok:
                failed.append(name + ' stream')

        if 'encode-changes' not in failed and 'encode-changes-async' not in failed:
            same_stream('encode-changes-async', 'encode-changes')
        for name, (out, expect, probe) in streams.items():
            if not a.ffmpeg or name in failed:
                continue
            with open(expect, 'rb') as f:
                want = f.read()
            try:
                got = ffmpeg_decode(out)
                info = ffprobe(out)
            except subprocess.CalledProcessError as e:
                got, info = b'', {'error': (e.stderr or b'').decode(errors='replace').strip()}
            wrong = {k: (info.get(k), v) for k, v in dict(probe or {}, codec_name='h264').items()
                     if info.get(k) != v}
            ok = got == want and not wrong
            print('%s %s: FFmpeg decodes %d bytes of pictures (%s), %s' % (
                'ok:  ' if ok else 'FAIL:', name, len(got), 'as given' if got == want else
                'not as given (%d expected)' % len(want), 'as described' if not wrong else wrong))
            if not ok:
                failed.append(name + ' ffmpeg')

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
