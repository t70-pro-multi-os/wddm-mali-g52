# SPDX-License-Identifier: GPL-2.0
"""Enough of the ARM64 Windows kernel to run a linked driver in Unicorn: threads and waits,
timers, DPCs, a level interrupt, guarded pool, device mappings, the registry with what is
on the disk after each flush, work items, IRPs, device interfaces. Time is virtual, so a run
repeats exactly. Whatever the WDK documentation forbids a driver raises Fault."""
import bisect
import collections
import copy
import ctypes
import inspect
import mmap
import random
import re
import struct

from unicorn import Uc, UcError, UC_ARCH_ARM64, UC_MODE_ARM, UC_HOOK_CODE, UC_HOOK_INSN
from unicorn import UC_PROT_READ, UC_PROT_WRITE, UC_PROT_EXEC, UC_PROT_ALL
from unicorn.arm64_const import (UC_ARM64_INS_MRS, UC_ARM64_REG_LR, UC_ARM64_REG_PC, UC_ARM64_REG_SP,
                                 UC_ARM64_REG_X0, UC_ARM64_REG_X29)

PAGE = 0x1000
US, MS = 1000, 1000000                          # of the virtual clock, in ns
SHARED = 0xFFFFF78000000000                     # KUSER_SHARED_DATA
TRAPS = 0x0000000F00000000                      # one word per modelled function
WINDOWS = 0xFFFFA00000000000                    # MmMapIoSpaceEx and locked pages
DIRECT = 0xFFFF800000000000                     # a physical page's own address
STACKS = 0xFFFFB00000000000
PASSIVE, APC, DISPATCH, DEVICE = 0, 1, 2, 8

STATUS = dict(TIMEOUT=0x102, PENDING=0x103, BUFFER_OVERFLOW=0x80000005, NO_MORE_ENTRIES=0x8000001A,
              UNSUCCESSFUL=0xC0000001, INVALID_PARAMETER=0xC000000D, MORE_PROCESSING_REQUIRED=0xC0000016,
              ACCESS_DENIED=0xC0000022, BUFFER_TOO_SMALL=0xC0000023, OBJECT_NAME_NOT_FOUND=0xC0000034,
              NOT_SUPPORTED=0xC00000BB, CANCELLED=0xC0000120)
SERVICE = r"\registry\machine\system\currentcontrolset\services\maliwddm"
DEVICE_KEY = r"\registry\machine\system\currentcontrolset\enum\acpi\hana678e\0\device parameters"
DRIVER_KEY = r"\registry\machine\system\currentcontrolset\control\class\{4d36e968-e325-11ce-bfc1-08002be10318}\0000"

# The layouts the model reads or fills: type, its fields.
LAYOUTS = """
IRP Tail.Overlay.CurrentStackLocation IoStatus UserIosb UserEvent StackCount CurrentLocation
IO_STACK_LOCATION MajorFunction MinorFunction Control DeviceObject Context Parameters.QueryInterface.InterfaceType Parameters.QueryInterface.Size Parameters.QueryInterface.Version Parameters.QueryInterface.Interface Parameters.DeviceIoControl.IoControlCode
DEVICE_OBJECT Type Size StackSize Flags
MDL Size MdlFlags ByteCount ByteOffset
DRIVER_OBJECT Type Size
"""

# These say nothing of their IRQL in wdm.h, but on Microsoft Learn.
UNSAID = dict.fromkeys(("ExAcquireRundownProtection", "ExAllocateTimer", "ExSetTimer", "ExCancelTimer", "ExDeleteTimer"), DISPATCH)


def levels(wdm):
    """The highest IRQL a function may be called at, by its declaration in wdm.h. Where an argument decides it is the
    highest there is, and the function here looks at the argument."""
    out = dict(UNSAID)
    for m in re.finditer(r"(?m)^(\w+)\s*\(", wdm):
        said = re.findall(r"_IRQL_(?:requires_max|requires|raises)_ ?\((PASSIVE|APC|DISPATCH)_LEVEL\)",
                          wdm[max(wdm.rfind(c, 0, m.start()) for c in ";#"):m.start()])
        if said:
            out[m[1]] = max(map(("PASSIVE", "APC", "DISPATCH").index, said))
    return out


class Fault(Exception):
    """What would be a bugcheck, a hang or a broken rule."""


class Wait:
    """A blocked call: until ready() or `timeout` ns pass; take() is its result."""
    def __init__(self, ready, timeout=None, take=lambda: 0, expired=STATUS["TIMEOUT"], what=""):
        self.ready, self.timeout, self.take, self.expired, self.what = ready, timeout, take, expired, what
        self.deadline = None


class Thread:
    def __init__(self, name, fn, args, obj, stack):
        self.name, self.start, self.obj, self.stack = name, (fn, args), obj, stack
        self.irql, self.crit, self.ctx, self.wait, self.done, self.result = PASSIVE, 0, None, None, False, None


class Registry:
    """One hive. `disk` is what a reset would leave: the last flush of any of its keys."""
    def __init__(self, keys=None):
        self.live = {SERVICE: {}, DEVICE_KEY: {}, DRIVER_KEY: {}, **copy.deepcopy(keys or {})}
        self.disk = copy.deepcopy(self.live)
        self.flushes = []

    def after_reset(self):
        return Registry(self.disk)

    def set(self, path, name, value, kind=4):
        self.live.setdefault(path, {})[name.lower()] = (name, kind, struct.pack("<I", value) if kind == 4 else value)
        self.disk = copy.deepcopy(self.live)

    def get(self, path, name, disk=False):
        value = (self.disk if disk else self.live).get(path, {}).get(name.lower())
        return value and (struct.unpack("<I", value[2])[0] if value[1] == 4 else value[2])


class Nt:
    def __init__(self, pe, symbols, layout, levels, registry, seed=0, ram=((0x90000000, 0x20000000), (0x140000000, 0x20000000))):
        self.symbols, self.K, self.levels, self.reg = symbols, layout, levels, registry
        self.names = sorted((va, name) for name, va in symbols.items() if not name.startswith("??"))
        self.uc = uc = Uc(UC_ARCH_ARM64, UC_MODE_ARM)
        self.rng, self.preempt = random.Random(seed), seed != 0
        self.now, self.irql, self.cur, self.label = 100000 * MS, PASSIVE, None, "boot"
        self.traps, self.calls, self.counts = {}, collections.deque(maxlen=60), collections.Counter()
        self.threads, self.dpcs, self.timers, self.seq, self.depth = [], collections.deque(), [], 0, 0
        self.objects, self.handles, self.next_handle = {}, {}, 0x80000004
        self.pool, self.maps, self.freed = {}, {}, {}
        self.window, self.stack_top = WINDOWS, STACKS
        self.interfaces, self.notify, self.log = {}, {}, []
        self.irq, self.isr, self.dpc_routine, self.stall_max = lambda: None, None, None, 0
        self.fail, self.raised = {}, None           # function -> how a test makes it fail; see register()
        # The clock Windows keeps in the shared page moves with the clock interrupt.
        self.shared = self.host(PAGE)
        uc.mem_map_ptr(SHARED, PAGE, UC_PROT_READ, self.shared)
        uc.mem_map(TRAPS, 0x10000, UC_PROT_READ | UC_PROT_EXEC)
        uc.mem_write(TRAPS, bytes.fromhex("00000014") * 0x4000)     # b .
        uc.hook_add(UC_HOOK_CODE, lambda u, pc, size, _: u.emu_stop(), None, TRAPS, TRAPS + 0xFFFF)
        uc.hook_add(UC_HOOK_INSN, self.mrs, None, 1, 0, UC_ARM64_INS_MRS)
        self.ram = []
        for pa, size in ram:
            self.ram.append([pa, pa + size, pa])
            self.host(size, pa)
        self.exit = self.trap("return", None)
        self.istack = self.map_stack(8)
        self.process = self.alloc(16, "process", fill=0, kind="object")
        self.wr(self.process, b"System")
        self.image(pe)
        self.touch()

    # ---- the machine ----

    @staticmethod
    def host(size, at=None):
        """Zeroed host memory; `at`: at that address, so that a model reading physical memory finds it."""
        libc = ctypes.CDLL(None, use_errno=True)
        libc.mmap.restype = ctypes.c_void_p
        libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
        libc.munmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t]
        if at:
            libc.munmap(at, size)                   # a previous machine's
        flags = mmap.MAP_PRIVATE | mmap.MAP_ANONYMOUS | 0x4000 | (0x100000 if at else 0)    # NORESERVE, FIXED_NOREPLACE
        va = libc.mmap(at, size, mmap.PROT_READ | mmap.PROT_WRITE, flags, -1, 0)
        assert va not in (None, ctypes.c_void_p(-1).value) and (at is None or va == at), hex(at or 0)
        return va

    def image(self, pe):
        base = pe.OPTIONAL_HEADER.ImageBase
        size = (pe.OPTIONAL_HEADER.SizeOfImage + PAGE - 1) & -PAGE
        self.uc.mem_map(base, size)
        self.uc.mem_write(base, pe.get_memory_mapped_image())
        for desc in pe.DIRECTORY_ENTRY_IMPORT:
            for item in desc.imports:
                name = item.name.decode()
                if name in ("IoFileObjectType", "PsThreadType"):    # data: the type's address
                    cell = self.alloc(16, "type", fill=0)
                    self.w64(cell, cell + 8)
                    self.w64(item.address, cell)
                else:
                    self.w64(item.address, self.trap(name, getattr(self, name, None)))
        cookie = self.rng.getrandbits(47) | 1       # the loader's, before the entry point
        self.w64(self.symbols["__security_cookie"], cookie)
        if "__security_cookie_complement" in self.symbols:
            self.w64(self.symbols["__security_cookie_complement"], ~cookie)
        self.uc.mem_protect(base, PAGE, UC_PROT_READ)
        for s in pe.sections:
            flags = s.Characteristics
            self.uc.mem_protect(base + s.VirtualAddress, (s.Misc_VirtualSize + PAGE - 1) & -PAGE,
                                UC_PROT_READ | (UC_PROT_WRITE if flags >> 31 else 0) | (UC_PROT_EXEC if flags >> 29 & 1 else 0))

    def trap(self, name, fn):
        address = TRAPS + 4 * (len(self.traps) + 1)
        self.traps[address] = (name, fn, len(inspect.signature(fn).parameters) if fn else 0)
        return address

    def override(self, name, fn):
        """Model a function of the image instead of running it."""
        self.uc.mem_protect(self.symbols[name] & -PAGE, PAGE, UC_PROT_ALL)
        # ldr x16, #8; br x16; the trap
        self.uc.mem_write(self.symbols[name], bytes.fromhex("5000005800021fd6") + struct.pack("<Q", self.trap(name, fn)))

    def mrs(self, uc, reg, cp, _):
        self.spend(100)
        value = {(3, 3, 14, 0, 2): self.now * 13 // 1000, (3, 3, 14, 0, 0): 13000000}.get(
            (cp.op0, cp.op1, cp.crn, cp.crm, cp.op2))
        if value is None:
            return 0
        uc.reg_write(reg, value)
        return 1

    def touch(self):
        """KeQueryInterruptTime's word, in 100 ns, as of the last 1 ms clock interrupt."""
        ctypes.c_uint64.from_address(self.shared + 8).value = self.now // MS * 10000

    def spend(self, ns):
        """Time the driver's own instructions take. The clock interrupt comes at any IRQL of a driver's."""
        self.now += ns
        self.touch()

    def rd(self, va, n):
        return bytes(self.uc.mem_read(va, n))

    def wr(self, va, data):
        self.uc.mem_write(va, bytes(data))

    def r32(self, va):
        return struct.unpack("<I", self.uc.mem_read(va, 4))[0]

    def r64(self, va):
        return struct.unpack("<Q", self.uc.mem_read(va, 8))[0]

    def w32(self, va, v):
        self.uc.mem_write(va, struct.pack("<I", v & 0xFFFFFFFF))

    def w64(self, va, v):
        self.uc.mem_write(va, struct.pack("<Q", v & (1 << 64) - 1))

    def get(self, va, field):
        off, size = self.K[field]
        return int.from_bytes(self.uc.mem_read(va + off, size), "little")

    def put(self, va, kind=None, **fields):
        """Fields of a structure by name ('__' for a dot)."""
        for name, v in fields.items():
            off, size = self.K[kind + "." + name.replace("__", ".")]
            self.uc.mem_write(va + off, v if isinstance(v, bytes) else (v & (1 << 8 * size) - 1).to_bytes(size, "little"))
        return va

    def new(self, kind, **fields):
        """A zeroed structure of the caller's; freed with drop()."""
        return self.put(self.alloc(self.K[kind], kind, fill=0), kind, **fields)

    def wide(self, va, n=None):
        """A UTF-16 string, of n bytes or up to its end."""
        if n is not None:
            return self.rd(va, n).decode("utf-16le")
        out = b""
        while not out.endswith(b"\0\0") or len(out) & 1:
            out += self.rd(va + len(out), 2)
        return out[:-2].decode("utf-16le")

    def narrow(self, va, limit=512):
        out = b""
        while len(out) < limit and not out.endswith(b"\0"):
            out += self.rd(va + len(out), 1)
        return out.rstrip(b"\0").decode("latin1")

    def ustr(self, va):
        return self.wide(self.r64(va + 8), struct.unpack("<H", self.rd(va, 2))[0])

    def where(self, va):
        i = bisect.bisect(self.names, (va, "~")) - 1
        return f"{self.names[i][1]}+{va - self.names[i][0]:#x}" if 0 <= i and va - self.names[i][0] < 0x8000 else hex(va)

    def trace(self):
        """The driver's own callers, by the frame records the ARM64 ABI requires."""
        out, fp = [self.where(self.uc.reg_read(UC_ARM64_REG_PC)), self.where(self.uc.reg_read(UC_ARM64_REG_LR))], self.uc.reg_read(UC_ARM64_REG_X29)
        for _ in range(12):
            try:
                fp, lr = struct.unpack("<QQ", self.rd(fp, 16))
            except UcError:
                break
            out.append(self.where(lr))
        return " < ".join(out)

    # ---- memory ----

    def phys(self, size, below=1 << 64, align=PAGE):
        for area in reversed(self.ram):
            pa = (area[2] + align - 1) & -align
            if pa + size <= min(area[1], below):
                area[2] = pa + size
                return pa
        raise Fault("the model is out of memory")

    def alloc(self, size, tag, fill=0xC5, kind="pool"):
        """Ends at a page nothing is mapped behind: an overrun faults where it happens."""
        room = (size + 15) & ~15
        span = (max(room, 1) + PAGE - 1) & -PAGE
        pa = self.phys(span + PAGE)
        self.uc.mem_map_ptr(DIRECT + pa, span, UC_PROT_READ | UC_PROT_WRITE, pa)
        ctypes.memset(pa, 0xC5, span)
        va = DIRECT + pa + span - room
        ctypes.memset(va - DIRECT, fill, size)
        self.pool[va] = (size, span, tag, kind)
        return va

    def drop(self, va, kind="pool"):
        if va not in self.pool or self.pool[va][3] != kind:
            raise Fault(f"free of {va:#x}, which is no {kind}: {self.freed.get(va)}")
        size, span, tag, _ = self.pool.pop(va)
        room = (size + 15) & ~15
        start = va - DIRECT + room - span
        if any(ctypes.string_at(start, span - room)[-64:].strip(b"\xC5")) or ctypes.string_at(va - DIRECT + size, room - size).strip(b"\xC5"):
            raise Fault(f"{tag} {va:#x} was written outside its {size} bytes")
        self.uc.mem_unmap(DIRECT + start, span)
        self.freed[va] = f"{tag}, freed at {self.trace()}"

    def map_stack(self, pages):
        base = self.stack_top + PAGE
        self.stack_top = base + pages * PAGE
        self.uc.mem_map(base, pages * PAGE, UC_PROT_READ | UC_PROT_WRITE)
        return self.stack_top - 0x100

    def map_window(self, pa, size, protect):
        va = self.window + (pa & (PAGE - 1))
        span = ((pa & (PAGE - 1)) + size + PAGE - 1) & -PAGE
        self.window += span + PAGE
        host = next((a for a in self.ram if a[0] <= pa < a[1]), None)
        if host or self.soc.is_ram(pa, size):
            self.uc.mem_map_ptr(va & -PAGE, span, UC_PROT_READ | UC_PROT_WRITE, pa & -PAGE)
        else:
            self.soc.claim(pa, size, protect)
            base = pa & -PAGE
            self.uc.mmio_map(va & -PAGE, span, lambda u, off, n, _: self.register(self.soc.read, base + off, n), None,
                             lambda u, off, n, v, _: self.register(self.soc.write, base + off, n, v), None)
        self.maps[va] = (pa, size, span)
        return va

    def register(self, access, *args):
        """A register access of the driver's. What it raises must not pass through Unicorn: burst() raises it."""
        try:
            return access(*args)
        except Exception as e:
            self.raised = self.raised or e
            self.uc.emu_stop()
            return 0

    # ---- time, interrupts, threads ----

    def at(self, when, fn, key=None):
        self.seq += 1
        bisect.insort(self.timers, (when, self.seq, key, fn), key=lambda t: t[:2])

    def cancel(self, key):
        found = [t for t in self.timers if t[2] == key]
        self.timers = [t for t in self.timers if t[2] != key]
        return bool(found)

    def due(self):
        while self.timers and self.timers[0][0] <= self.now:
            self.timers.pop(0)[3]()

    def interrupts(self):
        """What the processor takes at this IRQL, at the driver's next call. (A register callback cannot stop the machine
        for it: Unicorn 2.1.4 would run that access again.)"""
        self.touch()
        self.due()
        storm = 0
        while self.irql < DEVICE and (line := self.irq()) is not None:
            storm += 1
            if storm > 200:
                raise Fault(f"interrupt {line} stays asserted: the ISR does not clear its source")
            if not self.isr:
                break
            self.inline(*self.isr, irql=DEVICE)
        while self.irql < DISPATCH and self.dpcs:
            fn, args = self.dpcs.popleft()
            self.inline(fn, *args, irql=DISPATCH)

    def burst(self):
        """Run driver code to its next call of a modelled function; None: only stopped."""
        pc = self.uc.reg_read(UC_ARM64_REG_PC)
        try:
            self.uc.emu_start(pc, 0, 0, 0)
        except UcError as e:
            raise Fault(f"{e} in {self.cur and self.cur.name} at {self.trace()}") from None
        if self.raised:
            raise self.raised
        return self.traps.get(self.uc.reg_read(UC_ARM64_REG_PC))

    def serve(self, trap):
        name, fn, n = trap
        self.now += 100
        x = [self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(max(n, 4))]
        self.calls.append(f"{self.now / 1e6:.4f} {self.cur.name if self.cur else '-'}@{self.irql} {name}({', '.join(map(hex, x[:n]))})")
        self.counts[name] += 1
        if fn is None:
            raise Fault(f"{name} is not modelled; {self.trace()}")
        if self.irql > self.levels.get(name, DEVICE):
            raise Fault(f"{name} at IRQL {self.irql}; {self.trace()}")
        try:
            if name in self.fail and (forced := self.fail[name](*x[:n])) is not None:
                return forced
            return fn(*x[:n]) or 0
        except UcError as e:
            raise Fault(f"{e}: {name}({', '.join(map(hex, x[:n]))}) from {self.trace()}") from None

    def back(self, value):
        if value is not None:
            self.uc.reg_write(UC_ARM64_REG_X0, value & (1 << 64) - 1)
        self.uc.reg_write(UC_ARM64_REG_PC, self.uc.reg_read(UC_ARM64_REG_LR))

    def enter(self, fn, args, sp):
        for i, a in enumerate(args):
            self.uc.reg_write(UC_ARM64_REG_X0 + i, a & (1 << 64) - 1)
        self.uc.reg_write(UC_ARM64_REG_SP, sp)
        self.uc.reg_write(UC_ARM64_REG_X29, 0)
        self.uc.reg_write(UC_ARM64_REG_LR, self.exit)
        self.uc.reg_write(UC_ARM64_REG_PC, fn)

    def inline(self, fn, *args, irql):
        """An ISR, a DPC or a callback: runs to its end on the interrupt stack, and may not wait."""
        ctx, was, self.irql = self.uc.context_save(), self.irql, irql
        self.depth += 1
        if self.depth > 3:
            raise Fault("nested too deep")
        self.enter(fn, args, self.istack - (self.depth - 1) * 2 * PAGE)
        while True:
            trap = self.burst()
            if trap and trap[0] == "return":
                break
            if trap:
                ret = self.serve(trap)
                if isinstance(ret, Wait):
                    if not ret.ready():
                        raise Fault(f"waits at IRQL {self.irql}: {ret.what}; {self.trace()}")
                    ret = ret.take()
                self.back(ret)
            self.interrupts()
        if self.irql != irql:
            raise Fault(f"{self.where(fn)} returns at IRQL {self.irql}, called at {irql}")
        ret, self.irql = self.uc.reg_read(UC_ARM64_REG_X0), was
        self.depth -= 1
        self.uc.context_restore(ctx)
        return ret

    def spawn(self, name, fn, *args):
        t = Thread(name, fn, args, self.alloc(16, "thread", fill=0, kind="object"), self.map_stack(6))
        self.objects[t.obj] = t
        self.threads.append(t)
        return t

    def step(self, t):
        """Run a ready thread until it blocks, ends or is preempted."""
        self.cur, self.irql = t, t.irql
        if t.ctx is None:
            self.enter(t.start[0], t.start[1], t.stack)
        else:
            self.uc.context_restore(t.ctx)
        if t.wait:
            w, t.wait = t.wait, None
            self.uc.reg_write(UC_ARM64_REG_X0, (w.take() if w.ready() else w.expired) & (1 << 64) - 1)
        self.interrupts()
        while True:
            trap = self.burst()
            if trap and trap[0] in ("return", "PsTerminateSystemThread"):
                if self.irql or t.crit:
                    raise Fault(f"{t.name} ends at IRQL {self.irql}, in {t.crit} critical regions")
                t.done, t.result = True, self.uc.reg_read(UC_ARM64_REG_X0)
                self.threads.remove(t)
                break
            if trap:
                ret = self.serve(trap)
                if isinstance(ret, Wait):
                    self.back(None)
                    if ret.ready():
                        ret = ret.take()
                    elif ret.timeout == 0:
                        ret = ret.expired
                    else:
                        if self.irql > APC:
                            raise Fault(f"{trap[0]} waits at IRQL {self.irql}: {ret.what}; {self.trace()}")
                        ret.deadline = None if ret.timeout is None else self.now + ret.timeout
                        if ret.timeout is not None:
                            self.at(ret.deadline, lambda: None)
                        t.wait, t.where = ret, self.trace()
                        break
                    self.uc.reg_write(UC_ARM64_REG_X0, ret & (1 << 64) - 1)
                else:
                    self.back(ret)
            self.interrupts()
            if self.preempt and self.irql == PASSIVE and self.rng.random() < 0.05 and len(self.ready()) > 1:
                break
        t.ctx, t.irql = None if t.done else self.uc.context_save(), self.irql
        self.cur, self.irql = None, PASSIVE
        self.interrupts()

    def ready(self):
        return [t for t in self.threads if t.wait is None or t.wait.ready()
                or t.wait.deadline is not None and t.wait.deadline <= self.now]

    def run(self, until, limit=60000 * MS):
        """Run the machine until until() holds."""
        end = self.now + limit
        while not until():
            if self.raised:
                raise self.raised
            self.interrupts()
            if until():
                return
            ready = self.ready()
            if ready:
                self.step(self.rng.choice(ready) if self.preempt else ready[0])
            elif not self.timers:
                raise Fault("nothing can run: " + "; ".join(f"{t.name} waits for {t.wait.what} at {t.where}" for t in self.threads))
            else:
                self.now = max(self.now, self.timers[0][0])
            if self.now > end:
                raise Fault("too slow: " + "; ".join(f"{t.name}: {t.wait and t.wait.what}" for t in self.threads))

    def call(self, fn, *args, name="dxgkrnl", limit=60000 * MS):
        """Call driver code on a thread of its own and run the machine until it returns."""
        t = self.spawn(name, self.symbols[fn] if isinstance(fn, str) else fn, *args)
        self.run(lambda: t.done, limit)
        self.release(t.obj)
        return t.result

    def sleep(self, ns):
        end = self.now + ns
        self.at(end, lambda: None)
        self.run(lambda: self.now >= end, ns + MS)

    def release(self, obj):
        del self.objects[obj]
        self.drop(obj, "object")

    # ---- the functions the driver imports ----

    def DbgPrintEx(self, component, level, fmt):
        args = [self.uc.reg_read(UC_ARM64_REG_X0 + i) for i in range(3, 8)]
        sp = self.uc.reg_read(UC_ARM64_REG_SP)
        self.log.append(self.format(self.narrow(fmt), iter(args + [self.r64(sp + 8 * i) for i in range(12)]), False))

    def format(self, fmt, args, wide):
        def one(m):
            flags, width, prec, size, conv = m.groups()
            if conv == "%":
                return "%"
            width = str(next(args) & 0xFFFFFFFF) if width == "*" else width
            prec = "." + str(next(args) & 0xFFFFFFFF) if prec == ".*" else prec or ""
            v = next(args)
            if conv in "sSZ":
                if conv == "Z":
                    v = self.ustr(v) if size == "w" else self.narrow(self.r64(v + 8))
                elif v:
                    v = self.wide(v) if (size in ("w", "l") or (conv == "s") == wide and size != "h") else self.narrow(v)
                return ("%" + flags + width + prec + "s") % (v or "(null)")
            if conv == "c":
                return chr(v & 0xFFFF)
            if conv == "p":
                return "%016X" % v
            bits = 64 if size in ("ll", "I64", "z", "I") else 32
            v &= (1 << bits) - 1
            if conv in "di" and v >> bits - 1:
                v -= 1 << bits
            return ("%" + flags + width + prec + {"i": "d", "u": "d"}.get(conv, conv)) % v
        return re.sub(r"%([-+ #0]*)(\d+|\*)?(\.\d+|\.\*)?(ll|I64|I32|I|l|h|w|z)?([diuxXcspSZ%])",
                      lambda m: one(re.match(r"(.*?)\0(.*?)\0(.*?)\0(.*?)\0(.)", "\0".join(g or "" for g in m.groups()))), fmt)

    def vprint(self, buf, count, fmt, va, wide):
        args = (self.r64(va + 8 * i) for i in range(64))
        text = self.format(self.wide(fmt) if wide else self.narrow(fmt), args, wide)
        data, unit = text.encode("utf-16le" if wide else "latin1"), 2 if wide else 1
        n = len(data) // unit
        self.wr(buf, (data + bytes(unit))[:count * unit])
        return n if n <= count else -1

    def _vsnwprintf(self, buf, count, fmt, va):
        return self.vprint(buf, count, fmt, va, True)

    def _vsnprintf(self, buf, count, fmt, va):
        return self.vprint(buf, count, fmt, va, False)

    def wcslen(self, s):
        return len(self.wide(s).encode("utf-16le")) // 2

    def RtlCompareMemory(self, a, b, n):
        a, b = self.rd(a, n), self.rd(b, n)
        return next((i for i in range(n) if a[i] != b[i]), n)

    def RtlInitUnicodeString(self, dest, src):
        n = len(self.wide(src).encode("utf-16le")) if src else 0
        self.wr(dest, struct.pack("<HHIQ", n, n + 2 if src else 0, 0, src))

    def append(self, dest, data):
        n, room, _, buf = struct.unpack("<HHIQ", self.rd(dest, 16))
        if n + len(data) > room:
            return STATUS["BUFFER_TOO_SMALL"]
        self.wr(buf + n, data + bytes(2 if n + len(data) + 2 <= room else 0))
        self.wr(dest, struct.pack("<H", n + len(data)))

    def RtlAppendUnicodeToString(self, dest, src):
        return self.append(dest, self.wide(src).encode("utf-16le"))

    def RtlAppendUnicodeStringToString(self, dest, src):
        return self.append(dest, self.ustr(src).encode("utf-16le"))

    def RtlPrefixUnicodeString(self, a, b, insensitive):
        a, b = self.ustr(a), self.ustr(b)
        return b.lower().startswith(a.lower()) if insensitive & 1 else b.startswith(a)

    def RtlGetVersion(self, info):
        self.wr(info + 4, struct.pack("<IIII", 10, 0, 26300, 2))

    def RtlIsNtDdiVersionAvailable(self, version):
        return version <= 0x0A000010                # NTDDI_WIN11_GE

    # An RTL_BITMAP: bits, and the words' address at 8.
    def RtlInitializeBitMap(self, bm, buf, bits):
        self.wr(bm, struct.pack("<IIQ", bits & 0xFFFFFFFF, 0, buf))

    def bits(self, bm, first, n, value):
        size, _, buf = struct.unpack("<IIQ", self.rd(bm, 16))
        if first + n > size:
            raise Fault(f"bits {first}+{n} of {size}")
        v = int.from_bytes(self.rd(buf, (size + 31) // 32 * 4), "little")
        mask = ((1 << n) - 1) << first
        self.wr(buf, (v | mask if value else v & ~mask).to_bytes((size + 31) // 32 * 4, "little"))

    def RtlClearAllBits(self, bm):
        self.bits(bm, 0, self.r32(bm), 0)

    def RtlClearBits(self, bm, first, n):
        self.bits(bm, first & 0xFFFFFFFF, n & 0xFFFFFFFF, 0)

    def RtlSetBits(self, bm, first, n):
        self.bits(bm, first & 0xFFFFFFFF, n & 0xFFFFFFFF, 1)

    def RtlFindClearBits(self, bm, n, hint):
        size, _, buf = struct.unpack("<IIQ", self.rd(bm, 16))
        free = "".join("1" if not b >> i & 1 else "0" for b in self.rd(buf, (size + 7) // 8) for i in range(8))[:size]
        at = free.find("1" * (n & 0xFFFFFFFF), hint & 0xFFFFFFFF)
        return (at if at >= 0 else free.find("1" * (n & 0xFFFFFFFF))) & 0xFFFFFFFF

    # Pool and mappings.
    def ExAllocatePool2(self, flags, size, tag):
        return self.pool_alloc(flags & 0x100, size, tag, 0xC5 if flags & 2 else 0)

    def ExAllocatePoolWithTag(self, kind, size, tag):
        return self.pool_alloc(kind & 1, size, tag, 0xC5)

    def pool_alloc(self, paged, size, tag, fill):
        if paged and self.irql > APC:
            raise Fault("paged pool at DISPATCH_LEVEL")
        if not size:
            raise Fault("an allocation of 0 bytes; " + self.trace())
        return self.alloc(size, struct.pack("<I", tag & 0xFFFFFFFF).decode("latin1") + " " + self.trace(), fill)

    def ExFreePoolWithTag(self, va, tag):
        self.drop(va)

    def MmAllocateContiguousMemorySpecifyCache(self, size, low, high, boundary, cache):
        span = (size + PAGE - 1) & -PAGE
        try:
            pa = self.phys(span + PAGE, high + 1)
        except Fault:
            return 0
        self.uc.mem_map_ptr(DIRECT + pa, span, UC_PROT_READ | UC_PROT_WRITE, pa)
        ctypes.memset(pa, 0xC5, span)
        self.pool[DIRECT + pa] = (span, span, "contiguous " + self.trace(), "contiguous")
        return DIRECT + pa

    def MmFreeContiguousMemorySpecifyCache(self, va, size, cache):
        if self.pool.get(va, (0,))[0] != (size + PAGE - 1) & -PAGE:
            raise Fault("contiguous memory freed with another size")
        self.drop(va, "contiguous")

    def MmGetPhysicalAddress(self, va):
        if not DIRECT <= va < DIRECT + (1 << 40):
            raise Fault(f"MmGetPhysicalAddress({va:#x}); {self.trace()}")
        return va - DIRECT

    def MmMapIoSpaceEx(self, pa, size, protect):
        if not protect & 0x600:                     # PAGE_NOCACHE, PAGE_WRITECOMBINE
            raise Fault("device memory mapped cached")
        return self.map_window(pa, size, protect)

    def MmUnmapIoSpace(self, va, size):
        pa, was, span = self.maps.pop(va, (0, 0, 0))
        if was != size:
            raise Fault(f"MmUnmapIoSpace({va:#x}, {size:#x}): mapped {was:#x}; {self.trace()}")
        self.uc.mem_unmap(va & -PAGE, span)

    def MmSizeOfMdl(self, base, size):
        return self.K["MDL"] + 8 * (((base & (PAGE - 1)) + size + PAGE - 1) // PAGE)

    def mdl(self, pages, size=None):
        """An MDL of locked pages (physical addresses)."""
        va = self.alloc(self.K["MDL"] + 8 * len(pages), "MDL", fill=0)
        self.put(va, "MDL", Size=self.K["MDL"] + 8 * len(pages), MdlFlags=2, ByteCount=size or PAGE * len(pages))
        self.wr(va + self.K["MDL"], struct.pack("<%dQ" % len(pages), *(p // PAGE for p in pages)))
        return va

    def MmMapLockedPagesSpecifyCache(self, mdl, mode, cache, base, bug, priority):
        n = (self.get(mdl, "MDL.ByteOffset") + self.get(mdl, "MDL.ByteCount") + PAGE - 1) // PAGE
        pfns = struct.unpack("<%dQ" % n, self.rd(mdl + self.K["MDL"], 8 * n))
        va, i, runs = self.window, 0, []
        self.window += (n + 1) * PAGE
        while i < n:
            k = i + 1
            while k < n and pfns[k] == pfns[k - 1] + 1:
                k += 1
            self.uc.mem_map_ptr(va + i * PAGE, (k - i) * PAGE, UC_PROT_READ | UC_PROT_WRITE, pfns[i] * PAGE)
            runs.append((va + i * PAGE, (k - i) * PAGE))
            i = k
        self.maps[va] = (pfns[0] * PAGE, n * PAGE, runs)
        return va + self.get(mdl, "MDL.ByteOffset")

    def MmUnmapLockedPages(self, va, mdl):
        pa, size, runs = self.maps.pop(va & -PAGE, (0, 0, 0))
        if not size:
            raise Fault("MmUnmapLockedPages of what is not mapped")
        for run in runs:
            self.uc.mem_unmap(*run)

    # Dispatcher objects, kept here by address.
    def KeInitializeEvent(self, ev, kind, state):
        self.objects[ev] = dict(kind="event", auto=kind & 1, set=bool(state & 0xFF))

    def KeSetEvent(self, ev, increment, wait):
        was, self.obj(ev, "event")["set"] = self.obj(ev, "event")["set"], True
        return was

    def KeClearEvent(self, ev):
        self.obj(ev, "event")["set"] = False

    def KeInitializeMutex(self, m, level):
        self.objects[m] = dict(kind="mutex", owner=None, count=0)

    def KeReleaseMutex(self, m, wait):
        o = self.obj(m, "mutex")
        if o["owner"] is not self.cur:
            raise Fault("a mutex released by a thread that does not own it; " + self.trace())
        o["count"] -= 1
        if not o["count"]:
            o["owner"] = None
        return 0

    def obj(self, va, kind):
        o = self.objects.get(va)
        if not isinstance(o, dict) or o["kind"] != kind:
            raise Fault(f"{va:#x} is no initialized {kind}; {self.trace()}")
        return o

    def KeWaitForSingleObject(self, va, reason, mode, alertable, timeout):
        due = None
        if timeout:
            due, = struct.unpack("<q", self.rd(timeout, 8))
            due = -due * 100 if due <= 0 else max(0, due * 100 - self.now)
        if self.irql == DISPATCH and due != 0:
            raise Fault("a wait at DISPATCH_LEVEL; " + self.trace())
        o, me = self.objects.get(va), self.cur
        if isinstance(o, Thread):
            return Wait(lambda: o.done, due, what=o.name)
        if o is None:
            raise Fault(f"a wait for {va:#x}, which was never initialized; {self.trace()}")

        def take():
            if o["kind"] == "mutex":
                o.update(owner=me, count=o["count"] + 1)
            elif o["auto"]:
                o["set"] = False
            return 0
        return Wait(lambda: o["owner"] in (None, me) if o["kind"] == "mutex" else o["set"], due, take,
                    what=f"{o['kind']} {va:#x}" + (f" of {o['owner'].name}" if o.get("owner") else ""))

    def KeDelayExecutionThread(self, mode, alertable, interval):
        due, = struct.unpack("<q", self.rd(interval, 8))
        return Wait(lambda: False, max(1, -due * 100), expired=0, what="a delay")

    def KeStallExecutionProcessor(self, us):
        self.now += (us & 0xFFFFFFFF) * US
        self.stall_max = max(self.stall_max, us & 0xFFFFFFFF)

    def ExAcquireFastMutex(self, m):
        o, me, was = self.objects.setdefault(m, dict(kind="fast", owner=None)), self.cur, self.irql
        if o["kind"] == "event":
            raise Fault("a fast mutex that is an event")
        if o["owner"] is me:
            raise Fault("a fast mutex acquired twice by one thread; " + self.trace())

        def take():
            o.update(owner=me, irql=was, at=self.now)
            self.irql = APC
            return 0
        return Wait(lambda: o["owner"] is None, None, take, what=f"fast mutex {m:#x}")

    def ExReleaseFastMutex(self, m):
        o = self.objects.get(m)
        if not o or o.get("owner") is not self.cur or self.irql != APC:
            raise Fault("a fast mutex released by a thread that does not own it; " + self.trace())
        self.irql, o["owner"] = o["irql"], None

    def KeInitializeSpinLock(self, lock):
        self.objects[lock] = dict(kind="spin", held=False)

    def KeAcquireSpinLockRaiseToDpc(self, lock):
        o = self.obj(lock, "spin")
        if o["held"]:
            raise Fault("a spin lock acquired twice; " + self.trace())
        was, self.irql, o["held"] = self.irql, DISPATCH, True
        return was

    def KeReleaseSpinLock(self, lock, irql):
        o = self.obj(lock, "spin")
        if not o["held"] or self.irql != DISPATCH:
            raise Fault("a spin lock released that is not held; " + self.trace())
        o["held"], self.irql = False, irql & 0xFF

    def KeGetCurrentIrql(self):
        return self.irql

    def KeEnterCriticalRegion(self):
        self.cur.crit += 1

    def KeLeaveCriticalRegion(self):
        self.cur.crit -= 1
        if self.cur.crit < 0:
            raise Fault("a critical region left twice")

    def ExInitializeRundownProtection(self, r):
        self.objects[r] = dict(kind="rundown", count=0, down=False)

    ExReInitializeRundownProtection = ExInitializeRundownProtection

    def ExAcquireRundownProtection(self, r):
        o = self.obj(r, "rundown")
        o["count"] += not o["down"]
        return not o["down"]

    def ExReleaseRundownProtection(self, r):
        o = self.obj(r, "rundown")
        o["count"] -= 1
        if o["count"] < 0:
            raise Fault("rundown protection released twice; " + self.trace())

    def ExWaitForRundownProtectionRelease(self, r):
        o = self.obj(r, "rundown")
        o["down"] = True
        return Wait(lambda: not o["count"], what="a rundown")

    # Timers and DPCs. A timer's DPC, or an ExTimer's callback, runs at DISPATCH_LEVEL.
    def KeInitializeDpc(self, dpc, fn, ctx):
        self.objects[dpc] = dict(kind="dpc", fn=fn, ctx=ctx)

    def KeInitializeTimer(self, timer):
        self.objects[timer] = dict(kind="timer", auto=0, set=False)

    def KeSetTimer(self, timer, due, dpc):
        return self.KeSetTimerEx(timer, due, 0, dpc)

    def KeSetTimerEx(self, timer, due, period, dpc):
        o, was = self.obj(timer, "timer"), self.cancel(timer)
        o["set"], due, period = False, -(due - (1 << 64)) * 100 if due >> 63 else 0, (period & 0xFFFFFFFF) * MS

        def fire(when):
            o["set"] = True
            if dpc:
                d = self.obj(dpc, "dpc")
                if not any(args[0] == dpc for _, args in self.dpcs):
                    self.dpcs.append((d["fn"], (dpc, d["ctx"], 0, 0)))
            if period:
                self.at(when + period, lambda: fire(when + period), timer)
        self.at(self.now + due, lambda: fire(self.now), timer)
        return was

    def KeCancelTimer(self, timer):
        self.obj(timer, "timer")
        return self.cancel(timer)

    def ExAllocateTimer(self, fn, ctx, attributes):
        t = self.alloc(16, "ExTimer " + self.trace(), fill=0, kind="object")
        self.objects[t] = dict(kind="extimer", fn=fn, ctx=ctx, fine=attributes & 4)    # EX_TIMER_HIGH_RESOLUTION
        return t

    def ExSetTimer(self, t, due, period, params):
        o, was = self.obj(t, "extimer"), self.cancel(t)
        if o["fine"] and not due >> 63:
            raise Fault("a high-resolution timer set to an absolute time; " + self.trace())
        due, period = -(due - (1 << 64)) * 100 if due >> 63 else 0, period * 100

        def fire(when):
            self.dpcs.append((o["fn"], (t, o["ctx"])))
            if period:
                self.at(when + period, lambda: fire(when + period), t)
        self.at(self.now + due, lambda: fire(self.now), t)
        return was

    def ExCancelTimer(self, t, params):
        self.obj(t, "extimer")
        return self.cancel(t)

    def ExDeleteTimer(self, t, cancel, wait, params):
        self.obj(t, "extimer")
        if wait & 0xFF and (not cancel & 0xFF or self.irql > APC):
            raise Fault("ExDeleteTimer waits without Cancel or above APC_LEVEL; " + self.trace())
        was = cancel & 0xFF and self.cancel(t)
        self.dpcs = collections.deque(d for d in self.dpcs if d[1][0] != t)
        self.release(t)
        return was

    def KeFlushQueuedDpcs(self):
        self.interrupts()

    def KeQueryPerformanceCounter(self, frequency):
        if frequency:
            self.w64(frequency, 10000000)
        return self.now // 100

    def KeQueryInterruptTimePrecise(self, qpc):
        self.w64(qpc, self.now // 100)
        return self.now // 100

    # Threads and processes.
    def PsCreateSystemThread(self, handle, access, oa, process, cid, fn, ctx):
        self.kernel_handle(oa)
        t = self.spawn(self.where(fn).split("+")[0], fn, ctx)
        self.w64(handle, self.handle(t))

    def PsTerminateSystemThread(self, status):
        raise AssertionError                        # handled by step()

    def KeGetCurrentThread(self):
        return self.cur.obj

    def KeSetPriorityThread(self, t, priority):
        return 8

    def KeQueryActiveProcessors(self):
        return 0xFF

    def KeSetSystemAffinityThreadEx(self, mask):
        return 0

    def IoGetCurrentProcess(self):
        return 0xFFFFC00000001000

    def PsGetProcessImageFileName(self, process):
        return self.process

    def PsGetCurrentProcessId(self):
        return 4

    def PsGetCurrentThreadId(self):
        return 8

    def PsIsSystemThread(self, t):
        return 1

    # Handles and objects.
    def handle(self, o):
        self.next_handle += 4
        self.handles[self.next_handle] = o
        return self.next_handle

    def kernel_handle(self, oa):
        """Returns the object's full name. A driver's handles are kernel handles."""
        if not oa:
            return None
        size, root, name, flags = self.r32(oa), self.r64(oa + 8), self.r64(oa + 16), self.r32(oa + 24)
        if size != 48 or not flags & 0x200:
            raise Fault("OBJECT_ATTRIBUTES without OBJ_KERNEL_HANDLE; " + self.trace())
        name = self.ustr(name).lower() if name else ""
        if root:
            name = (self.key(root) + "\\" + name).rstrip("\\")
        return name

    def key(self, h):
        o = self.handles.get(h)
        if not isinstance(o, str):
            raise Fault(f"{h:#x} is no open key; {self.trace()}")
        return o

    def ZwClose(self, h):
        if h not in self.handles:
            raise Fault(f"ZwClose({h:#x}): not open; {self.trace()}")
        o = self.handles.pop(h)
        if isinstance(o, File):
            o.close()

    def ObReferenceObjectByHandle(self, h, access, kind, mode, obj, info):
        o = self.handles.get(h)
        if o is None:
            raise Fault("a reference by a closed handle")
        o.refs = getattr(o, "refs", 0) + 1
        self.w64(obj, o.obj)

    def ObfDereferenceObject(self, va):
        o = self.objects.get(va)
        if isinstance(o, dict) and o["kind"] in ("callback", "device"):
            o["refs"] -= 1
            return
        if o is None or getattr(o, "refs", 0) <= 0:
            raise Fault(f"{va:#x} dereferenced more often than referenced; {self.trace()}")
        o.refs -= 1
        if isinstance(o, File):
            o.close()

    # The registry.
    def ZwCreateKey(self, handle, access, oa, index, kind, options, disposition):
        path = self.kernel_handle(oa)
        if path.rpartition("\\")[0] not in self.reg.live and path not in self.reg.live:
            return STATUS["OBJECT_NAME_NOT_FOUND"]
        if disposition:
            self.w32(disposition, 2 if path in self.reg.live else 1)
        self.reg.live.setdefault(path, {})
        self.w64(handle, self.handle(path))

    def ZwOpenKey(self, handle, access, oa):
        path = self.kernel_handle(oa)
        if path not in self.reg.live:
            return STATUS["OBJECT_NAME_NOT_FOUND"]
        self.w64(handle, self.handle(path))

    def IoOpenDeviceRegistryKey(self, pdo, kind, access, handle):
        if pdo != self.pdo:
            raise Fault("not the physical device object")
        self.w64(handle, self.handle({1: DEVICE_KEY, 2: DRIVER_KEY}[kind & 0xFF]))

    def values(self, h):
        path = self.key(h)
        if path not in self.reg.live:
            raise Fault("a deleted key used")
        return self.reg.live[path]

    def value_info(self, value, kind, buf, size, need):
        name, typ, data = value
        name = name.encode("utf-16le")
        head = {0: struct.pack("<III", 0, typ, len(name)) + name, 2: struct.pack("<III", 0, typ, len(data)) + data,
                1: struct.pack("<IIIII", 0, typ, (20 + len(name) + 7) & ~7, len(data), len(name)) + name}[kind & 0xFF]
        if kind & 0xFF == 1:
            head = head.ljust((len(head) + 7) & ~7, b"\0") + data
        self.w32(need, len(head))
        size &= 0xFFFFFFFF
        if size < 12:
            return STATUS["BUFFER_TOO_SMALL"]
        self.wr(buf, head[:size])
        return 0 if size >= len(head) else STATUS["BUFFER_OVERFLOW"]

    def ZwQueryValueKey(self, h, name, kind, buf, size, need):
        value = self.values(h).get(self.ustr(name).lower())
        return self.value_info(value, kind, buf, size, need) if value else STATUS["OBJECT_NAME_NOT_FOUND"]

    def ZwEnumerateValueKey(self, h, index, kind, buf, size, need):
        values = list(self.values(h).values())
        index &= 0xFFFFFFFF
        return self.value_info(values[index], kind, buf, size, need) if index < len(values) else STATUS["NO_MORE_ENTRIES"]

    def ZwSetValueKey(self, h, name, index, kind, data, size):
        name = self.ustr(name)
        self.values(h)[name.lower()] = (name, kind & 0xFFFFFFFF, self.rd(data, size & 0xFFFFFFFF))

    def ZwDeleteValueKey(self, h, name):
        return 0 if self.values(h).pop(self.ustr(name).lower(), None) else STATUS["OBJECT_NAME_NOT_FOUND"]

    def ZwDeleteKey(self, h):
        path = self.key(h)
        if any(k.startswith(path + "\\") for k in self.reg.live):
            return 0xC0000121                       # STATUS_CANNOT_DELETE
        self.reg.live.pop(path, None)

    def ZwFlushKey(self, h):
        self.reg.disk = copy.deepcopy(self.reg.live)
        self.reg.flushes.append((self.label, self.cur.name, self.key(h).rpartition("\\")[2], self.soc.spm.owner is not None))
        return Wait(lambda: False, 5 * MS, expired=0, what="a registry flush")

    # Work items, notifications, callback objects.
    def IoSizeofWorkItem(self):
        return 0x60

    def IoInitializeWorkItem(self, obj, item):
        self.objects[item] = dict(kind="item", obj=obj, thread=None)

    def IoUninitializeWorkItem(self, item):
        o = self.obj(item, "item")
        if o["thread"] and not o["thread"].done:
            raise Fault("a queued work item uninitialized; " + self.trace())
        del self.objects[item]

    def IoQueueWorkItemEx(self, item, fn, queue, ctx):
        o = self.obj(item, "item")
        if o["thread"] and not o["thread"].done and o["thread"].ctx is None:
            raise Fault("a work item queued twice; " + self.trace())
        o["thread"] = t = self.spawn("work:" + self.where(fn).split("+")[0], fn, o["obj"], ctx, item)
        t.reap = True

    def IoRegisterPlugPlayNotification(self, category, flags, data, driver, fn, ctx, entry):
        key = self.alloc(16, "notification " + self.trace(), fill=0, kind="object")
        self.objects[key] = dict(kind="notification")
        category &= 0xFFFFFFFF
        what = self.rd(data, 16) if category == 2 else data
        self.notify[key] = (category, what, fn, ctx)
        self.w64(entry, key)
        if category == 2 and flags & 1:
            started = [self.announce(key, path) for path in list(self.interfaces.get(what, ()))]
            return Wait(lambda: all(t.done for t in started), what="the first arrivals")

    ARRIVAL = struct.pack("<IHH8B", 0xCB3A4004, 0x46F0, 0x11D0, 0xB0, 0x8F, 0, 0x60, 0x97, 0x13, 0x05, 0x3F)
    REMOVAL = struct.pack("<IHH8B", 0xCB3A4005, 0x46F0, 0x11D0, 0xB0, 0x8F, 0, 0x60, 0x97, 0x13, 0x05, 0x3F)

    def announce(self, key, path, event=ARRIVAL):
        """Call one registration's callback for one interface, on a thread of the PnP manager's."""
        _, guid, fn, ctx = self.notify[key]
        data = path.encode("utf-16le")
        block = self.alloc(64 + len(data) + 2, "interface notification", fill=0)
        self.wr(block + 64, data)
        self.wr(block + 48, struct.pack("<HHIQ", len(data), len(data) + 2, 0, block + 64))
        self.wr(block, struct.pack("<HH", 1, 48) + event + guid + bytes(4) + struct.pack("<Q", block + 48))
        t = self.spawn("pnp:" + self.where(fn).split("+")[0], fn, block, ctx)
        t.reap, t.block = True, block
        return t

    def arrive(self, guid, path, device):
        """A device interface is enabled now."""
        self.interfaces.setdefault(guid, {})[path] = device
        for key, (category, what, _, _) in list(self.notify.items()):
            if category == 2 and what == guid:
                self.announce(key, path)

    def IoUnregisterPlugPlayNotificationEx(self, key):
        *_, fn, _ = self.notify.pop(key)
        self.release(key)
        name = "pnp:" + self.where(fn).split("+")[0]
        return Wait(lambda: not any(t.name == name for t in self.threads), what="a running notification")

    def ExCreateCallback(self, out, oa, create, multiple):
        self.kernel_handle(oa)
        va = self.alloc(16, "callback", fill=0, kind="object")
        self.objects[va] = dict(kind="callback", refs=1)
        self.w64(out, va)

    def ExRegisterCallback(self, cb, fn, ctx):
        self.obj(cb, "callback")["fn"] = (fn, ctx)
        return cb

    def ExUnregisterCallback(self, cb):
        del self.obj(cb, "callback")["fn"]

    def PcwRegister(self, registration, info):
        self.w64(registration, 0xFFFFC00000002000)

    def PcwUnregister(self, registration):
        pass

    # Devices, files and IRPs.
    def device(self, name, handler):
        """A device object whose requests handler(irp, stack) answers: (status, information)."""
        va = self.new("DEVICE_OBJECT", Type=3, Size=self.K["DEVICE_OBJECT"], StackSize=4)
        self.objects[va] = dict(kind="device", name=name, handler=handler, refs=0)
        return va

    def IoGetDeviceInterfaces(self, guid, pdo, flags, out):
        paths = self.interfaces.get(self.rd(guid, 16), {})
        data = "".join(p + "\0" for p in paths).encode("utf-16le") + b"\0\0"
        va = self.alloc(len(data), "interface list " + self.trace())
        self.wr(va, data)
        self.w64(out, va)

    def IoGetDeviceObjectPointer(self, name, access, file, device):
        name = self.ustr(name)
        dev = next((d for group in self.interfaces.values() for p, d in group.items() if p == name), None)
        if dev is None:
            return STATUS["OBJECT_NAME_NOT_FOUND"]
        f = File(self, name, dev)
        f.refs = 1
        self.w64(file, f.obj)
        self.w64(device, dev)

    def IoGetAttachedDeviceReference(self, dev):
        self.obj(dev, "device")["refs"] += 1
        return dev

    def ZwCreateFile(self, handle, access, oa, iosb, size, attributes, share):
        path = self.kernel_handle(oa)
        dev = self.soc.open(path)
        if not isinstance(dev, tuple):
            return dev
        self.w64(handle, self.handle(File(self, path, *dev)))

    def IoGetRelatedDeviceObject(self, file):
        return self.objects[file].device

    def irp(self, dev, event, iosb, mode):
        """An IRP the I/O manager frees at its completion."""
        n = self.get(dev, "DEVICE_OBJECT.StackSize")
        va = self.alloc(self.K["IRP"] + n * self.K["IO_STACK_LOCATION"], "IRP " + self.trace(), fill=0)
        self.put(va, "IRP", StackCount=n, CurrentLocation=n + 1, UserEvent=event, UserIosb=iosb,
                 Tail__Overlay__CurrentStackLocation=va + self.K["IRP"] + n * self.K["IO_STACK_LOCATION"])
        self.objects[va] = dict(kind="irp", owned=mode, buffers=None)
        return va

    def stack(self, irp, back=0):
        return self.get(irp, "IRP.Tail.Overlay.CurrentStackLocation") - back * self.K["IO_STACK_LOCATION"]

    def IoBuildSynchronousFsdRequest(self, major, dev, buf, size, offset, event, iosb):
        irp = self.irp(dev, event, iosb, True)
        self.put(self.stack(irp, 1), "IO_STACK_LOCATION", MajorFunction=major)
        return irp

    def IoBuildDeviceIoControlRequest(self, code, dev, inbuf, insize, outbuf, outsize, internal, event):
        iosb = self.r64(self.uc.reg_read(UC_ARM64_REG_SP))
        irp = self.irp(dev, event, iosb, True)
        self.objects[irp]["buffers"] = (inbuf, insize & 0xFFFFFFFF, outbuf, outsize & 0xFFFFFFFF)
        self.put(self.stack(irp, 1), "IO_STACK_LOCATION", MajorFunction=15 if internal & 0xFF else 14,
                 Parameters__DeviceIoControl__IoControlCode=code)
        return irp

    def IofCallDriver(self, dev, irp):
        o, at = self.obj(dev, "device"), self.stack(irp, 1)
        self.put(irp, "IRP", Tail__Overlay__CurrentStackLocation=at, CurrentLocation=self.get(irp, "IRP.CurrentLocation") - 1)
        self.put(at, "IO_STACK_LOCATION", DeviceObject=dev)
        if self.get(at, "IO_STACK_LOCATION.MajorFunction") == 27 and self.irql:
            raise Fault("a PnP request above PASSIVE_LEVEL")
        status, info = o["handler"](irp, at)
        if status == STATUS["PENDING"]:
            return status                           # the handler completes it later
        return self.complete(irp, status, info)

    def complete(self, irp, status, info):
        self.put(irp, "IRP", IoStatus=struct.pack("<IIQ", status, 0, info))
        o = self.objects.pop(irp)
        assert o["owned"]
        iosb, event = self.get(irp, "IRP.UserIosb"), self.get(irp, "IRP.UserEvent")
        if status < 0xC0000000 and iosb:            # an error at once sets neither
            self.wr(iosb, struct.pack("<IIQ", status, 0, info))
        if status < 0xC0000000 and event:
            self.obj(event, "event")["set"] = True
        self.drop(irp)
        return status

    # ---- the end ----

    def reap(self):
        for va, o in list(self.objects.items()):
            if isinstance(o, Thread) and o.done and (getattr(o, "reap", False) or not getattr(o, "refs", 0)
                                                     and o not in self.handles.values()):
                if getattr(o, "block", 0):
                    self.drop(o.block)
                self.release(va)

    def leftovers(self):
        """What a driver that was unloaded left behind."""
        self.reap()
        out = [f"thread {t.name}" for t in self.threads] + [f"handle of {h}" for h in self.handles.values()]
        out += [f"timer {self.objects.get(k) and self.objects[k]['kind']} {k:#x}" for _, _, k, _ in self.timers if k]
        out += [f"mapping of {pa:#x}" for pa, _, _ in self.maps.values()]
        out += [f"{kind}: {tag}" for size, span, tag, kind in self.pool.values() if " " in tag]
        return out + [f"{o['refs']} references to device {o['name']}" for o in self.objects.values()
                      if isinstance(o, dict) and o["kind"] == "device" and o["refs"]]


class File:
    def __init__(self, nt, name, device, context=None):
        self.nt, self.name, self.device, self.context, self.refs = nt, name, device, context, 0
        self.obj = nt.alloc(16, "file " + name, fill=0, kind="object")
        nt.objects[self.obj] = self

    def close(self):
        if not self.refs and self not in self.nt.handles.values() and self.obj in self.nt.objects:
            self.nt.release(self.obj)
