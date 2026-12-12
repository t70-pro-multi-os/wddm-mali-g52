#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Take the MT6789 video codec libraries from the official T70 Pro firmware.

The Windows codec service (vcodec/host, docs/MT6789-VIDEO.md) runs the
stock vendor's codec daemon and its libraries. None of them is in this
repository: this script takes them from the official Teclast firmware
package, checks each against the sha256 pinned in pinned.json next to it,
and lays them out for the service.

    stock-vcodec.py --rar "T70Pro(G3D1)_Android 16_V1.08_20260803_ROW_SZ.rar" --out DIR

The path through the package:

  1. bsdtar streams Firmware/super.img out of the RAR (bsdtar from
     libarchive with RAR5 support: macOS /usr/bin/bsdtar, Linux bsdtar,
     tar.exe on Windows 11). Nothing of the 4 GB is written to disk.
  2. super.img is an Android sparse image; the stream is expanded chunk by
     chunk and only the blocks of the vendor_a logical partition, found
     from the LP metadata at the start of the device, are kept, in a
     temporary file (about 280 MB).
  3. vendor_a is EROFS (LZ4, 4 KiB clusters); the pinned files are read
     from it by this script's own reader, decompressed and hashed.

--super takes a super.img (sparse or raw) already out of the package and
--vendor-image a vendor_a image, for tests and for a second check.

Output layout (what vcodec/host's --root expects):

  DIR/vendor/bin/v3avpud-64b
  DIR/vendor/lib64/<soname>.so
  DIR/manifest.json     what was written, with sha256 and source

Exit status 0 only when every pinned file was found and matched.
"""

import argparse
import hashlib
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
PINNED = os.path.join(HERE, 'pinned.json')


class Error(Exception):
    pass


# ---------------------------------------------------------------- sparse

SPARSE_MAGIC = 0xED26FF3A
CHUNK_RAW, CHUNK_FILL, CHUNK_DONT_CARE, CHUNK_CRC32 = 0xCAC1, 0xCAC2, 0xCAC3, 0xCAC4


def read_exact(stream, size):
    out = bytearray()
    while len(out) < size:
        b = stream.read(size - len(out))
        if not b:
            raise Error('unexpected end of image (wanted %d more bytes)' % (size - len(out)))
        out += b
    return bytes(out)


class SparseStream:
    """Expand an Android sparse image read sequentially.

    blocks() yields (offset, data) for every stretch of the expanded image
    in increasing order; DONT_CARE stretches are skipped (they read as zero
    and are not needed). A raw (non-sparse) image is passed through.
    """

    def __init__(self, stream, digest=None):
        self.stream = stream
        self.digest = digest

    def _read(self, size):
        b = read_exact(self.stream, size)
        if self.digest is not None:
            self.digest.update(b)
        return b

    def blocks(self, piece=1 << 20):
        head = self._read(28)
        magic, major, minor, fhdr, chdr, blksz, total_blks, total_chunks, _ = \
            struct.unpack('<IHHHHIIII', head)
        if magic != SPARSE_MAGIC:
            # A raw image: the bytes are the device.
            offset = 0
            yield offset, head
            offset += len(head)
            while True:
                b = self.stream.read(piece)
                if not b:
                    return
                if self.digest is not None:
                    self.digest.update(b)
                yield offset, b
                offset += len(b)
        if major != 1 or fhdr < 28 or chdr < 12 or blksz % 4:
            raise Error('unsupported sparse image (version %d.%d, header %d/%d, block %d)'
                        % (major, minor, fhdr, chdr, blksz))
        self._read(fhdr - 28)
        block = 0
        for _ in range(total_chunks):
            ch = self._read(chdr)
            kind, _, count, total = struct.unpack('<HHII', ch[:12])
            body = total - chdr
            offset = block * blksz
            if kind == CHUNK_RAW:
                if body != count * blksz:
                    raise Error('sparse raw chunk size %d for %d blocks' % (body, count))
                left = body
                while left:
                    b = self._read(min(left, piece))
                    yield offset, b
                    offset += len(b)
                    left -= len(b)
            elif kind == CHUNK_FILL:
                if body != 4:
                    raise Error('sparse fill chunk with %d bytes' % body)
                pattern = self._read(4)
                left = count * blksz
                fill = pattern * (min(left, piece) // 4)
                while left:
                    n = min(left, len(fill))
                    yield offset, fill[:n]
                    offset += n
                    left -= n
            elif kind == CHUNK_DONT_CARE:
                self._read(body)
            elif kind == CHUNK_CRC32:
                self._read(body)
            else:
                raise Error('unknown sparse chunk type %#x' % kind)
            block += count
        if block != total_blks:
            raise Error('sparse chunks cover %d of %d blocks' % (block, total_blks))


# ---------------------------------------------------------------- LP (super)

LP_GEOMETRY_MAGIC = 0x616C4467
LP_HEADER_MAGIC = 0x414C5030
LP_RESERVED = 4096
LP_GEOMETRY_SIZE = 4096
LP_SECTOR = 512


def lp_partitions(read):
    """Parse the primary LP metadata; read(offset, size) reads the device.

    Returns {name: [(device offset, length), ...]} for the linear extents
    of every logical partition.
    """
    geo = read(LP_RESERVED, 52)
    magic, struct_size = struct.unpack_from('<II', geo, 0)
    if magic != LP_GEOMETRY_MAGIC:
        raise Error('no LP metadata geometry at %#x' % LP_RESERVED)
    metadata_max, slots, logical_block = struct.unpack_from('<III', geo, 40)
    base = LP_RESERVED + 2 * LP_GEOMETRY_SIZE
    hdr = read(base, 128)
    hmagic, major, minor, header_size = struct.unpack_from('<IHHI', hdr, 0)
    if hmagic != LP_HEADER_MAGIC:
        raise Error('no LP metadata header at %#x' % base)
    if major != 10:
        raise Error('LP metadata version %d.%d not supported' % (major, minor))
    tables_size, = struct.unpack_from('<I', hdr, 44)
    desc = struct.unpack_from('<' + 'III' * 4, hdr, 80)
    tables = read(base + header_size, tables_size)

    def table(i):
        off, num, size = desc[3 * i:3 * i + 3]
        return [tables[off + k * size: off + (k + 1) * size] for k in range(num)]

    parts = table(0)
    extents = table(1)
    out = {}
    for p in parts:
        name = p[:36].split(b'\0', 1)[0].decode('ascii', 'replace')
        _, first, count, _ = struct.unpack_from('<IIII', p, 36)
        runs = []
        for e in extents[first:first + count]:
            sectors, ttype, tdata, tsource = struct.unpack('<QIQI', e[:24])
            if ttype != 0 or tsource != 0:
                raise Error('%s: only linear extents on the super device are supported' % name)
            runs.append((tdata * LP_SECTOR, sectors * LP_SECTOR))
        out[name] = runs
    return out


def take_partition(blocks, name, dest):
    """Copy one logical partition out of a stream of (offset, data).

    The LP metadata sits at the start of the device, so it is parsed from
    the first stretches; then every stretch overlapping the partition's
    extents is written at the right place in dest. Returns the size.
    """
    head = bytearray()
    runs = None
    total = 0
    written = 0
    for offset, data in blocks:
        if runs is None:
            # Gather the metadata area (it is within the first 1 MiB).
            if offset > len(head):
                head += bytes(offset - len(head))
            head[offset:offset + len(data)] = data
            need = LP_RESERVED + 2 * LP_GEOMETRY_SIZE + 65536 * 2
            if len(head) < need:
                continue
            reader = lambda o, s: bytes(head[o:o + s]) if o + s <= len(head) else _short(o, s)
            parts = lp_partitions(reader)
            if name not in parts:
                raise Error('super image has no %s (has %s)' % (name, ', '.join(sorted(parts))))
            runs = []
            pos = 0
            for dev, length in parts[name]:
                runs.append((dev, length, pos))
                pos += length
            total = pos
            dest.truncate(total)
            data = bytes(head)
            offset = 0
        end = offset + len(data)
        for dev, length, pos in runs:
            lo = max(offset, dev)
            hi = min(end, dev + length)
            if lo < hi:
                dest.seek(pos + lo - dev)
                dest.write(data[lo - offset:hi - offset])
                written += hi - lo
    if runs is None:
        raise Error('image too small for LP metadata')
    return total


def _short(offset, size):
    raise Error('LP metadata reaches past what was read (%#x+%#x)' % (offset, size))


# ---------------------------------------------------------------- LZ4

def lz4_block(src, out_size):
    """Decompress one LZ4 block (no frame) into exactly out_size bytes."""
    dst = bytearray()
    i = 0
    n = len(src)
    while i < n:
        token = src[i]
        i += 1
        lit = token >> 4
        if lit == 15:
            while True:
                b = src[i]
                i += 1
                lit += b
                if b != 255:
                    break
        dst += src[i:i + lit]
        i += lit
        if len(dst) >= out_size or i >= n:
            break
        off = src[i] | (src[i + 1] << 8)
        i += 2
        if off == 0 or off > len(dst):
            raise Error('bad LZ4 match offset %d at output %d' % (off, len(dst)))
        ml = token & 15
        if ml == 15:
            while True:
                b = src[i]
                i += 1
                ml += b
                if b != 255:
                    break
        ml += 4
        start = len(dst) - off
        if off >= ml:
            dst += dst[start:start + ml]
        else:
            for k in range(ml):
                dst.append(dst[start + k])
        if len(dst) >= out_size:
            break
    if len(dst) < out_size:
        raise Error('LZ4 block gave %d of %d bytes' % (len(dst), out_size))
    return bytes(dst[:out_size])


# ---------------------------------------------------------------- EROFS

EROFS_MAGIC = 0xE0F5E1E2
EROFS_SB_OFFSET = 1024
INCOMPAT_LZ4_0PADDING = 0x1
INCOMPAT_KNOWN = INCOMPAT_LZ4_0PADDING
LAYOUT_PLAIN, LAYOUT_COMP_FULL, LAYOUT_INLINE, LAYOUT_COMP_COMPACT, LAYOUT_CHUNK = range(5)
LC_PLAIN, LC_HEAD1, LC_NONHEAD, LC_HEAD2 = range(4)
ADVISE_COMPACTED_2B = 0x1
ADVISE_BIG_PCLUSTER_1 = 0x2
ADVISE_UNSUPPORTED = 0x2 | 0x4 | 0x8 | 0x10 | 0x20
S_IFMT, S_IFDIR, S_IFREG, S_IFLNK = 0o170000, 0o040000, 0o100000, 0o120000


class Erofs:
    """Read-only EROFS reader for the layouts Android's vendor image uses.

    Plain, inline and LZ4-compressed (full or compact indexes, one block
    per physical cluster) files; directories; symlinks. Features this
    image does not use (big physical clusters, tail packing, fragments,
    deduplication, chunked files, other algorithms) are refused with an
    error, not guessed.
    """

    def __init__(self, f):
        self.f = f
        sb = self.read(EROFS_SB_OFFSET, 128)
        magic, = struct.unpack_from('<I', sb, 0)
        if magic != EROFS_MAGIC:
            raise Error('not an EROFS image')
        self.blkbits = sb[12]
        self.blksz = 1 << self.blkbits
        self.root_nid, = struct.unpack_from('<H', sb, 14)
        self.meta_blkaddr, = struct.unpack_from('<I', sb, 40)
        self.incompat, = struct.unpack_from('<I', sb, 80)
        if self.incompat & ~INCOMPAT_KNOWN:
            raise Error('EROFS features %#x not supported' % (self.incompat & ~INCOMPAT_KNOWN))
        if self.blksz != 4096:
            raise Error('EROFS block size %d not supported' % self.blksz)

    def read(self, offset, size):
        self.f.seek(offset)
        b = self.f.read(size)
        if len(b) != size:
            raise Error('EROFS read past the end (%#x+%#x)' % (offset, size))
        return b

    def inode(self, nid):
        pos = self.meta_blkaddr * self.blksz + nid * 32
        raw = self.read(pos, 64)
        fmt, xcount, mode = struct.unpack_from('<HHH', raw, 0)
        extended = fmt & 1
        layout = (fmt >> 1) & 7
        if extended:
            size, = struct.unpack_from('<Q', raw, 8)
            isize = 64
        else:
            size, = struct.unpack_from('<I', raw, 8)
            isize = 32
        u, = struct.unpack_from('<I', raw, 16)
        xsize = 0 if xcount == 0 else 12 + (xcount - 1) * 4
        return {'nid': nid, 'pos': pos, 'isize': isize, 'xsize': xsize,
                'mode': mode, 'size': size, 'layout': layout, 'u': u}

    def data(self, ino):
        layout = ino['layout']
        size = ino['size']
        if layout == LAYOUT_PLAIN:
            return self.read(ino['u'] * self.blksz, size) if size else b''
        if layout == LAYOUT_INLINE:
            full = size // self.blksz
            tail = size - full * self.blksz
            out = self.read(ino['u'] * self.blksz, full * self.blksz) if full else b''
            if tail:
                out += self.read(ino['pos'] + ino['isize'] + ino['xsize'], tail)
            return out
        if layout in (LAYOUT_COMP_FULL, LAYOUT_COMP_COMPACT):
            return self._compressed(ino)
        raise Error('EROFS data layout %d not supported (nid %d)' % (layout, ino['nid']))

    # Compressed files: one index per logical cluster (lcluster) says
    # whether a physical cluster (pcluster) starts in it and where.

    def _map_header(self, ino):
        end = ino['pos'] + ino['isize'] + ino['xsize']
        hpos = (end + 7) & ~7
        h = self.read(hpos, 8)
        advise, = struct.unpack_from('<H', h, 4)
        algo = h[6]
        cbits = h[7]
        if advise & ADVISE_UNSUPPORTED:
            raise Error('EROFS compression advice %#x not supported (nid %d)' % (advise, ino['nid']))
        if cbits & 0x7f:
            raise Error('EROFS logical clusters other than 4 KiB not supported (nid %d)' % ino['nid'])
        if algo & 0xf not in (0,) or (algo >> 4) not in (0,):
            raise Error('EROFS algorithms %#x not supported (nid %d)' % (algo, ino['nid']))
        return hpos, advise

    def _indexes(self, ino):
        """[(type, clusterofs, pblk or None, delta0)] per lcluster."""
        lbits = 12
        total = (ino['size'] + (1 << lbits) - 1) >> lbits
        hpos, advise = self._map_header(ino)
        out = []
        if ino['layout'] == LAYOUT_COMP_FULL:
            base = hpos + 8 + 8
            raw = self.read(base, total * 8)
            for k in range(total):
                adv, cofs, u = struct.unpack_from('<HHI', raw, k * 8)
                t = adv & 3
                if t == LC_NONHEAD:
                    out.append((t, 1 << lbits, None, u & 0xffff))
                else:
                    out.append((t, cofs, u, 0))
            return out
        ebase = hpos + 8
        initial = ((32 - ebase % 32) // 4) & 7
        c2b = 0
        if advise & ADVISE_COMPACTED_2B and initial < total:
            c2b = ((total - initial) // 16) * 16
        for lcn in range(total):
            pos = ebase
            shift = 2
            n = lcn
            if n >= initial:
                pos += initial * 4
                n -= initial
                if n < c2b:
                    shift = 1
                else:
                    pos += c2b * 2
                    n -= c2b
            pos += n << shift
            out.append(self._unpack_compact(pos, shift, lbits))
        return out

    def _unpack_compact(self, pos, shift, lbits):
        vcnt = 2 if shift == 2 else 16
        packsz = vcnt << shift
        pack_start = pos - pos % packsz
        pack = self.read(pack_start, packsz)
        encodebits = (packsz - 4) * 8 // vcnt
        i = (pos - pack_start) >> shift
        lobits = max(lbits, 12)

        def decode(k):
            bit = encodebits * k
            v = struct.unpack_from('<I', pack + b'\0\0\0\0', bit // 8)[0] >> (bit & 7)
            return v & ((1 << lobits) - 1), (v >> lobits) & 3

        lo, t = decode(i)
        if t == LC_NONHEAD:
            if lo & (1 << 11):
                raise Error('EROFS big physical clusters not supported')
            if i + 1 != vcnt:
                return (t, 1 << lbits, None, lo)
            lo2, t2 = decode(i - 1)
            d = 0 if t2 != LC_NONHEAD else (1 if lo2 & (1 << 11) else lo2)
            return (t, 1 << lbits, None, d + 1)
        nblk = 1
        k = i
        while k > 0:
            k -= 1
            l2, t2 = decode(k)
            if t2 == LC_NONHEAD:
                k -= l2
            if k >= 0:
                nblk += 1
        base, = struct.unpack_from('<I', pack, packsz - 4)
        return (t, lo, base + nblk, 0)

    def _compressed(self, ino):
        lbits = 12
        size = ino['size']
        idx = self._indexes(ino)
        heads = []
        for lcn, (t, cofs, pblk, _) in enumerate(idx):
            if t != LC_NONHEAD:
                start = (lcn << lbits) + cofs
                if start < size:
                    heads.append((start, t, pblk))
        if not heads or heads[0][0] != 0:
            raise Error('EROFS file without a head at offset 0 (nid %d)' % ino['nid'])
        out = bytearray()
        for k, (start, t, pblk) in enumerate(heads):
            end = heads[k + 1][0] if k + 1 < len(heads) else size
            length = end - start
            block = self.read(pblk * self.blksz, self.blksz)
            if t == LC_PLAIN:
                if length > self.blksz:
                    raise Error('EROFS plain cluster longer than a block (nid %d)' % ino['nid'])
                piece = block[:length]
            else:
                src = block
                if self.incompat & INCOMPAT_LZ4_0PADDING:
                    z = 0
                    while z < len(src) and src[z] == 0:
                        z += 1
                    src = src[z:]
                piece = lz4_block(src, length)
            if len(out) != start:
                raise Error('EROFS extents out of order (nid %d)' % ino['nid'])
            out += piece
        return bytes(out)

    def listdir(self, ino):
        if ino['mode'] & S_IFMT != S_IFDIR:
            raise Error('not a directory (nid %d)' % ino['nid'])
        data = self.data(ino)
        entries = {}
        for bstart in range(0, len(data), self.blksz):
            blk = data[bstart:bstart + self.blksz]
            first_nameoff, = struct.unpack_from('<H', blk, 8)
            count = first_nameoff // 12
            ents = [struct.unpack_from('<QHBB', blk, k * 12) for k in range(count)]
            for k, (nid, nameoff, ftype, _) in enumerate(ents):
                end = ents[k + 1][1] if k + 1 < count else len(blk)
                name = blk[nameoff:end]
                if k + 1 == count:
                    name = name.split(b'\0', 1)[0]
                entries[name.decode('utf-8', 'surrogateescape')] = nid
        return entries

    def lookup(self, path, follow=True, depth=0):
        if depth > 16:
            raise Error('too many symlinks at %s' % path)
        ino = self.inode(self.root_nid)
        parts = [p for p in path.split('/') if p]
        walked = []
        for k, part in enumerate(parts):
            names = self.listdir(ino)
            if part not in names:
                raise Error('%s: not in the vendor image' % '/'.join(walked + [part]))
            ino = self.inode(names[part])
            walked.append(part)
            if ino['mode'] & S_IFMT == S_IFLNK and (follow or k + 1 < len(parts)):
                target = self.data(ino).decode('utf-8')
                if target.startswith('/vendor/'):
                    base = target[len('/vendor/'):]
                elif target.startswith('/'):
                    raise Error('%s links outside the vendor image (%s)' % ('/'.join(walked), target))
                else:
                    base = '/'.join(walked[:-1] + [target])
                rest = '/'.join([base] + parts[k + 1:])
                return self.lookup(rest, follow, depth + 1)
        return ino

    def read_file(self, path):
        ino = self.lookup(path)
        if ino['mode'] & S_IFMT != S_IFREG:
            raise Error('%s is not a regular file' % path)
        return self.data(ino)


# ---------------------------------------------------------------- main

def load_pinned(path):
    with open(path) as f:
        pinned = json.load(f)
    for e in pinned['files']:
        if not all(k in e for k in ('path', 'as', 'sha256')):
            raise Error('pinned.json entry without path, as or sha256: %r' % e)
        if '..' in e['as'].split('/') or e['as'].startswith('/'):
            raise Error('pinned.json: unsafe destination %r' % e['as'])
    return pinned


def bsdtar_command():
    for name in ('bsdtar', 'tar'):
        exe = shutil.which(name)
        if not exe:
            continue
        try:
            v = subprocess.run([exe, '--version'], capture_output=True, text=True).stdout
        except OSError:
            continue
        if 'bsdtar' in v or 'libarchive' in v:
            return exe
    raise Error('bsdtar (libarchive) is needed to read the RAR: install libarchive-tools, '
                'or extract Firmware/super.img by other means and pass --super')


def vendor_from_stream(stream, tmpdir, digest):
    path = os.path.join(tmpdir, 'vendor_a.img')
    with open(path, 'w+b') as dest:
        size = take_partition(SparseStream(stream, digest).blocks(), 'vendor_a', dest)
    return path, size


def extract(args):
    pinned = load_pinned(args.pinned)
    tmp = tempfile.mkdtemp(prefix='stock-vcodec-', dir=args.tmp)
    source = {}
    try:
        if args.vendor_image:
            vendor = args.vendor_image
            source['vendor_image'] = os.path.basename(vendor)
        else:
            digest = hashlib.sha256()
            if args.super:
                with open(args.super, 'rb') as s:
                    vendor, size = vendor_from_stream(s, tmp, digest)
                source['super'] = os.path.basename(args.super)
            else:
                tar = bsdtar_command()
                member = pinned['source']['member']
                print('reading %s from %s' % (member, os.path.basename(args.rar)), flush=True)
                p = subprocess.Popen([tar, '-xOf', args.rar, member], stdout=subprocess.PIPE)
                try:
                    vendor, size = vendor_from_stream(p.stdout, tmp, digest)
                    # Drain the rest so the hash covers the whole super.img.
                    while True:
                        b = p.stdout.read(1 << 20)
                        if not b:
                            break
                        digest.update(b)
                finally:
                    p.stdout.close()
                    rc = p.wait()
                if rc:
                    raise Error('%s exited with %d' % (tar, rc))
                source['rar'] = os.path.basename(args.rar)
            if not args.vendor_image:
                # The hash covers the stream as far as it was read: the whole
                # file for --rar, up to the end of the sparse chunks for --super.
                source['super_sha256'] = digest.hexdigest()
                want = pinned['source'].get('super_sha256')
                if want and source['super_sha256'] != want:
                    print('note: super.img sha256 %s is not the pinned %s; the files are '
                          'still checked one by one' % (source['super_sha256'], want))
        written = []
        bad = []
        with open(vendor, 'rb') as f:
            fs = Erofs(f)
            for e in pinned['files']:
                data = fs.read_file(e['path'])
                h = hashlib.sha256(data).hexdigest()
                if h != e['sha256']:
                    bad.append((e['path'], h, e['sha256']))
                    continue
                written.append((e, data, h))
        if bad:
            for path, got, want in bad:
                print('MISMATCH %s: %s, pinned %s' % (path, got, want), file=sys.stderr)
            raise Error('%d file(s) did not match pinned.json; nothing written' % len(bad))
        if args.print_hashes:
            return written
        os.makedirs(args.out, exist_ok=True)
        manifest = {'pinned': pinned['source'].get('name'), 'source': source, 'files': []}
        for e, data, h in written:
            dest = os.path.join(args.out, *e['as'].split('/'))
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            with open(dest, 'wb') as out:
                out.write(data)
            manifest['files'].append({'as': e['as'], 'from': e['path'], 'size': len(data), 'sha256': h})
        with open(os.path.join(args.out, 'manifest.json'), 'w') as m:
            json.dump(manifest, m, indent=2)
            m.write('\n')
        print('%d files written to %s' % (len(written), args.out))
        return written
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument('--rar', help='the official firmware package (.rar)')
    src.add_argument('--super', help='Firmware/super.img (sparse or raw)')
    src.add_argument('--vendor-image', help='an already extracted vendor_a EROFS image')
    ap.add_argument('--out', help='destination directory')
    ap.add_argument('--pinned', default=PINNED, help='pinned list (default: pinned.json here)')
    ap.add_argument('--tmp', help='directory for the temporary vendor image')
    ap.add_argument('--print-hashes', action='store_true',
                    help='check and stop without writing anything')
    args = ap.parse_args(argv)
    if not args.out and not args.print_hashes:
        ap.error('--out is required')
    try:
        extract(args)
    except Error as e:
        print('stock-vcodec: %s' % e, file=sys.stderr)
        return 1
    return 0


if __name__ == '__main__':
    sys.exit(main())
