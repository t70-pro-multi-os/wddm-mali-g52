#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Run a linked ARM64 maliwddm.sys from DriverEntry to its first jobs and presents, on the
firmware it is built for: the resources and methods of the DSDT, GpuPowerDxe's GPU and its
record, SPM0's power lease (emu_t70.py), with Windows around it (emu_nt.py, emu_dxgk.py).

    verify-start.py --wdk OUT --mu MU --image OUT/maliwddm/maliwddm.sys --report REPORT [CASE ...]

OUT is the output of tools/build-mt6789-arm64.py and MU a Mu-Silicium checkout, whose DSDT
source is compiled here; --dsdt takes a compiled one. Requires pefile, unicorn, ACPICA, gcc
and the LLVM toolchain used by the build. A pass here is not a start on the tablet: the
hardware is modelled, and only as far as its registers are documented.
"""
import collections
import concurrent.futures
import ctypes
import multiprocessing
from pathlib import Path
import re
import struct
import sys
import tempfile
import threading
import time
import traceback

sys.dont_write_bytecode = True
import emu_image
import emu_t70
from emu_dxgk import PARAMS, Boot, Env
from emu_nt import DEVICE_KEY, MS, PAGE, Fault, Registry
from emu_t70 import DSI0, GPU, LAYER, MFGTOP, MMSYS, OVL0, PWM0, RDMA0, Hang

CASES, LIMIT = {}, 90                                       # seconds of real time for one case


def case(fn):
    CASES[fn.__name__] = fn
    return fn


def params(key=PARAMS, **values):
    """The service's Parameters, or the device's, with these values."""
    return Registry({PARAMS: {}, key: {name.lower(): (name, 4, struct.pack("<I", v)) for name, v in values.items()}})


def boot(env, prepare=None, spm=True, **kw):
    b = Boot(env, **kw)
    if prepare:
        prepare(b)
    return b.load(spm)


def started(env, prepare=None, **kw):
    b = boot(env, prepare, **kw)
    status = b.start()
    assert status == 0, f"StartDevice: {status:#x}"
    return b


def refused(env, prepare=None, untouched=False, **kw):
    """A start that fails has to leave the panel to Basic Display: the display neither taken nor written, SPM0's lease
    given back, nothing of the GPU on that was not, nothing left behind. Returns the boot and the status."""
    b = boot(env, prepare, **kw)
    found = b.soc.power.SocOnSet()
    status = b.start()
    assert status >> 31, "the start succeeded"
    assert not b.owned, f"{status:#x} after the display was taken"
    assert not b.soc.writes, f"{status:#x} after writing the display's {b.soc.writes[0][1]:#x}"
    left = b.unload()
    assert not left, left
    assert b.soc.spm.token == 0 or b.soc.spm.poisoned, "SPM0's lease is still held"
    assert b.soc.spm.poisoned or not b.soc.power.SocOnSet() & ~found, f"the GPU is left at {b.soc.power.SocOnSet():#x}"
    assert not untouched or not b.soc.accesses and "Enter" not in b.soc.spm.log, "a register was accessed, or SPM0 entered"
    return b, status


# ---- starting ----

@case
def headers(env):
    """The INF is for GPU0's _HID. What this tree has of the providers' interfaces is what they are built with, comments
    aside: MtkSpm's two leases, of which only the GPU's takes part in a start here, and MtkGpio's GUID."""
    def code(path):
        return re.sub(r"(?s)/\*.*?\*/|//[^\n]*", " ", path.read_text()).split()
    for name in "MfgPowerInterface.h", "VcodecPowerInterface.h":
        assert code(env.headers["spm"].with_name(name)) == code(emu_image.ROOT / "drivers/common" / name), name
    ours, theirs = (emu_t70.guids(h) for h in (emu_image.ROOT / "drivers/maliwddm/panel_gpio.h", env.headers["gpio"]))
    assert list(ours.values()) == list(theirs.values()), "MtkGpio's interface GUID"
    ids = re.findall(r"(?m)^%MW\.DeviceDesc% = \w+,(\S+)", (emu_image.ROOT / "drivers/maliwddm/maliwddm.inf").read_text())
    assert ids and set(ids) == {"ACPI\\" + env.hid}, ids


@case
def start(env):
    """GPU0's ranges, interrupts, pins and methods are what the driver asks for. The GPU is on before the display is
    taken, once, and nothing failed."""
    b = started(env)
    assert (b.sources, b.targets) == (1, 1) and b.owned == [True], b.owned
    (status, v), = b.step("RESOURCES")
    assert status == 0 and v[:2] == [env.K["MT_HAVE_DISPLAY_ALL"], 8], v
    assert b.step("START_DONE") == [(0, [1, 1, 1, 1])], b.step("START_DONE")
    assert not b.failures(), b.failures()
    b.end()


@case
def resources(env):
    """Without any one of its ranges or pins the start fails before a register is touched, as often as Windows tries.
    None of that counts as a try: on the firmware that has them all, it is the first."""
    every = emu_t70.resources(env.acpi((2240, 1400), emu_t70.firmware(env.power))["_CRS"])
    assert [r[0] for r in every] == ["memory"] * 8 + ["interrupt"] * 3 + ["gpio"] * 8, every
    registry = params(Mt6789Probation=3)
    for r in every[:8] + every[-1:]:
        b, status = refused(env, registry=registry, without=[r], untouched=True)
        assert status == 0xC0000182, f"without {r}: {status:#x}"
        registry = b.registry.after_reset()
    b = started(env, registry=registry)
    assert b.registry.get(PARAMS, "Mt6789ProbationBoots") == 1, b.registry.get(PARAMS, "Mt6789ProbationBoots")
    assert b.version == env.K["DXGKDDI_INTERFACE_VERSION_WDDM2_0"], "fell back to WDDM 1.3"
    b.end()


@case
def provider(env):
    """Without SPM0's power lease, or with one of another layout, version or owner, the start fails before the display."""
    def other(b):
        b.soc.spm.guid = bytes(16)

    def bigger(b):
        b.soc.spm.size += 8
    refused(env, spm=False)
    for prepare in (other, bigger, lambda b: b.soc.spm.refuse.update(Acquire=0x80000011)):
        refused(env, prepare)


# What of the model (model.h, STUCK_*) a power-on meets, and for which domain or rail.
STUCK = [("POWER_ON", 0), ("POWER_ON", 3), ("SRAM_ACK", 0), ("SRAM_ACK", 3), ("PROT_CLEAR", 0), ("REF", 0), ("PLL", 0), ("MUX", 0),
         ("BG3D", 0), ("TOP_CFG", 0), ("DCM", 0), ("RAIL_ON", 0), ("RAIL_ON", 1), ("DA", 1), ("MAINPLL", 0), ("ACP", 0)]


@case
def gpu(env):
    """A GPU that does not come up fails the start before the display: SPM0 refusing, any one of the PMIC's or SPM0's
    accesses or of the power sequence's steps failing, a reset that never ends, another GPU, the display refused."""
    calls = started(env, found=1).nt.counts
    faults = {name + " refused": lambda b, name=name: b.soc.spm.refuse.update({name: 0xC00000A3}) for name in ("Enter", "Read32")}
    for name in "PmicRead16", "PmicWrite16", "Read32", "Write32":
        n = calls[f"{emu_t70.Spm0.KIND}.{name}"]
        assert n, name
        faults.update({f"{name} {i} of {n}": lambda b, name=name, i=i: b.soc.spm.refuse.update({name: (i, 0xC0000185)})
                       for i in (1, n // 2, n - 3)})        # the last three reads are only for the record
    faults.update({f"{what} {arg} stuck": lambda b, what=what, arg=arg: b.soc.power.soc_stick(b.soc.power.stuck[what], arg)
                   for what, arg in STUCK})
    faults.update({"no end of a reset": lambda b: setattr(b.soc, "resets", False), "another GPU": lambda b: setattr(b.soc, "ident", 0x74021000),
                   "the display refused": lambda b: setattr(b, "refuse_post", 0xC0000001)})
    failed = []
    for name, fault in faults.items():
        try:
            refused(env, fault, found=1)
        except AssertionError as e:
            failed.append(f"{name}: {e}")
    assert not failed, failed


@case
def firmware(env):
    """However the firmware leaves the GPU the start brings it up. One that GpuPowerDxe turned on is taken over as it is,
    also while SPM0 has no way to the PMIC yet."""
    for found in (None, *range(env.power.soc_states())):
        b = started(env, found=found)
        assert b.step("START_DONE") == [(0, [1, 1, 1, 1])], (found, b.step("START_DONE"))
    b = started(env, lambda b: b.soc.spm.refuse.update(Pmic=0xC00000BB))
    assert b.step("START_DONE") == [(0, [1, 1, 1, 1])], b.step("START_DONE")
    assert b.desktop().draw(1)

    # Without GpuPowerDxe's successful power-on record, SPM0 cannot attest
    # the rails through PMIC, so this start must stay with Basic Display.
    b, status = refused(env, lambda b: b.soc.spm.refuse.update(Pmic=0xC00000BB), found=0)
    assert status == 0xC00000BB, f"PMIC denied without a firmware power-on record: {status:#x}"

    # A record whose result is not RES_POWERED is not evidence either, even
    # when the firmware had powered the GPU. Keep the GPU and display untouched.
    def deny_unverified_handoff(b):
        b.soc.spm.refuse.update(Pmic=0xC00000BB)
        size, page = b.methods.args
        invalid = bytearray(page)
        result = env.record.start + 0x08  # GRES, the firmware's recorded result
        invalid[result:result + 4] = bytes(4)
        devinfo = b.methods.keywords.get("devinfo", True)
        b.methods = lambda clocks=emu_t70.PWM_ON: env.acpi(size, bytes(invalid), clocks, devinfo)

    b, status = refused(env, deny_unverified_handoff)
    assert status == 0xC00000BB, f"PMIC denied with an unverified firmware record: {status:#x}"


@case
def gates(env):
    """A display block without its clock hangs the SoC when touched. The driver starts without that block."""
    def gate(bit):
        def prepare(b):
            b.soc.disp[MMSYS + 0x100] |= 1 << bit
        return prepare
    b = started(env, lambda b: setattr(b.soc, "pwm_clock", False)).desktop()
    b.power(0)
    b.power(1)
    b.end()
    for bit in emu_t70.GATES.values():
        b = started(env, gate(bit))
        b.power(0)
        b.power(1)
        b.end()


# ---- after a hang ----

@case
def hang(env):
    """A block that stops the SoC at its first access does so once: the next starts are refused before anything is
    touched, until the override allows one more."""
    for block in (MFGTOP, GPU, MMSYS, OVL0, RDMA0, DSI0, PWM0):
        b = boot(env, lambda b: setattr(b.soc, "stuck", block))
        try:
            raise AssertionError(f"{block:#x} was not touched: {b.start():#x}")
        except Hang:
            registry = b.registry.after_reset()
        for _ in range(2):
            b, status = refused(env, registry=registry, untouched=True)
            assert status == env.K["MT_GUARD_STATUS"], f"after a hang at {block:#x}: {status:#x}"
            registry = b.registry.after_reset()
        registry.set(PARAMS, "Mt6789GuardOverride", 1)
        b = started(env, registry=registry)
        assert b.registry.get(PARAMS, "Mt6789GuardOverride", disk=True) is None, "the override is still set"
        b.end()


@case
def probation(env):
    """With a probation of three, the third start of a driver whose screen nobody confirmed is Basic Display's."""
    registry = params(Mt6789Probation=3)
    for n in 1, 2:
        b = started(env, registry=registry)
        assert b.registry.get(PARAMS, "Mt6789ProbationBoots", disk=True) == n
        registry = b.registry.after_reset()
    _, status = refused(env, registry=registry, untouched=True)
    assert status == env.K["MT_GUARD_STATUS"], f"{status:#x}"


@case
def scheduler_policy(env):
    """Migrate the old MT6789 DWORD zero only once, preserving other scheduler values."""
    path = r"\registry\machine\system\currentcontrolset\control\graphicsdrivers\scheduler"
    name = "EnablePreemption"
    for value, kind, expected in ((0, 4, None), (1, 4, 1), (bytes(4), 3, bytes(4))):
        registry = params()
        registry.set(path, name, value, kind)
        b = started(env, registry=registry)
        assert b.registry.get(path, name) == expected
        assert b.registry.get(PARAMS, "LegacySchedulerCleaned", disk=True) == 1
        b.end()
    registry = b.registry.after_reset()
    registry.set(path, name, 0)
    b = started(env, registry=registry)
    assert b.registry.get(path, name) == 0
    b.end()


@case
def versions(env):
    """WDDM 2.0 is kept once the desktop has been drawn for 20 s. Two starts in a row that never show a frame end in 1.3,
    which draws as well."""
    b = started(env).desktop()
    b.vsync(1)
    for i in range(60):
        assert b.draw(i + 1)
        if i % 5 == 0:
            b.swap()
    b.nt.sleep(22000 * MS)
    assert b.registry.get(PARAMS, "WddmProbeArmed", disk=True) == 0, "a good boot is not confirmed"
    registry = b.registry.after_reset()
    for _ in range(2):
        b = started(env, registry=registry)
        assert b.version >= env.K["DXGKDDI_INTERFACE_VERSION_WDDM2_0"]
        b.nt.sleep(3000 * MS)
        registry = b.registry.after_reset()
    b = started(env, registry=registry)
    assert b.version == env.K["DXGKDDI_INTERFACE_VERSION_WDDM1_3"]
    assert b.desktop().draw(1)
    b.end()


# ---- the GPU at work ----

@case
def first_job(env):
    """The first job writes what it should and ends by its interrupt; without interrupts, by the 1 ms poll."""
    b = started(env).desktop()
    assert b.draw(0x600D) and b.took < 3, b.took
    b.until(lambda: b.step("FIRST_JOB"), 100, "the first job is not recorded")
    assert [status for status, _ in b.step("FIRST_JOB")] == [0], b.step("FIRST_JOB")
    b.soc.deaf = True
    assert b.draw(0x600E) and b.took < 5, b.took
    b.end()


@case
def presents(env):
    """A blt has what the chains before it left and nothing of the next one's, and a fill comes after it: in the middle of
    the screen or in another surface, only where they may draw. A source that is gone by then costs its blt and no fence."""
    for vcu in False, True:
        b = started(env, lambda b: vcu and b.soc.vcu.publish(), vcu=vcu,
                    registry=params(DEVICE_KEY, ScanOut=1)).desktop()
        b.vsync(1)
        b.swap()
        shape = dict(Width=1024, Height=3, Pitch=PAGE)
        drawn, copy, jobs = b.buffer(3 * PAGE, **shape), b.buffer(3 * PAGE, **shape), b.buffer(PAGE)
        b.soc.job_time = 20 * MS
        for to, x, y in (b.front, 700, 500), (copy, 100, 0):
            def row(n):
                return b.pixels(x - 1, y + n, 8) if to is b.front else struct.unpack("<8I", ctypes.string_at(copy.pages[y + n] + 4 * x - 4, 32))
            was = row(0)
            fences = [b.render([(0, b.chain(drawn, 7))], [drawn]), b.blt(drawn, to, (0, 1, 6, 3), (x, y)),
                      b.blt(None, to, (0, 0, 6, 2), (x, y), [(x + 4, y, x + 5, y + 1)], 0x123456),
                      b.render([(0, b.chain(jobs, 8, into=drawn))], [jobs, drawn])]
            assert all(b.pending(0, f) for f in fences) and row(0) == was, "drawn before the chain ended"
            b.finish(fences[-1])
            assert [f for _, node, f in b.done if node == 0][-4:] == fences, (b.done[-4:], fences)
            assert row(0) == (was[0], 1, 1, 1, 1, 0x123456, 0, was[7]), row(0)
            assert row(1)[1:7] == (7, 0, 0, 0, 0, 0), row(1)
            assert b.results(drawn)[1] == 8
        assert b.shown(b.front), "the rest of the screen is not as it was"
        was = b.pixels(900, 500, 6)
        b.finish(b.blt(copy, b.front, (100, 0, 106, 2), (900, 500), before=lambda: b.free(copy)))
        assert b.shown(b.front) and b.pixels(900, 500, 6) == was, "drawn from a surface that is gone"
        b.swap()
        assert b.shown(b.front) and b.direct(b.front) == vcu and b.draw(9)
        b.end()


@case
def rectangles(env):
    """Of a window that others cover in part its rectangles are drawn, however many, and nothing beside them."""
    b = started(env).desktop()
    b.vsync(1)
    b.swap()
    for n in 1, 16, 17, 100:
        was = b.pixels(300, 200 + n, 2 * n)
        rects = [(300 + 2 * i, 200 + n, 301 + 2 * i, 201 + n) for i in range(n)]
        b.finish(b.blt(None, b.front, (0, 0, 2 * n, 1), (300, 200 + n), rects, 0x123456))
        now = b.pixels(300, 200 + n, 2 * n)
        assert now[::2] == (0x123456,) * n and now[1::2] == was[1::2], f"{n} rectangles"
    b.end()


@case
def governor(env):
    """DVFS asked for: the fastest row comes from the eFuse word that DVIN hands on, if the firmware has any. SPM0 has no
    hop, so the governor records the rows it would take, up under load and down again, and leaves the GPU alone."""
    K = env.K
    for devinfo in True, False:
        b = started(env, registry=params(DEVICE_KEY, Mt6789Dvfs=1), devinfo=devinfo).desktop()
        (status, v), = b.step("DVFS_START")                 # the segment: each word of the test's is its own number
        assert v[1] == K["MT_OPP_TOP"], v
        assert v[2] & 0xFFFF == (K["MT_TOP_SEGMENT"] | K["MT_DEVINFO_SEGMENT"] << 8 if devinfo else K["MT_TOP_NO_DEVINFO"]), v
        calls = len(b.soc.spm.log)
        for i in range(100):
            assert b.draw(i + 1)
        b.nt.sleep(200 * MS)
        rows = [v[0] >> 8 & 0xFF for _, v in b.step("OPP")]
        top = rows.index(K["MT_OPP_TOP"])
        assert rows[:top] == sorted(rows[:top], reverse=True) and rows[top:] == sorted(rows[top:]) and rows[-1] > rows[top], rows
        assert len(b.soc.spm.log) == calls, "SPM0's lease entered"
        assert v[2] >> 24 == 0xFF, f"Mt6789DvfsTop recorded as {v[2] >> 24}, and nobody set it"
        b.end()


@case
def governor_v2(env):
    """The default uses the SPM0 V2 hop under load. Explicit fixed mode never changes the PLL."""
    for fixed in False, True:
        reg = params(DEVICE_KEY, Mt6789Dvfs=0) if fixed else params()
        b = started(env, registry=reg, spm_v2=True).desktop()
        (status, v), = b.step("DVFS_START")
        assert status == 0 and (v[0] & 0x3FFFF) == (0x30000 if fixed else 0x30101), v
        for i in range(100):
            assert b.draw(i + 1)
        b.nt.sleep(200 * MS)
        hops = b.soc.spm.log.count("MfgPllHop")
        assert hops == 0 if fixed else hops > 0, hops
        if not fixed:
            assert b.step("OPP") and all(not st for st, _ in b.step("OPP")), b.step("OPP")
        b.end()


@case
def lost_job(env):
    """A chain that never ends, and one that faults, cost their own fence and no more: the driver resets the GPU, reports
    the fence, and the next chain runs."""
    b = started(env).desktop()
    other = b.buffer(3 * PAGE)
    for kind in "hangs", "faults":
        resets = b.soc.gpu.sim_resets()
        b.soc.job_time = None if kind == "hangs" else MS
        va = b.chain(b.target, 1)
        first = b.render([(0, va if kind == "hangs" else va + (1 << 30))], [b.target])
        b.soc.job_time = MS
        second = b.render([(0, b.chain(other, 2))], [other])
        b.finish(second)
        assert [f for _, node, f in b.done if node == 0][-2:] == [first, second], b.done
        assert b.soc.gpu.sim_resets() > resets, "the GPU was not reset"
        assert b.results(other) == ([1] * 4, 2), b.results(other)
    b.end()


@case
def preemption(env):
    """A request is answered once the chain on the GPU has ended or, with TimeSlice, been stopped. That one, and one that
    waits for the GPU's power, are the scheduler's again: the driver does not go on with them until they are submitted anew,
    and no tile is drawn twice."""
    for slice in 0, 5:
        b = started(env, registry=params(DEVICE_KEY, TimeSlice=slice)).desktop()
        b.soc.job_time = 50 * MS
        for held in False, True:
            if held:
                b.component(1)
                b.until(lambda: not b.mfg(), 500, "the GPU is still on in F1")
                b.soc.spm.refuse["Enter"] = (1, 0xC0000185)
                b.component(0)
            seen, va = len(b.preempted), b.chain(b.target, 3)
            fence = b.render([(0, va)], [b.target])
            b.preempt()
            b.until(lambda: len(b.preempted) > seen, 200, "a preemption request is not answered")
            back = fence not in [f for _, node, f in b.done if node == 0]
            assert back == (held or slice > 0), (held, slice, b.preempted, b.done[-1])
            if back:
                b.nt.sleep(200 * MS)
                b.finish(b.render([(0, va)], [b.target]))
            assert b.results(b.target) == ([1] * 4, 3), (held, slice, b.results(b.target))
        b.preempt(b.pager)
        assert b.preempted[-1][0] == b.pager, "the paging node does not answer"
        b.end()


@case
def timeouts(env):
    """dxgkrnl's timeout recovery: ResetEngine names a fence that is still queued, an adapter-wide reset completes them
    all, and the GPU works after both."""
    b = started(env).desktop()
    for reset in "engine", "adapter":
        b.soc.job_time = None
        hung = [b.render([(0, b.chain(b.target, 1))], [b.target]) for _ in range(3)]
        b.nt.sleep(100 * MS)
        b.preempt()
        b.nt.sleep(100 * MS)
        assert all(b.pending(0, f) for f in hung), "a hung chain was reported as done"
        b.soc.job_time = MS
        if reset == "engine":
            assert b.reset_engine() == hung[0]
            assert b.completed() == hung[0], (b.completed(), hung)
        else:
            b.reset_adapter()
            assert b.completed() == hung[-1], (b.completed(), hung)
        assert b.draw(3), reset
    b.end()


@case
def lost_gpu(env):
    """A GPU that no reset brings back loses its power. dxgkrnl's recovery ends what waited for it, what comes then ends
    before its next timeout, and the screen goes on. The next F0 or D0 starts the GPU again."""
    b = started(env).desktop()
    b.vsync(1)
    for back in b.component, b.power:
        b.soc.resets, b.soc.job_time = False, None
        hung = b.render([(0, b.chain(b.target, 1))], [b.target])
        b.until(lambda: not b.mfg(), 5000, "a GPU that does not reset is left on")
        b.preempt()
        b.nt.sleep(2000 * MS)
        assert b.reset_engine() == hung
        for _ in range(3):
            b.swap()
            assert b.shown(b.front)
            assert not b.draw(2) and b.took < 2000, b.took
        b.soc.resets, b.soc.job_time = True, MS
        for state in (1, 0) if back == b.component else (0, 1):
            back(state)
        assert b.draw(3), "the GPU is not started again"
    b.end()


# ---- the panel ----

@case
def dirty_spans(env):
    """Cache maintenance for a clipped BLT follows the touched pixels, including both boundary lines."""
    from unicorn import UC_HOOK_CODE
    from unicorn.arm64_const import UC_ARM64_REG_X0
    b = started(env, registry=params(DEVICE_KEY, ScanOut=0)).desktop()
    nt = b.nt
    shape = dict(Width=1024, Height=16, Pitch=PAGE)
    source, target = b.buffer(16 * PAGE, **shape), b.buffer(16 * PAGE, **shape)
    for y in range(16):
        ctypes.memset(source.pages[y], 1 + y, PAGE)
        ctypes.memset(target.pages[y], 0x5a, PAGE)
    lines = collections.defaultdict(list)
    def hit(uc, pc, size, name):
        lines[name].append(uc.reg_read(UC_ARM64_REG_X0))
    hooks = []
    for op in "MwDcClean", "MwDcCleanInvalidate":
        for suffix in "_loop", "Rows_loop":
            pc = nt.symbols.get(op + suffix)
            if pc:
                hooks.append(nt.uc.hook_add(UC_HOOK_CODE, hit, op, pc, pc))
    # The initial flip ran before the hooks were installed.
    nt.uc.ctl_flush_tb()
    # First find the line size used by this ARM64 CPU model.
    b.finish(b.blt(None, target, (0, 0, 1024, 1), (0, 15), color=0))
    step = lines["MwDcClean"][1] - lines["MwDcClean"][0]
    assert 16 <= step <= 256 and step & (step - 1) == 0, step
    lines.clear()
    # A 16-row source but only four changed rows and two boundary lines.
    x = step // 4 - 3
    b.finish(b.blt(source, target, (0, 0, 1024, 16), (0, 0), [(x, 3, x + 8, 7)]))
    for hook in hooks:
        nt.uc.hook_del(hook)
    for y in range(14):
        actual = ctypes.string_at(target.pages[y], PAGE)
        expected = bytearray([0x5a]) * PAGE
        if 3 <= y < 7:
            expected[x * 4:(x + 8) * 4] = bytes([1 + y]) * 32
        assert actual == expected, y
    clean, inval = lines["MwDcClean"], lines["MwDcCleanInvalidate"]
    assert (len(clean), len(inval)) == (8, 16), (step, len(clean), len(inval))
    expected = [y * PAGE + off for y in range(4) for off in (0, step)]
    for group in (clean, inval[:8], inval[8:]):
        assert [va - group[0] for va in group] == expected, group
    assert clean == inval[8:]
    # Padded rows change alignment on every line. Clip a negative destination
    # to x=0, and apply the source offset after clipping. Leave padding alone.
    for pitch in (124, 132, 172):
        a = b.buffer(PAGE, Width=30, Height=8, Pitch=pitch)
        c = b.buffer(PAGE, Width=30, Height=8, Pitch=pitch)
        data = bytes(i % 251 for i in range(PAGE))
        ctypes.memmove(a.pages[0], data, PAGE)
        ctypes.memset(c.pages[0], 0xaa, PAGE)
        b.finish(b.blt(a, c, (3, 1, 30, 7), (-4, 2), [(-4, 2, 6, 8), (19, 2, 23, 8)]))
        want = bytearray([0xaa] * PAGE)
        for y in range(2, 8):
            for x in (*range(6), *range(19, 23)):
                start = (y - 1) * pitch + (x + 7) * 4
                want[y * pitch + x * 4:y * pitch + x * 4 + 4] = data[start:start + 4]
        assert ctypes.string_at(c.pages[0], PAGE) == want, pitch
    b.end()


@case
def repaint_primary(env):
    """A completed blit or fill must survive a visibility off/on cycle without another desktop repaint."""
    b = started(env).desktop()
    b.finish(b.blt(b.back, b.front, (0, 0, 48, 1), (0, 0)))
    b.finish(b.blt(None, b.front, (0, 0, 16, 1), (16, 0), color=0x456789))
    before = b.pixels(0, 0, 64)
    assert before[16:32] == (0x456789,) * 16
    b.visible(0)
    assert b.shown()
    b.visible(1)
    b.until(lambda: b.pixels(0, 0, 64) == before, 50, "visibility restore replaced a completed present with stale pixels")
    b.end()


@case
def hidden_present(env):
    """While the VidPN source is hidden no CPU present may relight the panel. Show the updated primary on reveal."""
    for mode in 0, 1:
        b = started(env, registry=params(DEVICE_KEY, ScanOut=mode)).desktop()
        b.visible(0)
        assert b.shown()
        b.finish(b.blt(b.back, b.front, (0, 0, b.soc.width, b.soc.height), (0, 0)))
        assert b.shown(), "hidden primary blit reached the live panel"
        b.finish(b.blt(None, b.front, (0, 0, 32, 1), (0, 0), color=0x123456))
        assert b.shown(), "hidden primary fill reached the live panel"
        b.visible(1)
        b.until(lambda: b.pixels(0, 0, 1) == (0x123456,), 50, "hidden update was lost on reveal")
        assert b.pixels(32, 0, 1) == struct.unpack("<I", ctypes.string_at(b.back.pages[0]+128, 4))
        b.end()


@case
def inactive_present(env):
    """An update of an unselected primary must wait for the flip that selects it."""
    for mode in 0, 1:
        b = started(env, registry=params(DEVICE_KEY, ScanOut=mode)).desktop()
        b.vsync(1)
        b.swap()
        first = b.pixels(0, 0, 16)
        b.finish(b.blt(None, b.back, (0, 0, 16, 1), (0, 0), color=0))
        assert b.pixels(0, 0, 16) == first, "black fill of a back primary reached the current frame"
        b.swap()
        assert b.pixels(0, 0, 16) == (0,) * 16, "back primary fill was not retained"
        b.end()


@case
def final_flip(env):
    """A flip submitted just before Windows disables VSync still reaches the fixed framebuffer, without another flip."""
    b = started(env, registry=params(DEVICE_KEY, ScanOut=0)).desktop()
    b.vsync(1)
    b.flip(b.back)
    b.vsync(0)
    b.until(lambda: b.shown(b.back), 50, "last flip lost when VSync stopped")
    assert b.soc.disp[LAYER] == b.soc.fb
    b.end()


@case
def final_ovl_flip(env):
    """A flip waiting for the next timed blank also completes if VSync is turned off in mode 2a."""
    b = started(env, registry=params(DEVICE_KEY, ScanOut=2)).desktop()
    b.vsync(1)
    for _ in range(20):
        b.swap()
    assert b.step("SCAN_LOCK")
    b.flip(b.back)
    b.nt.sleep(3 * MS)
    b.vsync(0)
    b.until(lambda: b.shown(b.back), 50, "pending OVL flip lost when VSync stopped")
    assert not b.soc.torn
    b.end()


@case
def fixed_framebuffer(env):
    """The default keeps the panel on LK's buffer through GPU jobs, flips, visibility and child power changes."""
    for size in (2240, 1400), (1400, 2240):
        b = started(env, lambda b: b.soc.vcu.publish(), vcu=True, size=size).desktop()
        assert b.soc.disp[LAYER] == b.soc.fb
        b.vsync(1)
        for i in range(12):
            assert b.draw(i + 1)
            b.swap()
            assert b.shown(b.front) and not b.direct(b.front)
        b.vsync(0)
        b.visible(0)
        assert b.shown()
        b.power(0)
        b.power(1)
        b.lit(b.front)
        assert not any(pa == LAYER for _, pa, _ in b.soc.writes)
        b.end()


@case
def frames(env):
    """The desktop as LK turned it and the other way round, at 2.0 and at 1.3: black, then the first frame; then 120
    flips, each in the blank, of which OVL0 layer 1's address is all that is written. The panel's rate and the line it is
    at are its own."""
    for size, wddm in ((2240, 1400), 0x2000), ((1400, 2240), 0x1300):
        registry = params(WddmProbe=wddm)
        registry.set(DEVICE_KEY, "ScanOut", 1)
        b = started(env, size=size, registry=registry).desktop()
        assert b.wddm == wddm, hex(b.wddm)
        b.vsync(1)
        b.swap()
        seen = len(b.soc.writes)
        for _ in range(120):
            b.swap()
            assert b.shown(b.front)
        written = {pa for _, pa, _ in b.soc.writes[seen:]} - set(emu_t70.STATUS_REGS)
        assert written == {LAYER}, [hex(pa) for pa in written]
        assert not b.soc.torn, b.soc.torn[:4]
        (status, v), = b.step("SCAN_LOCK")
        assert status == 0 and abs(v[0] - 60000) < 60, f"the panel's rate measured as {v[0]} mHz"
        for _ in range(20):
            b.nt.sleep(7 * MS)                              # another part of a frame each time
            line, row = b.line(), b.soc.row()
            assert (row - line in (0, 1)) if line is not None else not 0 < row < b.soc.height, (line, row)
        b.end()


@case
def iommu(env):
    """Without mtkvcu frames are copied to where OVL0 can read them. With its lease OVL0 reads the primaries' own pages,
    whether mtkvcu starts before the driver or later."""
    for vcu in "absent", "first", "late":
        b = started(env, lambda b: vcu == "first" and b.soc.vcu.publish(), vcu=vcu != "absent",
                    registry=params(DEVICE_KEY, ScanOut=1)).desktop()
        b.vsync(1)
        b.swap()
        assert b.direct(b.front) == (vcu == "first"), hex(b.soc.disp[LAYER])
        if vcu == "late":
            b.soc.vcu.publish()
            b.nt.sleep(100 * MS)
        for _ in range(10):
            b.swap()
            assert b.shown(b.front)
        assert b.direct(b.front) == (vcu != "absent"), hex(b.soc.disp[LAYER])
        assert not b.soc.torn, b.soc.torn[:4]
        b.end()


@case
def sleep(env):
    """Twice asleep and awake: the panel dark, the GPU without power and no register accessed in between; then black
    until the source is visible again, the brightness as before to a percent, and the GPU draws."""
    b = started(env).desktop()
    b.vsync(1)
    b.swap()
    light = b.soc.backlight()
    assert light
    for i in range(2):
        b.visible(0)
        b.power(0)
        assert b.soc.backlight() == 0 and [b.soc.level(pin) for pin in (15, 37)] == [0, 0], "the panel is lit in D3"
        assert b.soc.power.SocOnSet() == 0, hex(b.soc.power.SocOnSet())
        seen = b.soc.accesses
        b.nt.sleep(5000 * MS)
        assert b.soc.accesses == seen, "a register accessed in D3"
        b.power(1)
        b.lit(b.front)
        assert abs(b.soc.backlight() - light) <= 10 and [b.soc.level(pin) for pin in (15, 37)] == [1, 1], "not as bright as before"
        b.swap()
        assert b.draw(i + 1)
    b.end()


@case
def pins(env):
    """The panel goes off and on by GPU0's pins in the stock driver's order and with its waits: edp_en and bl_power, and
    with PanelOffLevel 2 the bridge's reset and the rails too."""
    # panel-along_cyx_cv101wu_lh1038b.c: lcm_power_ctrl, jdi_prepare, jdi_power_delay_work; (pin of DT panel1@0, level, ms after it)
    rails = [(43, 0, 0), (36, 0, 0), (153, 0, 10), (49, 0, 5), (155, 0, 10), (3, 0, 510),
             (43, 1, 2), (3, 1, 0), (155, 1, 0), (49, 1, 0), (153, 1, 0), (36, 1, 0), (43, 0, 0)]
    for level in 1, 2:
        stock = [(37, 0, 50), (15, 0, 10), *(rails if level == 2 else ()), (15, 1, 500), (37, 1, 0)]
        b = started(env, registry=params(DEVICE_KEY, PanelOffLevel=level)).desktop()
        b.visible(0)
        b.power(0)
        b.power(1)
        log = [(at / MS, pin, v) for at, pin, v in b.soc.pin_log if v != "open"]
        assert [(pin, v) for _, pin, v in log] == [(pin, v) for pin, v, _ in stock], log
        assert all(after[0] - at >= wait for (at, _, _), after, (_, _, wait) in zip(log, log[1:], stock)), log
        b.lit(b.front)
        b.end()


@case
def panel_runtime(env):
    """Separate target 0 from engine idle. Replay the adapter-only D3/D0 seen on the tablet with the panel lit."""
    b = started(env).desktop()
    k = b.K
    count_type = k["DXGKQAITYPE_NUMPOWERCOMPONENTS"]
    info_type = k["DXGKQAITYPE_POWERCOMPONENTINFO"]
    size = k["DXGK_POWER_RUNTIME_COMPONENT"]
    def component(index):
        status, out = b.query(info_type, size, struct.pack("<I", index))
        assert status == 0, (index, hex(status))
        def field(name):
            at, n = k["DXGK_POWER_RUNTIME_COMPONENT." + name]
            return int.from_bytes(out[at:at + n], "little")
        return field

    status, count = b.query(count_type, 4)
    assert status == 0
    # A real engine F1 must save GPU power without blanking a visible child.
    b.component(1)
    b.until(lambda: not b.mfg(), 500, "the GPU is still on in F1")
    assert b.soc.backlight() and b.shown(b.front)
    b.component(0)
    assert b.shown(b.front)

    # A device D-state is different: WDDM requires black until visibility
    # returns. Do not infer that PoFx must choose D3 from an engine F-state.
    for state in ("PowerDeviceD3", "PowerDeviceD0"):
        b.good("SetPowerState", b.context, k["DISPLAY_ADAPTER_HW_ID"], k[state], k["PowerActionNone"])
    assert b.soc.backlight() and b.shown(), "D0 must start hidden even with the backlight lit"
    b.visible(1)
    b.until(lambda: b.shown(b.front), 50, "the panel did not return")
    assert int.from_bytes(count, "little") == 2, "live panel absent from runtime power description"
    engine, panel = component(0), component(1)
    assert engine("ComponentMapping.ComponentType") == k["DXGK_POWER_COMPONENT_ENGINE"]
    assert engine("ComponentMapping.EngineDesc.NodeIndex") == 0 and engine("StateCount") == 2
    assert panel("ComponentMapping.ComponentType") == k["DXGK_POWER_COMPONENT_MONITOR"]
    assert panel("ComponentMapping.MonitorDesc.VidPnTargetID") == b.child == 0
    assert panel("ComponentGuid") not in (0, engine("ComponentGuid"))
    assert panel("StateCount") == 1 and panel("States[0].NominalPower") != 0
    assert panel("Flags.Value") == 0 and panel("ProviderCount") == 0
    before = len(b.fstates), len(b.soc.pin_log)
    b.good("SetPowerComponentFState", b.context, 1, 0)
    assert b.ddi("SetPowerComponentFState", b.context, 1, 1) == 0xC000000D
    assert before == (len(b.fstates), len(b.soc.pin_log)) and b.shown(b.front)
    assert b.query(info_type, size, struct.pack("<I", 2))[0] == 0xC000000D
    b.end()
    b = started(env, registry=params(DEVICE_KEY, RuntimePower=0))
    assert b.query(count_type, 4) == (0, bytes(4))
    b.end()


@case
def idle(env):
    """F1 takes the GPU's power away once it has been idle, F0 brings it back for the next chain. If SPM0 refuses that
    once, the chain waits for the next try."""
    b = started(env).desktop()
    for name in None, None, "Enter", "Read32", "Write32":
        assert b.draw(1)
        b.component(1)
        b.until(lambda: not b.mfg(), 500, "the GPU is still on in F1")
        if name:
            b.soc.spm.refuse[name] = (1, 0xC0000185)
        b.component(0)
        assert b.mfg() == (name is None), name
        assert b.draw(2), f"SPM0's {name} refused once"
    b.end()


@case
def brightness(env):
    """Windows' brightness calls set DISP_PWM0's high width, rising with the level, 0 % still lit; its period stays."""
    b = started(env).desktop()
    v2 = b.interface("GUID_DEVINTERFACE_BRIGHTNESS_2", "DXGK_BRIGHTNESS_INTERFACE_2", env.K["DXGK_BRIGHTNESS_INTERFACE_VERSION_2"], b.child)
    assert v2, "no brightness interface"
    get, widths = (lambda f: b.nt.get(v2, "DXGK_BRIGHTNESS_INTERFACE_2." + f)), []
    for level in (100, 60, 30, 0):
        assert b.nt.call(get("SetBrightness"), get("Context"), level) & 0xFFFFFFFF == 0
        b.nt.sleep(300 * MS)
        widths.append(b.soc.backlight())
    assert widths == sorted(set(widths), reverse=True) and widths[-1] > 0, widths
    assert b.soc.disp[PWM0 + 0x1C] & 0xFFFF == 1023
    b.end()


@case
def disk(env):
    """A start waits for the disk where its record says that a sequence begins or is over, not while it has SPM0's registers.
    After it no call of dxgkrnl's waits for it at all."""
    b = started(env)
    seen = len(b.registry.flushes)
    waits = [(key, lent) for label, thread, key, lent in b.registry.flushes if (label, thread) == ("StartDevice", "ddi")]
    assert set(waits) == {("device parameters", False)} and len(waits) <= 12, collections.Counter(waits)
    b.desktop()
    b.vsync(1)
    for i in range(20):
        assert b.draw(i + 1)
        b.swap()
    b.component(1)
    b.nt.sleep(100 * MS)
    b.component(0)
    b.visible(0)
    b.power(0)
    b.power(1)
    waits = {f"{label}: {key}" for label, thread, key, _ in b.registry.flushes[seen:] if thread == "ddi"}
    assert not waits, sorted(waits)


@case
def interleaved(env):
    """The same life with the threads preempted at random."""
    for seed in range(1, 6):
        b = started(env, seed=seed, vcu=seed & 1).desktop()
        if seed & 1:
            b.soc.vcu.publish()
        b.vsync(1)
        for i in range(8):
            assert b.draw(i + 1)
            b.swap()
        b.component(1)
        b.nt.sleep(30 * MS)
        b.component(0)
        b.visible(0)
        b.power(0)
        b.power(1)
        b.lit(b.front)
        assert b.draw(9)
        b.end()


# ---- running them ----

def watch(over):
    """Stop a case that does not end, wherever its machine is: code that spins calls nothing and takes no virtual time."""
    if not over.wait(LIMIT):
        while not over.wait(0.1):
            if Boot.last:
                Boot.last.nt.raised = Fault(f"not done in {LIMIT} s; {Boot.last.nt.cur and Boot.last.nt.cur.name}")
                Boot.last.nt.uc.emu_stop()


def run(name):
    """One case, in a process whose environment is main's."""
    start, error, over, Boot.last = time.monotonic(), None, threading.Event(), None
    threading.Thread(target=watch, args=(over,), daemon=True).start()
    try:
        CASES[name](ENV)
    except Exception:
        error = traceback.format_exc().rstrip().split("\n")[3:]
        if b := Boot.last:
            error += ["", "the last calls:", *list(b.nt.calls)[-12:], "", "the driver's last words:", *b.nt.log[-6:], "", "its record:"]
            error += [f"{step:#x} {status:#x} {' '.join(map(hex, v))}" for step, status, v, _ in b.record()[-12:]]
    over.set()
    return dict(status="fail" if error else "pass", seconds=round(time.monotonic() - start, 1), what=CASES[name].__doc__, error=error)


def main():
    global ENV
    args = emu_image.arguments(__doc__, ("cases", dict(nargs="*", metavar="CASE", help="only these: " + ", ".join(CASES))))
    with tempfile.TemporaryDirectory() as temp:
        dsdt = args.dsdt or emu_image.aml(args.mu / emu_image.DSDT, Path(temp))
        ENV = Env(args.wdk, args.mu, dsdt, Path(temp))
        for size in (2240, 1400), (1400, 2240):             # once for all of them: ACPICA takes a second
            ENV.acpi(size, emu_t70.firmware(ENV.power))
        results, names = {}, args.cases or list(CASES)
        with concurrent.futures.ProcessPoolExecutor(4, multiprocessing.get_context("fork")) as pool:
            for name, result in zip(names, pool.map(run, names)):
                results[name] = result
                print(f"{result['status']} {name} ({result['seconds']} s)", *result["error"] or (), sep="\n    ", flush=True)
        failed = [name for name, r in results.items() if r["error"]]
        emu_image.report(args, dsdt, __doc__, "fail" if failed else "pass", results)
    print(f"{len(results) - len(failed)} of {len(results)} emulated ARM64 start cases passed" + (": failed " + ", ".join(failed) if failed else ""))
    sys.exit(bool(failed))


if __name__ == "__main__":
    main()
