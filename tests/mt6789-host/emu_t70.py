# SPDX-License-Identifier: GPL-2.0
"""The T70 Pro around ACPI\\HANA678E, for verify-start.py: the resources and methods of the
compiled DSDT, SPM0's power lease and mtkvcu's IOMMU lease in the layouts of their own
headers, the MFG power model of tests/mt6789-host with the firmware's GpuPowerDxe run on
it, the Mali of tests/malikm-host, and the display path as LK leaves it, its raster
running. An access that would hang the SoC raises Hang; anything else the hardware or a
provider does not allow raises Fault."""
import ctypes
import re
import struct
import subprocess

from emu_nt import Fault, MS, PAGE, STATUS, US

SPM_HEADER = "Windows/MtkSpm/MfgPowerInterface.h"           # under Mu-Silicium: the providers' own
GPIO_HEADER = "Windows/MtkGpio/OutputReadyInterface.h"
FIRMWARE, FIRMWARE_INCLUDE = "Platforms/Teclast/t70proPkg/Drivers/GpuPowerDxe/GpuPowerDxe.c", "Silicon/MediaTek/MediaTekPkg/Include"
DEVINFO = "Platforms/Teclast/t70proPkg/Drivers/DevinfoAcpiDxe/DevinfoSsdt.asl"      # LK's eFuse words, for DVIN
HANDOFF = 0x43F7F000                                        # the board handoff page
GPU_ID = 0x90930010
GPU, MFGTOP, MMSYS, OVL0, OVL0_2L, RDMA0, DSI0, PWM0 = (
    0x13000000, 0x13FBF000, 0x14000000, 0x14005000, 0x14006000, 0x14007000, 0x14013000, 0x1100E000)
LAYER = OVL0 + 0xF60                                        # OVL0 layer 1's address, LK's framebuffer layer
STATUS_REGS = (OVL0 + 0x08, OVL0_2L + 0x08, RDMA0 + 0x04, DSI0 + 0x0C)      # a bit is cleared by writing 0 to it
# MMSYS CG_CON0's gate of each display block (stock clk-mt6789-mm.c, mm_clks[]).
GATES = {OVL0: 2, OVL0_2L: 4, RDMA0: 3, 0x14009000: 10, 0x1400B000: 9, 0x1400C000: 8, 0x1400D000: 13,
         0x1400E000: 14, 0x1400F000: 16, DSI0: 19}
GSIV = {"GPU": 428, "MMU": 429, "JOB": 430}
MFG_ON = 0x7F                                               # SocOnSet: the domains, the reference clock, the mux and MFGPLL
# DISP_PWM0's clock as BLRD reads it: CLK_CFG_9, IFRAO2_STA, ULPOSC_CON, and UNIVPLL's CON0, CON1 and CON3.
PWM_ON, PWM_OFF = ((mux << 16, gate, 0xFFFFFFFF, 0xFF800001, 0x180000, 1) for mux, gate in ((0x01, 0), (0x81, 4)))

GLUE = """
#include "model.h"
void soc_fault(unsigned at, int status, int applies) { Soc.FailAt = at ? Soc.Calls + at : 0; Soc.FailStatus = status; Soc.FailApplies = applies; }
void soc_stick(int what, int arg) {
    Soc.Stuck = what; Soc.StuckArg = arg;
    if (what == STUCK_MAINPLL) { Soc.Clk |= 0x10000; Soc.Main0 = 0; }
}
unsigned soc_violations(void) { return Soc.Violations; }
const char *soc_first(void) { return Soc.FirstViolation; }
int soc_states(void) { return SOC_STATES; }
/* For GpuPowerDxe.c: the registers by address and the rails by number. What the model asks of a
 * running MFGPLL is the driver's way, by hopping; the firmware writes the PCW with the GPU off it. */
static MT_IO Io;
unsigned fw_read(unsigned long At) {
    static const unsigned page[] = { 0x10006, 0x10001, 0x10000, 0x1000C, 0x13FBF };
    ULONG r = 0, v = 0;
    while (r < 5 && page[r] != At >> 12) r++;
    SocIo(&Io); Io.Rd(Io.Ctx, r, At & 0xFFF, &v);
    return v;
}
void fw_write(unsigned long At, unsigned V) {
    static const unsigned page[] = { 0x10006, 0x10001, 0x10000, 0x1000C, 0x13FBF };
    ULONG r = 0;
    while (r < 5 && page[r] != At >> 12) r++;
    if (At == 0x1000C26C && !(Soc.Clk & 0x040000u)) Soc.Pll1 = V & ~0x80000000u;
    else { SocIo(&Io); Io.Wr(Io.Ctx, r, At & 0xFFF, V); }
}
void fw_rail(int R, unsigned Uv) {
    if (Uv) Soc.Sel[R] = (USHORT)((Soc.Sel[R] & ~0x7F) | (Uv - 500000) / 6250);
    else { Soc.En[R] |= 1; Soc.On[R] = 1; }
}
unsigned fw_uv(int R) { return 500000 + 6250 * (Soc.Sel[R] & 0x7F); }
int fw_on(int R) { return Soc.On[R]; }
int fw_gpu(void) { return (SocOnSet() & 0x7F) == 0x7F; }
"""
# As much of EDK2 as GpuPowerDxe.c uses. Its registers are the model's.
EDK2 = """
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>
typedef uint8_t BOOLEAN; typedef uint32_t UINT32; typedef uint64_t UINT64, UINTN, EFI_STATUS, EFI_PHYSICAL_ADDRESS, EFI_GUID;
typedef char CHAR8; typedef void VOID, EFI_SYSTEM_TABLE, *EFI_EVENT, *EFI_HANDLE;
typedef struct { int GcdMemoryType; } EFI_GCD_MEMORY_SPACE_DESCRIPTOR;
#define STATIC static
#define CONST const
#define IN
#define OUT
#define EFIAPI
#define DEBUG(x)
#define EFI_ERROR(x) ((x) != 0)
enum { FALSE, TRUE, SIZE_4KB = 0x1000, EfiGcdMemoryTypeNonExistent = 0, EfiGcdMemoryTypeMemoryMappedIo, EFI_MEMORY_UC = 1,
       EFI_UNSUPPORTED = 3, EFI_NOT_READY = 6, EVT_NOTIFY_SIGNAL = 0, TPL_CALLBACK = 8 };
#include <Protocol/MtkPmic.h>
extern unsigned fw_read(unsigned long), fw_uv(int), fw_page[];
extern void fw_write(unsigned long, unsigned), fw_rail(int, unsigned);
extern int fw_on(int), fw_gpu(void);
static UINT32 MmioRead32(UINTN A) {
    if (A >> 12 == HANDOFF >> 12) return fw_page[(A & 0xFFF) / 4];
    if (A == 0x13000000) { if (!fw_gpu()) abort(); return GPU_ID; }
    return fw_read(A);
}
static void MmioWrite32(UINTN A, UINT32 V) { if (A >> 12 == HANDOFF >> 12) fw_page[(A & 0xFFF) / 4] = V; else fw_write(A, V); }
static void MmioOr32(UINTN A, UINT32 V) { MmioWrite32(A, MmioRead32(A) | V); }
static void MmioAnd32(UINTN A, UINT32 V) { MmioWrite32(A, MmioRead32(A) & V); }
static void MmioAndThenOr32(UINTN A, UINT32 M, UINT32 V) { MmioWrite32(A, (MmioRead32(A) & M) | V); }
static void MicroSecondDelay(UINTN Us) { (void)Us; }
static void WriteBackDataCacheRange(void *At, UINTN Bytes) { (void)At; (void)Bytes; }
static int Of(const char *Name) { return strcmp(Name, "buck_vgpu") ? strcmp(Name, "ldo_vsram_gpu") ? (abort(), 0) : 1 : 0; }
static EFI_STATUS SetEnable(const char *N, BOOLEAN On) { if (!On) abort(); fw_rail(Of(N), 0); return 0; }
static EFI_STATUS IsEnabled(const char *N, BOOLEAN *On) { *On = fw_on(Of(N)) != 0; return 0; }
static EFI_STATUS SetVoltage(const char *N, UINT32 Uv) { fw_rail(Of(N), Uv); return 0; }
static EFI_STATUS GetVoltage(const char *N, UINT32 *Uv) { *Uv = fw_uv(Of(N)); return 0; }
static MTK_PMIC_PROTOCOL Pmic6366 = { 0, 0, SetEnable, IsEnabled, SetVoltage, GetVoltage };
static void (*Ready)(EFI_EVENT, void *);
static EFI_STATUS Locate(EFI_GUID *G, void *R, void **P) { (void)G; (void)R; *P = &Pmic6366; return 0; }
static EFI_STATUS Event(int T, int L, void (*Fn)(EFI_EVENT, void *), void *C, EFI_GUID *G, EFI_EVENT *E) {
    (void)T; (void)L; (void)C; (void)G; (void)E; Ready = Fn; return 0; }
static EFI_STATUS Space(EFI_PHYSICAL_ADDRESS A, EFI_GCD_MEMORY_SPACE_DESCRIPTOR *D) { (void)A; D->GcdMemoryType = 1; return 0; }
static EFI_STATUS Add(int T, UINT64 A, UINT64 N, UINT64 F) { (void)T; (void)A; (void)N; (void)F; return 0; }
static EFI_STATUS Attributes(UINT64 A, UINT64 N, UINT64 F) { (void)A; (void)N; (void)F; return 0; }
static struct { EFI_STATUS (*LocateProtocol)(EFI_GUID *, void *, void **);
                EFI_STATUS (*CreateEventEx)(int, int, void (*)(EFI_EVENT, void *), void *, EFI_GUID *, EFI_EVENT *); } Boot = { Locate, Event }, *gBS = &Boot;
static struct { EFI_STATUS (*GetMemorySpaceDescriptor)(UINT64, EFI_GCD_MEMORY_SPACE_DESCRIPTOR *);
                EFI_STATUS (*AddMemorySpace)(int, UINT64, UINT64, UINT64);
                EFI_STATUS (*SetMemorySpaceAttributes)(UINT64, UINT64, UINT64); } Dxe = { Space, Add, Attributes }, *gDS = &Dxe;
static EFI_GUID gEfiEventReadyToBootGuid;
#define gMediaTekPmicProtocolGuid gEfiEventReadyToBootGuid
#define GpuPowerDxeEntryPoint static Entry
#include SOURCE
void FW_BOOT(void) { mDone = FALSE; if (Entry(NULL, NULL)) abort(); Ready(NULL, NULL); }
"""
# What sim.h says should stay 0, whatever else its counters are.
WRONG = """
#include "mock/ntddk.h"
#include "sim.h"
unsigned sim_wrong(void) { return sim.bad_config + sim.flush_without_lock + sim.started_while_locked + sim.started_unpowered +
                                  sim.started_while_active + sim.bad_power_off; }
unsigned sim_resets(void) { return sim.resets; }
"""


class Hang(Fault):
    """The SoC stops; only the watchdog's reset is left."""


def guid(text):
    n = [int(v, 16) for v in re.findall(r"0[xX][0-9a-fA-F]+", text)]
    assert len(n) == 11, text
    return struct.pack("<IHH8B", *n)


def guids(header):
    return {name: guid(body) for name, body in re.findall(r"(?:const GUID |DEFINE_GUID\()(\w+)\s*[=,](.*?);", header.read_text(), re.S)}


def models(root, tmp, mu):
    """The register models of the two host tests, as shared libraries, and the firmware's GpuPowerDxe on the first."""
    (tmp / "glue.c").write_text(GLUE + "unsigned fw_page[0x400];\n")
    host, common = root / "tests/mt6789-host", root / "drivers/common"
    cc = ["gcc", "-shared", "-fPIC", "-O1", "-std=gnu11", "-w"]
    source = mu / FIRMWARE
    for name in re.findall(r"#include <(.+)>", source.read_text()):
        if not (mu / FIRMWARE_INCLUDE / name).exists():
            (tmp / "edk2" / name).parent.mkdir(parents=True, exist_ok=True)
            (tmp / "edk2" / name).touch()
    bits = "".join(f"#define BIT{i} (1u << {i})\n" for i in range(32))
    for on in (0, 1):
        (tmp / f"firmware{on}.c").write_text(
            f'#define HANDOFF {HANDOFF:#x}\n#define GPU_ID {GPU_ID:#x}u\n#define T70_GPU_POWER_ON {on}\n#define FW_BOOT fw_boot{on}\n'
            f'#define SOURCE "{source}"\n' + bits + EDK2)
    subprocess.run([*cc, "-I" + str(host), "-I" + str(host / "mock"), "-I" + str(common), "-I" + str(tmp / "edk2"),
                    "-I" + str(mu / FIRMWARE_INCLUDE), "-o", str(tmp / "power.so"), str(tmp / "glue.c"), str(tmp / "firmware0.c"),
                    str(tmp / "firmware1.c"), str(host / "model.c"), str(common / "mt6789_calc.c")], check=True)
    sim = root / "tests/malikm-host"
    (tmp / "stub.c").write_text("void mock_note_read(const volatile void *p) { (void)p; }\n"     # mock.c's, on our clock
                                "unsigned long long sim_now;\nunsigned long long KeQueryInterruptTime(void) { return sim_now; }\n")
    (tmp / "wrong.c").write_text(WRONG)
    subprocess.run([*cc, "-D_KERNEL_MODE", "-DMALI_SOC_MT6789", f"-DSIM_GPU_ID={GPU_ID:#x}u", "-DSIM_MMU_FEATURES=0x2830u",
                    "-I" + str(sim), "-I" + str(sim / "mock"), "-I" + str(root / "include"), "-o", str(tmp / "gpu.so"),
                    str(sim / "sim.c"), str(tmp / "stub.c"), str(tmp / "wrong.c")], check=True)
    power = ctypes.CDLL(str(tmp / "power.so"))
    power.stuck = {name: i for i, name in enumerate(re.findall(r"(?m)^\s+STUCK_(\w+),", (host / "model.h").read_text()))}
    return power, ctypes.CDLL(str(tmp / "gpu.so"))


RD32 = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint32))
WR32 = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_uint32)
RD16 = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32, ctypes.POINTER(ctypes.c_uint16))
WR16 = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint16)
DELAY = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_uint32)


def firmware(power, found=None):
    """The GPU as the firmware hands it over, and the handoff page with its record: GpuPowerDxe as t70pro.dsc builds it
    on what LK leaves; `found`, a state of the model (SOC_*): the build that only looks, on that."""
    page = (ctypes.c_uint32 * 0x400).in_dll(power, "fw_page")
    ctypes.memset(page, 0, PAGE)
    power.SocReset(1 if found is None else found)
    power.fw_boot1() if found is None else power.fw_boot0()
    if power.soc_violations():
        raise Fault("GpuPowerDxe: " + first(power))
    return bytes(page)


def first(power):
    power.soc_first.restype = ctypes.c_char_p
    return power.soc_first().decode()


HOP = ctypes.CFUNCTYPE(ctypes.c_int32, ctypes.c_void_p, ctypes.c_uint32)


class MtIo(ctypes.Structure):                               # MT_IO, mt6789.h
    _fields_ = [("Ctx", ctypes.c_void_p), ("Rd", RD32), ("Wr", WR32), ("PmicRd", RD16), ("PmicWr", WR16),
                ("DelayUs", DELAY), ("Rec", ctypes.c_void_p), ("Hop", HOP)]


def resources(crs):
    """_CRS as the ACPI driver translates it: (kind, ...) in order."""
    out, at = [], 0
    while crs[at] != 0x79:
        assert crs[at] & 0x80, "a small resource descriptor in GPU0._CRS"
        kind, size = crs[at], struct.unpack_from("<H", crs, at + 1)[0]
        body = crs[at + 3:at + 3 + size]
        at += 3 + size
        if kind == 0x86:
            out.append(("memory", *struct.unpack_from("<II", body, 1)))
        elif kind == 0x89:
            assert body[0] == 1, "not a level, active-high, exclusive interrupt"
            out += [("interrupt", v) for v in struct.unpack_from("<%dI" % body[1], body, 2)]
        elif kind == 0x8C:
            assert body[1] == 1, "a GpioInt in GPU0._CRS"
            first, last = struct.unpack_from("<H", body, 11)[0] - 3, struct.unpack_from("<H", body, 14)[0] - 3
            out += [("gpio", v) for v in struct.unpack_from("<%dH" % ((last - first) // 2), body, first)]
        else:
            raise AssertionError(f"resource descriptor {kind:#x}: teach the test how Windows passes it")
    return out


class T70:
    def __init__(self, nt, power, gpu, crs, frame, headers, vcu=False, without=(), spm_v2=False):
        self.nt, self.power, self.gpu, nt.soc = nt, power, gpu, self
        self.resources = [r for r in resources(crs) if r not in without]
        self.fb, self.fb_size, self.width, self.height, self.pitch = frame
        nt.host(self.fb_size, self.fb)
        ctypes.memset(self.fb, 0x5A, self.fb_size)
        self.pins = {}                                      # connection id -> pin
        self.pin_log, self.open_pins = [], set()
        self.writes, self.accesses, self.claimed, self.torn = [], 0, [], []
        self.io = MtIo()                                    # MFG power, as firmware() left it
        power.SocIo(ctypes.byref(self.io))
        # The Mali. A chain stops at its second tile and is run to its end job_time later; None: never.
        self.base = ctypes.addressof((ctypes.c_uint32 * 0x8000).in_dll(gpu, "sim_regs"))
        gpu.READ_REGISTER_ULONG.argtypes, gpu.READ_REGISTER_ULONG.restype = [ctypes.c_void_p], ctypes.c_uint32
        gpu.WRITE_REGISTER_ULONG.argtypes = [ctypes.c_void_p, ctypes.c_uint32]
        gpu.sim_reset()
        self.job_time, self.deaf, self.resets, self.cold, self.ident = MS, False, True, True, GPU_ID
        nt.irq = self.line
        # The display as LK leaves it: OVL0 layer 1 on the framebuffer, colour blocks in the path.
        size = self.height << 16 | self.width
        self.disp = {MMSYS + 0x100: 0xFFFFFFFF & ~sum(1 << g for g in GATES.values()), MMSYS + 0xF0C: 1, MMSYS + 0xF20: 1,
                     MMSYS + 0xF30: 1, OVL0 + 0x0C: 1 | 1 << 22, OVL0 + 0x20: size, OVL0 + 0x2C: 2, OVL0 + 0x50: 0x1000 | 0xFF,
                     OVL0 + 0x58: size, OVL0 + 0x64: self.pitch, LAYER: self.fb, OVL0_2L + 0x0C: 1 << 22, RDMA0 + 0x10: 1,
                     DSI0 + 0x00: 1, DSI0 + 0x14: 1, DSI0 + 0x20: 8, DSI0 + 0x24: 199, DSI0 + 0x28: 63, DSI0 + 0x2C: self.height,
                     DSI0 + 0x104: 1, DSI0 + 0x108: 1, PWM0: 1, PWM0 + 0x18: 0, PWM0 + 0x1C: 600 << 16 | 1023}
        for block in GATES:
            if block >= 0x14009000 and block != DSI0:
                self.disp.update({block: 1, block + 0x20: 1, block + 0x30: self.width << 16 | self.height})
        self.lines = 8 + 199 + 63 + self.height
        self.t0, self.scanning = nt.now, True
        self.pwm_clock, self.stuck = True, None             # stuck: the block (its page) whose every access hangs the SoC
        self.spm = Spm0(self, headers["spm"], spm_v2)
        self.vcu = Vcu0(self, headers["vcu"]) if vcu else None
        # MtkGpio's word that a pin's level is written before it becomes an output.
        nt.interfaces[guids(headers["gpio"])["GUID_DEVINTERFACE_MTK_GPIO_OUTPUT_READY"]] = {
            r"\??\ACPI#HANA6795#0#output-ready": nt.device("GPO0", None)}

    # ---- physical memory ----

    def is_ram(self, pa, size):
        return self.fb <= pa and pa + size <= self.fb + self.fb_size

    def claim(self, pa, size, protect):
        """A driver maps only its own device's ranges."""
        if not any(r[0] == "memory" and r[1] <= pa and pa + size <= r[1] + r[2] for r in self.resources):
            raise Fault(f"maps {pa:#x}+{size:#x}, which GPU0's _CRS does not give it; {self.nt.trace()}")
        if not protect & 0x200:
            raise Fault("registers mapped with write combining")
        self.claimed.append(pa)

    def where(self, address):
        """The physical address OVL0 reads for one of its layer."""
        return self.vcu.physical(address) if self.vcu else address

    def fetch(self, address, size=4):
        """What OVL0 gets for an address of its layer."""
        pa = self.where(address)
        if not self.is_ram(pa, size) and not any(a[0] <= pa < a[1] for a in self.nt.ram):
            raise Fault(f"OVL0 reads {address:#x}, physical {pa:#x}, where there is no memory")
        return ctypes.string_at(pa, size)

    def access(self, pa, n):
        self.nt.spend(200)
        if n != 4 or pa & 3:
            raise Fault(f"a {n}-byte register access at {pa:#x}")
        self.accesses += 1
        if pa & -PAGE == self.stuck:
            raise Hang(f"{pa:#x} does not answer; {self.nt.trace()}")
        return pa & -PAGE, pa & (PAGE - 1)

    def read(self, pa, n):
        block, off = self.access(pa, n)
        if GPU <= pa < GPU + 0x4000:
            self.powered(pa)
            self.clock()
            value = self.gpu.READ_REGISTER_ULONG(self.base + pa - GPU)
            if pa in (GPU + 0x20, GPU + 0x2C) and not self.resets:      # GPU_IRQ's RESET_COMPLETED
                value &= ~0x100
            return value if pa != GPU else self.ident
        if block == MFGTOP:
            value = ctypes.c_uint32()
            self.checked(self.io.Rd(self.io.Ctx, 4, off, ctypes.byref(value)), pa)
            return value.value
        self.clocked(block, pa)
        if block in (OVL0, OVL0_2L) and off in (0x240, 0x244):
            row = self.row() if self.disp[block + 0x0C] & 1 and self.scanning else None
            return (0x02 if row is None or row >= self.height else 0x20) if off == 0x240 else (row or 0) % self.height << 16
        return self.disp.get(pa, 0)

    def write(self, pa, n, value):
        block, off = self.access(pa, n)
        if GPU <= pa < GPU + 0x4000:
            self.powered(pa)
            self.clock()
            self.gpu.WRITE_REGISTER_ULONG(self.base + pa - GPU, value)
            slot, reg = divmod(pa - GPU - 0x1800, 0x80)
            if 0 <= slot < 3 and reg == 0x60 and value == 1 and self.job_time is not None:      # JS_COMMAND_NEXT: START
                self.nt.at(self.nt.now + self.job_time, lambda: self.mfg() and not self.cold and self.gpu.sim_run(slot, 0))
            return
        if block == MFGTOP:
            self.checked(self.io.Wr(self.io.Ctx, 4, off, value), pa)
            return
        self.clocked(block, pa)
        self.writes.append((self.nt.now, pa, value))
        if pa in STATUS_REGS:
            self.disp[pa] = self.disp.get(pa, 0) & value
            return
        if block in (MMSYS, RDMA0):
            raise Fault(f"writes {pa:#x}, which the display's owner only reads; {self.nt.trace()}")
        if pa == LAYER:
            for at in (0, self.pitch * self.height - 4):    # the whole frame has to be there for OVL0
                self.fetch(value + at)
            if self.scanning and self.row() < self.height:
                self.torn.append((self.nt.now, value, self.row()))
        self.disp[pa] = value

    def row(self):
        """The line OVL fetches now; from `height` on, the vertical blank."""
        line = 1000000000 // 60 // self.lines
        return (self.nt.now - self.t0) // line % self.lines

    def clocked(self, block, pa):
        if block == PWM0 and not self.pwm_clock:
            raise Hang(f"DISP_PWM0 {pa:#x} read with its clock gated; {self.nt.trace()}")
        if block in GATES and self.disp[MMSYS + 0x100] >> GATES[block] & 1:
            raise Hang(f"{pa:#x} read with its MMSYS clock gated; {self.nt.trace()}")

    def scans(self, iova, size):
        """Whether OVL0 reads its frame through any of these IO addresses."""
        at = self.disp[LAYER]
        return self.vcu.translate[0] and at < iova + size and iova < at + self.pitch * self.height

    # ---- the GPU ----

    def mfg(self):
        """Whether the Mali has its power and clocks. Without them it loses what it was told."""
        on = self.power.SocOnSet() & MFG_ON == MFG_ON
        self.cold |= not on
        return on

    def power_on(self):
        self.sound()
        self.gpu.sim_reset()
        ctypes.c_uint64.in_dll(self.gpu, "sim_ts_step").value = 0
        ctypes.c_uint32.in_dll(self.gpu, "sim_tile_budget").value = 1
        self.cold = False

    def powered(self, pa):
        if not self.mfg():
            raise Hang(f"the Mali's {pa:#x} accessed with MFG at {self.power.SocOnSet():#x}; {self.nt.trace()}")
        if self.cold:
            self.power_on()

    def sound(self):
        if self.gpu.sim_wrong():
            raise Fault(f"the Mali was driven wrong {self.gpu.sim_wrong()} times (sim.h)")

    def checked(self, status, pa):
        if status or self.power.soc_violations():
            raise Hang(f"MFG_TOP {pa:#x}: {first(self.power)}; {self.nt.trace()}")

    def clock(self):
        ctypes.c_uint64.in_dll(self.gpu, "sim_ts").value = self.nt.now * 13 // 1000
        ctypes.c_uint64.in_dll(self.gpu, "sim_now").value = self.nt.now // 100

    def line(self):
        """The GSIV the Mali asserts, None for none. `deaf`: the interrupts are lost on the way."""
        if not self.mfg() or self.cold or self.deaf:
            return None
        for name, stat in (("JOB", 0x100C), ("MMU", 0x200C), ("GPU", 0x02C)):
            if self.gpu.READ_REGISTER_ULONG(self.base + stat):
                return GSIV[name]
        return None

    # ---- the resource hub: GPU0's GpioIo connections ----

    def open(self, path):
        m = re.fullmatch(r"\\device\\resource_hub\\([0-9a-f]+)", path)
        if not m or int(m[1], 16) not in self.pins:
            return STATUS["OBJECT_NAME_NOT_FOUND"]
        pin = self.pins[int(m[1], 16)]
        if pin in self.open_pins:
            return 0xC0000043                               # exclusive
        self.open_pins.add(pin)
        self.pin_log.append((self.nt.now, pin, "open"))
        return self.nt.device(f"GPIO{pin}", lambda irp, at: self.pin(pin, irp, at)), pin

    def pin(self, pin, irp, at):
        code = self.nt.get(at, "IO_STACK_LOCATION.Parameters.DeviceIoControl.IoControlCode")
        inbuf, insize, _, _ = self.nt.objects[irp]["buffers"]
        assert code == self.nt.K["IOCTL_GPIO_WRITE_PINS"] and insize == 1, hex(code)
        self.pin_log.append((self.nt.now, pin, self.nt.rd(inbuf, 1)[0]))
        return 0, 0

    def level(self, pin):
        """What was last written to a pin; LK leaves the panel's high."""
        return next((v for _, p, v in reversed(self.pin_log) if p == pin and v != "open"), 1)

    def backlight(self):
        """DISP_PWM0's high width, 0 while it is off."""
        return self.disp[PWM0 + 0x1C] >> 16 if self.disp[PWM0] & 1 else 0


class Provider:
    """A driver's interface, asked for with IRP_MN_QUERY_INTERFACE."""
    version = 1

    def __init__(self, soc, name, link, device_guid, interface_guid):
        self.soc, self.nt, self.guid, self.refs, self.token = soc, soc.nt, interface_guid, 0, 0
        self.link, self.device_guid = link, device_guid
        self.dev = self.nt.device(name, self.dispatch)
        self.table, self.size = None, self.nt.K[self.KIND]

    def publish(self):
        self.nt.arrive(self.device_guid, self.link, self.dev)

    def dispatch(self, irp, at):
        get = self.nt.get
        if (get(at, "IO_STACK_LOCATION.MajorFunction"), get(at, "IO_STACK_LOCATION.MinorFunction")) != (27, 8):
            raise Fault("not a query for an interface")
        q = "IO_STACK_LOCATION.Parameters.QueryInterface."
        if self.nt.get(irp, "IRP.IoStatus") & 0xFFFFFFFF != STATUS["NOT_SUPPORTED"]:
            raise Fault("a PnP request without STATUS_NOT_SUPPORTED in it")
        if self.nt.rd(get(at, q + "InterfaceType"), 16) != self.guid:
            return STATUS["NOT_SUPPORTED"], 0               # passed down, and nobody below knows it
        out = get(at, q + "Interface")
        if get(at, q + "Version") != self.version:
            return STATUS["NOT_SUPPORTED"], 0
        if get(at, q + "Size") < self.size:
            return STATUS["BUFFER_TOO_SMALL"], 0
        self.table = self.table or {name: self.nt.trap(f"{self.KIND}.{name}", getattr(self, name)) for name in self.METHODS}
        self.nt.put(out, self.KIND, Header__Size=self.size, Header__Version=self.version, Header__Context=self.dev,
                    Header__InterfaceReference=self.table["Reference"], Header__InterfaceDereference=self.table["Dereference"],
                    **{name: va for name, va in self.table.items() if not name.endswith("eference")})
        self.refs += 1
        return 0, 0

    def Reference(self, context):
        self.refs += 1

    def Dereference(self, context):
        self.refs -= 1
        if self.refs < 0:
            raise Fault("the interface dereferenced twice")

    def passive(self):
        if self.nt.irql:
            raise Fault(f"{self.KIND} above PASSIVE_LEVEL; {self.nt.trace()}")


class Spm0(Provider):
    """MtkSpm V1 or V2 with the power model's frequency hop."""
    KIND = "MTK_MFG_POWER_INTERFACE"
    METHODS = "Reference Dereference Acquire Enter Read32 Write32 PmicRead16 PmicWrite16 Leave Release".split()

    def __init__(self, soc, header, v2):
        g = guids(header)
        self.version = 2 if v2 else 1
        super().__init__(soc, "SPM0", r"\??\ACPI#HANA679A#0#{50e6e1fd-4b2c-4ffc-ae53-518e156830d5}",
                         g["GUID_DEVINTERFACE_MTK_MFG_POWER"], g[f"GUID_MTK_MFG_POWER_INTERFACE_V{self.version}"])
        if v2:
            self.size = self.nt.K["MTK_MFG_POWER_INTERFACE_V2"]
            self.hop = self.nt.trap("SPM0.MfgPllHop", self.MfgPllHop)
        self.owner, self.poisoned, self.pmic, self.refuse, self.log = None, False, 0, {}, []

    def dispatch(self, irp, at):
        status, info = super().dispatch(irp, at)
        if not status and self.version == 2:
            out = self.nt.get(at, "IO_STACK_LOCATION.Parameters.QueryInterface.Interface")
            self.nt.put(out, "MTK_MFG_POWER_INTERFACE_V2", MfgPllHop=self.hop)
        return status, info

    def MfgPllHop(self, context, token, pcw):
        self.entered(token)
        self.log.append("MfgPllHop")
        status = self.refused("MfgPllHop") or self.soc.io.Hop(self.soc.io.Ctx, pcw & 0xFFFFFFFF)
        self.lawful()
        return status & 0xFFFFFFFF

    def refused(self, name):
        """A test's word on one call: a status, or (n, status) for the n-th only."""
        rule = self.refuse.get(name)
        if rule is None:
            return 0
        if isinstance(rule, tuple):
            self.refuse[name] = (rule[0] - 1, rule[1])
            return rule[1] if rule[0] == 1 else 0
        return rule

    def Acquire(self, context, token):
        self.passive()
        self.log.append("Acquire")
        if status := self.refused("Acquire"):
            return status
        if self.token:
            return 0x80000011                               # STATUS_DEVICE_BUSY
        if self.poisoned:
            return 0xC00000A3                               # STATUS_DEVICE_NOT_READY
        self.token = 0x5350304D
        self.nt.w64(token, self.token)

    def Enter(self, context, token):
        self.passive()
        self.log.append("Enter")
        if status := self.refused("Enter"):
            return status
        if token != self.token or not token:
            return STATUS["ACCESS_DENIED"]
        if self.poisoned:
            return 0xC00000A3
        if self.owner:
            raise Fault("the lease entered twice")
        self.owner = self.nt.cur

    def entered(self, token, region=0, offset=0):
        self.passive()
        if token != self.token or self.owner is not self.nt.cur or region > 3 or offset > 4092 or offset & 3:
            self.poisoned = True
            raise Fault(f"an access outside the lease's contract; {self.nt.trace()}")

    def Read32(self, context, token, region, offset, value):
        self.entered(token, region & 0xFFFFFFFF, offset & 0xFFFFFFFF)
        v = ctypes.c_uint32()
        status = self.refused("Read32") or self.soc.io.Rd(self.soc.io.Ctx, region & 0xFFFFFFFF, offset & 0xFFFFFFFF, ctypes.byref(v))
        self.lawful()
        self.nt.w32(value, v.value)
        return status & 0xFFFFFFFF

    def Write32(self, context, token, region, offset, value):
        self.entered(token, region & 0xFFFFFFFF, offset & 0xFFFFFFFF)
        status = self.refused("Write32") or self.soc.io.Wr(self.soc.io.Ctx, region & 0xFFFFFFFF, offset & 0xFFFFFFFF, value & 0xFFFFFFFF)
        self.lawful()
        return status & 0xFFFFFFFF

    def PmicRead16(self, context, token, address, value):
        self.entered(token)
        self.pmic += 1
        self.nt.now += 30 * US
        v = ctypes.c_uint16()
        status = self.refused("PmicRead16") or self.refused("Pmic") or self.soc.io.PmicRd(self.soc.io.Ctx, address & 0xFFFFFFFF, ctypes.byref(v))
        self.lawful()
        self.nt.wr(value, struct.pack("<H", v.value))
        return status & 0xFFFFFFFF

    def PmicWrite16(self, context, token, address, value):
        self.entered(token)
        self.pmic += 1
        self.nt.now += 30 * US
        status = self.refused("PmicWrite16") or self.refused("Pmic") or self.soc.io.PmicWr(self.soc.io.Ctx, address & 0xFFFFFFFF, value & 0xFFFF)
        self.lawful()
        return status & 0xFFFFFFFF

    def lawful(self):
        if self.soc.power.soc_violations():
            raise Hang("the power model: " + first(self.soc.power))

    def Leave(self, context, token, quarantine):
        self.entered(token)
        self.log.append("Leave")
        self.owner = None
        self.poisoned |= bool(quarantine & 0xFF)
        self.soc.mfg()

    def Release(self, context, token):
        self.passive()
        self.log.append("Release")
        if token != self.token or self.owner:
            return STATUS["ACCESS_DENIED"]
        if self.poisoned:
            return 0x80000011
        self.token = 0


class Vcu0(Provider):
    """mtkvcu's display IOMMU lease V1, as MtkMmIommuInterface.h promises it."""
    KIND = "MTK_MM_IOMMU_DISPLAY_INTERFACE"
    METHODS = "Reference Dereference Acquire Map Unmap Invalidate Ports Faults Release".split()
    BASE, SIZE = 0x40000000, 0x8000000

    def __init__(self, soc, header):
        g = guids(header)
        super().__init__(soc, "VCU0", r"\??\ACPI#HANA67C8#0#{5988b46a-2e4c-4521-bd61-9f387e29a9ce}\iommu",
                         g["GUID_DEVINTERFACE_MTK_MM_IOMMU"], g["GUID_MTK_MM_IOMMU_DISPLAY_INTERFACE_V1"])
        self.entries, self.stale, self.translate = {}, set(), [False, False]

    def Acquire(self, context, pa, size, token, base, bytes_):
        self.passive()
        if self.token:
            return 0x80000011
        self.token, self.fb = 0x56435530, (pa, size & 0xFFFFFFFF)
        self.nt.w64(token, self.token)
        self.nt.w32(base, self.BASE)
        self.nt.w32(bytes_, self.SIZE)

    def held(self, token, iova=BASE, pages=0):
        if token != self.token or not token:
            raise Fault("the IOMMU lease used without holding it; " + self.nt.trace())
        if iova & (PAGE - 1) or not self.BASE <= iova <= self.BASE + self.SIZE - pages * PAGE:
            raise Fault(f"IO address {iova:#x} outside the window")

    def Map(self, context, token, iova, pfns, pages):
        iova, pages = iova & 0xFFFFFFFF, pages & 0xFFFFFFFF
        self.held(token, iova, pages)
        for i, pfn in enumerate(struct.unpack("<%dQ" % pages, self.nt.rd(pfns, 8 * pages))):
            self.entries[iova + i * PAGE] = pfn * PAGE
            self.stale.add(iova + i * PAGE)

    def Unmap(self, context, token, iova, pages):
        iova, pages = iova & 0xFFFFFFFF, pages & 0xFFFFFFFF
        self.held(token, iova, pages)
        if self.soc.scans(iova, pages * PAGE):
            raise Fault("IO pages taken from under OVL0; " + self.nt.trace())
        for i in range(pages):
            if self.entries.pop(iova + i * PAGE, None) is None:
                raise Fault("an IO page unmapped twice")
            self.stale.add(iova + i * PAGE)

    def Invalidate(self, context, token, iova, size):
        self.held(token)
        if self.nt.irql > 1:
            raise Fault("Invalidate above APC_LEVEL")
        iova = iova & 0xFFFFFFFF
        self.stale -= {a for a in self.stale if iova <= a < iova + (size & 0xFFFFFFFF)}

    def Ports(self, context, token, ovl, translate):
        self.held(token)
        self.translate[ovl & 1] = bool(translate & 0xFF)

    def Faults(self, context, token, last):
        self.held(token)
        if last:
            self.nt.w32(last, 0)
        return 0

    def Release(self, context, token):
        self.passive()
        self.held(token)
        if self.translate[0]:
            raise Fault("the IOMMU lease given back with OVL0 still behind it")
        self.token, self.entries = 0, {}

    def physical(self, address):
        """Where OVL0's read of `address` goes."""
        if not self.translate[0] or self.token and self.fb[0] <= address < sum(self.fb):
            return address
        page = address & -PAGE
        if page not in self.entries or page in self.stale:
            raise Fault(f"OVL0 reads IO address {address:#x}, which is not entered and invalidated")
        return self.entries[page] | address & (PAGE - 1)
