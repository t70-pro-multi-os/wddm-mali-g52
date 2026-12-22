// SPDX-License-Identifier: GPL-2.0
/* The MT6789 model (model.h). */
#include <stdio.h>
#include <stdarg.h>
#include "model.h"

SOC Soc;
PUCHAR SocRing;
UCHAR SocRingWriter;
ULONG SocRingT0;

#define REF_SEL         0x030000u
#define PLL_SEL         0x040000u
#define REF_PDN         0x800000u
#define CON_BITS        0x011Fu
#define CON_ON          0x000Du
#define CON_OFF         0x0112u

static void Bad(const char *Fmt, ...)
{
    va_list ap;
    if (Soc.Violations++ == 0) {
        va_start(ap, Fmt);
        vsnprintf(Soc.FirstViolation, sizeof(Soc.FirstViolation), Fmt, ap);
        va_end(ap);
    }
}

static int Stuck(int What, int Arg)
{
    return Soc.Stuck == What && Soc.StuckArg == Arg;
}

static int Fail(void)
{
    return ++Soc.Calls == Soc.FailAt;
}

static void Ev(int Kind, ULONG A, ULONG B)
{
    if (Soc.Evs < 512) {
        Soc.Ev[Soc.Evs].Kind = Kind;
        Soc.Ev[Soc.Evs].A = A;
        Soc.Ev[Soc.Evs].B = B;
    }
    Soc.Evs++;
}

static int RailsOn(void) { return Soc.On[0] && Soc.On[1]; }
static int PllOn(void) { return (Soc.Pll0 & 1) && (Soc.Pll3 & 3) == 1; }
static ULONG Uv(int R);
static int DomainLive(int N) { return Soc.Powered[N] && (Soc.Con[N] & CON_BITS) == CON_ON && !Soc.Ack[N]; }

static int TopClocked(void)
{
    for (int n = 0; n < 4; n++)
        if (!DomainLive(n))
            return 0;
    return !(Soc.Clk & REF_PDN) && (Soc.Clk & PLL_SEL) && PllOn();
}

static void TopReset(void)
{
    memset(Soc.Top, 0, sizeof(Soc.Top));
    Soc.Top[0] = 1;                             /* BG3D gated */
    Soc.Top[0xB0 / 4] = 0x600;                  /* bits the sequence clears */
}

static ULONG ProtSta(int Which)
{
    return Which == 0 ? Soc.ProtA : Which == 1 ? Soc.ProtB : Soc.ProtC;
}

static int Mfg1Protected(void)
{
    return (Soc.ProtA & 0x600000) == 0x600000 && (Soc.ProtB & 0x200000) == 0x200000 &&
           (Soc.ProtC & 0xE0) == 0xE0;
}

static ULONG Uv(int R)
{
    return 500000u + 6250u * (Soc.Sel[R] & 0x7F);
}

/* The slowest row at least as fast as Hz (the PCW's rounding allowed):
 * what the rails must hold for the clock to run at Hz. -1 above the table. */
static int RowFor(ULONG Hz)
{
    for (int i = MT_OPP_COUNT - 1; i >= 0; i--)
        if ((unsigned long long)MtOpp[i].Khz * 1000u + 2000u >= Hz)
            return i;
    return -1;
}

/* The rails against each other and against Hz, the fastest the GPU's
 * clock is or passes through. */
static void Safe(const char *What, ULONG Hz)
{
    ULONG v = Uv(0), s = Uv(1);
    int r;

    if (!Soc.On[0] || !Soc.On[1])
        return;
    if (s < v || s - v > MT_BUCK_DIFF_UV)
        Bad("%s: VSRAM_GPU %u uV against VGPU %u uV", What, s, v);
    if (Hz == 0)
        return;
    r = RowFor(Hz);
    if (r < 0)
        Bad("%s: the GPU clock at %u Hz, above the table", What, Hz);
    else if (v < MtOpp[r].VgpuUv || s < MtOpp[r].VsramUv)
        Bad("%s: the GPU clock at %u Hz needs %u/%u uV, the rails hold %u/%u", What, Hz, MtOpp[r].VgpuUv,
            MtOpp[r].VsramUv, v, s);
}

static int PllOn(void);

/* The GPU's clock while MFGPLL feeds it, else 0. */
static ULONG GpuHz(void)
{
    return PllOn() && (Soc.Clk & 0x040000u) ? MtPllHz(Soc.Pll1) : 0;
}

/* ---- SPM ---- */

static void ConWrite(int N, ULONG V)
{
    ULONG old = Soc.Con[N], now = V & CON_BITS;
    int wantOn = (now & 4) && (now & 8);

    Soc.Con[N] = now;
    /* Power switch. */
    if (wantOn && !Soc.Powered[N]) {
        if (!RailsOn())
            Bad("MFG%d powered with the rails off", N);
        for (int p = 0; p < N; p++)
            if (!DomainLive(p))
                Bad("MFG%d powered before MFG%d", N, p);
        if (N >= 2 && (Soc.Clk & REF_PDN))
            Bad("MFG%d powered with mfg_ref gated", N);
        if (N >= 2 && (Soc.ProtB & 0x200000))
            Bad("MFG%d powered with MFG1's bus still protected", N);
        if (!Stuck(STUCK_POWER_ON, N) && RailsOn())
            Soc.Powered[N] = 1;
    } else if (!(now & 4) && Soc.Powered[N]) {
        for (int c = N + 1; c < 4; c++)
            if (Soc.Powered[c])
                Bad("MFG%d off under MFG%d", N, c);
        if (!(now & 2) || !(now & 0x10) || (now & 1) || !(now & 0x100))
            Bad("MFG%d off without isolation, clock off, reset and SRAM down (0x%x)", N, now);
        if (!Stuck(STUCK_POWER_OFF, N)) {
            Soc.Powered[N] = 0;
            if (N == 0)
                TopReset();
        }
    }
    /* Controls that only mean something with the power there. */
    if (!Soc.Powered[N] && ((old ^ now) & 0x113) && ((now & 0x113) != (CON_OFF & 0x113)) && !(now & 4))
        Bad("MFG%d controls changed unpowered (0x%x)", N, now);
    if ((old & 0x100) && !(now & 0x100)) {
        if (!Soc.Powered[N])
            Bad("MFG%d SRAM up unpowered", N);
        if (!Stuck(STUCK_SRAM_ACK, N))
            Soc.Ack[N] = 0;
    }
    if (!(old & 0x100) && (now & 0x100)) {
        if (N == 1 && !Mfg1Protected())
            Bad("MFG1 SRAM down with its bus unprotected");
        /* Without power nothing of the domain answers. */
        if (Soc.Powered[N] && !Stuck(STUCK_SRAM_UNACK, N))
            Soc.Ack[N] = 1;
    }
    if (N == 1 && (old & 1) && !(now & 1) && !Mfg1Protected())
        Bad("MFG1 into reset with its bus unprotected");
}

static ULONG SpmRead(ULONG Off, int *Ok)
{
    ULONG s = 0;
    switch (Off) {
    case 0x16C:
    case 0x170:
        for (int n = 0; n < 4; n++)
            s |= Soc.Powered[n] ? 1u << (n + 2) : 0;
        return s | 0x3u;                        /* other domains: not the GPU's */
    }
    if (Off >= 0x308 && Off <= 0x314 && !(Off & 3)) {
        int n = (Off - 0x308) / 4;
        return Soc.Con[n] | (Soc.Ack[n] ? 0x1000u : 0) | 0x20000u;   /* a bit the sequence ignores */
    }
    *Ok = 0;
    return 0;
}

static void SpmWrite(ULONG Off, ULONG V, int *Ok)
{
    if (Off >= 0x308 && Off <= 0x314 && !(Off & 3)) {
        ConWrite((Off - 0x308) / 4, V);
        return;
    }
    *Ok = 0;
}

/* ---- INFRACFG_AO ---- */

static void ProtSet(ULONG *R, ULONG V, int Release)
{
    if (Release) {
        if (!DomainLive(1))
            Bad("MFG1 bus released with MFG1 not on");
        if (!Stuck(STUCK_PROT_CLEAR, 0))
            *R &= ~V;
    } else if (!Stuck(STUCK_PROT_SET, 0)) {
        *R |= V;
    }
}

static ULONG InfraRead(ULONG Off, int *Ok)
{
    switch (Off) {
    case 0x228: return ProtSta(0) | 0x1;
    case 0x258: return ProtSta(1) | 0x2;
    case 0x724: return ProtSta(2) | 0x100;
    case 0x290: return Soc.Acp;
    }
    *Ok = 0;
    return 0;
}

static void InfraWrite(ULONG Off, ULONG V, int *Ok)
{
    switch (Off) {
    case 0x2A0: ProtSet(&Soc.ProtA, V, 0); return;
    case 0x2A4: ProtSet(&Soc.ProtA, V, 1); return;
    case 0x2A8: ProtSet(&Soc.ProtB, V, 0); return;
    case 0x2AC: ProtSet(&Soc.ProtB, V, 1); return;
    case 0x714: ProtSet(&Soc.ProtC, V, 0); return;
    case 0x718: ProtSet(&Soc.ProtC, V, 1); return;
    case 0x290:
        if ((V ^ Soc.Acp) & ~0x200u || !(V & 0x200))
            Bad("INFRA 0x290: 0x%x over 0x%x", V, Soc.Acp);
        if (!Stuck(STUCK_ACP, 0))
            Soc.Acp = V;
        return;
    }
    *Ok = 0;
}

/* ---- TOPCKGEN ---- */

static ULONG TopckRead(ULONG Off, int *Ok)
{
    if (Off == 0x50)
        return Soc.Clk;
    *Ok = 0;
    return 0;
}

static void TopckWrite(ULONG Off, ULONG V, int *Ok)
{
    if (V & ~(REF_PDN | PLL_SEL))
        Bad("TOPCKGEN 0x%x: bits 0x%x not the GPU's", Off, V);
    if (Off == 0x54) {
        if ((V & PLL_SEL) && !(Soc.Clk & PLL_SEL)) {
            if (!PllOn())
                Bad("mfg_pll_sel to MFGPLL with MFGPLL off");
            if (!Stuck(STUCK_MUX, 0))
                Soc.Clk |= PLL_SEL;
            Safe("mfg_pll_sel to MFGPLL", GpuHz());
        }
        if ((V & REF_PDN) && !(Soc.Clk & REF_PDN)) {
            if (Soc.Powered[2] || Soc.Powered[3])
                Bad("mfg_ref gated under MFG2/MFG3");
            Soc.Clk |= REF_PDN;
        }
    } else if (Off == 0x58) {
        if (V & PLL_SEL)
            Soc.Clk &= ~PLL_SEL;
        if ((V & REF_PDN) && !Stuck(STUCK_REF, 0)) {
            if ((Soc.Clk & REF_SEL) && !((Soc.Main0 & 0xFF800001u) == 0xFF800001u && (Soc.Main3 & 3) == 1))
                Bad("mfg_ref ungated on a stopped MAINPLL");
            Soc.Clk &= ~REF_PDN;
        }
    } else {
        *Ok = 0;
    }
}

/* ---- APMIXEDSYS ---- */

static ULONG ApRead(ULONG Off, int *Ok)
{
    switch (Off) {
    case 0x268: return Soc.Pll0;
    case 0x26C: return Soc.Pll1;
    case 0x274: return Soc.Pll3;
    case 0x340: return Soc.Main0;
    case 0x34C: return Soc.Main3;
    }
    *Ok = 0;
    return 0;
}

static void ApWrite(ULONG Off, ULONG V, int *Ok)
{
    switch (Off) {
    case 0x268:
        if ((V & 1) && !(Soc.Pll0 & 1) && (Soc.Pll3 & 3) != 1)
            Bad("MFGPLL enabled unpowered or isolated");
        if (!(V & 1) && (Soc.Pll0 & 1) && (Soc.Clk & PLL_SEL) && Soc.Powered[0] && !Soc.Top[0])
            Bad("MFGPLL off under a running GPU");
        Soc.Pll0 = Stuck(STUCK_PLL, 0) ? (V & ~1u) : V;
        return;
    case 0x26C:
        /* Running, only the post-divider may be written (the stock
         * module's way across 962/948 MHz); the PCW moves by hopping. */
        if ((Soc.Pll0 & 1) && ((V ^ Soc.Pll1) & 0x003FFFFFu))
            Bad("MFGPLL's PCW written while it runs");
        if ((Soc.Pll0 & 1) && ((V ^ Soc.Pll1) & 0x07000000u)) {
            ULONG pd = (V >> 24) & 7;
            if (pd != 1 && pd != 2)
                Bad("MFGPLL's post-divider to %u", pd);
            Ev(EV_CON1, V & 0x073FFFFFu, 0);
        }
        Soc.Pll1 = V & ~0x80000000u;            /* the change bit does not stay */
        Safe("MFGPLL_CON1", GpuHz());
        return;
    case 0x274:
        if ((Soc.Pll0 & 1) && (!(V & 1) || (V & 2)))
            Bad("MFGPLL powered down or isolated while enabled");
        Soc.Pll3 = V;
        return;
    case 0x340:
    case 0x34C:
        Bad("MAINPLL written");
        return;
    }
    *Ok = 0;
}

/* ---- MFG_TOP ---- */

static ULONG MfgRead(ULONG Off, int *Ok)
{
    (void)Ok;
    if (!TopClocked()) {
        Bad("MFG_TOP 0x%x read unclocked", Off);
        return 0xDEADDEAD;
    }
    if (Off == 0x130 && Stuck(STUCK_DCM, 0))
        return 0;
    return Soc.Top[Off / 4];
}

static void MfgWrite(ULONG Off, ULONG V, int *Ok)
{
    (void)Ok;
    if (!TopClocked()) {
        Bad("MFG_TOP 0x%x written unclocked", Off);
        return;
    }
    switch (Off) {
    case 0x004: Soc.Top[0] |= V & 1; return;
    case 0x008: if (!Stuck(STUCK_BG3D, 0)) Soc.Top[0] &= ~(V & 1); return;
    case 0x024: if (!Stuck(STUCK_TOP_CFG, 0)) Soc.Top[0x24 / 4] = V; return;
    case 0x170:
        Soc.Top[0x170 / 4] = V;
        if (V == 3 && !Stuck(STUCK_IDLE, 0))
            Soc.Top[0x178 / 4] |= 4;
        return;
    case 0x178: Bad("MFG_TOP 0x178 written"); return;
    }
    Soc.Top[Off / 4] = V;
}

/* ---- the lease's register access ---- */

static NTSTATUS Rd(void *Ctx, ULONG Region, ULONG Off, ULONG *Value)
{
    int ok = 1;
    (void)Ctx;
    if (Fail())
        return Soc.FailStatus;
    if (Off > 0xFFC || (Off & 3)) {
        Bad("read out of contract: region %u 0x%x", Region, Off);
        return STATUS_ACCESS_DENIED;
    }
    switch (Region) {
    case MT_R_SPM: *Value = SpmRead(Off, &ok); break;
    case MT_R_INFRA: *Value = InfraRead(Off, &ok); break;
    case MT_R_TOPCKGEN: *Value = TopckRead(Off, &ok); break;
    case MT_R_APMIXED: *Value = ApRead(Off, &ok); break;
    case MT_R_MFGTOP: *Value = MfgRead(Off, &ok); break;
    default: ok = 0; break;
    }
    if (!ok)
        Bad("read of a register the sequence has no business with: region %u 0x%x", Region, Off);
    return STATUS_SUCCESS;
}

static NTSTATUS Wr(void *Ctx, ULONG Region, ULONG Off, ULONG Value)
{
    int ok = 1, failed;
    (void)Ctx;
    failed = Fail();
    if (failed && !Soc.FailApplies)
        return Soc.FailStatus;
    if (Off > 0xFFC || (Off & 3)) {
        Bad("write out of contract: region %u 0x%x", Region, Off);
        return STATUS_ACCESS_DENIED;
    }
    if (Region < ARRAYSIZE(Soc.Writes))
        Soc.Writes[Region]++;
    switch (Region) {
    case MT_R_SPM: SpmWrite(Off, Value, &ok); break;
    case MT_R_INFRA: InfraWrite(Off, Value, &ok); break;
    case MT_R_TOPCKGEN: TopckWrite(Off, Value, &ok); break;
    case MT_R_APMIXED: ApWrite(Off, Value, &ok); break;
    case MT_R_MFGTOP: MfgWrite(Off, Value, &ok); break;
    default: ok = 0; break;
    }
    if (!ok)
        Bad("write of a register the sequence has no business with: region %u 0x%x", Region, Off);
    return failed ? Soc.FailStatus : STATUS_SUCCESS;
}

/* ---- the PMIC, through the executor's policy ---- */

static const USHORT EnReg[2] = { 0x1508, 0x1BC8 }, StaReg[2] = { 0x1520, 0x1BE4 }, SelReg[2] = { 0x1526, 0x1BF4 };

static NTSTATUS PmicRd(void *Ctx, ULONG A, USHORT *V)
{
    (void)Ctx;
    Soc.PmicOps++;
    if (Fail())
        return Soc.FailStatus;
    if (Soc.PmicShut)
        return STATUS_DEVICE_NOT_READY;
    for (int r = 0; r < 2; r++) {
        if (A == EnReg[r]) { *V = Soc.En[r]; return STATUS_SUCCESS; }
        if (A == StaReg[r]) { *V = (USHORT)(Soc.On[r] | 0x8000); return STATUS_SUCCESS; }
        if (A == SelReg[r]) { *V = Soc.Sel[r]; return STATUS_SUCCESS; }
    }
    if (A == 0x1BE2) {
        ULONG da = Soc.Sel[1] & 0x7F;
        if (Stuck(STUCK_DA, 1))
            da--;
        *V = (USHORT)(da << 8 | 0x81);
        return STATUS_SUCCESS;
    }
    if (A == 0x28) {
        *V = 0x5840;
        return STATUS_SUCCESS;
    }
    Bad("PMIC read 0x%x outside the executor's policy", A);
    return STATUS_INVALID_PARAMETER;
}

static void RailState(int R)
{
    int was = Soc.On[R], en = Soc.En[R] & 1;
    if (en && !was && !Stuck(STUCK_RAIL_ON, R))
        Soc.On[R] = 1;
    if (!en && was && !Stuck(STUCK_RAIL_OFF, R))
        Soc.On[R] = 0;
}

static NTSTATUS PmicWr(void *Ctx, ULONG A, USHORT V)
{
    NTSTATUS ok;
    (void)Ctx;
    Soc.PmicOps++;
    Soc.PmicWrites++;
    ok = Fail() ? Soc.FailStatus : STATUS_SUCCESS;
    if (!NT_SUCCESS(ok) && !Soc.FailApplies)
        return ok;
    if (Soc.PmicShut)
        return STATUS_DEVICE_NOT_READY;
    for (int r = 0; r < 2; r++) {
        if (A == EnReg[r]) {
            if ((V & ~1u) != (Soc.En[r] & ~1u)) {
                Bad("PMIC 0x%x: bits outside the enable changed", A);
                return STATUS_INVALID_PARAMETER;
            }
            if ((V & 1) && !(Soc.En[r] & 1)) {
                if (!MtRailInTable(r, Uv(r)))
                    Bad("rail %d on at %u uV, not in the table", r, Uv(r));
                if (r == 1 && !Soc.On[0])
                    Bad("VSRAM_GPU on before VGPU");
                if (r == 1 && !MtRailPairInTable(Uv(0), Uv(1)))
                    Bad("rails on at %u/%u uV, not a row of the table", Uv(0), Uv(1));
            }
            if (!(V & 1) && (Soc.En[r] & 1)) {
                for (int n = 0; n < 4; n++)
                    if (Soc.Powered[n])
                        Bad("rail %d off under MFG%d", r, n);
                if (r == 0 && (Soc.En[1] & 1))
                    Bad("VGPU off under VSRAM_GPU");
            }
            Soc.En[r] = V;
            RailState(r);
            return ok;
        }
        if (A == SelReg[r]) {
            if ((V & ~0x7Fu) != (Soc.Sel[r] & ~0x7Fu)) {
                Bad("PMIC 0x%x: bits outside the selector changed", A);
                return STATUS_INVALID_PARAMETER;
            }
            if (!MtRailInTable(r, 500000u + 6250u * (V & 0x7F)))
                Bad("rail %d set to %u uV, not in the table", r, 500000u + 6250u * (V & 0x7F));
            Soc.Sel[r] = V;
            if (Soc.En[r] & 1) {
                Ev(EV_SEL, (ULONG)r, V & 0x7Fu);
                Safe(r == 0 ? "VGPU" : "VSRAM_GPU", GpuHz());
            }
            return ok;
        }
    }
    Bad("PMIC write 0x%x outside the executor's policy", A);
    return STATUS_INVALID_PARAMETER;
}

/* SPM0's hop (docs/MT6789-POWER.md): MFGPLL running, the PCW within the
 * VCO's range, the rails holding what the faster end needs. */
static NTSTATUS Hop(void *Ctx, ULONG Pcw)
{
    ULONG from = GpuHz(), to, pd = (Soc.Pll1 >> 24) & 7;
    unsigned long long vco = (26000000ULL * Pcw) >> 14;
    int failed;

    (void)Ctx;
    failed = Fail();
    if (failed && !Soc.FailApplies)
        return Soc.FailStatus;
    if (!PllOn()) {
        Bad("hop with MFGPLL off");
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (Pcw > 0x3FFFFF || vco < 1500000000ULL || vco > 3800000000ULL) {
        Bad("hop to PCW 0x%x, VCO %llu Hz", Pcw, vco);
        return STATUS_INVALID_PARAMETER;
    }
    to = (ULONG)(vco >> pd);
    Ev(EV_HOP, Pcw, 0);
    if (!Stuck(STUCK_HOP, 0))
        Soc.Pll1 = (Soc.Pll1 & ~0x3FFFFFu) | Pcw;
    if (Soc.Clk & 0x040000u)
        Safe("hop", to > from ? to : from);
    return failed ? Soc.FailStatus : STATUS_SUCCESS;
}

static void DelayUs(void *Ctx, ULONG Us)
{
    (void)Ctx;
    Soc.Us += Us;
}

static void Rec(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    (void)Ctx;
    if (SocRing != NULL)
        MtRecAppend(SocRing, SocRingWriter, Step, St, SocRingT0 + (ULONG)(Soc.Us / 1000), A, B, C, D);
    if (Soc.Steps < 1024) {
        Soc.Step[Soc.Steps] = Step;
        Soc.StepStatus[Soc.Steps] = St;
    }
    Soc.Steps++;
    if (Step == MT_STEP_MFG_OFF(1) && NT_SUCCESS(St))
        Soc.Mfg1WentOff = 1;
}

void SocIo(MT_IO *Io)
{
    Io->Ctx = &Soc;
    Io->Rd = Rd;
    Io->Wr = Wr;
    Io->PmicRd = PmicRd;
    Io->PmicWr = PmicWr;
    Io->DelayUs = DelayUs;
    Io->Rec = Rec;
    Io->Hop = Hop;
}

void SocReset(int State)
{
    memset(&Soc, 0, sizeof(Soc));
    for (int n = 0; n < 4; n++) {
        Soc.Con[n] = CON_OFF;
        Soc.Ack[n] = 1;
    }
    Soc.ProtA = 0x600000;
    Soc.ProtB = 0x200000;
    Soc.ProtC = 0xE0;
    Soc.Acp = 0x5;                              /* other bits in the same register */
    Soc.Clk = REF_PDN | 0x01000000u;            /* another clock's bit in the same register */
    Soc.Main0 = 0xFF800001u;
    Soc.Main3 = 1;
    Soc.Pll0 = 0x00000100u;
    Soc.Pll1 = 0x80000000u | 0x00100000u;
    Soc.Pll3 = 2;
    Soc.En[0] = 0x0200;                         /* other bits in the enable registers */
    Soc.En[1] = 0x0400;
    Soc.Sel[0] = 0x0180 | 48;                   /* 0.8 V */
    Soc.Sel[1] = 0x8000 | 56;                   /* 0.85 V */
    TopReset();
    if (State == SOC_BOOT) {
        Soc.Clk &= ~REF_PDN;
        Soc.Pll0 |= 1;
        Soc.Pll3 = 1;
        Soc.Pll1 = (2u << 24) | 0x100000;
        Soc.En[0] |= 1;
        Soc.En[1] |= 1;
        Soc.On[0] = Soc.On[1] = 1;
    } else if (State == SOC_ON || State == SOC_OTHER || State == SOC_PARTIAL) {
        const MT_OPP *o = &MtOpp[State == SOC_OTHER ? 32 : MT_OPP_FIXED];

        Soc.En[0] |= 1;
        Soc.En[1] |= 1;
        Soc.On[0] = Soc.On[1] = 1;
        Soc.Sel[0] = (USHORT)(0x0180 | (o->VgpuUv - 500000u) / 6250u);
        Soc.Sel[1] = (USHORT)(0x8000 | (o->VsramUv - 500000u) / 6250u);
        Soc.Con[0] = CON_ON;
        Soc.Powered[0] = 1;
        Soc.Ack[0] = 0;
        if (State == SOC_PARTIAL) {
            Soc.Con[1] = CON_OFF | 4 | 8;       /* powered, still isolated */
            Soc.Powered[1] = 1;
        } else {
            for (int n = 1; n < 4; n++) {
                Soc.Con[n] = CON_ON;
                Soc.Powered[n] = 1;
                Soc.Ack[n] = 0;
            }
            Soc.ProtA = Soc.ProtB = Soc.ProtC = 0;
            Soc.Clk &= ~REF_PDN;
            Soc.Clk |= PLL_SEL;
            Soc.Pll0 |= 1;
            Soc.Pll3 = 1;
            Soc.Pll1 = MtPllCon1(o->Khz, o->Posdiv);
            Soc.Top[0] = 0;
        }
    }
}

ULONG SocOnSet(void)
{
    ULONG s = 0;
    for (int n = 0; n < 4; n++)
        if (Soc.Powered[n] || (Soc.Con[n] & CON_BITS) != CON_OFF)
            s |= 1u << n;
    if (!(Soc.Clk & REF_PDN))
        s |= 1u << 4;
    if (Soc.Clk & PLL_SEL)
        s |= 1u << 5;
    if ((Soc.Pll0 & 1) || (Soc.Pll3 & 3) != 2)
        s |= 1u << 6;
    if ((Soc.En[0] & 1) || Soc.On[0])
        s |= 1u << 7;
    if ((Soc.En[1] & 1) || Soc.On[1])
        s |= 1u << 8;
    return s;
}

int SocAllOff(void)
{
    return SocOnSet() == 0;
}

int SocRailsRow(void)
{
    for (int i = 0; i < (int)MT_OPP_COUNT; i++)
        if (MtOpp[i].VgpuUv == Uv(0) && MtOpp[i].VsramUv == Uv(1))
            return i;
    return -1;
}

int SocAllOnAt(ULONG Opp)
{
    ULONG sel[2];

    if (Opp >= MT_OPP_COUNT || !MtRailSel(MtOpp[Opp].VgpuUv, &sel[0]) || !MtRailSel(MtOpp[Opp].VsramUv, &sel[1]))
        return 0;
    for (int n = 0; n < 4; n++)
        if (!DomainLive(n))
            return 0;
    return TopClocked() && Soc.On[0] && Soc.On[1] && (Soc.Sel[0] & 0x7F) == sel[0] &&
           (Soc.Sel[1] & 0x7F) == sel[1] &&
           (Soc.Pll1 & 0x073FFFFFu) == MtPllCon1(MtOpp[Opp].Khz, MtOpp[Opp].Posdiv) && !(Soc.Top[0] & 1) &&
           Soc.Top[0x130 / 4] == 3 && !(Soc.ProtA & 0x600000) && !(Soc.ProtB & 0x200000) && !(Soc.ProtC & 0xE0) &&
           (Soc.Acp & 0x200);
}

int SocAllOn(void)
{
    return SocAllOnAt(MT_OPP_FIXED);
}
