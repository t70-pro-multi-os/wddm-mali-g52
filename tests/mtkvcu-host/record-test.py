#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""tools/mt6789-record.py on mtkvcu's record (docs/MT6789-VIDEO.md section 5).

Checks: every step, IOMMU event, lease event, decode event and devinfo
kind mtkvcu defines has the decoder's name, and VCU_START's range bits are mtkvcu's
ranges; a ring written the way RecOpen and RecWrite write it (two starts:
one that serves LK's devinfo, takes the IOMMU, serves the display,
refuses a decoder and stops, one without DVIN that finds a table in use, refuses a
register and ends without a stop) decodes to the values written; a reg export of
VCU0's key decodes to the same text; an offline hive is searched under
both GPU0's and VCU0's keys (regipy stood in for by a stub).
"""
import importlib.util
import os
import re
import struct
import subprocess
import sys
import tempfile
import types

sys.dont_write_bytecode = True

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.normpath(os.path.join(HERE, "..", ".."))
TOOL = os.path.join(ROOT, "tools", "mt6789-record.py")
DRIVER = os.path.join(ROOT, "drivers", "mtkvcu", "mtkvcu.c")

spec = importlib.util.spec_from_file_location("mt6789_record", TOOL)
rec = importlib.util.module_from_spec(spec)
spec.loader.exec_module(rec)

STATUS_SUCCESS = 0
STATUS_DEVICE_BUSY = 0x80000011
STATUS_NOT_FOUND = 0xC0000225
STATUS_OBJECT_NAME_NOT_FOUND = 0xC0000034
STATUS_DEVICE_NOT_READY = 0xC00000A3
STATUS_ACCESS_DENIED = 0xC0000022
STATUS_DEVICE_HARDWARE_ERROR = 0xC0000483
VCU_KEY = r"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Enum\ACPI\HANA67C8\0\Device Parameters"

fails = 0
checks = 0


def check(cond, what):
    global fails, checks
    checks += 1
    if not cond:
        fails += 1
        print("FAIL: " + what)


def enum_values(src, prefix):
    return {n: int(v, 0) for n, v in re.findall(r"\b(%s\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+)\s*[,}]" % prefix, src)}


class Writer:
    """mtkvcu.c RecOpen and RecWrite, in Python."""

    def __init__(self):
        self.data = bytearray(rec.BYTES)
        struct.pack_into("<IHHHHII", self.data, 0, rec.MAGIC, 1, 32, 32, rec.CAPACITY, 0, 0)
        self.t = 5000

    def open(self):
        nxt, sess = struct.unpack_from("<II", self.data, 12)
        struct.pack_into("<I", self.data, 16, sess + 1)

    def write(self, step, status, v0=0, v1=0, v2=0, v3=0):
        nxt, sess = struct.unpack_from("<II", self.data, 12)
        nxt += 1
        struct.pack_into("<I", self.data, 12, nxt)
        self.t += 7
        struct.pack_into("<IBBHIIIIII", self.data, rec.HEADER + ((nxt - 1) % rec.CAPACITY) * rec.ENTRY,
                         nxt, ord("V"), sess & 0xFF, step, status, self.t, v0, v1, v2, v3)


def ring(steps, io, lease, kinds, dec):
    w = Writer()
    # A start that takes the IOMMU (case A), leases the display a window
    # and stops.
    w.open()
    w.write(steps["VCU_START"], STATUS_SUCCESS, 0x7FF, 11, 4, 0)
    w.write(steps["VCU_SPM_LEASE"], STATUS_NOT_FOUND)
    w.write(steps["VCU_DEVINFO"], STATUS_SUCCESS, kinds["VCU_DEVINFO_SERVED"], 884, 220, 0xC0)
    disp = 0x100
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_BOOT"] | disp, 0, 0x110, 0x2 | 0x60 << 16)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_BOOT_PORTS"] | disp, 0, 0, 0)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_SMI"], 0xB | 0x4F1 << 16, 0x4514, 0xE100E10)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_TAKEN"] | disp, 0x7F810000, 0x7F810000, 256)
    w.write(steps["VCU_LEASE"], STATUS_SUCCESS, lease["LEASE_ACQUIRE"], 0x10000000, 0x7E000000, 0xC00000)
    w.write(steps["VCU_SERVICE"], STATUS_SUCCESS, 4321, 1)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_RESTORED"], 0x7F810000, 1, 2)
    w.write(steps["VCU_IOMMU"], STATUS_DEVICE_HARDWARE_ERROR, io["IO_EV_PAUSE"], 3, 0x40000, 0x10200000)
    w.write(steps["VCU_MAP"], STATUS_SUCCESS, 0x1000000, 0x400000, 5)
    w.write(steps["VCU_HELLO"], STATUS_SUCCESS, struct.unpack("<I", b"V3.1")[0], 0x1F, 0x3, 1)
    w.write(steps["VCU_DECODE"], STATUS_DEVICE_NOT_READY, dec["VDEC_EV_OPEN"], 1, 1920 | 1088 << 16, 1)
    w.write(steps["VCU_CODEC_POWER"], STATUS_DEVICE_NOT_READY, 3, 0, 0, 600000)
    w.write(steps["VCU_SERVICE"], STATUS_SUCCESS, 4321, 0, 52, 1)
    w.write(steps["VCU_LEASE"], STATUS_SUCCESS, lease["LEASE_RELEASE"], 3 | 2 << 16, 5 | 0 << 16, 0 | 2 << 16)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_STOP"] | disp, 1, 0x40000, 0x10200000)
    w.write(steps["VCU_STOP"], STATUS_SUCCESS, 52, 1, 1, 0)
    # A start that finds a table in use on OVL0's ports (case B).
    w.open()
    w.write(steps["VCU_START"], STATUS_SUCCESS, 0x3FF, 10, 3, 0)
    w.write(steps["VCU_SPM_LEASE"], STATUS_NOT_FOUND)
    w.write(steps["VCU_DEVINFO"], STATUS_OBJECT_NAME_NOT_FOUND, kinds["VCU_DEVINFO_NONE"])
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_BOOT"] | disp, 0x5F000000, 0x110, 0x2)
    w.write(steps["VCU_IOMMU"], STATUS_SUCCESS, io["IO_EV_BOOT_PORTS"] | disp, 1 | 1 << 16, 0, 0)
    w.write(steps["VCU_IOMMU"], STATUS_DEVICE_BUSY, io["IO_EV_RUNNING"] | disp, 0x5F000000, 3, 0)
    w.write(steps["VCU_DECODE"], STATUS_ACCESS_DENIED, dec["VDEC_EV_REFUSED"], 0x25010, 2, 0x7)
    return bytes(w.data)


def reg_export(data, key):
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


def run(path, *extra):
    p = subprocess.run([sys.executable, TOOL, path] + list(extra), capture_output=True, text=True)
    return p.returncode, p.stdout


def body(text):
    return "\n".join(l for l in text.splitlines() if not l.startswith("record from "))


class Key:
    def __init__(self, name, sub=None, values=None):
        self.name, self.sub, self.values = name, sub or {}, values or {}

    def iter_subkeys(self):
        return iter(self.sub.values())

    def get_value(self, name):
        return self.values[name]


def stub_hive(gpu, vcu):
    """regipy's RegistryHive over a ControlSet001 with GPU0's and VCU0's keys."""
    def dev(hid, data):
        return Key(hid, {"0": Key("0", {"Device Parameters": Key("Device Parameters", values={rec.VALUE: data})})})
    acpi = Key("ACPI", {"HANA678E": dev("HANA678E", gpu), "HANA67C8": dev("HANA67C8", vcu)})
    root = Key("", {"ControlSet001": Key("ControlSet001", {"Enum": Key("Enum", {"ACPI": acpi})}),
                    "Select": Key("Select", values={"Current": 1})})

    class RegistryHive:
        def __init__(self, path):
            self.root = root

        def get_key(self, path):
            k = root
            for part in path.strip("\\").split("\\"):
                k = k.sub[part]
            return k

    regipy = types.ModuleType("regipy")
    registry = types.ModuleType("regipy.registry")
    registry.RegistryHive = RegistryHive
    regipy.registry = registry
    sys.modules["regipy"] = regipy
    sys.modules["regipy.registry"] = registry


def main():
    src = open(DRIVER).read()

    # The decoder knows what mtkvcu.c writes.
    steps = enum_values(src, "VCU_")
    steps = {n: v for n, v in steps.items() if 0xE0 <= v <= 0xEF}
    check(len(steps) >= 8, "only %d steps found in mtkvcu.c" % len(steps))
    for name, val in steps.items():
        check(rec.step_name(val) == name, "step 0x%02X: mtkvcu.c says %s, the decoder %s" % (
            val, name, rec.step_name(val)))
    check(rec.VCU_START == steps.get("VCU_START") and rec.VCU_STOP == steps.get("VCU_STOP"), "start and stop")
    io = enum_values(src, "IO_EV_")
    check(len(io) == 10 and all(v in rec.VCU_IOMMU_EVENT for v in io.values()),
          "IOMMU events %s, decoder %s" % (sorted(io.values()), sorted(rec.VCU_IOMMU_EVENT)))
    check(re.search(r"#define IO_DISP_ASSUMED 0x100u", src) is not None, "IO_DISP_ASSUMED is bit 8")
    lease = enum_values(src, "LEASE_")
    check(lease == {"LEASE_ACQUIRE": 1, "LEASE_RELEASE": 2}, "lease events %s" % lease)
    table = re.search(r"known_ranges\[\] = \{(.*?)\n\};", src, re.S)
    ranges = re.findall(r"\{\s*0x[0-9A-Fa-f]+,\s*0x[0-9A-Fa-f]+\s*\},\s*/\*\s*([^*]*?)\s*\*/", table.group(1))
    check(len(ranges) == len(rec.VCU_RANGES), "%d ranges in mtkvcu.c, %d names" % (len(ranges), len(rec.VCU_RANGES)))
    for (bit, name), comment in zip(rec.VCU_RANGES, ranges):
        check(name in comment.split(), "range bit 0x%X: mtkvcu.c %r, decoder %s" % (bit, comment, name))

    hdr = open(os.path.join(ROOT, "drivers", "mtkvcu", "vcu_devinfo.h")).read()
    kinds = {n: int(v) for n, v in re.findall(r"#define\s+(VCU_DEVINFO_(?:NONE|SERVED|BAD))\s+(\d+)u", hdr)}
    check(len(kinds) == 3 and all(v in rec.VCU_DEVINFO_KIND for v in kinds.values()),
          "devinfo kinds %s, decoder %s" % (kinds, sorted(rec.VCU_DEVINFO_KIND)))
    dec = enum_values(src, "VDEC_EV_")
    check(len(dec) == 2 and all(v in rec.VCU_DECODE_EVENT for v in dec.values()),
          "decode events %s, decoder %s" % (dec, sorted(rec.VCU_DECODE_EVENT)))
    data = ring(steps, io, lease, kinds, dec)
    r = rec.Ring(data)
    runs = r.starts()
    check(r.next == 26 and r.session == 2 and len(runs) == 2, "Next %d, Session %d, %d starts" % (
        r.next, r.session, len(runs)))

    tmp = tempfile.mkdtemp(prefix="vcu-record-")
    try:
        raw = os.path.join(tmp, "vcu-record.bin")
        open(raw, "wb").write(data)
        code, out = run(raw)
        check(code == 0, "exit %d on the raw value" % code)
        for want in ("26 entries written since the ring was made (Next), 2 starts (Session); 26 kept",
                     "start (session byte 1), mtkvcu: 19 entries",
                     "failed: seq 14 VCU_DECODE STATUS_DEVICE_NOT_READY",
                     "1 (a decoder asked for); codec 1 (H.264); 1920x1088; requests 1",
                     "failed: seq 15 VCU_CODEC_POWER STATUS_DEVICE_NOT_READY",
                     "drain; both engines; instance 0; Vcore vote 600000 µV",
                     "ranges 0x000007FF (VDEC VDEC_FMT larb7 VENC_SYS VENC SMI IOMMU GCE larb0 larb1 VENC_CLK); "
                     "memory ranges 11; interrupts 4; at no known address 0",
                     "  ends at VCU_STOP",
                     "start (session byte 2), mtkvcu: 7 entries",
                     "failed: seq 22 VCU_DEVINFO STATUS_OBJECT_NAME_NOT_FOUND",
                     "1 (served); bytes 884; count 220; word 3 0x000000C0",
                     "0 (none: no DVIN or an empty buffer, no file); bytes 0",
                     "failed: seq 2 VCU_SPM_LEASE STATUS_NOT_FOUND",
                     "  ends at VCU_DECODE, without a stop",
                     "ranges 0x000003FF (VDEC VDEC_FMT larb7 VENC_SYS VENC SMI IOMMU GCE larb0 larb1); "
                     "memory ranges 10; interrupts 3; at no known address 0",
                     "no codec lease on SPM0",
                     "0 (as found), DISP taken to be on; PT_BASE 0x00000000; CTRL 0x00000110; "
                     "INT_CONTROL0 0x2, INT_MAIN_CONTROL 0x60",
                     "1 (OVL ports as found), DISP taken to be on; larb0 port 1 0x0 (bypass); port 2 0x0 (bypass)",
                     "2 (taken), DISP taken to be on; PT_BASE written 0x7F810000; read back 0x7F810000; "
                     "second levels 256",
                     "9 (SMI common as found); 0x100 0xB; 0x300 0x4F1; 0x220 0x00004514; 0x234 0x0E100E10",
                     "4 (restored); PT_BASE read back 0x7F810000; for the display's ports; table gone 2 times",
                     "8 (interrupts off for 10 s); pauses 3; last FAULT_ST1 0x00040000; "
                     "last fault address 0x10200000",
                     "display lease acquired; window 0x10000000; framebuffer 0x7E000000; "
                     "framebuffer bytes 0xC00000",
                     "process 4321; attached",
                     "offset 0x1000000; length 0x400000; maps 5",
                     'firmware 0x312E3356 ("V3.1"); decoder capability 0x0000001F',
                     "process 4321; gone; messages sent 52; timeouts 1",
                     "display lease released; maps 3, unmaps 2; invalidations 5, timeouts 0; "
                     "faults 0, port switches 2",
                     "5 (given up at the stop), DISP taken to be on; faults 1; last FAULT_ST1 0x00040000",
                     "messages sent 52; timeouts 1; hellos 1",
                     "larb0 port 1 0x1 (translates); port 2 0x1 (translates)",
                     "3 (a table in use: left alone, no lease), DISP taken to be on; PT_BASE 0x5F000000; "
                     "translating: larb0 port 1, larb0 port 2",
                     "2 (a register refused); offset 0x25010; write; value 0x00000007"):
            check(want in out, "not in the output: " + want)
        check("step 0xE" not in out, "a step without a name")
        # mtkvcu has no start guard: no verdict for its record.
        check("start guard" not in out, "a start guard line for mtkvcu's record")

        exp = os.path.join(tmp, "vcu-record.reg")
        open(exp, "wb").write(reg_export(data, VCU_KEY))
        found = rec.from_reg_export(rec.text_of(open(exp, "rb").read()))
        check(len(found) == 1 and found[0][0] == VCU_KEY and found[0][1] == data, "reg export does not read back")
        code, out2 = run(exp)
        check(code == 0 and body(out2) == body(out), "the reg export decodes differently")
    finally:
        for f in os.listdir(tmp):
            os.remove(os.path.join(tmp, f))
        os.rmdir(tmp)

    # An offline hive: GPU0's key and VCU0's.
    gpu = bytes(rec.BYTES)
    stub_hive(gpu, data)
    found = dict(rec.from_hive("SYSTEM"))
    want = {"ControlSet001\\Enum\\ACPI\\%s\\0\\Device Parameters (Select\\Current)" % hid: d
            for hid, d in (("HANA678E", gpu), ("HANA67C8", data))}
    check(found == want, "the hive gives %s" % sorted(found))

    print("vcu record-test: %d checks, %d failed -> %s" % (checks, fails, "FAIL" if fails else "PASS"))
    return 1 if fails else 0


if __name__ == "__main__":
    sys.exit(main())
