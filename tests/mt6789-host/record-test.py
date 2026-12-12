#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""tools/mt6789-record.py against the ring mt6789-host --record wrote.

  record-test.py RING [GUARD [DVFS]]       the checks below
  record-test.py RING [GUARD] --forms DIR  keep the reg export and reg
                                           query forms of the ring it
                                           writes, in DIR

Checks: every step in drivers/common/mt6789.h and maligpu.h has its
name in the decoder; the ring reads back as test.c TestRecordFile made it
(wrapped, four starts, a failed MFG2 with its unwind, maliwddm's display
entries, a start that ends at a BEGIN) and the decoder's start guard
refuses on it as MtGuardScan does; a reg export (UTF-16, wrapped hex) and
reg query output of the same bytes decode to the same text; a value of
another size or layout is refused. GUARD, from TestGuardFile: the two
refused starts, the start on the override, and the decoder's verdict on
the ring as it stood after each. DVFS, from TestDvfsFile: the operating
point's entries in the order the start wrote them, decoded, none of them a
step the guard scans; the decoder's table is drivers/common/mt6789_calc.c's.
"""
import importlib.util
import os
import re
import struct
import subprocess
import sys

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "tools", "mt6789-record.py")

spec = importlib.util.spec_from_file_location("mt6789_record", TOOL)
rec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rec)

fails = 0
checks = 0


def check(cond, what):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print("FAIL: " + what)


def reg_export(data, key):
    """As reg export writes it: UTF-16 LE with a BOM, CRLF, hex wrapped."""
    head = '"%s"=hex:' % rec.VALUE
    out, line = [], head
    hexes = ["%02x" % b for b in data]
    for i, x in enumerate(hexes):
        piece = x + ("," if i + 1 < len(hexes) else "")
        if len(line) + len(piece) > 77 and i + 1 < len(hexes):
            out.append(line + "\\")
            line = "  "
        line += piece
    out.append(line)
    text = "Windows Registry Editor Version 5.00\r\n\r\n[%s]\r\n%s\r\n\r\n" % (key, "\r\n".join(out))
    return b"\xff\xfe" + text.encode("utf-16-le")


def reg_query(data, key):
    return ("\r\n%s\r\n    %s    REG_BINARY    %s\r\n\r\n" % (key, rec.VALUE, data.hex().upper())).encode("ascii")


def run(path, *extra):
    p = subprocess.run([sys.executable, TOOL, path] + list(extra), capture_output=True, text=True)
    return p.returncode, p.stdout


def body(text):
    """The decoded text without the line naming where it came from."""
    return "\n".join(l for l in text.splitlines() if not l.startswith("record from "))


def cut(data, seq):
    """The ring as it stood with entry seq the newest: later slots empty."""
    b = bytearray(data)
    nxt = struct.unpack_from("<I", b, 12)[0]
    for s in range(seq + 1, nxt + 1):
        off = rec.HEADER + (s - 1) % rec.CAPACITY * rec.ENTRY
        b[off:off + rec.ENTRY] = bytes(rec.ENTRY)
    struct.pack_into("<I", b, 12, seq)
    return bytes(b)


def guard_checks(path, ring_next):
    """GUARD: boots 5 and 6 refused on boot 4's GPU_ID, boot 7 on the override;
    boots 8 to 10 on a probation of 3, the third refused by it."""
    data = open(path, "rb").read()
    r = rec.Ring(data)
    hung = ring_next
    runs = r.starts()
    check(len(runs) >= 6, "guard: %d starts" % len(runs))
    if len(runs) < 6:
        return
    w5, k6, w7, w8, w9, w10 = runs[-6:]
    check([e["step"] for e in w5] == [0x01, rec.GUARD, 0x71] and [e["step"] for e in k6] == [0x01, rec.GUARD, 0x71],
          "guard: boots 5 and 6 are START, GUARD, STOP")
    for e in (w5[1], k6[1]):
        check(e["status"] == 0xC0000483 and e["v"] == (0x50, hung, ord("K") | 4 << 8, 1),
              "guard: refusal seq %d: status 0x%08X V %s" % (e["seq"], e["status"], e["v"]))
    check(w7[1]["step"] == rec.GUARD and w7[1]["status"] == 0 and w7[1]["v"] == (0x50, hung, ord("K") | 4 << 8, 2),
          "guard: boot 7 on the override")
    check(w7[-1]["step"] == 0x0F, "guard: boot 7 started")
    # The probation: each start counted right after START, before its
    # GUARD entry; the third refused with verdict 5, nothing hung.
    for n, run_ in ((1, w8), (2, w9), (3, w10)):
        check([e["step"] for e in run_[:3]] == [0x01, rec.PROBATION, rec.GUARD] and
              run_[1]["status"] == 0 and run_[1]["v"][:2] == (n, 3),
              "probation: start %d of 3 counted: %s" % (n, [(hex(e["step"]), e["v"]) for e in run_[:3]]))
    for run_ in (w8, w9):
        check(run_[2]["status"] == 0 and run_[2]["v"][3] == 0 and run_[-1]["step"] == 0x0F,
              "probation: boot of session %d up" % run_[0]["session"])
    ready = [e for e in w9 if e["step"] == 0x57]
    check([e["step"] for e in w10] == [0x01, rec.PROBATION, rec.GUARD, 0x71] and
          w10[2]["status"] == 0xC0000483 and ready and w10[2]["v"] == (0x57, ready[-1]["seq"], ord("W") | w9[0]["session"] << 8, 5),
          "probation: the third start refused: %s" % (w10[2]["v"],))
    # As the next start's guard sees it now: the refusal of the probation
    # is passed over, and the GPU came up at the boot before it.
    gr = r.guard()
    check(not gr[0] and gr[1] == 0x57 and ready and gr[2] == ready[-1]["seq"] and gr[4] is None,
          "guard: goes on after the probation's refusal: %s" % (gr[:4],))
    # As boot 6 and boot 7 saw it: refused, carried by the GUARD entries.
    for before, by in ((w5[-1]["seq"], w5[1]["seq"]), (k6[-1]["seq"], k6[1]["seq"])):
        gr = rec.Ring(cut(data, before)).guard()
        check(gr[:4] == (True, 0x50, hung, ord("K") | 4 << 8) and gr[4] is not None and gr[4]["seq"] == by,
              "guard: cut at %d: %s" % (before, gr[:4]))
    code, out = run(path)
    check(code == 0, "exit %d on the guard ring" % code)
    for want in ("start guard: the next start goes on (the newest step of the sequences, seq %d GPU_READY, came back)"
                 % (ready[-1]["seq"] if ready else 0),
                 "REFUSED BY THE START GUARD: GPU_ID at seq %d did not come back; the GPU was not powered" % hung,
                 "started on the override: the guard had GPU_ID at seq %d" % hung,
                 "0x72 GUARD        STATUS_DEVICE_HARDWARE_ERROR",
                 "verdict 1 (refused: a step hung); hung at 0x50 GPU_ID; its seq %d; by malikm, session byte 4" % hung,
                 "verdict 2 (one try: the override was 1 and is deleted); hung at 0x50 GPU_ID",
                 "verdict 0 (go: nothing hung); last came back from 0x3F OFF_DONE",
                 "0x73 PROBATION    STATUS_SUCCESS",
                 "start 3 of 3",
                 "verdict 5 (refused by the probation: its starts are used up, or the count could not be written); "
                 "last came back from 0x57 GPU_READY",
                 "on probation: start 1 of 3",
                 "on probation: start 3 of 3",
                 "REFUSED BY THE PROBATION: start 3 of 3; nothing hung, the GPU was not powered"):
        check(want in out, "guard ring: not in the output: " + want)
    check(out.count("REFUSED BY THE PROBATION") == 1 and out.count("REFUSED BY THE START GUARD") == 2,
          "guard ring: refusals in the summaries")
    cpath = path + ".cut"
    open(cpath, "wb").write(cut(data, k6[-1]["seq"]))
    code, out = run(cpath, "--summary")
    os.remove(cpath)
    check(code == 0 and "THE NEXT START REFUSES: seq %d GPU_ID by malikm, session byte 4" % hung in out and
          "carried by the GUARD entry seq %d" % k6[1]["seq"] in out, "guard: the refusal carried, as printed")


def dvfs_checks(path):
    # The decoder's rows are MtOpp's.
    calc = open(os.path.join(ROOT, "drivers", "common", "mt6789_calc.c")).read()
    table = calc[calc.index("const MT_OPP MtOpp[MT_OPP_COUNT]"):]
    table = table[:table.index("};")]
    rows = [tuple(int(x) for x in m) for m in re.findall(r"\{\s*(\d+),\s*(\d+),\s*(\d+),\s*(\d+)\s*\}", table)]
    check(len(rows) == 45 and [r_[0] for r_ in rows] == rec.OPP_KHZ and [r_[1] for r_ in rows] == rec.OPP_VGPU,
          "the decoder's table is not MtOpp (%d rows)" % len(rows))
    for s in range(0xD0, 0xE0):
        check(not rec.in_sequence(s), "step 0x%02X is in the guard's sequences" % s)

    r = rec.Ring(open(path, "rb").read())
    runs = r.starts()
    check(len(runs) == 1 and runs[0][0]["step"] == 0x01 and runs[0][-1]["step"] == 0x71, "dvfs: one start, START to STOP")
    es = [e for e in r.entries if 0xD0 <= e["step"] <= 0xDF]
    want = [0xD0] + [0xD1] * 6 + [0xD3] + [0xD1] * 4 + [0xD4, 0xD1, 0xD2, 0xD5]
    check([e["step"] for e in es] == want, "dvfs: entries %s" % [hex(e["step"]) for e in es])
    check(not any(e["step"] & rec.BEGIN for e in r.entries if 0xD0 <= e["step"] & 0xFF <= 0xDF), "dvfs: a BEGIN")
    if len(es) == len(want):
        check(es[0]["v"] == (1 | 1 << 8 | 3 << 16, 7, 1 | 1 << 8 | 0xFF << 24, 0), "dvfs: DVFS_START %s" % (es[0]["v"],))
        check(es[1]["v"][0] & 0xFFFF == 44 | 41 << 8 and es[1]["v"][1] == 0x0211F627, "dvfs: the first change")
        bad = es[13]
        check(bad["status"] == 0xC0000483 and bad["v"][0] >> 24 == 5 and (bad["v"][2] >> 16) & 0xFF == 29 and
              bad["v"][2] >> 24 == 32, "dvfs: the failed change, rails at 29 and clock at 32")
        check(es[14]["status"] == 0xC00000BB and es[14]["v"][3] == 1, "dvfs: refused after it")
    check(not r.guard()[0] and r.guard()[1] == 0x3F, "dvfs: the guard goes on (%s)" % (r.guard()[:2],))
    code, out = run(path)
    for want_ in ("0xD0 DVFS_START", "asked 1 (on); running 1 (on); hop yes, table valid; top row 7 (1003 MHz, "
                  "856.25 mV); from the devinfo segment 0x01 (MT6789)\n",
                  "from row 44 (390 MHz, 675.00 mV); to row 41 (467 MHz, 681.25 mV); rail steps 1; MFGPLL_CON1 "
                  "0x0211F627 (posdiv 4, PCW 0x11F627, 467.0 MHz)",
                  "50%; ceiling row 29 (733 MHz, 718.75 mV); was row 7 (1003 MHz, 856.25 mV); budget 444 mW",
                  "changes 10; fastest row 26, slowest row 44; now row 32 (700 MHz, 700.00 mV); ceiling row 29; "
                  "mean load 75% over 10 samples; DVFS 1 (on); over 61.0 s",
                  "failed in rate (MFGPLL not at the new rate after the hop)",
                  "rails at row 29 (733 MHz, 718.75 mV); clock at row 32 (700 MHz, 700.00 mV)",
                  "GPU on, an earlier change failed, hop yes; refusal 1 of this start",
                  "changes 10; refused 1; failed 1; at row 32 (700 MHz, 700.00 mV); ceiling row 29; DVFS 0 (off); "
                  "changes not recorded one by one 0",
                  "failed: seq 48 OPP STATUS_DEVICE_HARDWARE_ERROR", "ends at STOP"):
        check(code == 0 and want_ in out, "dvfs ring: not in the output: " + want_)


def main():
    power = rec.fields(dict(step=0x95, writer=0, v=[3, 0, 2, 2 | (1 << 8)]))
    check(power[:4] == ["adapter D0", "action 0", "adapter D0", "child off"], "child still off on adapter D0")
    timing = rec.fields(dict(step=0x96, writer=0, v=[32, 0, 1400, 1400]))
    check(timing[-1] == "VACT_NL saved 1400 read 1400", "panel timing readback")
    args = sys.argv[1:]
    forms = None
    if "--forms" in args:
        i = args.index("--forms")
        forms = args[i + 1]
        del args[i:i + 2]
    ring_path = args[0]
    guard_path = args[1] if len(args) > 1 else None
    dvfs_path = args[2] if len(args) > 2 else None
    data = open(ring_path, "rb").read()

    # The decoder knows every step the drivers write.
    hdr = open(os.path.join(ROOT, "drivers", "common", "mt6789.h")).read()
    hdr += open(os.path.join(ROOT, "drivers", "common", "maligpu.h")).read()
    steps = {}
    for name, val in re.findall(r"#define\s+(?:MT|MK)_STEP_(\w+)\s+\(?0x([0-9A-Fa-f]+)u", hdr):
        if name != "BEGIN":
            steps[name] = int(val, 16)
    for n in range(4):
        steps["MFG_ON(%d)" % n] = 0x23 + n
        steps["MFG_OFF(%d)" % n] = 0x34 + n
    check(len(steps) > 50, "only %d steps found in the headers" % len(steps))
    for name, val in steps.items():
        if name in ("MFG_ON", "MFG_OFF"):
            continue
        check(rec.step_name(val) == name, "step 0x%02X: the headers say %s, the decoder %s" % (
            val, name, rec.step_name(val)))
    check(rec.BEGIN == 0x8000 and "BEGIN" in re.findall(r"#define\s+MT_STEP_(BEGIN)\s+0x8000u", hdr),
          "BEGIN is 0x8000")

    # maliwddm's scan-out and colour entries (scanout_mt6789.c,
    # color_mt6789.c), as the drivers lay out their four values.
    def text(step, v, status=0):
        return "; ".join(rec.fields({"step": step, "v": v, "writer": ord("W"), "status": status}))
    for step, v, want in (
            (0xA0, [0x7FF, 0x10004, 428, 333], ["OVL0 OVL0_2L RDMA0 DSI0 MMSYS", "DITHER0", "GSIV 333 1",
                                                "last vector 333"]),
            (0xA1, [0 | 1 << 4 | 0x2 << 8, 0x400001, 0x2000, 8960], ["OVL0 layer 1, SRC_CON 0x2", "L_PITCH or L1_ADDR"]),
            (0xA2, [0, 1, 0x1, 0x22 | 1386 << 16], ["why 0 (none)", "eng_act", "wait_SOF", "last row 1386"]),
            (0xA2, [8, 1, 0, 0], ["why 8 (DSI0 in command mode)"]),
            (0xA3, [3, 12546048, 0x81000000, 0x83000000], ["back buffers 3"]),
            (0xA4, [2, 17, 1 | 0x7FF << 8, 1670 | 1400 << 16], ["mode 2a (blank)", "no GSIV 333", "ScanOut 1",
                                                                 "lines 1670, active 1400"]),
            (0xA5, [60028, 123, 40, 0 | 7 << 16], ["60.028 Hz", "12.3 us", "relearned 0, skipped 7"]),
            (0xA6, [2, 3, 0x10, 60028], ["2b", "frame done 3", "60.028 Hz"]),
            (0xA6, [3, 0, 0x10, 30], ["never arrived", "probe ticks 30"]),
            (0xA7, [13, 2, 100, 200], ["a flip waited 2 s", "from 2a (blank)"]),
            (0xA8, [90, 2, 1400 << 16 | 2240, 90], ["turned 90", "copied turned", "primary 1400x2240"]),
            (0xA9, [1, 3, 1, 0], ["D0", "mode 2b (frame done)"]),
            (0xAA, [10, 20, 3 | 1 << 16, 4 | 5 << 16], ["deferred 3, late 1", "in place 4, stale 5"]),
            (0xAB, [1 | 1 << 8 | 0 << 16 | 1 << 24, 0, 1 | 2 | 0 << 8, 0x7FF],
             ["RDMA0_SOUT 1 DITHER0_MOUT 1 RDMA0_SEL_IN 0 DSI0_SEL_IN 1", "in path 1, usable"]),
            (0xAB, [0, 0x200, 3 << 8, 0x7FF], ["in path 0, not in the path"]),
            (0xAC, [0x406 | 1 << 31, 2240 << 16 | 1400, 0x1, 0x2 | 1 << 31],
             ["CCORR0 EN 1 CFG 0x406", "GAMMA0 EN 0 CFG 0x1", "DITHER0 EN 1 CFG 0x2"]),
            (0xAD, [0x80, 0x1, 0x1, 0x20200001], ["COLOR0 CFG_MAIN 0x00000080", "DITHER0 REG15 0x20200001"]),
            (0xAE, [2 | 1 << 8 | 1 << 16 | 1 << 17, 2048 | 1700 << 16, 1270, 1],
             ["RGB256x3x16, gains, in blank 1, DITHER set 1", "R 2048 G 1700 of 2048", "B 1270 of 2048"]),
            (0xAF, [1, 1, 0, 0], ["no lease: stopped at the owner's interface", "0 interfaces found"]),
            (0xAF, [1, 4, 1, 2 | 80 << 16], ["stopped at the interface's size", "interface version 2, 80 bytes"]),
            (0xAF, [1, 5, 1, 1 | 88 << 16], ["no lease: stopped at Acquire", "1 interfaces found"]),
            (0xAF, [2, 1, 0x40000000, 0x3000000], ["window refused: too small", "size 0x03000000"]),
            (0xAF, [4, 0x40000000, 0x8000000, 10 | 3 << 8], ["ports translate", "10 slots, 3 back buffers"]),
            (0xAF, [5, 3, 1, 0], ["Ports failed", "to translation", "ports now bypass"]),
            (0xAF, [6, 2, 0x40C00000, 0], ["faults 2", "last IO address 0x40C00000"]),
            (0xAF, [7, 21, 1, 0], ["why 21 (IOMMU fault)", "after a fault", "at a fallback"]),
            (0xAF, [9, 12, 9 | 1 << 16, 2 | 5 << 16], ["emptied 9, kept 1", "no slot 2, flips refused 5"]),
            (0xAF, [7, 0, 0, 2], ["ports bypass again", "the owner going"]),
            (0xAF, [7, 0, 0, 3], ["a late bind undone"]),
            (0xAF, [12, 1, 1, 1], ["the owner's interface arrived", "was waiting", "arrivals 1", "bind queued"]),
            (0xAF, [12, 4, 2, 0], ["was bound", "nothing queued"]),
            (0xAF, [13, 0x10000000, 0x8000000, 10 | 3 << 8 | 2 << 16],
             ["bound late", "window 0x10000000", "10 slots, 3 back buffers, 2 primaries in place"]),
            (0xAF, [14, 1, 4, 1], ["the owner's query-remove", "was bound", "lease handed back"]),
            (0xAF, [14, 2, 1, 0], ["removal complete", "was waiting", "no lease held"]),
            (0xAF, [14, 3, 1, 0], ["removal cancelled", "binds again"]),
            (0xAF, [15, 2, 0, 0], ["arrived out of D0", "deferred 2"]),
            (0xAF, [16, 1, 0, 0], ["not registered: the owner's removal"]),
            (0xB0, [0, 1, 1, 1], ["direct flip offered", "independent flip offered", "DirectFlip 1"]),
            (0xB0, [0, 0, 0, 0], ["direct flip not offered", "independent flip not offered"]),
            (0xB0, [1 | 1 << 8 | 3 << 16, 32, 2240 | 1400 << 16, 8960],
             ["a flip not shown: not 32-bit pixels in the framebuffer's byte order", "refusals 3",
              "format 32 (A8B8G8R8)", "2240x1400, pitch 8960"]),
            (0xB0, [1 | 4 << 8 | 1 << 16, 21, 2240 | 1400 << 16, 8960], ["rows past the allocation"]),
            (0xB0, [2, 5, 0, 0], ["at the stop: flips not shown 5"]),
            (0xA7, [22, 2, 0, 0], ["why 22 (IO address not entered)"])):
        got = text(step, v)
        for w_ in want:
            check(w_ in got, "step 0x%02X: %r not in %r" % (step, w_, got))

    # The ring as TestRecordFile made it.
    r = rec.Ring(data)
    check(r.next == 699 and r.session == 4, "Next %d, Session %d" % (r.next, r.session))
    check(len(r.entries) == 511 and r.lost == 188 and r.entries[0]["seq"] == 189 and r.entries[-1]["seq"] == 699,
          "kept %d, lost %d" % (len(r.entries), r.lost))
    check(not r.misplaced and r.writing == 0, "misplaced or half-written entries")
    runs = r.starts()
    check(len(runs) == 4, "%d starts" % len(runs))
    if len(runs) == 4:
        w, k1, w2, k2 = runs
        check({e["writer"] for e in w} == {ord("W")} and w[0]["step"] != 0x01, "start 1: maliwddm, wrapped")
        check(sum(1 for e in w if e["step"] == 0x2F) == 5, "start 1: five ON_DONE kept")
        check(w2[0]["step"] == 0x01 and w2[-1]["step"] == 0x08 and w2[0]["v"][0] == 14, "start 3: maliwddm build 14")
        check(k1[0]["step"] == 0x01 and k1[-1]["step"] == 0x71, "start 2: START to STOP")
        bad = [e for e in k1 if rec.failed(e["status"]) and not e["step"] & rec.BEGIN]
        check([rec.step_name(e["step"]) for e in bad] == ["MFG_ON(2)", "SPM_LEAVE"],
              "start 2 failures: %s" % [rec.step_name(e["step"]) for e in bad])
        unwind = [e for e in k1 if e["step"] == 0x40]
        check(len(unwind) == 1 and unwind[0]["v"][0] == 0x25 and unwind[0]["status"] == 0, "start 2: UNWIND")
        check(k2[-1]["step"] == 0x8050 and k2[-1]["seq"] == 699, "start 4 ends at BEGIN GPU_ID")
        for run_ in (k1, w2, k2):
            check(run_[1]["step"] == rec.GUARD and run_[1]["status"] == 0 and run_[1]["v"][3] == 0,
                  "start %d: GUARD going on after START" % run_[0]["session"])
        on = [e for e in w if e["step"] == 0x2F][0]
        check(on["v"][3] == 390000000 and on["v"][0] & 0x3C == 0x3C, "ON_DONE: 390 MHz, MFG0 to MFG3")
    check(r.guard()[:4] == (True, 0x50, 699, ord("K") | 4 << 8), "the decoder's guard: %s" % (r.guard()[:4],))

    # The printed text, from the raw value.
    code, raw_out = run(ring_path)
    check(code == 0, "exit %d on the raw value" % code)
    for want in ("699 entries written since the ring was made (Next), 4 starts (Session); 511 kept, "
                 "the 188 oldest overwritten",
                 "start guard: THE NEXT START REFUSES: seq 699 GPU_ID by malikm, session byte 4 did not come back",
                 "Mt6789GuardOverride = 1 (REG_DWORD) under the driver's service Parameters key",
                 "its beginning is not kept",
                 "failed: seq 529 MFG_ON(2) STATUS_IO_TIMEOUT",
                 "ENDS AT A BEGIN: seq 699 GPU_ID did not come back (the newest entry",
                 "read 0x90930010 (product 0x9093: arch 9.0.9, r0p1, status 0); expected 0x9093",
                 "PWR_STATUS 0x0000003F (MFG0+MFG1+MFG2+MFG3)",
                 "CON1 0x020F0000 (posdiv 4, PCW 0x0F0000, 390.0 MHz)",
                 "vgpu before 0x000001B0 (sel 48, 800.00 mV); after 0x0000019C (sel 28, 675.00 mV)",
                 "from 4 (D3); to 1 (D0); GPU up 0; GPU powered 0",
                 "from 5 (D3Final); to 1 (D0)",
                 "width 2240; height 1400; pitch 8960; reported 20 (R8G8B8)",
                 "framebuffer 0x7E000000; used 22 (X8R8G8B8); target 0",
                 "2240x1400; pitch 8960; base 0x7E000000",
                 "differs: 0x00000000 (none); region 0xC00000 bytes; ready 1, revision 1, format 1",
                 "slot 1; bits 0x00000002 (done); JS_STATUS 0x00000001 (DONE); MMU fault 0 (none)",
                 "jobs done 96; jobs failed 0; GPU resets 0",
                 "maliwddm build 14",
                 "CNTFRQ_EL0 13000000 Hz (13.0 MHz); over the window GPU_TIMESTAMP 26004 ticks, CNTVCT 26001: "
                 "the timestamp at 13001499 Hz (13.0 MHz); across a gap with the counter stopped +3 ticks "
                 "against the timer",
                 "GPU_TIMESTAMP - CNTVCT 4294967360 ticks; QueryPerformanceFrequency 13000000 Hz (13.0 MHz); "
                 "the gap 26010 CNTVCT ticks"):
        check(want in raw_out, "not in the output: " + want)
    code, summ = run(ring_path, "--summary")
    check(code == 0 and "   seq      time" not in summ and "ENDS AT A BEGIN" in summ, "--summary")
    code, last = run(ring_path, "--last", "1")
    check(code == 0 and "start (session byte 3)" not in last and "start (session byte 4)" in last, "--last 1")

    # The same bytes as reg export and reg query give them.
    key = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\ACPI\HANA678E\0\Device Parameters"
    tmp = forms or os.path.join(HERE, "record-forms")
    os.makedirs(tmp, exist_ok=True)
    exp = os.path.join(tmp, "record.reg")
    qry = os.path.join(tmp, "record-query.txt")
    open(exp, "wb").write(reg_export(data, key))
    open(qry, "wb").write(reg_query(data, key))
    found = rec.from_reg_export(rec.text_of(open(exp, "rb").read()))
    check(len(found) == 1 and found[0][0] == key and found[0][1] == data, "reg export does not read back")
    found = rec.from_reg_query(rec.text_of(open(qry, "rb").read()))
    check(len(found) == 1 and found[0][1] == data, "reg query does not read back")
    for path in (exp, qry):
        code, out = run(path)
        check(code == 0 and body(out) == body(raw_out), "%s decodes differently" % os.path.basename(path))

    # Values that are not this record.
    bad = os.path.join(tmp, "bad.bin")
    open(bad, "wb").write(data[:-32])
    code, out = run(bad)
    check(code == 1 and "not 16384" in out, "a short value was taken (%d)" % code)
    open(bad, "wb").write(b"T7RG" + data[4:6] + b"\x02\x00" + data[8:])
    code, out = run(bad)
    check(code == 1, "a value with another header size was taken")
    os.remove(bad)
    if not forms:
        for path in (exp, qry):
            os.remove(path)
        os.rmdir(tmp)

    if guard_path:
        guard_checks(guard_path, r.next)
    if dvfs_path:
        dvfs_checks(dvfs_path)

    print("record-test: %d checks, %d failed -> %s" % (checks, fails, "FAIL" if fails else "PASS"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
