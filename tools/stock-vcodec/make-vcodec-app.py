#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Stage a WoaSetup app from the Windows ARM64 host and official stock extraction.

Pass the resulting apps directory to make-kit.py --apps. MtkVcodec.exe is
the host renamed for the app convention. An existing MtkVcodec directory
is an error. Use a fresh apps directory when refreshing the payload.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import tempfile

PINNED = Path(__file__).resolve().with_name('pinned.json')
APP = 'MtkVcodec'


def arm64_host(path):
    data = path.read_bytes()
    if len(data) >= 64 and data[:2] == b'MZ':
        pe, = struct.unpack_from('<I', data, 0x3c)
        if 64 <= pe <= len(data) - 26 and data[pe:pe + 4] == b'PE\0\0':
            machine, _, _, _, _, opt_size, flags = struct.unpack_from('<HHIIIHH', data, pe + 4)
            magic, = struct.unpack_from('<H', data, pe + 24)
            if (machine == 0xaa64 and magic == 0x20b and 2 <= opt_size <= len(data) - pe - 24
                    and flags & 0x0002 and not flags & 0x2000):
                return data
    raise ValueError(f'{path}: expected a Windows ARM64 executable')


def file_entries(path):
    files = {}
    for entry in json.loads(path.read_text(encoding='utf-8'))['files']:
        name = entry['as']
        if name in files:
            raise ValueError(f'{path}: duplicate entry {name}')
        files[name] = entry
    return files


def verified_stock(root):
    root = root.resolve(strict=True)
    pins = file_entries(PINNED)
    manifest = root / 'manifest.json'
    recorded = file_entries(manifest)
    if recorded.keys() != pins.keys():
        missing = sorted(pins.keys() - recorded.keys())
        extra = sorted(recorded.keys() - pins.keys())
        raise ValueError(f'{manifest}: file list differs from pins (missing {missing}, extra {extra})')

    files = {}
    for name, pin in pins.items():
        item = recorded[name]
        if item['from'] != pin['path'] or item['sha256'] != pin['sha256']:
            raise ValueError(f'{manifest}: entry differs from pin for {name}')
        path = root / name
        if not path.is_file() or path.resolve() != path:
            raise ValueError(f'{path}: expected a regular file in the extraction')
        data = path.read_bytes()
        if len(data) != item['size'] or hashlib.sha256(data).hexdigest() != pin['sha256']:
            raise ValueError(f'{path}: size or SHA-256 mismatch')
        files[name] = data
    return files


def stage_app(out, host, files):
    if out.is_symlink() or (out.exists() and not out.is_dir()):
        raise ValueError(f'{out}: expected an apps directory')
    existing = out.is_dir()
    dest = out / APP if existing else out

    def check_destination():
        if (dest.exists() or dest.is_symlink() or
                (existing and any(p.name.casefold() == APP.casefold() for p in out.iterdir()))):
            raise ValueError(f'{dest}: already exists; use a fresh destination')

    check_destination()
    with tempfile.TemporaryDirectory(prefix='.vcodec-app-', dir=dest.parent) as tmp:
        staged = Path(tmp) / 'payload'
        app = staged if existing else staged / APP
        app.mkdir(parents=True)
        (app / f'{APP}.exe').write_bytes(host)
        for name, data in files.items():
            path = app / 'stock' / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        check_destination()
        staged.rename(dest)
    return out / APP


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('--host', required=True, type=Path, help='built Windows ARM64 vcuhost.exe')
    ap.add_argument('--stock', required=True, type=Path, help='output of stock-vcodec.py')
    ap.add_argument('--out', required=True, type=Path, help='apps directory for make-kit.py --apps')
    a = ap.parse_args()
    try:
        host = arm64_host(a.host)
        files = verified_stock(a.stock)
        app = stage_app(a.out, host, files)
    except (OSError, ValueError, KeyError, TypeError) as error:
        ap.exit(1, f'make-vcodec-app: {error}\n')
    print(f'{app}: staged ARM64 host and {len(files)} pinned stock files')


if __name__ == '__main__':
    main()
