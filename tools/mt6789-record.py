#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Decode the MT6789 start record (docs/MT6789-RECORD.md).

malikm and maliwddm keep a ring of what each start, power change and stop
did on the T70 Pro's GPU0 in the REG_BINARY value Mt6789Record, under
GPU0's Device Parameters key. This prints every entry kept, oldest first,
start by start: the step's name, the status's name and the four values
read the way the record's table describes them. Under the header it says
what the next start's guard will find (MtGuardScan): the step that hung,
and so a start that will be refused, or that the next start goes on.

The input is one file; its kind is told from its contents:

  raw       the value's 16384 bytes, as tools/device-round saves them
  .reg      a `reg export` of the key (UTF-16 or ANSI), or of a parent key
  query     the output of `reg query <key> /v Mt6789Record`
  hive      an offline SYSTEM hive (needs regipy: pip install regipy).
            Every ControlSetNNN\\Enum\\ACPI\\HANA678E\\<instance>\\Device
            Parameters is read along with VCU0 (HANA67C8). Guard values
            (Mt6789Guard; the override and the probation under
            Services\\<driver>\\Parameters) are printed. Nothing is
            written to the hive: --apply-logs works on a copy.

mtkvcu, the video driver on VCU0, keeps a record of the same layout in its
own key (writer V, steps 0xE0 to 0xEF, docs/MT6789-VIDEO.md section 5);
it is read the same way.

A SYSTEM hive copied from a Windows that did not shut down cleanly is
"dirty": the newest changes, the record's last entries among them, may
still be only in SYSTEM.LOG1 and SYSTEM.LOG2 beside it. Windows replays
them when it loads the hive (at boot, or `reg load` from another Windows
or WinPE), so the surest way is a `reg export` from there. --apply-logs
replays them here with regipy instead, into a copy, oldest log first; it
does not check the logs' sequence numbers or hashes as Windows does, so
the result is printed next to the primary file's, not instead of it.

Usage:
  mt6789-record.py FILE [--session N] [--last N] [--raw]
  mt6789-record.py SYSTEM --apply-logs [--log SYSTEM.LOG1 --log SYSTEM.LOG2]

Exit: 0 a record was decoded, 1 none was found or it does not have the
record's layout, 2 bad arguments.
"""

import argparse
import os
import re
import shutil
import struct
import sys
import tempfile

MAGIC = 0x47523754                      # "T7RG"
VERSION = 1
HEADER = 32
ENTRY = 32
CAPACITY = 511
BYTES = HEADER + CAPACITY * ENTRY       # 16384
VALUE = "Mt6789Record"
BEGIN = 0x8000
# The ACPI IDs whose Device Parameters key has a record: GPU0, VCU0.
RECORD_DEVICES = ("HANA678E", "HANA67C8")

WRITERS = {ord("W"): "maliwddm", ord("K"): "malikm", ord("V"): "mtkvcu"}

NTSTATUS = {
    0x00000000: "STATUS_SUCCESS",
    0x00000102: "STATUS_TIMEOUT",
    0x00000103: "STATUS_PENDING",
    0x80000011: "STATUS_DEVICE_BUSY",
    0x8000001A: "STATUS_NO_MORE_ENTRIES",
    0xC0000001: "STATUS_UNSUCCESSFUL",
    0xC0000002: "STATUS_NOT_IMPLEMENTED",
    0xC0000004: "STATUS_INFO_LENGTH_MISMATCH",
    0xC0000005: "STATUS_ACCESS_VIOLATION",
    0xC0000008: "STATUS_INVALID_HANDLE",
    0xC000000D: "STATUS_INVALID_PARAMETER",
    0xC000000E: "STATUS_NO_SUCH_DEVICE",
    0xC0000010: "STATUS_INVALID_DEVICE_REQUEST",
    0xC0000017: "STATUS_NO_MEMORY",
    0xC0000022: "STATUS_ACCESS_DENIED",
    0xC0000023: "STATUS_BUFFER_TOO_SMALL",
    0xC0000034: "STATUS_OBJECT_NAME_NOT_FOUND",
    0xC0000035: "STATUS_OBJECT_NAME_COLLISION",
    0xC000009A: "STATUS_INSUFFICIENT_RESOURCES",
    0xC000009D: "STATUS_DEVICE_NOT_CONNECTED",
    0xC00000A3: "STATUS_DEVICE_NOT_READY",
    0xC00000B5: "STATUS_IO_TIMEOUT",
    0xC00000BB: "STATUS_NOT_SUPPORTED",
    0xC00000E5: "STATUS_INTERNAL_ERROR",
    0xC0000120: "STATUS_CANCELLED",
    0xC0000182: "STATUS_DEVICE_CONFIGURATION_ERROR",
    0xC0000184: "STATUS_INVALID_DEVICE_STATE",
    0xC0000185: "STATUS_IO_DEVICE_ERROR",
    0xC0000225: "STATUS_NOT_FOUND",
    0xC00002B6: "STATUS_DEVICE_REMOVED",
    0xC00002B9: "STATUS_NOINTERFACE",
    0xC0000483: "STATUS_DEVICE_HARDWARE_ERROR",
}


def status_name(s):
    if s in NTSTATUS:
        return NTSTATUS[s]
    kind = {0: "success", 1: "informational", 2: "warning", 3: "error"}[s >> 30]
    return "0x%08X (%s)" % (s, kind)


def failed(s):
    return s >> 30 == 3


# ---- register fields (docs/MT6789-POWER.md) ----

def h(v):
    return "0x%08X" % v


def bits(v, names):
    on = [n for b, n in names if v & b]
    return " ".join(on) if on else "none"


def mfg_domains(v):
    on = ["MFG%d" % n for n in range(4) if v & (1 << (n + 2))]
    return "+".join(on) if on else "no MFG"


PWR_CON = [(0x1, "RST_B"), (0x2, "ISO"), (0x4, "ON"), (0x8, "ON_2ND"), (0x10, "CLK_DIS"),
           (0x100, "SRAM_PDN"), (0x1000, "SRAM_ACK")]


def pwr_con(v):
    return "%s (%s)" % (h(v), bits(v, PWR_CON))


def clk_cfg4(v):
    return "%s (ref parent %d, %s, ref gate %s)" % (
        h(v), (v >> 16) & 3, "pll_sel MFGPLL" if v & 0x40000 else "pll_sel mfg_ref",
        "closed" if v & 0x800000 else "open")


def pll_rate(con1):
    pcw = con1 & 0x3FFFFF
    posdiv = (con1 >> 24) & 7
    return pcw * 26000000 // (1 << 14) // (1 << posdiv)


def pll_con0(v):
    return "%s (%s)" % (h(v), "enabled" if v & 1 else "disabled")


def pll_con1(v):
    return "%s (posdiv %d, PCW 0x%06X, %.1f MHz%s)" % (
        h(v), 1 << ((v >> 24) & 7), v & 0x3FFFFF, pll_rate(v) / 1e6, ", change" if v & 0x80000000 else "")


def pll_con3(v):
    return "%s (power %s, isolation %s)" % (h(v), "on" if v & 1 else "off", "on" if v & 2 else "off")


def mv(sel):
    return "%.2f mV" % (500 + 6.25 * (sel & 0x7F))


def take_over(w, v):
    fw = "vgpu %.2f mV, vsram_gpu %.2f mV" % (v[1] / 1000, v[2] / 1000) if v[1] or v[2] else "nothing"
    return ["the PMIC's answer " + status_name(v[0]), "the firmware's word " + fw, "MFGPLL_CON1 " + pll_con1(v[3])]


def acp(v):
    return "%s (the GPU's coherency port %s)" % (h(v), "off" if v & 0x200 else "on")


def rail_en_sta(v):
    return "enable %s, status %s" % ("on" if v & 1 else "off", "on" if (v >> 16) & 1 else "off")


def selector(v):
    return "%s (sel %d, %s)" % (h(v), v & 0x7F, mv(v))


def vsram_sel_da(v):
    sel, da = v & 0xFFFF, v >> 16
    return "sel %d (%s), readback %d (%s)" % (sel & 0x7F, mv(sel), (da >> 8) & 0x7F, mv(da >> 8))


def onoff(v, bit=1):
    return "%s (%s)" % (h(v), "on" if v & bit else "off")


def prot(which, v):
    mask = {"_1": 0x200000, "": 0x600000, "_2": 0xE0}[which]
    have = v & mask
    state = "MFG protected" if have == mask else "MFG released" if have == 0 else "MFG part protected"
    return "%s (%s)" % (h(v), state)


def bg3d(v):
    return "%s (BG3D %s)" % (h(v), "gated" if v & 1 else "running")


def hz(v):
    return "%d Hz (%.1f MHz)" % (v, v / 1e6) if v else "0"


D3DFMT = {0: "none", 20: "R8G8B8", 21: "A8R8G8B8", 22: "X8R8G8B8"}


def d3dfmt(v):
    return "%d (%s)" % (v, D3DFMT.get(v, "D3DDDIFMT %d" % v))


FB_DIFF = [(0x1, "base"), (0x2, "width"), (0x4, "height"), (0x8, "pitch"), (0x10, "format"),
           (0x20, "past the region")]

HAVE = [(0x1, "Mali"), (0x2, "MFG_TOP"), (0x4, "OVL"), (0x8, "DSI"), (0x10, "DISP_PWM"), (0x20, "RDMA0"),
        (0x40, "MMSYS"), (0x80, "COLOR..DITHER")]

# ---- maliwddm's scan-out and colour (docs/MT6789-DISPLAY.md) ----

# scanout_mt6789.c's blocks, 1 << MTD_*.
DISP_BLOCKS = [(1 << i, n) for i, n in enumerate(
    ["OVL0", "OVL0_2L", "RDMA0", "DSI0", "MMSYS", "COLOR0", "CCORR0", "AAL0", "GAMMA0", "POSTMASK0", "DITHER0"])]
SCAN_MODE = {0: "0 (copy)", 2: "2a (blank)", 3: "2b (frame done)"}
SCAN_WHY = {
    0: "none", 1: "ScanOut 0", 2: "no OVL range", 3: "no layer reads the framebuffer",
    4: "OVL shadow not bypassed", 5: "layer size or pitch", 6: "layer flipped", 7: "RDMA0 not direct link",
    8: "DSI0 in command mode", 9: "OVL state machine", 10: "back buffers", 11: "framebuffer above 4 GB",
    12: "no memory", 13: "a flip waited 2 s", 14: "layer address readback", 15: "OVL underflow",
    16: "OVL or layer changed", 17: "no GSIV 333 or DSI0 range", 18: "FRAME_DONE never arrived",
    19: "FRAME_DONE stopped", 20: "escape", 21: "IOMMU fault", 22: "IO address not entered",
}
COLOR_WHY = {0: "usable", 1: "Gamma 0", 2: "ranges missing", 3: "not in the path", 4: "clocks gated"}
OVL_FSM = [(0x1, "idle"), (0x2, "wait_SOF"), (0x20, "eng_act")]
RAMP_TYPE = {0: "uninitialized", 1: "default", 2: "RGB256x3x16", 3: "DXGI_1", 4: "MATRIX_3x4", 5: "MATRIX_V2"}
RAMP_KIND = {0: "identity", 1: "gains", 2: "other"}


def why(table):
    def f(v):
        return "%d (%s)" % (v, table.get(v, "?"))
    return f


def en_cfg(name, v):
    return "%s EN %d CFG 0x%X" % (name, v >> 31, v & 0x7FFFFFFF)


def scan_find(w, v):
    # Found: the layer's L_CON and L_PITCH; not found (status
    # STATUS_NOT_FOUND): layers 0 and 1's addresses.
    return ["%s layer %d, SRC_CON 0x%X" % ("OVL0_2L" if v[0] & 0xF else "OVL0", (v[0] >> 4) & 0xF, v[0] >> 8),
            "EN " + h(v[1]), "L_CON or L0_ADDR " + h(v[2]), "L_PITCH or L1_ADDR " + h(v[3])]


def scan_irq(w, v):
    ev = {1: "FRAME_DONE enabled", 2: "FRAME_DONE arrives: 2b", 3: "FRAME_DONE never arrived: 2a",
          4: "FRAME_DONE stopped: 2a"}.get(v[0], "event %d" % v[0])
    last = "probe ticks %d" % v[3] if v[0] == 3 else "%d.%03d Hz" % (v[3] // 1000, v[3] % 1000)
    return [ev, "frame done %d" % v[1], "INTEN/INTSTA " + h(v[2]), last]


IOMMU_WINDOW = {0: "ok", 1: "too small", 2: "past 4 GiB", 3: "over the framebuffer", 4: "not on 64 KiB"}
IOMMU_PORTS = {1: "OVL not on the framebuffer or a frame waits", 2: "no blank", 3: "Ports failed"}
IOMMU_BIND = {1: "the owner's interface (none, or more than one)", 2: "its open",
              3: "IRP_MN_QUERY_INTERFACE", 4: "the interface's size, version or calls", 5: "Acquire"}
IOMMU_AT = {0: "at a fallback", 1: "at the stop", 2: "the owner going", 3: "a late bind undone"}
IOMMU_LIFE = {0: "off", 1: "waiting", 2: "queued", 3: "deferred to D0", 4: "bound"}
IOMMU_GOING = {1: "query-remove", 2: "removal complete", 3: "removal cancelled"}


# D3DDDIFORMAT values a flip's allocation may carry.
D3D_FORMATS = {0: "no format", 20: "R8G8B8", 21: "A8R8G8B8", 22: "X8R8G8B8", 23: "R5G6B5", 31: "A2B10G10R10",
               32: "A8B8G8R8", 33: "X8B8G8R8", 35: "A2R10G10B10", 113: "A16B16G16R16F"}
FLIP_WHY = {0: "shown", 1: "not 32-bit pixels in the framebuffer's byte order", 2: "no rows or columns",
            3: "rows shorter than the width", 4: "rows past the allocation"}


def scan_flip(w, v):
    e = v[0] & 0xFF
    if e == 0:
        return ["direct flip " + ("offered" if v[1] else "not offered"),
                "independent flip " + ("offered" if v[2] else "not offered"), "DirectFlip %d" % v[3]]
    if e == 1:
        return ["a flip not shown: " + FLIP_WHY.get((v[0] >> 8) & 0xFF, "why %d" % ((v[0] >> 8) & 0xFF)),
                "refusals %d" % (v[0] >> 16), "format %d (%s)" % (v[1], D3D_FORMATS.get(v[1], "?")),
                "%dx%d, pitch %d" % (v[2] & 0xFFFF, v[2] >> 16, v[3])]
    if e == 2:
        return ["so far: flips not shown %d" % v[1], "looks that found an underrun: OVL %d" % v[2],
                "RDMA0 %d, DSI0 %d" % (v[3] & 0xFFFF, v[3] >> 16)]
    return ["event %d" % e]


def scan_iommu(w, v):
    # iommu_mt6789.c MTD_IO_EV_*.
    e = v[0]
    if e == 0:
        return ["ScanIommu 0"]
    if e == 1:
        out = ["no lease: stopped at " + IOMMU_BIND.get(v[1], str(v[1])), "%d interfaces found" % v[2]]
        if v[1] >= 4:
            out.append("interface version %d, %d bytes" % (v[3] & 0xFFFF, v[3] >> 16))
        return out
    if e == 2:
        return ["window refused: " + IOMMU_WINDOW.get(v[1], str(v[1])), "base " + h(v[2]), "size " + h(v[3])]
    if e == 3:
        return ["back buffer %d's entries failed" % v[1], "slot %d" % v[2]]
    if e == 4:
        return ["ports translate", "window " + h(v[1]), "size " + h(v[2]),
                "%d slots, %d back buffers" % (v[3] & 0xFF, v[3] >> 8)]
    if e == 5:
        return ["ports not switched: " + IOMMU_PORTS.get(v[1], str(v[1])),
                "to translation" if v[2] else "to bypass", "ports now " + ("translate" if v[3] else "bypass")]
    if e == 6:
        return ["fault on OVL's ports", "faults %d" % v[1], "last IO address " + h(v[2])]
    if e == 7:
        return ["ports bypass again", "why " + why(SCAN_WHY)(v[1]), "after a fault" if v[2] else "no fault",
                IOMMU_AT.get(v[3], "at %d" % v[3])]
    if e == 8:
        return ["a primary's entries failed", "slot %d" % v[1], "failures %d" % v[2]]
    if e == 9:
        return ["lease given back", "slots taken %d" % v[1], "emptied %d, kept %d" % (v[2] & 0xFFFF, v[2] >> 16),
                "no slot %d, flips refused %d" % (v[3] & 0xFFFF, v[3] >> 16)]
    if e == 10:
        return ["slot %d kept: OVL still read it" % v[1], "kept %d" % v[2]]
    if e == 11:
        return ["D0: ports not set again"]
    if e == 12:
        return ["the owner's interface arrived", "was " + IOMMU_LIFE.get(v[1], str(v[1])), "arrivals %d" % v[2],
                "bind queued" if v[3] else "nothing queued"]
    if e == 13:
        return ["bound late: ports translate", "window " + h(v[1]), "size " + h(v[2]),
                "%d slots, %d back buffers, %d primaries in place" % (v[3] & 0xFF, (v[3] >> 8) & 0xFF, v[3] >> 16)]
    if e == 14:
        last = "binds again" if v[1] == 3 else "lease handed back" if v[3] else "no lease held"
        return ["the owner's " + IOMMU_GOING.get(v[1], str(v[1])), "was " + IOMMU_LIFE.get(v[2], str(v[2])), last]
    if e == 15:
        return ["arrived out of D0: binds in D0", "deferred %d" % v[1]]
    if e == 16:
        return ["not registered: " + ("the owner's arrivals" if v[1] == 0 else "the owner's removal")]
    return ["event %d" % e]


def color_set(w, v):
    return ["%s, %s, in blank %d, DITHER set %d" % (RAMP_TYPE.get(v[0] & 0xFF, "?"), RAMP_KIND.get((v[0] >> 8) & 0xFF, "?"),
                                                  (v[0] >> 16) & 1, (v[0] >> 17) & 1),
            "R %d G %d of 2048" % (v[1] & 0xFFFF, v[1] >> 16), "B %d of 2048" % v[2], "sets %d" % v[3]]

# maliwddm: DEVICE_POWER_STATE; malikm: WDF_POWER_DEVICE_STATE.
DSTATE_W = {0: "unspecified", 1: "D0", 2: "D1", 3: "D2", 4: "D3"}
DSTATE_K = {0: "invalid", 1: "D0", 2: "D1", 3: "D2", 4: "D3", 5: "D3Final", 6: "PrepareForHibernation"}

RAWSTAT = [(0x1, "GPU_FAULT"), (0x80, "MULTIPLE_GPU_FAULTS"), (0x100, "RESET_COMPLETED"),
           (0x200, "POWER_CHANGED_SINGLE"), (0x400, "POWER_CHANGED_ALL"),
           (0x10000, "PRFCNT_SAMPLE_COMPLETED"), (0x20000, "CLEAN_CACHES_COMPLETED")]

# Mali exception codes (JS_STATUS, AS_FAULTSTATUS low byte), as Linux
# panfrost_exception_name has them for a job-manager GPU.
EXCEPTION = {
    0x00: "NOT_STARTED", 0x01: "DONE", 0x02: "INTERRUPTED", 0x03: "STOPPED", 0x04: "TERMINATED",
    0x08: "ACTIVE", 0x40: "JOB_CONFIG_FAULT", 0x41: "JOB_POWER_FAULT", 0x42: "JOB_READ_FAULT",
    0x43: "JOB_WRITE_FAULT", 0x44: "JOB_AFFINITY_FAULT", 0x48: "JOB_BUS_FAULT",
    0x50: "INSTR_INVALID_PC", 0x51: "INSTR_INVALID_ENC", 0x52: "INSTR_TYPE_MISMATCH",
    0x53: "INSTR_OPERAND_FAULT", 0x54: "INSTR_TLS_FAULT", 0x55: "INSTR_BARRIER_FAULT",
    0x56: "INSTR_ALIGN_FAULT", 0x58: "DATA_INVALID_FAULT", 0x59: "TILE_RANGE_FAULT",
    0x5A: "ADDR_RANGE_FAULT", 0x5B: "IMPRECISE_FAULT", 0x60: "OOM", 0x68: "UNKNOWN",
    0x80: "DELAYED_BUS_FAULT", 0x88: "SHAREABILITY_FAULT",
}
for _n in range(4):
    EXCEPTION[0xC0 + _n] = "TRANSLATION_FAULT_%d" % _n
    EXCEPTION[0xC8 + _n] = "PERMISSION_FAULT_%d" % _n
    EXCEPTION[0xD0 + _n] = "TRANSTAB_BUS_FAULT_%d" % _n
    EXCEPTION[0xD8 + _n] = "ACCESS_FLAG_%d" % _n
    EXCEPTION[0xE0 + _n] = "ADDRESS_SIZE_FAULT_IN%d" % _n
    EXCEPTION[0xE8 + _n] = "MEMORY_ATTRIBUTES_FAULT_%d" % _n


def exception(v):
    return "%s (%s)" % (h(v), EXCEPTION.get(v & 0xFF, "exception 0x%02X" % (v & 0xFF)))


def mmu_fault(v):
    if v == 0:
        return "0 (none)"
    access = ["ATOMIC", "EXECUTE", "READ", "WRITE"][(v >> 8) & 3]
    return "%s (%s, %s, source 0x%04X)" % (h(v), EXCEPTION.get(v & 0xFF, "0x%02X" % (v & 0xFF)), access,
                                          v >> 16)


def gpu_id(v):
    if v == 0:
        return "0"
    p = v >> 16
    return "%s (product 0x%04X: arch %d.%d.%d, r%dp%d, status %d)" % (
        h(v), p, p >> 12, (p >> 8) & 0xF, (p >> 4) & 0xF, (v >> 12) & 0xF, (v >> 4) & 0xFF, v & 0xF)


def mask_count(v):
    return "%s (%d)" % (h(v), bin(v).count("1"))


# ---- the operating points (drivers/common/mt6789_calc.c MtOpp) ----

OPP_KHZ = [1100000, 1086000, 1072000, 1058000, 1045000, 1031000, 1017000, 1003000, 990000, 976000, 962000,
           948000, 935000, 921000, 907000, 893000, 880000, 868000, 857000, 846000, 835000, 823000, 812000,
           801000, 790000, 778000, 767000, 756000, 745000, 733000, 722000, 711000, 700000, 674000, 648000,
           622000, 596000, 570000, 545000, 519000, 493000, 467000, 441000, 415000, 390000]
OPP_VGPU = [900000, 893750, 887500, 881250, 875000, 868750, 862500, 856250, 850000, 843750, 831250, 825000,
            818750, 812500, 806250, 800000, 793750, 787500, 781250, 775000, 768750, 762500, 756250, 756250,
            750000, 743750, 737500, 731250, 725000, 718750, 712500, 706250, 700000, 700000, 700000, 693750,
            693750, 693750, 687500, 687500, 687500, 681250, 681250, 681250, 675000]
DVFS_MODE = {0: "off", 1: "on", 2: "shadow"}
OPP_PART = {0: "none", 1: "state (the rails or MFGPLL not at the row the driver had)",
            2: "voltage (a selector write or its readback)", 3: "post-divider", 4: "hop",
            5: "rate (MFGPLL not at the new rate after the hop)"}
TOP_SOURCE = {0: "no devinfo (no DVIN, or an empty buffer)", 1: "the devinfo segment",
              2: "devinfo unreadable (DVIN failed or malformed)"}


def opp(r):
    if r < len(OPP_KHZ):
        return "row %d (%d MHz, %.2f mV)" % (r, OPP_KHZ[r] // 1000, OPP_VGPU[r] / 1000)
    return "row %d (not in the table)" % r


def mode(v):
    return "%d (%s)" % (v, DVFS_MODE.get(v, "?"))


def dvfs_start(w, v):
    src = v[2] & 0xFF
    top = "%s" % TOP_SOURCE.get(src, "source %d" % src)
    if src == 1:
        top += " 0x%02X (%s)" % ((v[2] >> 8) & 0xFF, "MT6789T" if (v[2] >> 8) & 0xFF == 2 else "MT6789")
    if src != 1 and v[3] != 0:
        top += " (%s)" % status_name(v[3])
    setting = v[2] >> 24
    return ["asked " + mode(v[0] & 0xFF), "running " + mode((v[0] >> 8) & 0xFF),
            "hop %s, table %s" % ("yes" if v[0] & 0x10000 else "no", "valid" if v[0] & 0x20000 else "INVALID"),
            "top " + opp(v[1]), "from " + top + (", Mt6789DvfsTop %d" % setting if setting != 0xFF else "")]


def opp_change(w, v):
    frm, to, steps, part = v[0] & 0xFF, (v[0] >> 8) & 0xFF, (v[0] >> 16) & 0x7F, v[0] >> 24
    if v[0] & 0x800000:
        return ["shadow, nothing changed", "from " + opp(frm), "to " + opp(to)]
    f = ["from " + opp(frm), "to " + opp(to), "rail steps %d" % steps]
    if part:
        f.append("failed in " + OPP_PART.get(part, "part %d" % part))
    return f + ["MFGPLL_CON1 " + pll_con1(v[1]),
                "readback vgpu sel %d (%s), vsram_gpu sel %d (%s)" % (v[2] & 0x7F, mv(v[2]), (v[2] >> 8) & 0x7F,
                                                                       mv(v[2] >> 8)),
                "rails at " + opp((v[2] >> 16) & 0xFF), "clock at " + opp(v[2] >> 24), "waited %d us" % v[3]]


def opp_flags(v):
    return "GPU %s%s%s, hop %s" % ("on" if v & 1 else "off", ", uncertain" if v & 2 else "",
                                   ", an earlier change failed" if v & 4 else "", "yes" if v & 8 else "no")


def opp_refused(w, v):
    f = ["at " + opp(v[0] & 0xFF), "asked " + opp((v[0] >> 8) & 0xFF), "top %d" % (v[1] & 0xFF)]
    if v[3]:
        f += ["cap %d" % ((v[1] >> 8) & 0xFF), "DVFS " + mode((v[1] >> 16) & 0xFF)]
    f.append(opp_flags(v[2]))
    f.append("refusal %d of this start" % v[3] if v[3] else "by the power sequence")
    return f


def shadow_at(m, row):
    return ["shadow at row %d" % row] if m == 2 else []


def opp_cap(w, v):
    m = (v[3] >> 16) & 0xFF
    return ["%d%%" % v[0], "ceiling " + opp(v[1] & 0xFF), "was " + opp((v[1] >> 8) & 0xFF),
            "budget %d mW" % v[2], "at " + opp(v[3] & 0xFF)] + shadow_at(m, (v[3] >> 8) & 0xFF) + ["DVFS " + mode(m)]


def opp_summary(w, v):
    return ["changes %d" % v[0], "fastest row %d, slowest row %d" % (v[1] & 0xFF, (v[1] >> 8) & 0xFF),
            "now " + opp((v[1] >> 16) & 0xFF), "ceiling row %d" % (v[1] >> 24),
            "mean load %d%% over %d samples" % (v[2] & 0xFF, v[2] >> 16), "DVFS " + mode((v[2] >> 8) & 0xFF),
            "over %.1f s" % (v[3] / 1000)]


def dvfs_stop(w, v):
    m = (v[2] >> 16) & 0xFF
    return ["changes %d" % v[0], "refused %d" % (v[1] & 0xFFFF), "failed %d" % (v[1] >> 16),
            "at " + opp(v[2] & 0xFF), "ceiling row %d" % ((v[2] >> 8) & 0xFF), "DVFS " + mode(m)] + \
        shadow_at(m, v[2] >> 24) + ["changes not recorded one by one %d" % v[3]]


# ---- the steps ----
# Each: name, and a function of (writer, values) giving the four fields.

def step_name(step):
    s = step & ~BEGIN
    if 0x23 <= s <= 0x26:
        return "MFG_ON(%d)" % (s - 0x23)
    if 0x34 <= s <= 0x37:
        return "MFG_OFF(%d)" % (s - 0x34)
    return STEPS[s][0] if s in STEPS else "step 0x%02X" % s


def named_step(v):
    return "0" if v == 0 else "0x%02X %s" % (v, step_name(v))


def mfg_on_off(w, v):
    return ["PWR_STATUS %s (%s)" % (h(v[0]), mfg_domains(v[0])),
            "PWR_STATUS_2ND %s (%s)" % (h(v[1]), mfg_domains(v[1])),
            "PWR_CON before " + pwr_con(v[2]),
            "after " + (pwr_con(v[3]) if v[3] or w is None else "0 (not started)")]


def dstate(w, v):
    names = DSTATE_W if w == ord("W") else DSTATE_K
    f = ["from %d (%s)" % (v[0], names.get(v[0], "?")), "to %d (%s)" % (v[1], names.get(v[1], "?"))]
    if w == ord("W"):
        f += ["GPU up %d" % v[2], "GPU powered %d" % v[3]]
    return f


def start(w, v):
    return ["maliwddm build %d" % v[0]] if w == ord("W") else ["resources in the list %d" % v[0]]


def start_done(w, v):
    if w == ord("W"):
        return ["GPU up %d" % v[0], "display sources %d" % v[1], "child devices %d" % v[2],
                "GPU powered %d" % v[3]]
    return ["GPU ready %d" % v[0], "interrupts connected %d" % v[1], "GPU powered %d" % v[2]]


def stop(w, v):
    if w == ord("W"):
        return ["jobs done %d" % v[0], "jobs failed %d" % v[1], "GPU resets %d" % v[2]]
    return []


GUARD_VERDICT = {
    0: "go: nothing hung",
    1: "refused: a step hung",
    2: "one try: the override was 1 and is deleted",
    3: "refused: the override could not be deleted",
    4: "go: nothing hung, an override left set is deleted",
    5: "refused by the probation: its starts are used up, or the count could not be written",
    6: "go: a step hung in another build's start",
}


def who(v):
    if v == 0:
        return "0"
    w = v & 0xFF
    return "%s, session byte %d" % (WRITERS.get(w, "writer 0x%02X" % w), v >> 8 & 0xFF)


def build(v):
    return ", build %d" % v if v else ""


def guard(w, v):
    hung = v[3] in (1, 2, 3, GUARD_OTHER)
    return ["verdict %d (%s)" % (v[3], GUARD_VERDICT.get(v[3], "?")),
            ("hung at " if hung else "last came back from ") + named_step(v[0]) if v[0] else "no step of the sequences",
            "its seq %d" % v[1], "by " + who(v[2]) + build(v[2] >> 16)]


def probation(w, v):
    return ["start %d of %d%s" % (v[0], v[1], build(v[2]))]


def signed32(v):
    return v - (1 << 32) if v & 0x80000000 else v


def gpu_time(w, v):
    rate = v[0] * v[1] // v[2] if v[2] else 0
    return ["CNTFRQ_EL0 " + hz(v[0]),
            "over the window GPU_TIMESTAMP %d ticks, CNTVCT %d: the timestamp at %s" % (v[1], v[2], hz(rate)),
            "across a gap with the counter stopped %+d ticks against the timer" % signed32(v[3])]


def gpu_time_base(w, v):
    off = v[1] << 32 | v[0]
    if off & (1 << 63):
        off -= 1 << 64
    return ["GPU_TIMESTAMP - CNTVCT %d ticks" % off, "QueryPerformanceFrequency " + hz(v[2]),
            "the gap %d CNTVCT ticks" % v[3]]


# What the lease is entered for (mt6789_host.c Run and DvfsDo).
SPM_OP = {0: "power off", 1: "power on", 2: "a change of the operating point", 3: "power off, the rails kept"}


def spm_op(v):
    return SPM_OP.get(v, "operation %d" % v)


def spm_enter(w, v, status=0):
    f = [spm_op(v[0])]
    if failed(status):
        f += (["refused %d times in a row" % v[1]] if v[1] else []) + ["lease held %d" % v[2], "lease poisoned %d" % v[3]]
    return f


def which_core(names):
    def f(v):
        return "%d (%s)" % (v, names.get(v, "?")) if v else "0 (none)"
    return f


# The panel (drivers/maliwddm/panel_calc.h, docs/MT6789-PANEL.md).
PANEL_ROLES = ["edp_en", "edp_rst", "bl_power", "avdd", "vdd18", "vdd33", "avee", "vdd12"]
PANEL_STATES = {0: "lit", 1: "dark", 2: "off", 3: "broken"}
PANEL_DEPTHS = {0: "PWM", 1: "backlight", 2: "panel"}
PWM_SRC = {0: "unread", 1: "26 MHz", 2: "104 MHz", 3: "130 MHz", 4: "65 MHz", 5: "16.25 MHz",
           6: "no known clock (by ratio)", 7: "unset (26 MHz pair written)"}


def role(r):
    return PANEL_ROLES[r] if r < len(PANEL_ROLES) else "role %d" % r


def roles(v):
    on = [PANEL_ROLES[i] for i in range(len(PANEL_ROLES)) if v & (1 << i)]
    return " ".join(on) if on else "none"


def pins(a, b):
    p = [(x >> (8 * i)) & 0xFF for x in (a, b) for i in range(4)]
    while p and p[-1] == 0:
        p.pop()
    return " ".join(str(x) for x in p) if p else "none"


def depth(v):
    return "depth %d (%s)" % (v, PANEL_DEPTHS.get(v, "?"))


def panel_state(v):
    return "%d (%s)" % (v, PANEL_STATES.get(v, "?"))


def lanes(v):
    lc, ld = v & 0xFF, (v >> 8) & 0xFF
    return "LCCON %s%s, LD0CON %s%s" % ("HS " if lc & 1 else "", "ULPM" if lc & 2 else "LP",
                                         "HS " if ld & 1 else "", "ULPM" if ld & 2 else "LP")


def dsi_regs(w, v):
    return ["MODE_CTRL %s (mode %d)" % (h(v[0]), v[0] & 3), "START " + h(v[1]), lanes(v[2]),
            "INTSTA " + h(v[3])]


def panel_summary(w, v):
    return [depth(v[0]), panel_state(v[1]), "%d ms" % v[2], "count %d" % v[3]]


# The GPU's runtime power (drivers/maliwddm/fstate_calc.h, docs/MT6789-RUNTIME-POWER.md).
RPM_WHY = {1: "F1, the hold-off over", 2: "D3", 3: "F0", 4: "D0", 5: "a submission", 6: "a reset without the GPU back"}
RPM_FAILED = {0: "", 1: ", the power-on failed", 2: ", MkGpuInit failed"}
RPM_CONTROL = {0xCBA549D4: "PREPARE_TO_START", 0x6C929C1D: "STARTED", 0x0A9D9621: "STOPPED"}


def rpm_why(v):
    return "%d (%s)" % (v & 0xFF, RPM_WHY.get(v & 0xFF, "?"))


def rpm_f(w, v):
    return ["component %d F%d to F%d" % (v[0] & 0xFF, (v[0] >> 8) & 0xFF, (v[0] >> 16) & 0xFF),
            "GPU on %d then %d" % (v[1] & 1, (v[1] >> 1) & 1), "request %d" % v[2], "%d us since asked" % v[3]]


def rpm_on(w, v):
    step = v[0] >> 8 & 0xFF
    return [rpm_why(v[0]) + RPM_FAILED.get(step, ", failed step %d" % step) +
            (", what waited let go" if v[0] & 0x10000 else ""), "on number %d" % v[1], "%d us" % v[2],
            "%d us since asked" % v[3]]


STEPS = {
    0x01: ("START", start),
    0x02: ("RESOURCES", lambda w, v: ["found %s (%s)" % (h(v[0]), bits(v[0], HAVE)), "memory ranges %d" % v[1],
                                      "at no known address %d" % v[2], "known but short %d" % v[3]]),
    0x03: ("SPM_FIND", lambda w, v: ["SPM0 interfaces %d" % v[0]]),
    0x04: ("SPM_QUERY", lambda w, v: ["interface size %d" % v[0], "version %d" % v[1]]),
    0x05: ("SPM_ACQUIRE", lambda w, v: []),
    0x06: ("SPM_ENTER", spm_enter),
    0x07: ("SPM_LEAVE", lambda w, v: ["left poisoned %d" % v[0], "failed step " + named_step(v[1]),
                                      "GPU clock " + hz(v[2]), spm_op(v[3])]),
    0x08: ("SPM_RELEASE", lambda w, v: ["not given back, lease poisoned" if v[0] else "given back"]),
    0x09: ("MFGTOP_MAP", lambda w, v: ["MFG_TOP 0x%X" % (v[1] << 32 | v[0])]),
    0x0A: ("POST_DISPLAY", lambda w, v: ["width %d" % v[0], "height %d" % v[1], "pitch %d" % v[2],
                                         "reported " + d3dfmt(v[3])]),
    0x0B: ("POST_FB", lambda w, v: ["framebuffer 0x%X" % (v[1] << 32 | v[0]), "used " + d3dfmt(v[2]),
                                    "target %d" % v[3]]),
    0x0C: ("DFBI", lambda w, v: ["%dx%d" % (v[0] >> 16, v[0] & 0xFFFF), "pitch %d" % v[1],
                                 "base 0x%X" % (v[3] << 32 | v[2])]),
    0x0D: ("DFBI_FB", lambda w, v: ["differs: %s (%s)" % (h(v[0]), bits(v[0], FB_DIFF)),
                                    "region 0x%X bytes" % (v[3] << 32 | v[1]),
                                    "ready %d, revision %d, format %d" % (v[2] & 0xFF, (v[2] >> 8) & 0xFF,
                                                                          v[2] >> 16)]),
    0x0E: ("EDID", lambda w, v: ["bytes %d" % v[0], "manufacturer 0x%04X" % v[1], "product 0x%04X" % v[2]]),
    0x0F: ("START_DONE", start_done),
    0x10: ("SURVEY_SPM", lambda w, v: ["PWR_STATUS %s (%s)" % (h(v[0]), mfg_domains(v[0])),
                                       "PWR_STATUS_2ND %s (%s)" % (h(v[1]), mfg_domains(v[1])),
                                       "MFG0 " + pwr_con(v[2] & 0xFFFF), "MFG1 " + pwr_con(v[2] >> 16),
                                       "MFG2 " + pwr_con(v[3] & 0xFFFF), "MFG3 " + pwr_con(v[3] >> 16)]),
    0x11: ("SURVEY_BUS", lambda w, v: ["_1 " + prot("_1", v[0]), "sta " + prot("", v[1]), "_2 " + prot("_2", v[2])]),
    0x12: ("SURVEY_CLK", lambda w, v: ["CLK_CFG_4 " + clk_cfg4(v[0]), "MFGPLL_CON0 " + pll_con0(v[1]),
                                       "CON1 " + pll_con1(v[2]), "CON3 " + pll_con3(v[3])]),
    0x13: ("SURVEY_RAILS", lambda w, v: ["vgpu " + rail_en_sta(v[0]), "vgpu " + selector(v[1]),
                                         "vsram_gpu " + rail_en_sta(v[2]), "vsram_gpu " + vsram_sel_da(v[3])]),
    0x20: ("RAIL_SELECT", lambda w, v: ["vgpu before " + selector(v[0]), "after " + selector(v[1]),
                                        "vsram_gpu before " + selector(v[2]), "after " + selector(v[3])]),
    0x21: ("VGPU_ON", lambda w, v: ["enable before " + onoff(v[0]), "status " + onoff(v[1]),
                                    "readback " + selector(v[2]), "wanted " + selector(v[3])]),
    0x22: ("VSRAM_ON", lambda w, v: ["enable before " + onoff(v[0]), "status " + onoff(v[1]),
                                     "readback %s (sel %d, %s)" % (h(v[2]), (v[2] >> 8) & 0x7F, mv(v[2] >> 8)),
                                     "wanted " + selector(v[3])]),
    0x27: ("BUS_RELEASE", lambda w, v: ["_1 " + prot("_1", v[0]), "sta " + prot("", v[1]), "_2 " + prot("_2", v[2])]),
    0x28: ("REF_ON", lambda w, v: ["CLK_CFG_4 before " + clk_cfg4(v[0]), "after " + clk_cfg4(v[1]),
                                   "MAINPLL_CON0 " + pll_con0(v[2]), "MAINPLL_CON3 " + pll_con3(v[3])]),
    0x29: ("PLL_PROGRAM", lambda w, v: ["CON1 before " + pll_con1(v[0]), "after " + pll_con1(v[1]),
                                        "CON0 " + pll_con0(v[2]), "CON3 " + pll_con3(v[3])]),
    0x2A: ("PLL_ON", lambda w, v: ["CON0 " + pll_con0(v[0]), "CON1 " + pll_con1(v[1]), "CON3 " + pll_con3(v[2]),
                                   "rate " + hz(v[3])]),
    0x2B: ("MUX_PLL", lambda w, v: ["CLK_CFG_4 " + clk_cfg4(v[0]),
                                    "retries %d%s" % (v[1], " (none took)" if v[1] == 7 else
                                                      " (the first set took)" if v[1] == 0 else "")]),
    0x2C: ("BG3D_ON", lambda w, v: [bg3d(v[0])]),
    0x2D: ("MFGTOP_CONFIG", lambda w, v: ["+0x20 " + h(v[0]), "+0xB0 " + h(v[1]), "+0xB4 " + h(v[2]),
                                          "+0x24 0x%X, +0xF60 0x%X" % (v[3] & 0xFFFF, v[3] >> 16)]),
    0x2E: ("MFGTOP_DCM", lambda w, v: ["+0x130 " + h(v[0])]),
    0x2F: ("ON_DONE", lambda w, v: ["PWR_STATUS %s (%s)" % (h(v[0]), mfg_domains(v[0])),
                                    "CLK_CFG_4 " + clk_cfg4(v[1]), "MFGPLL_CON1 " + pll_con1(v[2]),
                                    "rate " + hz(v[3])]),
    0x30: ("BUS_IDLE", lambda w, v: ["MFG_TOP +0x178 " + h(v[1])]),
    0x31: ("BG3D_OFF", lambda w, v: [bg3d(v[0])]),
    0x32: ("MUX_REF", lambda w, v: ["CLK_CFG_4 before " + clk_cfg4(v[0]), "after " + clk_cfg4(v[1])]),
    0x33: ("PLL_OFF", lambda w, v: ["CON0 before " + pll_con0(v[0]), "CON3 before " + pll_con3(v[1]),
                                    "CON0 after " + pll_con0(v[2]), "CON3 after " + pll_con3(v[3])]),
    0x38: ("BUS_PROTECT", lambda w, v: ["%s" % ("all took" if v[0] == 0 else "write %d did not take" % v[0]),
                                        "_1 " + prot("_1", v[1]), "sta " + prot("", v[2]),
                                        "_2 " + prot("_2", v[3])]),
    0x39: ("REF_OFF", lambda w, v: ["CLK_CFG_4 before " + clk_cfg4(v[0]), "after " + clk_cfg4(v[1])]),
    0x3A: ("VSRAM_OFF", lambda w, v: ["enable before " + onoff(v[0]), "after " + onoff(v[1]),
                                      "status " + onoff(v[2])]),
    0x3B: ("VGPU_OFF", lambda w, v: ["enable before " + onoff(v[0]), "after " + onoff(v[1]),
                                     "status " + onoff(v[2])]),
    0x3C: ("ACP_OFF", lambda w, v: ["INFRACFG_AO +0x290 before " + acp(v[0]), "after " + acp(v[1])]),
    0x3D: ("TAKE_OVER", take_over),
    0x3F: ("OFF_DONE", lambda w, v: ["PWR_STATUS %s (%s)" % (h(v[0]), mfg_domains(v[0])),
                                     "CLK_CFG_4 " + clk_cfg4(v[1]), "MFGPLL_CON0 " + pll_con0(v[2]),
                                     "first failed step " + named_step(v[3])]),
    0x40: ("UNWIND", lambda w, v: ["failed step " + named_step(v[0]), "power-off failed at " + named_step(v[1]),
                                   "left uncertain %d" % v[2]]),
    0x41: ("CLEAR", lambda w, v: ["power-off failed at " + named_step(v[0]), "left uncertain %d" % v[1]]),
    0x50: ("GPU_ID", lambda w, v: ["read " + gpu_id(v[0]), "expected 0x%04X" % v[1]]),
    0x51: ("GPU_RESET", lambda w, v: ["%d (%s)" % (v[0], {0: "neither", 1: "soft", 2: "hard"}.get(v[0], "?")),
                                      "GPU_INT_RAWSTAT %s (%s)" % (h(v[1]), bits(v[1], RAWSTAT))]),
    0x52: ("GPU_PRESENT", lambda w, v: ["SHADER " + mask_count(v[0]), "TILER " + mask_count(v[1]),
                                        "L2 " + mask_count(v[2]), "STACK " + mask_count(v[3])]),
    0x53: ("GPU_FEATURES", lambda w, v: ["L2_FEATURES " + h(v[0]), "CORE_FEATURES " + h(v[1]),
                                         "MMU_FEATURES %s (VA %d bits, PA %d bits)" % (h(v[2]), v[2] & 0xFF,
                                                                                      (v[2] >> 8) & 0xFF),
                                         "AS_PRESENT 0x%X, JS_PRESENT 0x%X" % (v[3] & 0xFFFF, v[3] >> 16)]),
    0x54: ("GPU_CORES", lambda w, v: ["L2_READY " + h(v[0]), "SHADER_READY " + h(v[1]), "TILER_READY " + h(v[2]),
                                      "did not come up " + which_core({1: "L2", 2: "shader", 3: "tiler"})(v[3])]),
    0x55: ("GPU_AS", lambda w, v: ["TRANSTAB " + h(v[0]), "TRANSCFG %s (mode %d)" % (h(v[1]), v[1] & 0xF),
                                   "MEMATTR 0x%08X%08X" % (v[3], v[2])]),
    0x56: ("GPU_CONFIG", lambda w, v: ["after the reset SHADER_CONFIG " + h(v[0]), "TILER_CONFIG " + h(v[1]),
                                       "L2_MMU_CONFIG " + h(v[2]), "JM_CONFIG " + h(v[3])]),
    0x57: ("GPU_READY", lambda w, v: []),
    0x58: ("GPU_OFF", lambda w, v: ["SHADER_READY " + h(v[0]), "TILER_READY " + h(v[1]), "L2_READY " + h(v[2]),
                                    "failed at " + which_core({1: "the shader cores", 3: "an L2 clean"})(v[3])]),
    0x59: ("GPU_AGAIN", lambda w, v: ["GPU resets %d" % v[0]]),
    0x5A: ("GPU_FAULT", lambda w, v: ["GPU_FAULT_STATUS " + exception(v[0]), "address 0x%X" % (v[2] << 32 | v[1]),
                                      "GPU_INT_STAT %s (%s)" % (h(v[3]), bits(v[3], RAWSTAT))]),
    0x60: ("FIRST_JOB", lambda w, v: ["slot %d" % v[0],
                                      "bits %s (%s)" % (h(v[1]), bits(v[1], [(1 << v[0], "done"),
                                                                             (1 << (16 + v[0]), "error")])),
                                      "JS_STATUS " + exception(v[2]), "MMU fault " + mmu_fault(v[3])]),
    0x70: ("DSTATE", dstate),
    0x71: ("STOP", stop),
    0x72: ("GUARD", guard),
    0x73: ("PROBATION", probation),
    0x74: ("GPU_TIME", gpu_time),
    0x75: ("GPU_TIME_BASE", gpu_time_base),
    0x80: ("PANEL_OPEN", lambda w, v: ["roles %s (%s)" % (h(v[0]), roles(v[0])),
                                       "GpioIo %d, I2C %d, other connections %d" % (
                                           v[1] & 0xFF, (v[1] >> 8) & 0xFF, v[1] >> 16),
                                       "PNLG " + pins(v[2], v[3])]),
    0x81: ("PANEL_PWM", lambda w, v: ["EN " + onoff(v[0]), "CON0 %s (div %d)" % (h(v[1]), (v[1] >> 16) & 0x3FF),
                                      "CON1 %s (period %d, high %d)" % (h(v[2]), v[2] & 0xFFF,
                                                                       (v[2] >> 16) & 0x1FFF),
                                      "source %s, period in use %d, firmware level %d%%" % (
                                          PWM_SRC.get(v[3] & 0xFF, "?"), v[3] >> 16, (v[3] >> 8) & 0xFF)]),
    0x82: ("PANEL_DSI", dsi_regs),
    0x83: ("PANEL_BRIDGE", lambda w, v: ["chip 0x%04X" % v[0], "firmware 0x%04X" % v[1], "tries %d" % v[2],
                                         "after an on" if v[3] else "at the start"]),
    0x84: ("PANEL_LEVEL", lambda w, v: ["level %d%%" % v[0], "cap %d%%" % v[1], "high %d" % v[2],
                                        "dark %d" % v[3] if v[3] <= 1 else "CON1 read back " + h(v[3])]),
    0x85: ("PANEL_CAP", lambda w, v: ["cap %d%%" % v[0], "was %d%%" % v[1], "level %d%%" % v[2],
                                      "high %d" % v[3]]),
    0x86: ("PANEL_GPIO_OPEN", lambda w, v: ["asked %s" % roles(v[0]), "open %s" % roles(v[1]),
                                            "open before %s" % roles(v[2])]),
    0x87: ("PANEL_GPIO", lambda w, v: ["%s (GPIO%d)" % (role(v[0]), v[1]), "to %d" % v[2], "write %d" % v[3]]),
    0x88: ("PANEL_OFF_BL", lambda w, v: [depth(v[0]), "pins done %s" % roles(v[1]), "%d ms" % v[2]]),
    0x89: ("PANEL_OFF_DSI", lambda w, v: ["MODE_CTRL before " + h(v[0]), "busy polls %d" % v[1],
                                          "INTSTA " + h(v[2]), lanes(v[3])]),
    0x8A: ("PANEL_OFF_RAILS", lambda w, v: ["pins done %s" % roles(v[0]), "%d ms" % v[2]]),
    0x8B: ("PANEL_OFF", panel_summary),
    0x8C: ("PANEL_ON_RAILS", lambda w, v: ["pins done %s" % roles(v[0]), "waited %d ms" % v[1],
                                           "%d ms" % v[2]]),
    0x8D: ("PANEL_ON_DSI", dsi_regs),
    0x8E: ("PANEL_ON_BL", lambda w, v: [depth(v[0]), "pins done %s" % roles(v[1]), "%d ms" % v[2]]),
    0x8F: ("PANEL_ON", panel_summary),
    0x90: ("PANEL_UNWIND", lambda w, v: ["after " + named_step(v[0]), "now " + panel_state(v[1]),
                                         "pins done %s" % roles(v[2]), "waited %d ms" % v[3]]),
    0x91: ("PANEL_FOUND", lambda w, v: ["was " + panel_state(v[0]), "now " + panel_state(v[1]),
                                        "MODE_CTRL " + h(v[2]), "START %s, open %s" % (
                                            h(v[3] & 0xFF), roles(v[3] >> 8))]),
    0x92: ("PANEL_STOP", lambda w, v: [panel_state(v[0]), "offs %d" % v[1], "ons %d" % v[2],
                                       "unwinds %d" % v[3]]),
    0x93: ("PANEL_ULPS", lambda w, v: ["LCCON " + h(v[0]), "LD0CON " + h(v[1])]),
    0x94: ("PANEL_PREPARE", lambda w, v: ["changed " + h(v[0]), "remaining " + h(v[1]),
                                          "LCCON " + h(v[2]), "LD0CON " + h(v[3])]),
    0x95: ("PANEL_POWER", lambda w, v: [("adapter" if v[0] & 1 else "child") +
                                        (" D0" if v[0] & 2 else " off"), "action %d" % v[1],
                                        "adapter " + ("off" if v[2] & 1 else "D0"),
                                        "child " + ("off" if v[2] & 2 else "D0"),
                                        panel_state(v[3] & 255) + " -> " + panel_state(v[3] >> 8)]),
    0x96: ("PANEL_TIMING", lambda w, v: ["changed " + h(v[0]), "remaining " + h(v[1]),
                                         "VACT_NL saved %d read %d" % (v[2], v[3])]),
    0x97: ("PANEL_ACPI", lambda w, v: ["roles %s (%s)" % (h(v[0]), roles(v[0])),
                                       "GpioIo %d, PNLG entries %d" % (v[1], v[2])]),
    0xA0: ("SCAN_RESOURCES", lambda w, v: ["blocks %s (%s)" % (h(v[0]), bits(v[0], DISP_BLOCKS)),
                                           "interrupts %d, GSIV 333 %d" % (v[1] & 0xFFFF, v[1] >> 16),
                                           "first vector %d" % v[2], "last vector %d" % v[3]]),
    0xA1: ("SCAN_FIND", scan_find),
    0xA2: ("SCAN_CHECK", lambda w, v: ["why " + why(SCAN_WHY)(v[0]), "RDMA0 GLOBAL_CON " + h(v[1]),
                                       "DSI0 MODE_CTRL " + h(v[2]),
                                       "OVL states %s, last row %d" % (bits(v[3] & 0xFFFF, OVL_FSM), v[3] >> 16)]),
    0xA3: ("SCAN_BUFFERS", lambda w, v: ["back buffers %d" % v[0], "bytes %d" % v[1], "first " + h(v[2]),
                                         "last " + h(v[3])]),
    0xA4: ("SCAN_MODE", lambda w, v: ["mode " + SCAN_MODE.get(v[0], str(v[0])), "why " + why(SCAN_WHY)(v[1]),
                                      "ScanOut %d, blocks %s" % (v[2] & 0xFF, bits(v[2] >> 8, DISP_BLOCKS)),
                                      "lines %d, active %d" % (v[3] & 0xFFFF, v[3] >> 16)]),
    0xA5: ("SCAN_LOCK", lambda w, v: ["%d.%03d Hz" % (v[0] // 1000, v[0] % 1000),
                                      "largest residual %.1f us" % (v[1] / 10.0), "samples %d" % v[2],
                                      "relearned %d, skipped %d" % (v[3] & 0xFFFF, v[3] >> 16)]),
    0xA6: ("SCAN_IRQ", scan_irq),
    0xA7: ("SCAN_FALLBACK", lambda w, v: ["why " + why(SCAN_WHY)(v[0]), "from " + SCAN_MODE.get(v[1], str(v[1])),
                                          "latches %d" % v[2], "deferred %d" % v[3]]),
    0xA8: ("SCAN_ROTATE", lambda w, v: ["turned %d" % v[0],
                                        {1: "copied as it is", 2: "copied turned"}.get(v[1], str(v[1])),
                                        "primary %dx%d" % (v[2] >> 16, v[2] & 0xFFFF), "path %d" % v[3]]),
    0xA9: ("SCAN_POWER", lambda w, v: ["D0" if v[0] else "leaving D0", "mode " + SCAN_MODE.get(v[1], str(v[1])),
                                       "FRAME_DONE to re-enable %d" % v[2], "why " + why(SCAN_WHY)(v[3])]),
    0xAA: ("SCAN_STOP", lambda w, v: ["latches %d" % v[0], "copies %d" % v[1],
                                      "deferred %d, late %d" % (v[2] & 0xFFFF, v[2] >> 16),
                                      "in place %d, stale %d" % (v[3] & 0xFFFF, v[3] >> 16)]),
    0xAB: ("COLOR_PATH", lambda w, v: ["RDMA0_SOUT %d DITHER0_MOUT %d RDMA0_SEL_IN %d DSI0_SEL_IN %d" % (
                                           v[0] & 0xFF, (v[0] >> 8) & 0xFF, (v[0] >> 16) & 0xFF, v[0] >> 24),
                                       "CG_CON0 " + h(v[1]),
                                       "in path %d, %s" % (v[2] & 1, COLOR_WHY.get(v[2] >> 8, "?")),
                                       "blocks %s" % bits(v[3], DISP_BLOCKS)]),
    0xAC: ("COLOR_STATE", lambda w, v: [en_cfg("CCORR0", v[0]), "CCORR0 SIZE " + h(v[1]), en_cfg("GAMMA0", v[2]),
                                        en_cfg("DITHER0", v[3])]),
    0xAD: ("COLOR_STATE2", lambda w, v: ["COLOR0 CFG_MAIN " + h(v[0]), en_cfg("AAL0", v[1]),
                                         en_cfg("POSTMASK0", v[2]), "DITHER0 REG15 " + h(v[3])]),
    0xAE: ("COLOR_SET", color_set),
    0xAF: ("SCAN_IOMMU", scan_iommu),
    0xC0: ("RPM_DECLARE", lambda w, v: ["runtime power %d" % v[0], "components %d" % v[1],
                                        "F1 latency %d us" % v[2], "F1 residency %d ms" % v[3]]),
    0xC1: ("RPM_F", rpm_f),
    0xC2: ("RPM_OFF", lambda w, v: [rpm_why(v[0]), "off number %d" % v[1], "%d us" % v[2], "longest %d us" % v[3]]),
    0xC3: ("RPM_ON", rpm_on),
    0xC4: ("RPM_BUSY", lambda w, v: ["running %d" % v[0], "queued %d" % v[1], "put back %d times" % v[2],
                                     rpm_why(v[3])]),
    0xC5: ("RPM_WAKE", lambda w, v: ["in F%d" % v[0], "wake %d" % v[1], "requests %d" % v[2]]),
    0xC6: ("RPM_SLOW", lambda w, v: ["%d us" % v[0], "declared %d us" % v[1], "slow %d times" % v[2],
                                     "on number %d" % v[3]]),
    0xC7: ("RPM_TDR", lambda w, v: ["resets while held %d" % v[0], "node %s" % (
        "all" if v[1] == 0xFFFFFFFF else "%d" % v[1]), "GPU powered %d" % v[2]]),
    0xC8: ("RPM_CONTROL", lambda w, v: ["%s {%08X-...}" % (RPM_CONTROL.get(v[0], "unknown"), v[0]),
                                        "in %d bytes" % v[1], "out %d bytes" % v[2], "call %d" % v[3]]),
    0xC9: ("RPM_REFUSED", lambda w, v: ["component %d" % v[0], "F%d" % v[1]]),
    0xCA: ("RPM_STOP", lambda w, v: ["offs %d" % v[0], "ons %d" % v[1], "longest F0 %d us" % v[2],
                                     "entries left out %d" % v[3]]),
    0xB0: ("SCAN_FLIP", scan_flip),
    0xB1: ("SCAN_VISIBILITY", lambda w, v: ["visible" if v[0] else "hidden", "on %d" % v[1],
                                           "off %d" % v[2], "flips %d" % v[3]]),
    0xB2: ("SCAN_PAINT", lambda w, v: ["visible" if v[0] & 1 else "hidden", "selected" if v[0] & 2 else "unselected",
                                      "kind %d" % v[1], "offscreen updates %d" % v[2], "flips %d" % v[3]]),
}
for _n in range(4):
    STEPS[0x23 + _n] = ("MFG_ON(%d)" % _n, mfg_on_off)
    STEPS[0x34 + _n] = ("MFG_OFF(%d)" % _n, mfg_on_off)
# 0xD0..0xDF: the operating point
STEPS.update({
    0xD0: ("DVFS_START", dvfs_start),
    0xD1: ("OPP", opp_change),
    0xD2: ("OPP_REFUSED", opp_refused),
    0xD3: ("OPP_CAP", opp_cap),
    0xD4: ("OPP_SUMMARY", opp_summary),
    0xD5: ("DVFS_STOP", dvfs_stop),
})


START = 0x01
GUARD = 0x72
PROBATION = 0x73
GUARD_OVERRIDE = 2
GUARD_PROBATION = 5
GUARD_OTHER = 6


def in_sequence(step):
    """MtStepInSequence: the power sequences and the lease around them, the GPU's start and stop, its
    runtime power, the display's first reads."""
    return 0x20 <= step <= 0x41 or 0x50 <= step <= 0x60 or step in (0x06, 0x07, 0x81, 0x82, 0xA4, 0xC2, 0xC3)


# The start guard is malikm's and maliwddm's; mtkvcu (writer V) has none.
GUARDED = (ord("W"), ord("K"))


def guarded(r):
    """A record the start guard reads: GPU0's, which has entries of malikm or
    maliwddm, or none yet. mtkvcu's, in its own value, gets no verdict."""
    return not r.entries or any(e["writer"] in GUARDED for e in r.entries)


def guard_lines(r):
    if not guarded(r):
        return []
    hung, step, seq, w, by, bld = r.guard()
    if not hung:
        if step == 0:
            return ["start guard: the next start goes on (no step of the sequences in the ring)"]
        return ["start guard: the next start goes on (the newest step of the sequences, seq %d %s, came back)" %
                (seq, step_name(step))]
    out = ["start guard: THE NEXT START REFUSES: seq %d %s by %s did not come back" % (
        seq, step_name(step), who(w))]
    if by is not None:
        out.append("  carried by the GUARD entry seq %d%s" % (
            by["seq"], "; the BEGIN itself is no longer in the ring" if seq < r.next - CAPACITY + 1 else ""))
    if bld:
        out.append("  it hung maliwddm build %d: a start of another build goes on" % bld)
    out.append("  to try once anyway: Mt6789GuardOverride = 1 (REG_DWORD) under the driver's service Parameters key")
    return out


def fields(e):
    s = e["step"] & ~BEGIN
    if s not in STEPS:
        return ["V %s" % " ".join(h(x) for x in e["v"])]
    fn = STEPS[s][1]
    if e["step"] & BEGIN:
        # A BEGIN entry carries what the step knew before it ran.
        if s == 0x50:
            return ["expected 0x%04X" % e["v"][1]]
        if s == 0x06:
            return [spm_op(e["v"][0])]
        if s == 0x40:
            return ["failed step " + named_step(e["v"][0])]
        if s in (0xC2, 0xC3):
            return [rpm_why(e["v"][0]), "number %d" % e["v"][1]]
        return [] if not any(e["v"]) else ["V %s" % " ".join(h(x) for x in e["v"])]
    if fn is spm_enter:
        return spm_enter(e["writer"], e["v"], e["status"])
    if fn is mfg_on_off:
        return mfg_on_off(e["writer"], e["v"])
    return fn(e["writer"], e["v"])


# ---- the video codec: mtkvcu on VCU0, writer V (docs/MT6789-VIDEO.md section 5) ----

VCU_START = 0xE0
VCU_STOP = 0xEF
# VCU_START's V[0]: a bit each for the _CRS ranges, in section 6's order.
VCU_RANGES = [(1 << i, n) for i, n in enumerate(
    ["VDEC", "VDEC_FMT", "larb7", "VENC_SYS", "VENC", "SMI", "IOMMU", "GCE", "larb0", "larb1", "VENC_CLK"])]
VCU_DOMAIN = {1: "VDEC", 2: "VENC"}
VCU_CODEC_ACTION = {0: "get", 1: "put", 2: "drop instance", 3: "drain"}
VCU_DECODE_EVENT = {1: "a decoder asked for", 2: "a register refused"}
VCU_REGISTER_OP = {0: "query", 1: "read", 2: "write"}
VCU_CODEC = {1: "H.264", 2: "HEVC", 3: "HEIF", 4: "VP8", 5: "VP9", 6: "MPEG-4", 7: "H.263", 8: "MPEG-1/2"}
# VCU_DEVINFO's V[0] (drivers/mtkvcu/vcu_devinfo.h).
VCU_DEVINFO_KIND = {0: "none: no DVIN or an empty buffer, no file", 1: "served",
                    2: "DVIN failed or not LK's devinfo, no file"}
VCU_IOMMU_EVENT = {0: "as found", 1: "OVL ports as found", 2: "taken", 3: "a table in use: left alone, no lease",
                   4: "restored", 5: "given up at the stop", 6: "no memory for the tables",
                   7: "no GSIV 335: not taken", 8: "interrupts off for 10 s", 9: "SMI common as found"}
# VCU_IOMMU 3's V[2]: the OVL ports translating, in event 1's order.
VCU_OVL_PORTS = [(1, "larb0 port 1"), (2, "larb0 port 2"), (4, "larb1 port 0"), (8, "larb1 port 1")]


def port(name, v):
    return "%s 0x%X (%s)" % (name, v, "translates" if v & 1 else "bypass")


def vcu_iommu(w, v):
    e = v[0] & 0xFF
    f = ["%d (%s)%s" % (e, VCU_IOMMU_EVENT.get(e, "?"), ", DISP taken to be on" if v[0] & 0x100 else "")]
    if e == 0:
        f += ["PT_BASE " + h(v[1]), "CTRL " + h(v[2]),
              "INT_CONTROL0 0x%X, INT_MAIN_CONTROL 0x%X" % (v[3] & 0xFFFF, v[3] >> 16)]
    elif e == 1:
        f += [port("larb0 port 1", v[1] & 0xFFFF), port("port 2", v[1] >> 16),
              port("larb1 port 0", v[2] & 0xFFFF), port("port 1", v[2] >> 16), "FAULT_ST1 " + h(v[3])]
    elif e == 2:
        f += ["PT_BASE written " + h(v[1]), "read back " + h(v[2]), "second levels %d" % v[3]]
    elif e == 3:
        f += ["PT_BASE " + h(v[1]),
              "translating: " + (", ".join(n for b, n in VCU_OVL_PORTS if v[2] & b) or "none")]
    elif e == 4:
        f += ["PT_BASE read back " + h(v[1]),
              "for the display's ports" if v[2] else "for the codec's ports", "table gone %d times" % v[3]]
    elif e == 5:
        f += ["faults %d" % v[1], "last FAULT_ST1 " + h(v[2]), "last fault address " + h(v[3])]
    elif e == 6:
        f += ["bytes asked for %d" % v[1]]
    elif e == 7:
        f += ["interrupts %d" % v[1], "first vector %d" % v[2], "last vector %d" % v[3]]
    elif e == 8:
        f += ["pauses %d" % v[1], "last FAULT_ST1 " + h(v[2]), "last fault address " + h(v[3])]
    elif e == 9:
        f += ["0x100 0x%X" % (v[1] & 0xFFFF), "0x300 0x%X" % (v[1] >> 16),
              "0x220 " + h(v[2]), "0x234 " + h(v[3])]
    return f


def vcu_decode(w, v):
    event = v[0]
    details = ["%d (%s)" % (event, VCU_DECODE_EVENT.get(event, "?"))]
    if event == 1:
        details += ["codec %d (%s)" % (v[1], VCU_CODEC.get(v[1], "?")),
                    "%dx%d" % (v[2] & 0xFFFF, v[2] >> 16), "requests %d" % v[3]]
    elif event == 2:
        details += ["offset 0x%X" % v[1], VCU_REGISTER_OP.get(v[2], "op %d" % v[2]), "value " + h(v[3])]
    return details


def vcu_lease(w, v):
    if v[0] == 1:
        return ["display lease acquired", "window " + h(v[1]), "framebuffer " + h(v[2]),
                "framebuffer bytes 0x%X" % v[3]]
    if v[0] == 2:
        return ["display lease released", "maps %d, unmaps %d" % (v[1] & 0xFFFF, v[1] >> 16),
                "invalidations %d, timeouts %d" % (v[2] & 0xFFFF, v[2] >> 16),
                "faults %d, port switches %d" % (v[3] & 0xFFFF, v[3] >> 16)]
    return ["event %d" % v[0]]


def fw_version(v):
    text = struct.pack("<I", v).split(b"\0")[0]
    if text and all(32 <= c < 127 for c in text):
        return '%s ("%s")' % (h(v), text.decode("ascii"))
    return h(v)


def vcu_service(w, v):
    if v[1]:
        return ["process %d" % v[0], "attached"]
    return ["process %d" % v[0], "gone", "messages sent %d" % v[2], "timeouts %d" % v[3]]


STEPS.update({
    VCU_START: ("VCU_START", lambda w, v: ["ranges %s (%s)" % (h(v[0]), bits(v[0], VCU_RANGES)),
                                           "memory ranges %d" % v[1], "interrupts %d" % v[2],
                                           "at no known address %d" % v[3]]),
    0xE1: ("VCU_SPM_LEASE", lambda w, v: ["interface version %d" % v[0] if v[0] else
                                          "no codec lease on SPM0"]),
    0xE2: ("VCU_POWER", lambda w, v: ["%s (%d)" % (VCU_DOMAIN.get(v[0], "?"), v[0]), "on" if v[1] else "off",
                                      "PWR_CON after " + h(v[2]), "bus protection after " + h(v[3])]),
    0xE3: ("VCU_LARB", lambda w, v: ["larb %d" % v[0], "ports enabled " + mask_count(v[1]),
                                     "port 0 MMU_EN before %d" % v[2], "after %d" % v[3]]),
    0xE4: ("VCU_IOMMU", vcu_iommu),
    0xE5: ("VCU_SERVICE", vcu_service),
    0xE6: ("VCU_HELLO", lambda w, v: ["firmware " + fw_version(v[0]), "decoder capability " + h(v[1]),
                                      "encoder capability " + h(v[2]), "hellos %d" % v[3]]),
    0xE7: ("VCU_IPI_TIMEOUT", lambda w, v: ["IPI %d" % v[0], "message " + h(v[1]), "instance %d" % v[2],
                                            "waited %d ms" % v[3]]),
    0xE8: ("VCU_IRQ", lambda w, v: ["%s (%d)" % (VCU_DOMAIN.get(v[0], "?"), v[0]), "status " + h(v[1])] +
                                      (["IRQ result " + h(v[2])] if v[2] else [])),
    0xE9: ("VCU_MAP", lambda w, v: ["offset 0x%X" % v[0], "length 0x%X" % v[1], "maps %d" % v[2]]),
    0xEA: ("VCU_LEASE", vcu_lease),
    0xEB: ("VCU_DEVINFO", lambda w, v: ["%d (%s)" % (v[0], VCU_DEVINFO_KIND.get(v[0], "?")), "bytes %d" % v[1],
                                        "count %d" % v[2], "word 3 " + h(v[3])]),
    0xEC: ("VCU_DECODE", vcu_decode),
    0xED: ("VCU_CODEC_POWER", lambda w, v: [VCU_CODEC_ACTION.get(v[0], "?"),
                                             "both engines" if v[0] == 3 else VCU_DOMAIN.get(v[1] + 1, "?"),
                                             "instance %d" % v[2], "Vcore vote %d µV" % v[3]]),
    0xEE: ("VCU_GCE", lambda w, v: ["codec %s" % {0: "VDEC", 1: "VENC"}.get(v[0], "?"),
                                       "core %d" % v[1], "flush order %d" % v[2], "result " + h(v[3])]),
    VCU_STOP: ("VCU_STOP", lambda w, v: ["messages sent %d" % v[0], "timeouts %d" % v[1], "hellos %d" % v[2]] +
               (["buffer cleanup " + h(v[3])] if v[3] else [])),
})


# ---- the ring ----

class Ring:
    def __init__(self, data):
        if len(data) < HEADER:
            raise ValueError("%d bytes, not a record" % len(data))
        (self.magic, self.version, self.header_size, self.entry_size, self.capacity, self.next,
         self.session) = struct.unpack_from("<IHHHHII", data, 0)
        self.size = len(data)
        problems = []
        if self.magic != MAGIC:
            problems.append("magic 0x%08X, not 0x%08X" % (self.magic, MAGIC))
        if (self.version, self.header_size, self.entry_size, self.capacity) != (VERSION, HEADER, ENTRY, CAPACITY):
            problems.append("version %d, header %d, entry %d, capacity %d" % (
                self.version, self.header_size, self.entry_size, self.capacity))
        if len(data) != BYTES:
            problems.append("%d bytes, not %d" % (len(data), BYTES))
        if problems:
            raise ValueError("not a version 1 record: " + "; ".join(problems))
        self.entries = []
        self.writing = 0
        for i in range(CAPACITY):
            seq, writer, sess, step, status, t, v0, v1, v2, v3 = struct.unpack_from(
                "<IBBHIIIIII", data, HEADER + i * ENTRY)
            if seq == 0:
                if writer or step:
                    self.writing += 1
                continue
            self.entries.append({"seq": seq, "slot": i, "writer": writer, "session": sess, "step": step,
                                 "status": status, "time": t, "v": (v0, v1, v2, v3)})
        self.entries.sort(key=lambda e: e["seq"])
        # Entry number Next went to slot (Next - 1) % 511.
        self.misplaced = [e for e in self.entries if (e["seq"] - 1) % CAPACITY != e["slot"] or e["seq"] > self.next]
        self.lost = max(0, self.next - CAPACITY)

    def guard(self):
        """What the next start's guard finds: MtGuardScan in drivers/common/mt6789_calc.c.

        (hung, step, seq, who, by_guard, build): the newest entry of the sequences,
        or the newest GUARD entry that refused for a hang, which carries the step it
        refused on. A refusal of the probation carries nothing: nothing hung. build:
        the maliwddm that wrote it, 0 not known."""
        slots = {e["slot"]: e for e in self.entries}
        oldest = self.next - CAPACITY + 1 if self.next > CAPACITY else 1

        def start_build(seq, w):
            # StartBuild: V[0] of the session's START, at or before the entry.
            if w & 0xFF != ord("W") or seq > self.next:
                return 0
            for s in range(seq, oldest - 1, -1):
                e = slots.get((s - 1) % CAPACITY)
                if e and e["seq"] == s and e["step"] == START and e["writer"] | e["session"] << 8 == w:
                    return e["v"][0] & 0xFFFF
            return 0

        for seq in range(self.next, oldest - 1, -1):
            e = slots.get((seq - 1) % CAPACITY)
            if e is None or e["seq"] != seq:
                continue
            step = e["step"] & ~BEGIN
            if step == GUARD:
                if not e["status"] & 0x80000000:      # NT_SUCCESS: it let its start go on
                    continue
                if e["v"][3] == GUARD_PROBATION:
                    continue
                w = e["v"][2] & 0xFFFF
                return True, e["v"][0], e["v"][1], w, e, e["v"][2] >> 16 or start_build(e["v"][1], w)
            if not in_sequence(step):
                continue
            w = e["writer"] | e["session"] << 8
            return bool(e["step"] & BEGIN), step, seq, w, None, start_build(seq, w)
        return False, 0, 0, 0, None, 0

    def starts(self):
        """The entries in runs of one Session byte, in Seq order."""
        runs = []
        for e in self.entries:
            if runs and runs[-1][0]["session"] == e["session"]:
                runs[-1].append(e)
            else:
                runs.append([e])
        return runs


def entry_line(e, t0):
    flag = "BEGIN" if e["step"] & BEGIN else ""
    name = "0x%02X %s" % (e["step"] & ~BEGIN, step_name(e["step"]))
    wr = chr(e["writer"]) if 32 < e["writer"] < 127 else "?"
    line = "%6d %9d ms %+7d  %s  %-5s %-17s %s" % (e["seq"], e["time"], e["time"] - t0, wr, flag, name,
                                                status_name(e["status"]))
    f = fields(e)
    return line + ("\n" + " " * 33 + "; ".join(f) if f else "")


def summary(run, is_last):
    first, last = run[0], run[-1]
    writers = sorted({WRITERS.get(e["writer"], "writer 0x%02X" % e["writer"]) for e in run})
    out = ["start (session byte %d), %s: %d entries, seq %d to %d, %d to %d ms since boot" % (
        first["session"], ", ".join(writers), len(run), first["seq"], last["seq"], first["time"], last["time"])]
    if first["step"] not in (0x01, VCU_START):
        out.append("  its beginning is not kept (the ring wrapped over it)")
    count = None
    for e in run:
        if failed(e["status"]) and not e["step"] & BEGIN:
            out.append("  failed: seq %d %s %s" % (e["seq"], step_name(e["step"]), status_name(e["status"])))
        if e["step"] == PROBATION:
            count = e
            out.append("  on probation: start %d of %d%s%s" % (
                e["v"][0], e["v"][1], build(e["v"][2]), "" if not failed(e["status"]) else ", the count NOT written (%s)" %
                status_name(e["status"])))
        if e["step"] == GUARD and failed(e["status"]) and e["v"][3] == GUARD_PROBATION:
            out.append("  REFUSED BY THE PROBATION: %s; nothing hung, the GPU was not powered" % (
                "start %d of %d" % (count["v"][0], count["v"][1]) if count else "no PROBATION entry before it"))
        elif e["step"] == GUARD and failed(e["status"]):
            out.append("  REFUSED BY THE START GUARD: %s at seq %d did not come back; the GPU was not powered" % (
                step_name(e["v"][0]), e["v"][1]))
        elif e["step"] == GUARD and e["v"][3] == GUARD_OVERRIDE:
            out.append("  started on the override: the guard had %s at seq %d" % (step_name(e["v"][0]), e["v"][1]))
        elif e["step"] == GUARD and e["v"][3] == GUARD_OTHER:
            out.append("  started after another build's hang: %s at seq %d%s" % (
                step_name(e["v"][0]), e["v"][1], build(e["v"][2] >> 16)))
    if last["step"] & BEGIN:
        out.append("  ENDS AT A BEGIN: seq %d %s did not come back%s" % (
            last["seq"], step_name(last["step"]),
            " (the newest entry: the start hung there or the record stopped)" if is_last else
            " before the next start"))
    elif last["step"] & ~BEGIN not in (0x71, 0x08, VCU_STOP):
        out.append("  ends at %s, without a stop: the rest was not flushed before the next start" %
                   step_name(last["step"]))
    else:
        out.append("  ends at %s" % step_name(last["step"]))
    return out


def decode(data, args, where):
    r = Ring(data)
    print("record from %s" % where)
    print("  %d entries written since the ring was made (Next), %d starts (Session); %d kept%s" % (
        r.next, r.session, len(r.entries),
        ", the %d oldest overwritten" % r.lost if r.lost else ""))
    if r.writing:
        print("  %d slot(s) were being written when the value was read (Seq 0)" % r.writing)
    if r.misplaced:
        print("  %d entry(ies) are not in the slot their Seq gives: the value is torn or not one ring" %
              len(r.misplaced))
    for line in guard_lines(r):
        print(line)
    all_runs = r.starts()
    runs = all_runs
    if args.session is not None:
        runs = [run for run in runs if run[0]["session"] == args.session & 0xFF]
    if args.last:
        runs = runs[-args.last:]
    for run in runs:
        print()
        for line in summary(run, run is all_runs[-1]):
            print(line)
        if args.summary:
            continue
        print("   seq      time     +ms  W  flag  step              status")
        t0 = run[0]["time"]
        for e in run:
            if args.raw:
                print("%6d %9d ms  %s %04X %08X %s" % (e["seq"], e["time"], chr(e["writer"]), e["step"],
                                                      e["status"], " ".join(h(x) for x in e["v"])))
            else:
                print(entry_line(e, t0))
    return r


# ---- inputs ----

HEXLINE = re.compile(r'^\s*"%s"\s*=\s*hex:(.*)$' % VALUE, re.I)


def from_reg_export(text):
    """Each "Mt6789Record"=hex:... with the key it is under."""
    found = []
    key = None
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line = lines[i]
        if line.startswith("[") and line.rstrip().endswith("]"):
            key = line.strip()[1:-1]
        m = HEXLINE.match(line)
        if m:
            hexs = m.group(1)
            while hexs.rstrip().endswith("\\") and i + 1 < len(lines):
                hexs = hexs.rstrip()[:-1]
                i += 1
                hexs += lines[i].strip()
            data = bytes(int(b, 16) for b in hexs.replace(" ", "").split(",") if b)
            found.append((key, data))
        i += 1
    return found


def from_reg_query(text):
    found = []
    key = None
    for line in text.splitlines():
        if line.startswith("HKEY_"):
            key = line.strip()
        m = re.match(r"^\s*%s\s+REG_BINARY\s+([0-9A-Fa-f]*)\s*$" % VALUE, line)
        if m:
            found.append((key, bytes.fromhex(m.group(1))))
    return found


def text_of(raw):
    if raw[:2] in (b"\xff\xfe", b"\xfe\xff"):
        return raw.decode("utf-16")
    if len(raw) > 4 and raw[1:2] == b"\0" and raw[3:4] == b"\0":
        return raw.decode("utf-16-le")
    return raw.decode("latin-1")


def hive_header(path):
    with open(path, "rb") as f:
        b = f.read(48)
    seq1, seq2 = struct.unpack_from("<II", b, 4)
    return seq1, seq2


SERVICE_VALUES = ("Mt6789GuardOverride", "Mt6789Probation", "Mt6789ProbationBoots", "Mt6789ProbationBuild")


def hive_value(hive, path, name):
    try:
        return hive.get_key(path).get_value(name)
    except Exception:
        return None


def guard_values(hive, cs, inst):
    """The guard's values in one control set, as tools/device-round reads them."""
    parts = []
    dp = "\\%s\\Enum\\ACPI\\HANA678E\\%s\\Device Parameters" % (cs, inst)
    for drv, key in (("malikm", dp), ("maliwddm", dp + "\\maliwddm")):
        v = hive_value(hive, key, "Mt6789Guard")
        if isinstance(v, int):
            parts.append("%s Mt6789Guard %s" % (drv, "0 (went on)" if v == 0 else "0x%08X (refused)" % (v & 0xFFFFFFFF)))
    for drv in ("malikm", "maliwddm"):
        vals = [(n, hive_value(hive, "\\%s\\Services\\%s\\Parameters" % (cs, drv), n)) for n in SERVICE_VALUES]
        vals = dict((n, v) for n, v in vals if v is not None)
        if "Mt6789GuardOverride" in vals:
            parts.append("%s Mt6789GuardOverride %s still set" % (drv, vals["Mt6789GuardOverride"]))
        limit, boots = vals.get("Mt6789Probation"), vals.get("Mt6789ProbationBoots")
        bld = vals.get("Mt6789ProbationBuild")
        if isinstance(limit, int) and limit:
            boots = boots if isinstance(boots, int) else 0
            nxt = min(boots + 1, 0xFFFFFFFF)
            parts.append("%s probation %d of %d starts counted%s; %s" % (
                drv, boots, limit, " for build %d" % bld if isinstance(bld, int) and bld else "",
                "the next start, %d of %d, is refused" % (nxt, limit) if nxt >= limit else
                "the next start is %d of %d" % (nxt, limit)))
    return parts


def from_hive(path):
    try:
        from regipy.registry import RegistryHive
    except ImportError:
        sys.exit("reading a hive needs regipy (pip install regipy)")
    hive = RegistryHive(path)
    current = None
    try:
        sel = hive.get_key("\\Select")
        current = sel.get_value("Current")
    except Exception:
        pass
    found = []
    sets = sorted(k.name for k in hive.root.iter_subkeys() if re.match(r"(?i)^ControlSet\d{3}$", k.name))
    for cs in sets:
        for hid in RECORD_DEVICES:
            try:
                acpi = hive.get_key("\\%s\\Enum\\ACPI\\%s" % (cs, hid))
            except Exception:
                continue
            for inst in acpi.iter_subkeys():
                where = "%s\\Enum\\ACPI\\%s\\%s\\Device Parameters" % (cs, hid, inst.name)
                try:
                    val = hive.get_key("\\" + where).get_value(VALUE)
                except Exception:
                    val = None
                if current is not None and cs.lower() == "controlset%03d" % current:
                    where += " (Select\\Current)"
                if hid == "HANA678E":
                    gv = guard_values(hive, cs, inst.name)
                    if gv:
                        print("%s guard values: %s" % (cs, "; ".join(gv)))
                if isinstance(val, (bytes, bytearray)):
                    found.append((where, bytes(val)))
                else:
                    print("%s: no %s" % (where, VALUE))
    return found


def replay_logs(path, logs):
    from regipy.recovery import apply_transaction_logs
    # The older log first, as Windows alternates between the two.
    logs = sorted(logs, key=lambda p: hive_header(p)[0])
    tmp = tempfile.mkdtemp(prefix="mt6789-record-")
    out = os.path.join(tmp, "SYSTEM.replayed")
    if len(logs) == 2:
        apply_transaction_logs(path, logs[1], logs[0], restored_hive_path=out)
    else:
        apply_transaction_logs(path, logs[0], restored_hive_path=out)
    return tmp, out


def main():
    ap = argparse.ArgumentParser(description="Decode the MT6789 start record (docs/MT6789-RECORD.md).")
    ap.add_argument("file", help="raw value, reg export, reg query output or SYSTEM hive")
    ap.add_argument("--session", type=int, help="only the start(s) with this session number (low byte)")
    ap.add_argument("--last", type=int, help="only the last N starts")
    ap.add_argument("--summary", action="store_true", help="only each start's summary")
    ap.add_argument("--raw", action="store_true", help="entries as raw hex, not decoded")
    ap.add_argument("--apply-logs", action="store_true",
                    help="hive: also replay SYSTEM.LOG1/LOG2 (or --log) into a copy and decode that")
    ap.add_argument("--log", action="append", default=[], help="a transaction log of the hive (twice for both)")
    args = ap.parse_args()

    with open(args.file, "rb") as f:
        raw = f.read()

    if raw[:4] == struct.pack("<I", MAGIC):
        sources = [("raw value " + args.file, raw)]
    elif raw[:4] == b"regf":
        seq1, seq2 = hive_header(args.file)
        dirty = seq1 != seq2
        print("hive %s: sequence numbers %d and %d, %s" % (
            args.file, seq1, seq2, "DIRTY: changes may be only in its .LOG1/.LOG2" if dirty else "clean"))
        sources = [("hive " + k, v) for k, v in from_hive(args.file)]
        if args.apply_logs:
            logs = args.log or [p for p in (args.file + ".LOG1", args.file + ".LOG2",
                                            os.path.splitext(args.file)[0] + ".LOG1",
                                            os.path.splitext(args.file)[0] + ".LOG2") if os.path.isfile(p)]
            logs = list(dict.fromkeys(logs))
            if not logs:
                sys.exit("--apply-logs: no SYSTEM.LOG1 or SYSTEM.LOG2 beside the hive; give them with --log")
            tmp, out = replay_logs(args.file, logs)
            try:
                sources += [("hive with %s replayed: %s" % (", ".join(os.path.basename(p) for p in logs), k), v)
                            for k, v in from_hive(out)]
            finally:
                shutil.rmtree(tmp, ignore_errors=True)
        elif dirty:
            print("  the newest entries may be missing: see --apply-logs, or reg load it on Windows and reg export")
    else:
        text = text_of(raw)
        if re.search(r"(?m)^(Windows Registry Editor|REGEDIT4)", text):
            sources = [("reg export [%s]" % k, v) for k, v in from_reg_export(text)]
        else:
            sources = [("reg query %s" % k, v) for k, v in from_reg_query(text)]

    if not sources:
        print("no %s found in %s" % (VALUE, args.file))
        return 1
    ok = 0
    for i, (where, data) in enumerate(sources):
        if i:
            print("\n" + "=" * 78)
        try:
            decode(data, args, where)
            ok += 1
        except ValueError as e:
            print("%s: %s" % (where, e))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
