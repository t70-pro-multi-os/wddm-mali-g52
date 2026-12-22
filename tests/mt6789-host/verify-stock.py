#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""The driver's GPU power, operating points and page tables against the code of the tablet's own kernel.

    verify-stock.py [--stock DIR] [--dtb effective.dtb]

mtk_gpufreq_mt6789.ko's __gpufreq_power_control and __gpufreq_generic_commit_gpu run in Unicorn, their
clocks through the stock providers (clk-common.ko on the descriptors of clk-mt6789.ko and
clk-mt6789-mfgcfg.ko), their rails as mt6358-regulator.ko and the device tree describe them.
mt6789_power.c runs on the same registers. What the two write and how long they wait has to be the same,
in the same order; where the driver does more, power() says what and why, and compares that with the stock
code that does it elsewhere. mali_kbase's page-table encoders, address space setup and register map run
against malimmu_calc.h and maligpu.h.

Between the modules is Linux itself, which is not in them: its clock core (drivers/clk/clk.c, the order of
prepare, enable and set_parent) and its regulator helpers (drivers/regulator/helpers.c) are modelled here.
No device: what the registers do, only the tablet shows. The stock files are the maker's and stay out of
this repository; where they are not, the test says so and compares nothing."""
import argparse
import ctypes
import hashlib
from pathlib import Path
import random
import re
import struct
import subprocess
import tempfile

from unicorn import UC_ARCH_ARM64, UC_HOOK_CODE, UC_MODE_ARM, Uc
from unicorn.arm64_const import (
    UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP, UC_ARM64_REG_SP_EL0, UC_ARM64_REG_X0, UC_ARM64_REG_X1,
    UC_ARM64_REG_X2, UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5, UC_ARM64_REG_X19, UC_ARM64_REG_X21)

from emu_image import ROOT
from emu_t70 import DELAY, MtIo, RD16, RD32, WR16, WR32

GPUFREQ, KBASE = "vendor_dlkm_a/mtk_gpufreq_mt6789.ko", "vendor_dlkm_a/mali_kbase_mt6789_a16w_jm.ko"
CLK, CHIP, MFGCFG, PMIC = (f"vendor_boot_a_0/{name}.ko" for name in ("clk-common", "clk-mt6789", "clk-mt6789-mfgcfg", "mt6358-regulator"))
SHA256 = {                                                  # firmware 0324_1_52_V1.08's
    GPUFREQ: "628068564e29bf109a2c5fa9059db7fa5a111fa1fbfb000eaa9e047260cf2b33",
    KBASE: "3b5a27d70fbe3891f6e0a051899a4cff22bf89a3f8aefebfe1981ae31ef5b4cf",
    CLK: "11548b41f27584f0c2e348fb533546b2ff7974bcdf82129787784a697af3c981",
    CHIP: "162ddd1cc3a88c6f884d153d04889071b8cf9574bf04a10684e5f72b04d2c32b",
    MFGCFG: "1ac893b2f2aef0b25cac1c1935ba7a874668495f23965057fcb673d6bfc71766",
    PMIC: "393eadc1ce78ebe87fb4bcf9b0c041ccb46d78cb0a04ed86e7506b0cd4a78b31"}
SPM, INFRA, TOPCKGEN, APMIXED, MFGTOP = REGIONS = range(5)  # MT_R_*
PCW, POSDIV, CON1 = 0x3FFFFF, 0x7000000, 0x26C              # MFGPLL_CON1
ROWS = 45
TEXT, STUBS, HEAP, STACK, IO = 0x20000000, 0x24000000, 0x30000000, 0x31000000, 0x50000000
STOP = STUBS + 0xFFF0
HOP = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32)
X = [UC_ARM64_REG_X0, UC_ARM64_REG_X1, UC_ARM64_REG_X2, UC_ARM64_REG_X3, UC_ARM64_REG_X4, UC_ARM64_REG_X5]

DUT = """
#define MT6789_NO_HOST
#include "mt6789.h"
#include "malimmu_calc.h"
MT_POWER P;             /* its Io, the first member, is the test's */
int dut_at(ULONG Row) { MT_IO io = P.Io; memset(&P, 0, sizeof(P)); P.Io = io; P.On = Row < MT_OPP_COUNT; P.Opp = Row; return 0; }
int dut_on(void) { return MtPowerOn(&P); }
int dut_off(int KeepRails) { return MtPowerOff(&P, (BOOLEAN)KeepRails); }
int dut_row(ULONG Row, ULONG Top) { return MtPowerSetOpp(&P, Row, Top); }
ULONG dut_opp(ULONG Row, ULONG N) { const MT_OPP *o = &MtOpp[Row]; return N == 0 ? o->Khz : N == 1 ? o->VgpuUv : N == 2 ? o->VsramUv : o->Posdiv; }
ULONG dut_con1(ULONG Row) { return MtPllCon1(MtOpp[Row].Khz, MtOpp[Row].Posdiv); }
mkm_u64 dut_table(mkm_u64 Pa) { return MkmTable(Pa); }
mkm_u64 dut_leaf(mkm_u64 Pa, int ReadOnly, int NoExec) { return MkmLeaf(MKM_AARCH64_4K, Pa, ReadOnly, NoExec); }
mkm_u64 dut_transtab(mkm_u64 Pa) { return MkmTranstab(MKM_AARCH64_4K, Pa); }
mkm_u64 dut_memattr(void) { return MkmMemattr(MKM_AARCH64_4K); }
mkm_u64 dut_transcfg(void) { return MkmTranscfg(MKM_AARCH64_4K); }
"""


class Guard:
    """Callbacks out of foreign code: what one raises must not pass through that code; it is kept for the caller."""
    error = None

    def guard(self, failed, fn, *args):
        try:
            return fn(*args) or 0
        except Exception as e:
            self.error = self.error or e
            return failed


class Stock(Guard):
    """Stock kernel modules in an emulator: their sections laid out and relocated; an import, or a function of
    theirs that `services` names, is answered by the test, and an import nobody names is an error."""

    def __init__(self, folder, soc, services, *modules):
        self.uc, self.services, self.at, self.names, self.end = Uc(UC_ARCH_ARM64, UC_MODE_ARM), services, {}, {}, TEXT
        for base, size in [(STUBS, 0x10000), (HEAP, 0x100000), (STACK, 0x10000)]:
            self.uc.mem_map(base, size)
        self.uc.reg_write(UC_ARM64_REG_SP_EL0, STACK)       # current: the stack cookie is a field of it
        for r in REGIONS:
            self.uc.mmio_map(IO + r * 0x10000, 0x1000, lambda _, at, n, r: self.answer(soc.read, r, at), r,
                             lambda _, at, n, v, r: self.answer(soc.write, r, at, v), r)
        self.uc.hook_add(UC_HOOK_CODE, self.service, begin=STUBS, end=STOP - 1)
        for name in modules:
            self.load(name, (folder / name).read_bytes())
        for name in services:                               # a function of the module's own: its entry goes to the test
            for at in self.at.get(name, ()):
                self.poke(at, "I", 0x14000000 | (self.stub(name) - at) >> 2 & 0x3FFFFFF)

    def answer(self, fn, *args):
        result = self.guard(0, fn, *args)
        if self.error:
            self.uc.emu_stop()
        return result

    def stub(self, name):
        at = next((a for a, n in self.names.items() if n == name), None)
        if at is None:
            at = STUBS + 0x10 + 0x20 * len(self.names)
            self.names[at] = name
        return at

    def service(self, uc, pc, *_):
        def run(*args):
            assert self.names[pc] in self.services, f"the stock code calls {self.names[pc]}, which nobody answers"
            return self.services[self.names[pc]](*args)
        uc.reg_write(UC_ARM64_REG_X0, self.answer(run, *map(uc.reg_read, X)) & 0xFFFFFFFFFFFFFFFF)
        uc.reg_write(UC_ARM64_REG_PC, uc.reg_read(UC_ARM64_REG_LR))

    def load(self, name, raw):
        assert hashlib.sha256(raw).hexdigest() == SHA256[name], f"{name} is another version"
        assert raw[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<H", raw, 18)[0] == 183
        table, (width, count, names) = struct.unpack_from("<Q", raw, 40)[0], struct.unpack_from("<HHH", raw, 58)
        sections = [struct.unpack_from("<IIQQQQIIQQ", raw, table + i * width) for i in range(count)]
        data = [bytes(s[5]) if s[1] == 8 else raw[s[4]:s[4] + s[5]] for s in sections]
        text = lambda strings, at: data[strings][at:].split(b"\0", 1)[0].decode()
        base, symbols = {}, {}
        for i, s in enumerate(sections):
            if s[2] & 2 and re.match(r"\.(text|data|rodata\S*|bss)$", text(names, s[0])):
                base[i] = self.end
                self.uc.mem_map(self.end, -(-max(s[5], 1) // 0x1000) * 0x1000)
                self.uc.mem_write(self.end, data[i])
                self.end += -(-max(s[5], 1) // 0x1000) * 0x1000
        for i, s in enumerate(sections):
            if s[1] == 2:
                symbols[i] = [(text(s[6], no), at, value) for no, _, _, at, value, _ in struct.iter_unpack("<IBBHQQ", data[i])]
                for symbol, at, value in symbols[i]:
                    if symbol and at in base:
                        self.at.setdefault(symbol, []).append(base[at] + value)
        for i, s in enumerate(sections):
            for at, info, add in struct.iter_unpack("<QQq", data[i]) if s[1] == 4 and s[7] in base else ():
                symbol, section, value = symbols[s[6]][info >> 32]
                if section and section not in base:
                    continue                                # tracing and allocation tags
                to = base[section] + value if section else self.at[symbol][0] if symbol in self.at else self.stub(symbol)
                self.relocate(base[s[7]] + at, info & 0xFFFFFFFF, to + add)

    def relocate(self, at, kind, to):
        if kind == 257:                                     # R_AARCH64_ABS64
            return self.poke(at, "Q", to)
        if kind == 261:                                     # PREL32
            return self.poke(at, "I", to - at & 0xFFFFFFFF)
        op, = self.peek(at, "I")
        if kind in (275, 276):                              # ADR_PREL_PG_HI21
            pages = (to >> 12) - (at >> 12)
            op |= (pages & 3) << 29 | (pages >> 2 & 0x7FFFF) << 5
        elif kind in (277, 278, 284, 285, 286, 299):        # ADD_ABS_LO12_NC, LDST8..LDST128_ABS_LO12_NC
            op |= (to & 0xFFF) >> {277: 0, 278: 0, 284: 1, 285: 2, 286: 3, 299: 4}[kind] << 10
        elif kind in (282, 283):                            # JUMP26, CALL26
            op |= (to - at) >> 2 & 0x3FFFFFF
        else:
            raise AssertionError(f"relocation {kind}")
        self.poke(at, "I", op)

    def poke(self, at, form, *values):
        self.uc.mem_write(at, struct.pack("<" + form, *values))

    def peek(self, at, form):
        return struct.unpack("<" + form, self.uc.mem_read(at, struct.calcsize("<" + form)))

    def string(self, at):
        return bytes(self.uc.mem_read(at, 64)).split(b"\0", 1)[0].decode()

    def call(self, fn, *args, end=STOP):
        """The function `fn`, or the code from the address `fn` to `end`."""
        for r, v in zip(X, args):
            self.uc.reg_write(r, v)
        self.uc.reg_write(UC_ARM64_REG_LR, STOP)
        self.uc.reg_write(UC_ARM64_REG_SP, STACK + 0xFF00)
        self.error = None
        self.uc.emu_start(self.at[fn][0] if isinstance(fn, str) else fn, end, count=1 << 20)
        if self.error:
            raise self.error
        assert self.uc.reg_read(UC_ARM64_REG_PC) == end, f"{fn} does not end"
        return self.uc.reg_read(UC_ARM64_REG_X0)


class Soc:
    """The registers both work on: what they do not use is random and has to be kept. A status follows its control
    at once, so that a poll costs no delay and what is left are the delays the sequence makes itself."""
    PAIRS = {(INFRA, 0x2A0): (0x228, 1), (INFRA, 0x2A4): (0x228, 0), (INFRA, 0x2A8): (0x258, 1), (INFRA, 0x2AC): (0x258, 0),
             (INFRA, 0x714): (0x724, 1), (INFRA, 0x718): (0x724, 0), (TOPCKGEN, 0x54): (0x50, 1), (TOPCKGEN, 0x58): (0x50, 0),
             (MFGTOP, 0x004): (0x000, 1), (MFGTOP, 0x008): (0x000, 0)}
    STATUS = {(SPM, 0x16C), (SPM, 0x170), (INFRA, 0x228), (INFRA, 0x258), (INFRA, 0x724), (TOPCKGEN, 0x50), (MFGTOP, 0x000), (MFGTOP, 0x178)}

    def __init__(self, rails):
        self.rails, self.reg, self.pmic, self.log = rails, {}, {}, []

    def reset(self, seed, ref=0, row=44):
        """Off, as stock leaves it: every register random but for what says so."""
        r = random.Random(seed)
        def word(clear, value=0):
            return r.getrandbits(32) & ~clear | value
        self.reg = {(SPM, 0x16C): word(0x3C), (SPM, 0x170): word(0x3C), **{(SPM, 0x308 + 4 * n): word(0x111F, 0x1112) for n in range(4)},
                    (INFRA, 0x228): word(0x600000, 0x600000), (INFRA, 0x258): word(0x200000, 0x200000), (INFRA, 0x724): word(0xE0, 0xE0),
                    (INFRA, 0x290): word(0x200, 0x200), (TOPCKGEN, 0x50): word(0x870000, 0x800000 | ref << 16),
                    (APMIXED, 0x268): word(1), (APMIXED, 0x274): word(3, 2), (APMIXED, 0x340): word(0, 0xFF800001), (APMIXED, 0x34C): word(3, 1),
                    (APMIXED, CON1): word(0x80000000 | PCW | POSDIV, dut.dut_con1(row)), (MFGTOP, 0x000): word(1, 1),
                    **{(MFGTOP, o): word(0) for o in (0x020, 0x024, 0x0B0, 0x0B4, 0x130, 0x170, 0xF60)}, (MFGTOP, 0x178): word(4, 4)}
        self.pmic = {a: r.getrandbits(16) for rail in self.rails for a in rail["at"]}
        for rail in self.rails:
            self.rail(rail, on=0, uv=table[row][rail["column"]])
        self.log = []
        return self

    def rail(self, rail, on=None, uv=None):
        enable, status, select, readback = rail["at"]
        if on is not None:
            self.pmic[enable] = self.pmic[enable] & ~1 | on
            self.pmic[status] = self.pmic[status] & ~1 | on
        if uv is not None:
            code = (uv - 500000) // 6250
            self.pmic[select] = self.pmic[select] & ~0x7F | code
            self.pmic[readback] = self.pmic[readback] & ~(0x7F << rail["shift"]) | code << rail["shift"]

    def read(self, r, at):
        assert (r, at) in self.reg, f"a read of region {r} at {at:#x}"
        return self.reg[r, at]

    def write(self, r, at, value):
        if (r, at) in self.PAIRS and not value:
            return                                          # sets or clears nothing: the stock mux code's SET for parent 0
        self.log.append(("write", r, at, value))
        if (r, at) in self.PAIRS:
            status, on = self.PAIRS[r, at]
            self.reg[r, status] = self.reg[r, status] | value if on else self.reg[r, status] & ~value
            return
        assert (r, at) in self.reg and (r, at) not in self.STATUS, f"a write to region {r} at {at:#x}"
        if r == SPM:                                        # the SRAM's acknowledge, the domain's power status
            bit = 4 << (at - 0x308) // 4
            for status in (0x16C, 0x170):
                self.reg[SPM, status] = self.reg[SPM, status] & ~bit | (bit if value & 0xC == 0xC else 0)
            value = value & ~0x1000 | (value & 0x100) << 4
        self.reg[r, at] = value & 0x7FFFFFFF if (r, at) == (APMIXED, CON1) else value      # the PCW change bit clears itself

    def pmic_write(self, at, value):
        self.log.append(("pmic", at, value))
        rail, = [rail for rail in self.rails if at in rail["at"]]
        enable, _, select, _ = rail["at"]
        assert at in (enable, select) and not (self.pmic[at] ^ value) & ~(1 if at == enable else 0x7F), f"a write to the PMIC at {at:#x}"
        self.rail(rail, on=value & 1) if at == enable else self.rail(rail, uv=500000 + 6250 * (value & 0x7F))

    def hop(self, pcw):
        self.log.append(("hop", pcw))
        self.reg[APMIXED, CON1] = self.reg[APMIXED, CON1] & ~PCW | pcw

    def delay(self, us):
        if us:
            self.log.append(("delay", us))


def regulators(folder, dtb):
    """VGPU and VSRAM_GPU: struct mt6358_regulator_info's registers, and the delay after the enable from the device tree."""
    k, rails = Stock(folder, None, {}, PMIC), []
    base, = k.at["mt6358_regulators"]
    named = {k.string(k.peek(at + 0x70, "Q")[0]): at for at in range(base, base + 0x56A8, 0x1D8)}
    for column, name, node in [(1, "VGPU", "buck-vgpu"), (2, "VSRAM_GPU", "ldo-vsram-gpu")]:
        at = named[name] + 0x70
        enable, bit, status, on, select, field, readback, wide, shift = (
            k.peek(at + o, "I")[0] for o in (0xC0, 0xC4, 0x140, 0x144, 0xA4, 0xA8, 0x14C, 0x150, 0x154))
        assert (bit, on, field, wide) == (1, 1, 0x7F, 0x7F), name
        ops, = k.at["mt6358_volt_range_ops"]
        assert ops in k.peek(named[name], "59Q") and {"regulator_enable_regmap", "regulator_disable_regmap", "regulator_set_voltage_sel_regmap"} <= {
            k.names.get(p) for p in k.peek(ops, "37Q")}
        node = "/soc/pwrap@10026000/mt6366/mt6358regulator/" + node
        cell = lambda prop: int(subprocess.check_output(["fdtget", "-tu", str(dtb), node, prop], text=True))
        assert (cell("regulator-min-microvolt"), cell("regulator-max-microvolt")) == (500000, 1293750)
        rails.append({"at": (enable, status, select, readback), "shift": shift, "column": column, "delay": cell("regulator-enable-ramp-delay")})
    return rails


class Clocks:
    """The stock clock providers under drivers/clk/clk.c's rules: a prepare or enable goes to the parent first, a
    disable or unprepare to it last; clk_set_parent takes the new parent before the switch and drops the old one after it."""

    def __init__(self, folder, soc):
        regmap = {TOPCKGEN + 1: TOPCKGEN, MFGTOP + 1: MFGTOP}
        self.k = k = Stock(folder, soc, {
            "regmap_read": lambda m, at, out, *_: k.poke(out, "I", soc.read(regmap[m], at)),
            "regmap_write": lambda m, at, v, *_: soc.write(regmap[m], at & 0xFFFFFFFF, v & 0xFFFFFFFF),
            "__const_udelay": lambda n, *_: soc.delay(n // 4295),
            **dict.fromkeys(("clk_hw_get_name", "mtk_clk_notify", "log_read_mmio", "log_post_read_mmio", "log_write_mmio",
                             "log_post_write_mmio"), lambda *_: 0)}, CLK, CHIP, MFGCFG)
        # The contexts as mtk_clk_register_pll, mtk_clk_register_mux and mtk_clk_register_gate fill them.
        self.pll, self.ref, self.mux, self.gate = (HEAP + 0x200 * i for i in range(4))
        pll, ref, mux = (self.named(*what) for what in [("apmixed_plls", 0xA80, 0xC0, "mfgpll"),
                                                        ("top_muxes", 0x1730, 0x70, "mfg_ref_sel"), ("top_muxes", 0x1730, 0x70, "mfg_pll_sel")])
        con0, con3 = k.peek(pll + 0x20, "II")
        for field, at in [(0x18, con0), (0x20, k.peek(pll + 0x98, "I")[0]), (0x28, con3), (0x40, CON1), (0x48, CON1), (0x50, con0)]:
            k.poke(self.pll + field, "Q", IO + APMIXED * 0x10000 + at)
        k.poke(self.pll + 0x88, "Q", pll)
        for clock, data in [(self.ref, ref), (self.mux, mux)]:
            k.poke(clock + 0x18, "Q", TOPCKGEN + 1)
            k.poke(clock + 0x28, "Q", data)
        _, clear, set_ = k.peek(k.at["mfgcfg_cg_regs"][0], "III")
        k.poke(self.gate + 0x20, "Q", MFGTOP + 1)
        k.poke(self.gate + 0x30, "II", set_, clear)
        parents = k.peek(k.at["mfg_pll_parents"][0], "QQ")
        assert [k.string(p) for p in parents] == ["mfg_ref_ck", "mfgpll_ck"]
        self.start()

    def named(self, array, size, stride, name):
        base, = self.k.at[array]
        return {self.k.string(self.k.peek(at + 8, "Q")[0]): at for at in range(base, base + size, stride)}[name]

    def start(self):
        self.parent = {self.mux: self.ref, self.gate: self.mux}
        self.count = {(c, step): 0 for c in (self.pll, self.ref, self.mux, self.gate) for step in ("prepare", "enable")}
        return self

    def take(self, clock, step):
        if not self.count[clock, step]:
            if clock in self.parent:
                self.take(self.parent[clock], step)
            self.provider(clock, step)
        self.count[clock, step] += 1
        return 0

    def drop(self, clock, step):
        self.count[clock, step] -= 1
        assert self.count[clock, step] >= 0
        if not self.count[clock, step]:
            self.provider(clock, {"enable": "disable", "prepare": "unprepare"}[step])
            if clock in self.parent:
                self.drop(self.parent[clock], step)

    def provider(self, clock, step):
        fn = {(self.pll, "prepare"): "mtk_pll_prepare", (self.pll, "unprepare"): "mtk_pll_unprepare",
              (self.ref, "enable"): "mtk_clk_mux_enable_setclr", (self.ref, "disable"): "mtk_clk_mux_disable_setclr",
              (self.gate, "enable"): "mtk_cg_enable", (self.gate, "disable"): "mtk_cg_disable"}.get((clock, step))
        if fn:
            assert self.k.call(fn, clock) & 0xFFFFFFFF == 0

    def set_parent(self, clock, new):
        old = self.parent[clock]
        if new != old:
            self.take(new, "prepare"), self.take(new, "enable")
            self.parent[clock] = new
            assert self.k.call("mtk_clk_mux_set_parent_setclr_lock", clock, int(new == self.pll)) & 0xFFFFFFFF == 0
            self.drop(old, "enable"), self.drop(old, "prepare")
        return 0

    def rate(self, khz):
        """mtk_pll_set_rate from the 26 MHz crystal, without the hopping driver."""
        assert self.k.call("mtk_pll_set_rate", self.pll, khz * 1000, 26000000) & 0xFFFFFFFF == 0


class Gpufreq:
    """mtk_gpufreq_mt6789.ko, its pointers as its probe sets them."""
    READY = 0x7FE0                                          # what a clock or rail handle is, apart from the clocks' contexts

    def __init__(self, folder, soc, clocks):
        self.soc, self.clocks, self.top = soc, clocks, None
        self.k = k = Stock(folder, soc, {
            "clk_prepare": lambda c, *_: 0 if c == self.READY else clocks.take(c, "prepare"),
            "clk_enable": lambda c, *_: 0 if c == self.READY else clocks.take(c, "enable"),
            "clk_disable": lambda c, *_: 0 if c == self.READY else clocks.drop(c, "enable"),
            "clk_unprepare": lambda c, *_: 0 if c == self.READY else clocks.drop(c, "prepare"),
            "clk_set_parent": lambda c, p, *_: clocks.set_parent(c, p), "clk_set_rate": self.hop,
            "regulator_enable": lambda r, *_: self.enable(soc.rails[r - 1], 1), "regulator_disable": lambda r, *_: self.enable(soc.rails[r - 1], 0),
            "regulator_is_enabled": lambda r, *_: soc.pmic[soc.rails[r - 1]["at"][0]] & 1,
            "regulator_get_voltage": lambda r, *_: 500000 + 6250 * (soc.pmic[soc.rails[r - 1]["at"][3]] >> soc.rails[r - 1]["shift"] & 0x7F),
            "regulator_set_voltage": self.voltage, "__const_udelay": lambda n, *_: soc.delay(n // 4295), "__udelay": lambda n, *_: soc.delay(n),
            "__gpufreq_abort": self.abort,
            **dict.fromkeys(("mutex_lock", "mutex_unlock", "_printk", "mtk_notify_gpu_freq_change", "aee_rr_rec_gpu_dvfs_vgpu",
                             "aee_rr_rec_gpu_dvfs_oppidx", "aee_rr_rec_gpu_dvfs_power_count", "log_read_mmio", "log_post_read_mmio",
                             "log_write_mmio", "log_post_write_mmio"), lambda *_: 0)}, GPUFREQ)
        for name, r in [("g_sleep", SPM), ("g_infracfg_ao_base", INFRA), ("g_topckgen_base", TOPCKGEN), ("g_apmixed_base", APMIXED), ("g_mfg_top_base", MFGTOP)]:
            k.poke(k.at[name][0], "Q", IO + r * 0x10000)
        k.poke(HEAP, "6Q", clocks.mux, clocks.ref, clocks.pll, clocks.ref, clocks.gate, self.READY)     # struct gpufreq_clk_info
        k.poke(k.at["g_clk"][0], "Q", HEAP)
        k.poke(HEAP + 0x40, "2Q", 1, 2)                                                                 # struct gpufreq_pmic_info
        k.poke(k.at["g_pmic"][0], "Q", HEAP + 0x40)

    def abort(self, message, *_):
        raise AssertionError("the stock module aborts: " + self.k.string(message))

    def enable(self, rail, on):                             # regulator_enable_regmap, _regulator_do_enable
        at = rail["at"][0]
        self.soc.pmic_write(at, self.soc.pmic[at] & ~1 | on)
        self.soc.delay(rail["delay"] if on else 0)
        return 0

    def voltage(self, r, low, high, *_):                    # regulator_set_voltage_sel_regmap: regmap_update_bits
        at = self.soc.rails[r - 1]["at"][2]
        assert 500000 <= low <= high and not (low - 500000) % 6250
        value = self.soc.pmic[at] & ~0x7F | (low - 500000) // 6250
        if value != self.soc.pmic[at]:
            self.soc.pmic_write(at, value)
        return 0

    def hop(self, clock, hz, *_):
        """clk_set_rate on clk_fhctl: the PCW moves with the GPU running. The module reads it back and stops the
        kernel if it is not the row's frequency, so the driver's PCW for the row goes there."""
        row, = [i for i, r in enumerate(table) if clock == self.READY and r[0] * 1000 == hz]
        self.soc.hop(dut.dut_con1(row) & PCW)

    def power(self, on):
        k, count = self.k, self.k.at["g_gpu"][0] + 0x24
        k.poke(count, "I", 1 - on)
        assert k.call("__gpufreq_power_control", on) & 0xFFFFFFFF == on

    def coherency_off(self):
        """__gpufreq_init_acp, inlined into the probe behind its first power-on."""
        probe = self.k.at["__gpufreq_pdrv_probe"][0]
        self.k.uc.reg_write(UC_ARM64_REG_X21, self.k.at["g_infracfg_ao_base"][0] & ~0xFFF)
        self.k.call(probe - 0x2D24 + 0x33F4, end=probe - 0x2D24 + 0x3420)

    def tables(self, top):
        """The working table of a chip whose fastest row is `top`, and the springboard the probe makes of it."""
        if top != self.top:
            k, gpu, probe = self.k, self.k.at["g_gpu"][0], self.k.at["__gpufreq_pdrv_probe"][0]
            signed, rows, springs = k.at["g_default_gpu"][0], ROWS - top, HEAP + 0x1000
            k.poke(gpu, "QQQ", signed, signed + 24 * top, springs)
            k.poke(gpu + 0x2C, "6I", ROWS, top, ROWS - 1, rows, 0, rows - 1)
            k.uc.mem_write(springs, bytes(8 * rows))
            k.uc.reg_write(UC_ARM64_REG_X19, 8 * rows)
            k.call(probe - 0x2D24 + 0x4108, springs, end=probe - 0x2D24 + 0x4208)
            self.top = top

    def row(self, old, new, top):
        k, gpu = self.k, self.k.at["g_gpu"][0]
        self.tables(top)
        khz, vgpu, vsram, _ = table[old]
        k.poke(gpu + 0x44, "IIII", old - top, khz, vgpu // 10, vsram // 10)
        k.poke(k.at["g_dvfs_state"][0], "I", 0)
        assert k.call("__gpufreq_generic_commit_gpu", new - top, 0) & 0xFFFFFFFF == 0


class Driver(Guard):
    """mt6789_power.c on the same registers."""

    def __init__(self, soc):
        def back(kind, fn):                                 # MT_IO's functions, without their context
            return kind(lambda _, *args: self.guard(-1, fn, *args))
        self.keep = [back(RD32, lambda r, at, out: out.__setitem__(0, soc.read(r, at))), back(WR32, soc.write),
                     back(RD16, lambda at, out: out.__setitem__(0, soc.pmic[at])), back(WR16, soc.pmic_write),
                     DELAY(lambda _, us: soc.delay(us)), back(HOP, soc.hop)]
        io = MtIo.in_dll(dut, "P")
        io.Rd, io.Wr, io.PmicRd, io.PmicWr, io.DelayUs = self.keep[:5]
        io.Hop = ctypes.cast(self.keep[5], ctypes.c_void_p)

    def __getattr__(self, name):
        def call(*args):
            self.error = None
            status = getattr(dut, "dut_" + name)(*args)
            if self.error:
                raise self.error
            assert not status, f"{name}{args}: {status & 0xFFFFFFFF:#x}"
        return call


def same(what, ours, stock):
    for i, (a, b) in enumerate(zip(ours + [None], stock + [None])):
        show = lambda e: e and " ".join(hex(v) if isinstance(v, int) else v for v in e)
        assert a == b, f"{what}, step {i} of {len(stock)}: the driver {show(a)}, the stock kernel {show(b)}"


def power(soc, stock, driver, clocks):
    """The GPU on and off, twice. Where the driver writes more than __gpufreq_power_control does:
    - MFGPLL's rate, before the PLL goes on. Stock sets it in its probe and at each change, and the register keeps
      it; what LK, or a change that failed, left there Windows does not know.
    - A rail's voltage, while the rail is off, when it is not the row's: the same, for the PMIC.
    - The GPU's port into the processors' coherency, when it is not off: stock turns it off once, behind the first
      power-on of its probe, and INFRACFG_AO keeps it.
    Off between two uses it leaves the rails on (MtPowerOff's KeepRails); stock takes them away each time."""
    count, row = 0, ROWS - 1

    def log(act, *args):
        soc.log = []
        act(*args)
        return soc.log
    for seed in range(16):
        for ref in range(4):                                # mfg_ref_sel's four parents
            soc.reset(seed, ref), clocks.start()
            rate = log(clocks.rate, table[row][0])
            soc.reset(seed, ref)
            cycles = [log(stock.power, on) for on in (1, 0, 1, 0)]
            end = soc.reg, soc.pmic
            for on in cycles[::2]:
                up = [e[:3] for e in on].index(("write", APMIXED, 0x274))
                on[up:up] = rate
            assert all([e[0] for e in on[:4]] == ["pmic", "delay"] * 2 for on in cycles[::2])
            assert all(e[0] == "pmic" for off in cycles[1::2] for e in off[-2:])
            soc.reset(seed, ref), driver.at(ROWS)
            for what, act, args, theirs in [("power on", driver.on, (), cycles[0]), ("power off, rails kept", driver.off, (1,), cycles[1][:-2]),
                                            ("power on, rails kept", driver.on, (), cycles[2][4:]), ("power off", driver.off, (0,), cycles[3])]:
                same(f"{what}, seed {seed}, reference {ref}", log(act, *args), theirs)
                count += 1
            assert (soc.reg, soc.pmic) == end
    # As LK leaves it: the rails at other voltages, the port on.
    def found():
        soc.reset(seed, ref, row=0)
        soc.reg[APMIXED, CON1] = soc.reg[APMIXED, CON1] & ~(PCW | POSDIV) | dut.dut_con1(row)
        soc.reg[INFRA, 0x290] &= ~0x200
    found()
    select = log(lambda: [stock.voltage(n + 1, table[row][rail["column"]], 1293125) for n, rail in enumerate(soc.rails)])
    port = log(stock.coherency_off)
    found(), driver.at(ROWS)
    assert len(select) == 2 and len(port) == 1
    same("power on after LK", log(driver.on), select + cycles[0] + port)
    return count + 1


def rows(soc, stock, driver, clocks):
    """Every change between two rows, for a chip of each segment, and the driver's MFGPLL_CON1 for every row."""
    count = 0
    for top in (0, 7):                                      # MT6789T, MT6789
        for old in range(top, ROWS):
            for new in range(top, ROWS):
                if new != old:
                    soc.reset(old * ROWS + new, row=old)
                    [soc.rail(rail, on=1) for rail in soc.rails]
                    before = dict(soc.reg), dict(soc.pmic)
                    stock.row(old, new, top)
                    log, end = soc.log, (soc.reg, soc.pmic)
                    soc.reg, soc.pmic, soc.log = *map(dict, before), []
                    driver.at(old)
                    driver.row(new, top)
                    same(f"row {old} to {new} of a table from {top}", soc.log, log)
                    assert (soc.reg, soc.pmic) == end
                    count += 1
    for row, (khz, _, _, posdiv) in enumerate(table):
        soc.reset(row)
        clocks.rate(khz)
        theirs, ours = soc.reg[APMIXED, CON1], dut.dut_con1(row)
        shift = posdiv - (theirs >> 24 & 7)                 # the provider takes the smallest divider that reaches 1.5 GHz
        assert ours >> 24 == posdiv and 0 <= shift <= 1 and abs((ours & PCW) - ((theirs & PCW) << shift)) <= shift, row
    return count + ROWS


def page_tables(folder):
    written, names = {}, (ROOT / "drivers/common/maligpu.h").read_text()
    names = {name: int(value, 16) for name, value in re.findall(r"#define (\w+)\s+(0x[0-9A-Fa-f]+)\b", names)}
    def write(_, register, value, *more):
        written[register & 0xFFFFFFFF] = value
    k = Stock(folder, None, {"kbase_reg_write64": write, "kbase_reg_write32": write, "wait_ready": lambda *_: 0}, KBASE)
    out, device, space, offsets, r, count = HEAP, HEAP + 0x1000, HEAP + 0x8000, HEAP + 0x10000, random.Random(57), 0

    # The registers by the module's own map, an index to an address: the interrupts' four of each block, the address space's.
    k.poke(device + 0x88, "QQQQ", IO, offsets, offsets + 0x4000, 0x2AF)
    k.call("kbase_regmap_v6_0_init", device)
    at = [p - IO for p in k.peek(offsets, "687Q")]
    for block, index in [("GPU", 7), ("JOB", 0x4D), ("MMU", 0x187)]:
        assert at[index:index + 4] == [names[f"{block}_INT_{n}"] for n in ("RAWSTAT", "CLEAR", "MASK", "STAT")], block
    space_registers = [("AS_TRANSTAB_LO", 0x18B), ("AS_MEMATTR_LO", 0x18C), ("AS_TRANSCFG_LO", 0x192), ("AS_COMMAND", 0x18E)]
    assert all(at[index] == names["AS0"] + names[name] for name, index in space_registers)

    for _ in range(256):
        pa = r.getrandbits(28) << 12
        for writable in (0, 1):
            for executable in (0, 1):
                # The flags as entry_set_ate reads them: read, write, no execute, inner shareable, memory attribute 1.
                k.call("entry_set_ate", out, pa, 0x4000 | 4 * writable | 8 * (not executable) | 0x200 | 0x10000, 3)
                stock, ours = k.peek(out, "Q")[0], dut.dut_leaf(pa, not writable, not executable)
                # nG and PXN are Linux io-pgtable's (ARM_64_LPAE_S1, panfrost's format for this GPU) and mean nothing to a
                # Mali, which flushes by address space and has no privileged level.
                assert ours & ~(1 << 11 | 1 << 53) == stock, f"{pa:#x} {writable}{executable}: {ours:#x}, stock {stock:#x}"
        k.call("entry_set_pte", out, pa)                    # bit 10 of a table entry is one the walk ignores
        assert k.peek(out, "Q")[0] & ~(1 << 10) == dut.dut_table(pa), hex(pa)
        k.poke(space + 0x30, "Q", pa)                       # kbase_mmu_table.pgd
        k.call("kbase_mmu_get_as_setup", space, space + 0x80)
        k.poke(space, "I", 0)                               # kbase_as.number, its current_setup at 0x80
        k.poke(device + 0x2084, "I", 31)                    # kbase_device.system_coherency: COHERENCY_NONE
        k.call("kbase_mmu_hw_configure", device, space)
        transtab, memattr, transcfg, command = (written[index] for _, index in space_registers)
        assert transtab == dut.dut_transtab(pa) and command == names["AS_COMMAND_UPDATE"]
        assert memattr >> 8 & 0xFF == dut.dut_memattr() >> 8 & 0xFF, hex(memattr)       # attribute 1, the entries' one
        # Bits 6 to 10, the size of an input address: stock leaves 55 bits, the driver the GPU's 48, as panfrost.
        assert transcfg == dut.dut_transcfg() & ~(0x1F << 6), hex(transcfg)
        count += 6
    return count


def main():
    global dut, table
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--stock", type=Path)
    parser.add_argument("--dtb", type=Path)
    args = parser.parse_args()
    folder = args.stock or ROOT.parent / "analysis/stock-binaries"
    dtb = args.dtb or ROOT.parent / "analysis/stock-fdt/effective.dtb"
    missing = [str(p) for p in [*(folder / name for name in SHA256), dtb] if not p.exists()]
    if missing:
        assert not (args.stock or args.dtb), f"missing: {missing}"
        print(f"SKIPPED, nothing compared: no stock files ({missing[0]})")
        return
    with tempfile.TemporaryDirectory() as tmp:
        tmp, common = Path(tmp), ROOT / "drivers/common"
        (tmp / "dut.c").write_text(DUT)
        subprocess.run(["gcc", "-shared", "-fPIC", "-O1", "-std=gnu11", "-w", "-I" + str(ROOT / "tests/mt6789-host/mock"), "-I" + str(common),
                        "-o", str(tmp / "dut.so"), str(tmp / "dut.c"), str(common / "mt6789_power.c"), str(common / "mt6789_calc.c")], check=True)
        dut = ctypes.CDLL(str(tmp / "dut.so"))
        for name in ("table", "leaf", "transtab", "memattr", "transcfg"):
            fn = getattr(dut, "dut_" + name)
            fn.restype, fn.argtypes = ctypes.c_uint64, {"leaf": [ctypes.c_uint64, ctypes.c_int, ctypes.c_int]}.get(
                name, [ctypes.c_uint64] * (name in ("table", "transtab")))
        soc = Soc(regulators(folder, dtb))
        clocks = Clocks(folder, soc)
        stock, driver = Gpufreq(folder, soc, clocks), Driver(soc)
        table = [(khz, vgpu * 10, vsram * 10, posdiv) for khz, vgpu, vsram, posdiv in
                 (stock.k.peek(stock.k.at["g_default_gpu"][0] + 24 * i, "4I") for i in range(ROWS))]
        assert table == [tuple(dut.dut_opp(i, n) for n in range(4)) for i in range(ROWS)]
        print("the driver as the stock kernel: %d power sequences, %d row changes and PLL settings, %d page-table entries "
              "and address space setups" % (power(soc, stock, driver, clocks), rows(soc, stock, driver, clocks), page_tables(folder)))


if __name__ == "__main__":
    main()
