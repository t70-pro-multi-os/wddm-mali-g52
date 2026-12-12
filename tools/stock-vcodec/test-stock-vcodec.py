#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Test stock-vcodec.py on a firmware package built here from made-up files.

The package goes through every step the real one does: files in an EROFS
image made by mkfs.erofs with LZ4 (compact indexes, as the stock vendor
image), placed as vendor_a in an LP super image written by this script,
made sparse by img2simg, and put at Firmware/super.img in an archive that
bsdtar reads. The test then checks that:

  * --rar, --super (sparse and raw) and --vendor-image give the same files,
    byte for byte, with the manifest the pinned list asks for;
  * a symlink with an absolute /vendor/ target is followed;
  * one wrong sha256 in the pinned list writes nothing and exits 1;
  * a super image without vendor_a is refused.

Needs mkfs.erofs (erofs-utils, with LZ4), img2simg and bsdtar.
"""

import hashlib
import json
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, 'stock-vcodec.py')

SECTOR = 512
GEOMETRY_MAGIC = 0x616C4467
HEADER_MAGIC = 0x414C5030


def made_up_files(rnd):
    """name -> bytes: compressible, incompressible, mixed and tiny files."""
    text = b''.join(b'line %d of a compressible library section\n' % i for i in range(9000))
    noise = bytes(rnd.getrandbits(8) for _ in range(150000))
    mixed = b''.join((text[i:i + 3000] + noise[i:i + 1100]) for i in range(0, 100000, 3000))
    return {
        'bin/chip/daemon.chip': noise[:70001] + text[:50000],
        'lib64/chip/liba.so': text,
        'lib64/chip/libb.so': mixed,
        'lib64/libtiny.so': b'tiny\n',
        'lib64/empty.so': b'',
    }


def lp_super(vendor, other):
    """An LP super device with vendor_a and one other partition."""
    meta_max, slots = 65536, 2
    first = (4096 + 2 * 4096 + 2 * slots * meta_max + 1048575) // 1048576 * 1048576
    parts, extents = [], []
    layout = []
    pos = first
    for name, data in (('system_a', other), ('vendor_a', vendor)):
        size = (len(data) + 4095) // 4096 * 4096
        parts.append(struct.pack('<36sIIII', name.encode(), 1, len(extents), 1, 1))
        extents.append(struct.pack('<QIQI', size // SECTOR, 0, pos // SECTOR, 0))
        layout.append((pos, data))
        pos += size
    groups = [struct.pack('<36sIQ', b'default', 0, 0), struct.pack('<36sIQ', b'main', 0, 0)]
    devices = [struct.pack('<QIIQ36sI', first // SECTOR, 0, 0, pos, b'super', 0)]
    tables = b''
    desc = []
    for t in (parts, extents, groups, devices):
        desc += [len(tables), len(t), len(t[0])]
        tables += b''.join(t)
    hdr = bytearray(struct.pack('<IHHI32sI32s12I', HEADER_MAGIC, 10, 0, 128, bytes(32), len(tables),
                                hashlib.sha256(tables).digest(), *desc))
    hdr += bytes(128 - len(hdr))
    hdr[12:44] = hashlib.sha256(bytes(hdr)).digest()
    geo = bytearray(struct.pack('<II32sIII', GEOMETRY_MAGIC, 52, bytes(32), meta_max, slots, 4096))
    geo[8:40] = hashlib.sha256(bytes(geo)).digest()
    dev = bytearray(pos)
    for at in (4096, 8192):
        dev[at:at + len(geo)] = geo
    base = 4096 + 2 * 4096
    for slot in range(2 * slots):
        at = base + slot * meta_max
        dev[at:at + 128] = hdr
        dev[at + 128:at + 128 + len(tables)] = tables
    for at, data in layout:
        dev[at:at + len(data)] = data
    return bytes(dev)


def run(args, expect=0):
    r = subprocess.run([sys.executable, TOOL] + args, capture_output=True, text=True)
    if r.returncode != expect:
        sys.stdout.write(r.stdout)
        sys.stderr.write(r.stderr)
        raise SystemExit('FAIL: %s exited %d, expected %d' % (' '.join(args), r.returncode, expect))
    return r


def check_out(out, files, pinned):
    for e in pinned['files']:
        with open(os.path.join(out, *e['as'].split('/')), 'rb') as f:
            got = f.read()
        want = files[e['from_fixture']]
        if got != want:
            raise SystemExit('FAIL: %s differs from the file put in the image' % e['as'])
    with open(os.path.join(out, 'manifest.json')) as f:
        m = json.load(f)
    if sorted(x['as'] for x in m['files']) != sorted(e['as'] for e in pinned['files']):
        raise SystemExit('FAIL: manifest lists %r' % [x['as'] for x in m['files']])


def main():
    for tool in ('mkfs.erofs', 'img2simg', 'bsdtar'):
        if not shutil.which(tool):
            raise SystemExit('%s is needed' % tool)
    rnd = random.Random(6789)
    files = made_up_files(rnd)
    tmp = tempfile.mkdtemp(prefix='test-stock-vcodec-')
    try:
        root = os.path.join(tmp, 'root')
        for name, data in files.items():
            p = os.path.join(root, name)
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, 'wb') as f:
                f.write(data)
        os.symlink('/vendor/lib64/chip/liba.so', os.path.join(root, 'lib64/liba-link.so'))
        os.symlink('chip/libb.so', os.path.join(root, 'lib64/libb-link.so'))
        vendor = os.path.join(tmp, 'vendor.img')
        subprocess.run(['mkfs.erofs', '-zlz4hc', '-T0', '--all-root', vendor, root], check=True,
                       stdout=subprocess.DEVNULL)
        with open(vendor, 'rb') as f:
            vbytes = f.read()

        pinned = {'source': {'name': 'fixture', 'member': 'Firmware/super.img', 'partition': 'vendor_a'},
                  'files': []}
        for path, fixture, dest in (
                ('bin/chip/daemon.chip', 'bin/chip/daemon.chip', 'vendor/bin/daemon'),
                ('lib64/chip/liba.so', 'lib64/chip/liba.so', 'vendor/lib64/liba.so'),
                ('lib64/libb-link.so', 'lib64/chip/libb.so', 'vendor/lib64/libb.so'),
                ('lib64/liba-link.so', 'lib64/chip/liba.so', 'vendor/lib64/liba-again.so'),
                ('lib64/libtiny.so', 'lib64/libtiny.so', 'vendor/lib64/libtiny.so'),
                ('lib64/empty.so', 'lib64/empty.so', 'vendor/lib64/empty.so')):
            pinned['files'].append({'path': path, 'as': dest, 'from_fixture': fixture,
                                    'sha256': hashlib.sha256(files[fixture]).hexdigest()})

        raw = os.path.join(tmp, 'super.raw')
        with open(raw, 'wb') as f:
            f.write(lp_super(vbytes, bytes(rnd.getrandbits(8) for _ in range(20000))))
        os.makedirs(os.path.join(tmp, 'pkg/Firmware'))
        sparse = os.path.join(tmp, 'pkg/Firmware/super.img')
        subprocess.run(['img2simg', raw, sparse], check=True)
        with open(sparse, 'rb') as f:
            pinned['source']['super_sha256'] = hashlib.sha256(f.read()).hexdigest()
        archive = os.path.join(tmp, 'package.zip')
        subprocess.run(['bsdtar', '-a', '-cf', archive, '-C', os.path.join(tmp, 'pkg'), 'Firmware'],
                       check=True)
        pin = os.path.join(tmp, 'pinned.json')
        with open(pin, 'w') as f:
            json.dump(pinned, f)

        cases = (('rar', ['--rar', archive]), ('sparse', ['--super', sparse]),
                 ('raw', ['--super', raw]), ('vendor', ['--vendor-image', vendor]))
        for name, src in cases:
            out = os.path.join(tmp, 'out-' + name)
            r = run(src + ['--pinned', pin, '--out', out, '--tmp', tmp])
            if name == 'rar' and 'note:' in r.stdout:
                raise SystemExit('FAIL: the package hash did not match: %s' % r.stdout)
            check_out(out, files, pinned)
            print('ok: %s' % name)

        bad = json.loads(json.dumps(pinned))
        bad['files'][2]['sha256'] = '0' * 64
        badpin = os.path.join(tmp, 'bad.json')
        with open(badpin, 'w') as f:
            json.dump(bad, f)
        out = os.path.join(tmp, 'out-bad')
        r = run(['--rar', archive, '--pinned', badpin, '--out', out, '--tmp', tmp], expect=1)
        if os.path.exists(out) or 'MISMATCH lib64/libb-link.so' not in r.stderr:
            raise SystemExit('FAIL: a mismatch still wrote files or was not named')
        print('ok: mismatch writes nothing')

        with open(raw, 'r+b') as f:
            dev = bytearray(f.read())
        at = dev.find(b'vendor_a\0')
        while at >= 0:
            dev[at:at + 8] = b'vendor_x'
            at = dev.find(b'vendor_a\0', at + 1)
        with open(raw, 'wb') as f:
            f.write(dev)
        r = run(['--super', raw, '--pinned', pin, '--out', os.path.join(tmp, 'out-none'), '--tmp', tmp],
                expect=1)
        if 'has no vendor_a' not in r.stderr:
            raise SystemExit('FAIL: missing vendor_a not reported: %s' % r.stderr)
        print('ok: no vendor_a')
        left = [n for n in os.listdir(tmp) if n.startswith('stock-vcodec-')]
        if left:
            raise SystemExit('FAIL: temporary directories left: %r' % left)
        print('PASS')
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == '__main__':
    main()
