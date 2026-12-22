#!/usr/bin/env python3
"""Rings for checking tools/device-round/guard.ps1 against the decoder.

usage: guard-cases.py OUT RING [RING ...]

For each ring the host model wrote (ring.bin, guard.bin), every earlier
state of it: the ring as it was when its Next was n, for each n from 0 up
to Next (the entries after n taken out, Next set to n). Those cover a
clean ring, a BEGIN that did not come back, of a known build and not, GUARD
entries that refused or let a start go on, and refusals of the probation,
which are passed over. A ring whose newest verdict is a refusal also goes
on, from the newest state whose verdict is a refusal a GUARD entry
carries, with D-state entries (DSTATE is none of the sequences') until
the BEGIN the refusal carries has been overwritten, and each of those
states is a case too: the refusal outliving its BEGIN.

One more ring for every value a step can have, with nothing but a BEGIN
of it: which steps the guard goes by, and their names.

Each ring's last state and its refusals also go in with every entry's
writer made mtkvcu's (V): a record the guard does not read, for which
both print no line.

OUT.bin gets the rings one after the other (16384 bytes each) and
OUT.json the lines tools/mt6789-record.py prints for each under its header
("start guard: ..." and the lines under it). guard-check.ps1 reads both.

SPDX-License-Identifier: GPL-2.0
"""
import importlib.util
import json
import os
import struct
import sys

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
TOOL = os.path.join(HERE, "..", "..", "tools", "mt6789-record.py")
spec = importlib.util.spec_from_file_location("mt6789_record", TOOL)
rec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rec)


def at(data, n):
    """The ring as it was when Next was n."""
    b = bytearray(data)
    for i in range(rec.CAPACITY):
        o = rec.HEADER + i * rec.ENTRY
        if struct.unpack_from("<I", b, o)[0] > n:
            b[o:o + rec.ENTRY] = bytes(rec.ENTRY)
    struct.pack_into("<I", b, 12, n)
    return bytes(b)


DSTATE = 0x70
VCU = ord("V")


def one(data, step):
    """The ring with a BEGIN of step, maliwddm's, and nothing else."""
    b = bytearray(at(data, 0))
    struct.pack_into("<IBBHIIIIII", b, rec.HEADER, 1, ord("W"), 1, rec.BEGIN | step, 0x103, 0, 0, 0, 0, 0)
    struct.pack_into("<I", b, 12, 1)
    return bytes(b)


def as_vcu(data):
    """The ring with every entry written by mtkvcu."""
    b = bytearray(data)
    for i in range(rec.CAPACITY):
        o = rec.HEADER + i * rec.ENTRY
        if struct.unpack_from("<I", b, o)[0]:
            b[o + 4] = VCU
    return bytes(b)


def filled(data):
    """The ring with D-state entries after its last refusal, until the BEGIN is gone; or None."""
    r = rec.Ring(data)
    seq, by = r.guard()[2], r.guard()[4]
    if by is None:
        return None
    b = bytearray(data)
    nxt = r.next
    last = r.entries[-1]
    while seq >= nxt - rec.CAPACITY + 1:
        nxt += 1
        struct.pack_into("<IBBHIIIIII", b, rec.HEADER + (nxt - 1) % rec.CAPACITY * rec.ENTRY,
                         nxt, last["writer"], last["session"], DSTATE, 0, last["time"], 0, 0, 0, 0)
    struct.pack_into("<I", b, 12, nxt)
    return bytes(b), r.next + 1


def main():
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    out, rings = sys.argv[1], sys.argv[2:]
    blobs, expected = [], []
    kinds = {"refuses": 0, "carried": 0, "gone": 0, "of a known build": 0, "goes on": 0, "empty": 0, "mtkvcu's": 0,
             "past the probation's refusal": 0}
    sources = []
    vcu = []
    for path in rings:
        data = open(path, "rb").read()
        sources.append((os.path.basename(path), data, 0))
        nxt = struct.unpack_from("<I", data, 12)[0]
        carried = [n for n in range(nxt + 1) if rec.Ring(at(data, n)).guard()[4] is not None]
        f = filled(at(data, carried[-1])) if carried else None
        if f:
            sources.append((os.path.basename(path) + " with D-states after", f[0], f[1]))
        for n in sorted({nxt} | set(carried[-3:])):
            vcu.append((os.path.basename(path) + " as mtkvcu's", n, as_vcu(at(data, n))))
    cases = []
    for name, data, start in sources:
        nxt = struct.unpack_from("<I", data, 12)[0]
        cases += [(name, n, at(data, n)) for n in range(start, nxt + 1)]
    cases += [("a BEGIN of step 0x%02X" % step, 1, one(data, step)) for step in range(0x100)]
    for name, n, ring in cases + vcu:
        r = rec.Ring(ring)
        lines = rec.guard_lines(r)
        guards = [e for e in r.entries if e["step"] == rec.GUARD]
        if lines and guards and rec.failed(guards[-1]["status"]) and guards[-1]["v"][3] == rec.GUARD_PROBATION:
            kinds["past the probation's refusal"] += 1
        blobs.append(ring)
        expected.append({"ring": name, "next": n, "lines": lines})
        if not lines:
            kinds["mtkvcu's"] += 1
            continue
        first = lines[0]
        if "REFUSES" in first:
            kinds["refuses"] += 1
            if len(lines) > 1 and "carried by" in lines[1]:
                kinds["carried"] += 1
                if "no longer in the ring" in lines[1]:
                    kinds["gone"] += 1
            kinds["of a known build"] += any("it hung maliwddm build" in x for x in lines)
        elif "no step of the sequences" in first:
            kinds["empty"] += 1
        else:
            kinds["goes on"] += 1
    with open(out + ".bin", "wb") as f:
        f.write(b"".join(blobs))
    with open(out + ".json", "w") as f:
        json.dump(expected, f, indent=0)
    print("%d rings from %s, and as mtkvcu's: %s" % (len(blobs), ", ".join(n for n, _, _ in sources),
                                    ", ".join("%s %d" % kv for kv in kinds.items())))
    # Every kind of verdict has to be there for the check to mean something.
    missing = [k for k, v in kinds.items() if not v]
    if missing:
        sys.exit("no ring gives: " + ", ".join(missing))


if __name__ == "__main__":
    main()
