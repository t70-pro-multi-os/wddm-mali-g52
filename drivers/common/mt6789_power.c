// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 GPU's power sequence (mt6789.h). Every register and PMIC
 * access goes through MT_IO: the SoC's own registers through the SoC power
 * driver's MFG lease, MFG_TOP through GPU0's mapping. No WDK call, so
 * tests/mt6789-host runs this file against a model of the SoC.
 *
 * Where the values come from (docs/MT6789-POWER.md has the detail):
 *   - the rails: the stock mt6358-regulator descriptors (enable, status,
 *     selector, readback, enable delay) and the stock DT (neither rail is
 *     always on);
 *   - the power domains and MFG1's bus protection: the stock SPM MTCMOS
 *     sequence for MFG0..MFG3, as Mu-Silicium's MtkMali Mfg.c has it;
 *   - the clocks and MFG_TOP: the stock mtk_gpufreq_mt6789.ko
 *     __gpufreq_power_control and __gpufreq_clock_control, and Linux
 *     clk-pll and clk-mux for MFGPLL and the two muxes;
 *   - the coherency port: the module's __gpufreq_init_acp;
 *   - the operating point: the module's table, row MT_OPP_FIXED until a
 *     change (MtPowerSetOpp) has run; the changes as the module's
 *     __gpufreq_generic_commit_gpu, __gpufreq_volt_scale_gpu and
 *     __gpufreq_freq_scale_gpu do them.
 */
#define MT6789_NO_HOST
#include "mt6789.h"

/* ---- SPM (MT_R_SPM) ---- */
#define SPM_PWR_STATUS          0x16Cu
#define SPM_PWR_STATUS_2ND      0x170u
#define SPM_PWR_CON(n)          (0x308u + 4u * (n))     /* MFG0..MFG3 */
#define PWR_RST_B               0x0001u
#define PWR_ISO                 0x0002u
#define PWR_ON                  0x0004u
#define PWR_ON_2ND              0x0008u
#define PWR_CLK_DIS             0x0010u
#define PWR_SRAM_PDN            0x0100u
#define PWR_SRAM_PDN_ACK        0x1000u
#define PWR_CON_BITS            0x011Fu     /* the control bits, not the ack */
#define PWR_CON_ON              0x000Du     /* RST_B, ON, ON_2ND */
#define PWR_CON_OFF             0x0112u     /* ISO, CLK_DIS, SRAM_PDN */
#define MFG_BIT(n)              (1u << ((n) + 2))
#define MFG_ALL                 0x3Cu

/* ---- INFRACFG_AO (MT_R_INFRA): MFG1's bus protection, set and clear
 * registers with a status register each ---- */
#define PROT_A_SET              0x2A0u
#define PROT_A_CLR              0x2A4u
#define PROT_A_STA              0x228u
#define PROT_A_MFG              0x600000u
#define PROT_B_SET              0x2A8u
#define PROT_B_CLR              0x2ACu
#define PROT_B_STA              0x258u
#define PROT_B_MFG              0x200000u
#define PROT_C_SET              0x714u
#define PROT_C_CLR              0x718u
#define PROT_C_STA              0x724u
#define PROT_C_MFG              0xE0u       /* set as 0x60 then 0x80, released 0x80 then 0x60 */
#define INFRA_MFG2ACP           0x290u      /* the GPU's port into the CPUs' coherency; bit 9 off */
#define ACP_DISABLE             0x200u

/* ---- TOPCKGEN (MT_R_TOPCKGEN): CLK_CFG with set and clear registers ---- */
#define TOP_CLK_CFG             0x50u
#define TOP_CLK_CFG_SET         0x54u
#define TOP_CLK_CFG_CLR         0x58u
#define MFG_REF_SEL             0x030000u   /* mfg_ref_sel's parent */
#define MFG_PLL_SEL             0x040000u   /* mfg_pll_sel: 1 MFGPLL, 0 mfg_ref_sel */
#define MFG_REF_PDN             0x800000u   /* mfg_ref_sel's gate: 1 off */

/* ---- APMIXEDSYS (MT_R_APMIXED) ---- */
#define MAINPLL_CON0            0x340u
#define MAINPLL_CON3            0x34Cu
#define MFGPLL_CON0             0x268u      /* bit 0 enable */
#define MFGPLL_CON1             0x26Cu      /* [26:24] post-divider, [21:0] PCW, bit 31 PCW change */
#define MFGPLL_CON3             0x274u      /* bit 0 power, bit 1 isolation */
#define PLL_FIELDS              0x073FFFFFu
#define PLL_PCW_CHG             0x80000000u

/* ---- MFG_TOP (MT_R_MFGTOP), GPU0's own range ---- */
#define MFG_CG_CON              0x000u      /* bit 0: BG3D gated */
#define MFG_CG_SET              0x004u
#define MFG_CG_CLR              0x008u
#define MFG_DCM_CON             0x130u

/* ---- the PMIC (MT6358) ---- */
static const struct {
    USHORT En, Sta, Sel, Da;
    UCHAR DaShift;
    ULONG DelayUs;
    ULONG StepOn, StepOff;
} Rail[2] = {
    { 0x1508, 0x1520, 0x1526, 0x1526, 0, 200, MT_STEP_VGPU_ON, MT_STEP_VGPU_OFF },     /* VGPU buck */
    { 0x1BC8, 0x1BE4, 0x1BF4, 0x1BE2, 8, 240, MT_STEP_VSRAM_ON, MT_STEP_VSRAM_OFF },   /* VSRAM_GPU LDO */
};

#define SPM_POLLS               2000u       /* x 10 us */
#define PMIC_POLLS              1000u
#define DA_POLLS                100u
#define MUX_TRIES               6u

/* ---- access, with the first failure of a step kept ---- */

static void Rec(MT_POWER *P, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    if (P->Io.Rec != NULL)
        P->Io.Rec(P->Io.Ctx, Step, St, A, B, C, D);
}

static void Begin(MT_POWER *P, ULONG Step)
{
    P->IoErr = STATUS_SUCCESS;
    Rec(P, Step | MT_STEP_BEGIN, STATUS_PENDING, 0, 0, 0, 0);
}

static ULONG Rd(MT_POWER *P, ULONG R, ULONG O)
{
    ULONG v = 0;
    if (NT_SUCCESS(P->IoErr)) {
        NTSTATUS st = P->Io.Rd(P->Io.Ctx, R, O, &v);
        if (!NT_SUCCESS(st)) {
            P->IoErr = st;
            v = 0;
        }
    }
    return v;
}

static void Wr(MT_POWER *P, ULONG R, ULONG O, ULONG V)
{
    if (NT_SUCCESS(P->IoErr)) {
        NTSTATUS st = P->Io.Wr(P->Io.Ctx, R, O, V);
        if (!NT_SUCCESS(st))
            P->IoErr = st;
    }
}

static void Rmw(MT_POWER *P, ULONG R, ULONG O, ULONG Clear, ULONG Set)
{
    ULONG v = Rd(P, R, O);
    Wr(P, R, O, (v & ~Clear) | Set);
}

static USHORT PRd(MT_POWER *P, ULONG A)
{
    USHORT v = 0;
    if (NT_SUCCESS(P->IoErr)) {
        NTSTATUS st = P->Io.PmicRd(P->Io.Ctx, A, &v);
        if (!NT_SUCCESS(st)) {
            P->IoErr = st;
            v = 0;
        }
    }
    return v;
}

static void PWr(MT_POWER *P, ULONG A, USHORT V)
{
    if (NT_SUCCESS(P->IoErr)) {
        NTSTATUS st = P->Io.PmicWr(P->Io.Ctx, A, V);
        if (!NT_SUCCESS(st))
            P->IoErr = st;
    }
}

static void Delay(MT_POWER *P, ULONG Us)
{
    P->Io.DelayUs(P->Io.Ctx, Us);
}

/* (register & Mask) == Want within Polls x 10 us; an access failure ends it. */
static NTSTATUS Wait(MT_POWER *P, ULONG R, ULONG O, ULONG Mask, ULONG Want, ULONG Polls)
{
    for (ULONG i = 0;; i++) {
        ULONG v = Rd(P, R, O);
        if (!NT_SUCCESS(P->IoErr))
            return P->IoErr;
        if ((v & Mask) == Want)
            return STATUS_SUCCESS;
        if (i == Polls)
            return STATUS_IO_TIMEOUT;
        Delay(P, 10);
    }
}

/* Both SPM status registers. */
static NTSTATUS WaitPower(MT_POWER *P, ULONG Mask, ULONG Want)
{
    for (ULONG i = 0;; i++) {
        ULONG a = Rd(P, MT_R_SPM, SPM_PWR_STATUS), b = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
        if (!NT_SUCCESS(P->IoErr))
            return P->IoErr;
        if ((a & Mask) == Want && (b & Mask) == Want)
            return STATUS_SUCCESS;
        if (i == SPM_POLLS)
            return STATUS_IO_TIMEOUT;
        Delay(P, 10);
    }
}

static NTSTATUS PWait(MT_POWER *P, ULONG A, USHORT Mask, USHORT Want, ULONG Polls)
{
    for (ULONG i = 0;; i++) {
        USHORT v = PRd(P, A);
        if (!NT_SUCCESS(P->IoErr))
            return P->IoErr;
        if ((v & Mask) == Want)
            return STATUS_SUCCESS;
        if (i == Polls)
            return STATUS_IO_TIMEOUT;
        Delay(P, 10);
    }
}

/* The end of a step: its status (an access failure wins over success), the
 * record, and the first failure's step kept. */
static NTSTATUS Step(MT_POWER *P, ULONG Id, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    if (NT_SUCCESS(St) && !NT_SUCCESS(P->IoErr))
        St = P->IoErr;
    Rec(P, Id, St, A, B, C, D);
    if (!NT_SUCCESS(St) && P->FailStep == 0)
        P->FailStep = Id;
    return St;
}

/* ---- the survey ---- */

typedef struct {
    ULONG Sta, Sta2, Con[4];
    ULONG ProtA, ProtB, ProtC;
    ULONG Clk, Pll0, Pll1, Pll3;
    USHORT En[2], RSta[2], Sel[2], Da[2];
} SURVEY;

static NTSTATUS Survey(MT_POWER *P, SURVEY *S)
{
    NTSTATUS st;

    RtlZeroMemory(S, sizeof(*S));
    P->IoErr = STATUS_SUCCESS;
    S->Sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    S->Sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    for (ULONG n = 0; n < 4; n++)
        S->Con[n] = Rd(P, MT_R_SPM, SPM_PWR_CON(n));
    st = Step(P, MT_STEP_SURVEY_SPM, STATUS_SUCCESS, S->Sta, S->Sta2, (USHORT)S->Con[0] | S->Con[1] << 16,
              (USHORT)S->Con[2] | S->Con[3] << 16);
    if (!NT_SUCCESS(st))
        return st;
    S->ProtA = Rd(P, MT_R_INFRA, PROT_A_STA);
    S->ProtB = Rd(P, MT_R_INFRA, PROT_B_STA);
    S->ProtC = Rd(P, MT_R_INFRA, PROT_C_STA);
    st = Step(P, MT_STEP_SURVEY_BUS, STATUS_SUCCESS, S->ProtB, S->ProtA, S->ProtC, 0);
    if (!NT_SUCCESS(st))
        return st;
    S->Clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    S->Pll0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    S->Pll1 = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    S->Pll3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    return Step(P, MT_STEP_SURVEY_CLK, STATUS_SUCCESS, S->Clk, S->Pll0, S->Pll1, S->Pll3);
}

static NTSTATUS SurveyRails(MT_POWER *P, SURVEY *S)
{
    P->IoErr = STATUS_SUCCESS;
    for (ULONG r = 0; r < 2; r++) {
        S->En[r] = PRd(P, Rail[r].En);
        S->RSta[r] = PRd(P, Rail[r].Sta);
        S->Sel[r] = PRd(P, Rail[r].Sel);
        S->Da[r] = PRd(P, Rail[r].Da);
    }
    return Step(P, MT_STEP_SURVEY_RAILS, STATUS_SUCCESS, S->En[0] | (ULONG)S->RSta[0] << 16, S->Sel[0],
                S->En[1] | (ULONG)S->RSta[1] << 16, S->Sel[1] | (ULONG)S->Da[1] << 16);
}

static BOOLEAN AnyOn(const SURVEY *S)
{
    if ((S->Sta | S->Sta2) & MFG_ALL)
        return TRUE;
    for (ULONG n = 0; n < 4; n++)
        if ((S->Con[n] & PWR_CON_BITS) != PWR_CON_OFF)
            return TRUE;
    if (!(S->Clk & MFG_REF_PDN) || (S->Clk & MFG_PLL_SEL))
        return TRUE;
    if ((S->Pll0 & 1) || (S->Pll3 & 3) != 2)
        return TRUE;
    return (S->En[0] & 1) || (S->En[1] & 1);
}

/* Everything on up to MFG_TOP, which answers only then. */
static BOOLEAN AllOn(const SURVEY *S)
{
    for (ULONG n = 0; n < 4; n++)
        if ((S->Con[n] & (PWR_CON_BITS | PWR_SRAM_PDN_ACK)) != PWR_CON_ON)
            return FALSE;
    return (S->Sta & S->Sta2 & MFG_ALL) == MFG_ALL && !(S->Clk & MFG_REF_PDN) && (S->Clk & MFG_PLL_SEL) &&
           (S->Pll0 & 1) && (S->Pll3 & 3) == 1;
}

/* What the survey found is the GPU on at row O, just as MtPowerOn and the
 * firmware leave it. Rails: SurveyRails' status. The firmware's own
 * measurement stands in for a PMIC that does not answer; nothing has
 * changed the rails since. */
static BOOLEAN TakeOver(MT_POWER *P, const SURVEY *S, const MT_OPP *O, ULONG Con1, const ULONG Sel[2],
                        NTSTATUS Rails)
{
    BOOLEAN ok = TRUE;

    if (!AllOn(S) || (S->Pll1 & PLL_FIELDS) != Con1 || (S->ProtA & PROT_A_MFG) || (S->ProtB & PROT_B_MFG) ||
        (S->ProtC & PROT_C_MFG))
        return FALSE;
    if (NT_SUCCESS(Rails)) {
        for (ULONG r = 0; r < 2; r++)
            if (!(S->En[r] & 1) || !(S->RSta[r] & 1) || (((ULONG)S->Da[r] >> Rail[r].DaShift) & 0x7Fu) != Sel[r])
                ok = FALSE;
    } else {
        ok = P->FwUv[0] == O->VgpuUv && P->FwUv[1] == O->VsramUv;
    }
    Rec(P, MT_STEP_TAKE_OVER, ok ? STATUS_SUCCESS : STATUS_DEVICE_CONFIGURATION_ERROR, (ULONG)Rails, P->FwUv[0],
        P->FwUv[1], S->Pll1);
    if (ok)
        P->FailStep = 0;        /* a PMIC that did not answer is no failure then */
    return ok;
}

/* ---- MFG1's bus protection ---- */

static NTSTATUS BusProtect(MT_POWER *P)
{
    static const struct { ULONG Set, Sta, Bits; } prot[4] = {
        { PROT_B_SET, PROT_B_STA, PROT_B_MFG },
        { PROT_C_SET, PROT_C_STA, 0x60 },
        { PROT_A_SET, PROT_A_STA, PROT_A_MFG },
        { PROT_C_SET, PROT_C_STA, 0x80 },
    };
    NTSTATUS st = STATUS_SUCCESS;
    ULONG i;

    Begin(P, MT_STEP_BUS_PROTECT);
    for (i = 0; i < 4 && NT_SUCCESS(st); i++) {
        Wr(P, MT_R_INFRA, prot[i].Set, prot[i].Bits);
        st = Wait(P, MT_R_INFRA, prot[i].Sta, prot[i].Bits, prot[i].Bits, SPM_POLLS);
    }
    return Step(P, MT_STEP_BUS_PROTECT, st, NT_SUCCESS(st) ? 0 : i, Rd(P, MT_R_INFRA, PROT_B_STA),
                Rd(P, MT_R_INFRA, PROT_A_STA), Rd(P, MT_R_INFRA, PROT_C_STA));
}

static NTSTATUS BusRelease(MT_POWER *P)
{
    NTSTATUS st;

    Begin(P, MT_STEP_BUS_RELEASE);
    Wr(P, MT_R_INFRA, PROT_C_CLR, 0x80);
    Wr(P, MT_R_INFRA, PROT_A_CLR, PROT_A_MFG);
    Wr(P, MT_R_INFRA, PROT_C_CLR, 0x60);
    Wr(P, MT_R_INFRA, PROT_B_CLR, PROT_B_MFG);
    st = Wait(P, MT_R_INFRA, PROT_B_STA, PROT_B_MFG, 0, SPM_POLLS);
    if (NT_SUCCESS(st))
        st = Wait(P, MT_R_INFRA, PROT_A_STA, PROT_A_MFG, 0, SPM_POLLS);
    if (NT_SUCCESS(st))
        st = Wait(P, MT_R_INFRA, PROT_C_STA, PROT_C_MFG, 0, SPM_POLLS);
    return Step(P, MT_STEP_BUS_RELEASE, st, Rd(P, MT_R_INFRA, PROT_B_STA), Rd(P, MT_R_INFRA, PROT_A_STA),
                Rd(P, MT_R_INFRA, PROT_C_STA), 0);
}

/* ---- the power domains ---- */

static NTSTATUS DomainOn(MT_POWER *P, ULONG N)
{
    ULONG bit = MFG_BIT(N), parents = ((1u << N) - 1) << 2, o = SPM_PWR_CON(N);
    ULONG sta, sta2, con;
    NTSTATUS st = STATUS_SUCCESS;

    Begin(P, MT_STEP_MFG_ON(N));
    sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    con = Rd(P, MT_R_SPM, o);
    if (!NT_SUCCESS(P->IoErr))
        return Step(P, MT_STEP_MFG_ON(N), P->IoErr, sta, sta2, con, 0);
    if ((sta & sta2 & parents) != parents || ((sta | sta2) & bit) || (con & PWR_CON_BITS) != PWR_CON_OFF)
        return Step(P, MT_STEP_MFG_ON(N), STATUS_DEVICE_BUSY, sta, sta2, con, 0);
    Rmw(P, MT_R_SPM, o, 0, PWR_ON);
    Rmw(P, MT_R_SPM, o, 0, PWR_ON_2ND);
    st = WaitPower(P, bit, bit);
    if (NT_SUCCESS(st)) {
        Delay(P, 100);
        Rmw(P, MT_R_SPM, o, PWR_CLK_DIS, 0);
        Rmw(P, MT_R_SPM, o, PWR_ISO, 0);
        Rmw(P, MT_R_SPM, o, 0, PWR_RST_B);
        Rmw(P, MT_R_SPM, o, PWR_SRAM_PDN, 0);
        st = Wait(P, MT_R_SPM, o, PWR_SRAM_PDN_ACK, 0, SPM_POLLS);
    }
    st = Step(P, MT_STEP_MFG_ON(N), st, Rd(P, MT_R_SPM, SPM_PWR_STATUS), Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND),
              con, Rd(P, MT_R_SPM, o));
    if (NT_SUCCESS(st) && N == 1)
        st = BusRelease(P);
    return st;
}

/* From any state the domain can be in: on, off, or part way. */
static NTSTATUS DomainOff(MT_POWER *P, ULONG N)
{
    ULONG bit = MFG_BIT(N), children = MFG_ALL & ~((bit << 1) - 1), o = SPM_PWR_CON(N);
    ULONG sta, sta2, con;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    con = Rd(P, MT_R_SPM, o);
    if (!NT_SUCCESS(P->IoErr))
        return Step(P, MT_STEP_MFG_OFF(N), P->IoErr, sta, sta2, con, 0);
    if (!((sta | sta2) & bit) && (con & PWR_CON_BITS) == PWR_CON_OFF)
        return Step(P, MT_STEP_MFG_OFF(N), STATUS_SUCCESS, sta, sta2, con, con);
    if ((sta | sta2) & children)
        return Step(P, MT_STEP_MFG_OFF(N), STATUS_DEVICE_BUSY, sta, sta2, con, 0);
    if (N == 1) {
        st = BusProtect(P);
        if (!NT_SUCCESS(st))
            return st;
    }
    Begin(P, MT_STEP_MFG_OFF(N));
    if (!(con & PWR_SRAM_PDN)) {
        Rmw(P, MT_R_SPM, o, 0, PWR_SRAM_PDN);
        /* A domain without power has no SRAM that could answer. */
        if ((sta | sta2) & bit)
            st = Wait(P, MT_R_SPM, o, PWR_SRAM_PDN_ACK, PWR_SRAM_PDN_ACK, SPM_POLLS);
    }
    if (NT_SUCCESS(st)) {
        Rmw(P, MT_R_SPM, o, 0, PWR_ISO);
        Rmw(P, MT_R_SPM, o, 0, PWR_CLK_DIS);
        Rmw(P, MT_R_SPM, o, PWR_RST_B, 0);
        Rmw(P, MT_R_SPM, o, PWR_ON, 0);
        Rmw(P, MT_R_SPM, o, PWR_ON_2ND, 0);
        st = WaitPower(P, bit, 0);
    }
    return Step(P, MT_STEP_MFG_OFF(N), st, Rd(P, MT_R_SPM, SPM_PWR_STATUS), Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND),
                con, Rd(P, MT_R_SPM, o));
}

/* ---- the rails ---- */

/* Both selectors, while both rails are off: the bits outside [6:0] kept
 * (the PMIC executor refuses a write that changes them). */
static NTSTATUS RailSelect(MT_POWER *P, const ULONG Sel[2])
{
    USHORT was[2] = { 0, 0 }, now[2] = { 0, 0 };
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    for (ULONG r = 0; r < 2 && NT_SUCCESS(st); r++) {
        USHORT en = PRd(P, Rail[r].En), want;
        if (!NT_SUCCESS(P->IoErr))
            break;
        if (en & 1) {
            st = STATUS_DEVICE_BUSY;
            break;
        }
        was[r] = PRd(P, Rail[r].Sel);
        want = (USHORT)((was[r] & ~0x7Fu) | Sel[r]);
        if (NT_SUCCESS(P->IoErr) && was[r] != want)
            PWr(P, Rail[r].Sel, want);
        now[r] = PRd(P, Rail[r].Sel);
        if (NT_SUCCESS(P->IoErr) && now[r] != want)
            st = STATUS_DEVICE_HARDWARE_ERROR;
    }
    return Step(P, MT_STEP_RAIL_SELECT, st, was[0], now[0], was[1], now[1]);
}

static NTSTATUS RailOn(MT_POWER *P, ULONG R, ULONG Sel)
{
    USHORT en, da = 0;
    NTSTATUS st;

    Begin(P, Rail[R].StepOn);
    en = PRd(P, Rail[R].En);
    if (NT_SUCCESS(P->IoErr) && !(en & 1)) {
        PWr(P, Rail[R].En, (USHORT)(en | 1));
        Delay(P, Rail[R].DelayUs);
    }
    st = PWait(P, Rail[R].Sta, 1, 1, PMIC_POLLS);
    for (ULONG i = 0; NT_SUCCESS(st); i++) {
        da = PRd(P, Rail[R].Da);
        if (!NT_SUCCESS(P->IoErr))
            break;
        if ((((ULONG)da >> Rail[R].DaShift) & 0x7Fu) == Sel)
            break;
        if (i == DA_POLLS) {
            st = STATUS_IO_TIMEOUT;
            break;
        }
        Delay(P, 10);
    }
    return Step(P, Rail[R].StepOn, st, en, PRd(P, Rail[R].Sta), da, Sel);
}

static NTSTATUS RailOff(MT_POWER *P, ULONG R)
{
    USHORT en;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    en = PRd(P, Rail[R].En);
    if (NT_SUCCESS(P->IoErr) && (en & 1)) {
        PWr(P, Rail[R].En, (USHORT)(en & ~1u));
        st = PWait(P, Rail[R].Sta, 1, 0, PMIC_POLLS);
    }
    return Step(P, Rail[R].StepOff, st, en, PRd(P, Rail[R].En), PRd(P, Rail[R].Sta), 0);
}

/* ---- the clocks ---- */

/* mfg_ref_sel's gate. Its parent stays what it is; one from MAINPLL needs
 * MAINPLL running, which this driver never changes. */
static NTSTATUS RefOn(MT_POWER *P)
{
    ULONG clk, after = 0, m0 = 0, m3 = 0;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && (clk & MFG_REF_SEL)) {
        m0 = Rd(P, MT_R_APMIXED, MAINPLL_CON0);
        m3 = Rd(P, MT_R_APMIXED, MAINPLL_CON3);
        if (NT_SUCCESS(P->IoErr) && ((m0 & 0xFF800001u) != 0xFF800001u || (m3 & 3) != 1))
            st = STATUS_DEVICE_NOT_READY;
    }
    if (NT_SUCCESS(st)) {
        Wr(P, MT_R_TOPCKGEN, TOP_CLK_CFG_CLR, MFG_REF_PDN);
        after = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
        if (NT_SUCCESS(P->IoErr) && ((after & MFG_REF_PDN) || (after & MFG_REF_SEL) != (clk & MFG_REF_SEL)))
            st = STATUS_DEVICE_HARDWARE_ERROR;
    }
    return Step(P, MT_STEP_REF_ON, st, clk, after, m0, m3);
}

static NTSTATUS RefOff(MT_POWER *P)
{
    ULONG clk, after;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && !(clk & MFG_REF_PDN))
        Wr(P, MT_R_TOPCKGEN, TOP_CLK_CFG_SET, MFG_REF_PDN);
    after = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && !(after & MFG_REF_PDN))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    return Step(P, MT_STEP_REF_OFF, st, clk, after, 0, 0);
}

/* MFGPLL's rate is set while it is off and not selected (Linux clk-pll
 * writes the post-divider and PCW, then the PCW-change bit). */
static NTSTATUS PllProgram(MT_POWER *P, ULONG Con1)
{
    ULONG c0, c3, clk, was = 0, now = 0;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    c0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    c3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && ((c0 & 1) || (c3 & 3) != 2 || (clk & MFG_PLL_SEL)))
        st = STATUS_DEVICE_BUSY;
    if (NT_SUCCESS(st)) {
        was = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
        Wr(P, MT_R_APMIXED, MFGPLL_CON1, (was & ~PLL_FIELDS & ~PLL_PCW_CHG) | Con1);
        now = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
        if (NT_SUCCESS(P->IoErr) && (now & PLL_FIELDS) != Con1)
            st = STATUS_DEVICE_HARDWARE_ERROR;
        if (NT_SUCCESS(st)) {
            Wr(P, MT_R_APMIXED, MFGPLL_CON1, now | PLL_PCW_CHG);
            Delay(P, 20);
        }
    }
    return Step(P, MT_STEP_PLL_PROGRAM, st, was, now, c0, c3);
}

static NTSTATUS PllOn(MT_POWER *P, ULONG Con1)
{
    ULONG c0, c1, c3;
    NTSTATUS st = STATUS_SUCCESS;

    Begin(P, MT_STEP_PLL_ON);
    Rmw(P, MT_R_APMIXED, MFGPLL_CON3, 0, 1);         /* power */
    Delay(P, 1);
    Rmw(P, MT_R_APMIXED, MFGPLL_CON3, 2, 0);         /* isolation off */
    Delay(P, 1);
    Rmw(P, MT_R_APMIXED, MFGPLL_CON0, 0, 1);         /* enable */
    Delay(P, 20);
    c0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    c1 = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    c3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    if (NT_SUCCESS(P->IoErr) && (!(c0 & 1) || (c3 & 3) != 1 || (c1 & PLL_FIELDS) != Con1))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    return Step(P, MT_STEP_PLL_ON, st, c0, c1, c3, MtPllHz(c1));
}

static NTSTATUS PllOff(MT_POWER *P)
{
    ULONG c0, c3;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    c0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    c3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    if (NT_SUCCESS(P->IoErr) && ((c0 & 1) || (c3 & 3) != 2)) {
        Rmw(P, MT_R_APMIXED, MFGPLL_CON0, 1, 0);
        Rmw(P, MT_R_APMIXED, MFGPLL_CON3, 0, 2);
        Rmw(P, MT_R_APMIXED, MFGPLL_CON3, 1, 0);
    }
    {
        ULONG n0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0), n3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
        if (NT_SUCCESS(P->IoErr) && ((n0 & 1) || (n3 & 3) != 2))
            st = STATUS_DEVICE_HARDWARE_ERROR;
        return Step(P, MT_STEP_PLL_OFF, st, c0, c3, n0, n3);
    }
}

/* mfg_pll_sel to MFGPLL: the stock module checks the mux and sets its
 * parent again, up to six more times, 10 us apart. */
static NTSTATUS MuxPll(MT_POWER *P)
{
    ULONG clk = 0, i;
    NTSTATUS st = STATUS_IO_TIMEOUT;

    Begin(P, MT_STEP_MUX_PLL);
    for (i = 0; i <= MUX_TRIES && NT_SUCCESS(P->IoErr); i++) {
        Wr(P, MT_R_TOPCKGEN, TOP_CLK_CFG_CLR, MFG_PLL_SEL);
        Wr(P, MT_R_TOPCKGEN, TOP_CLK_CFG_SET, MFG_PLL_SEL);
        Delay(P, 10);
        clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
        if (NT_SUCCESS(P->IoErr) && (clk & MFG_PLL_SEL)) {
            st = STATUS_SUCCESS;
            break;
        }
    }
    if (!NT_SUCCESS(P->IoErr))
        st = P->IoErr;
    return Step(P, MT_STEP_MUX_PLL, st, clk, i, 0, 0);
}

static NTSTATUS MuxRef(MT_POWER *P)
{
    ULONG clk, after;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && (clk & MFG_PLL_SEL))
        Wr(P, MT_R_TOPCKGEN, TOP_CLK_CFG_CLR, MFG_PLL_SEL);
    after = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    if (NT_SUCCESS(P->IoErr) && (after & MFG_PLL_SEL))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    return Step(P, MT_STEP_MUX_REF, st, clk, after, 0, 0);
}

/* ---- MFG_TOP: only with MFG0..MFG3 on, mfg_ref ungated, MFGPLL on and
 * selected ---- */

static NTSTATUS Bg3dOn(MT_POWER *P)
{
    ULONG cg;

    Begin(P, MT_STEP_BG3D_ON);
    Wr(P, MT_R_MFGTOP, MFG_CG_CLR, 1);
    cg = Rd(P, MT_R_MFGTOP, MFG_CG_CON);
    return Step(P, MT_STEP_BG3D_ON, (cg & 1) ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS, cg, 0, 0, 0);
}

/* __gpufreq_clock_control's writes after the BG3D gate, read back. */
static NTSTATUS MfgTopConfig(MT_POWER *P)
{
    ULONG r20, rb0, rb4, r24, rf60;
    NTSTATUS st = STATUS_SUCCESS;

    Begin(P, MT_STEP_MFGTOP_CONFIG);
    Rmw(P, MT_R_MFGTOP, 0x020, 0, 0x3C00000);
    Rmw(P, MT_R_MFGTOP, 0x0B0, 0x600, 0);
    Rmw(P, MT_R_MFGTOP, 0x0B4, 0, 0x10);
    Rmw(P, MT_R_MFGTOP, 0x0B0, 0x100, 0x80000);
    Rmw(P, MT_R_MFGTOP, 0x024, 0, 1);
    Rmw(P, MT_R_MFGTOP, 0xF60, 0, 1);
    r20 = Rd(P, MT_R_MFGTOP, 0x020);
    rb0 = Rd(P, MT_R_MFGTOP, 0x0B0);
    rb4 = Rd(P, MT_R_MFGTOP, 0x0B4);
    r24 = Rd(P, MT_R_MFGTOP, 0x024);
    rf60 = Rd(P, MT_R_MFGTOP, 0xF60);
    if (NT_SUCCESS(P->IoErr) && ((r20 & 0x3C00000) != 0x3C00000 || (rb0 & 0x80700) != 0x80000 ||
                                 !(rb4 & 0x10) || !(r24 & 1) || !(rf60 & 1)))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    return Step(P, MT_STEP_MFGTOP_CONFIG, st, r20, rb0, rb4, (r24 & 0xFFFF) | rf60 << 16);
}

static NTSTATUS MfgTopDcm(MT_POWER *P)
{
    ULONG v;

    Begin(P, MT_STEP_MFGTOP_DCM);
    Wr(P, MT_R_MFGTOP, MFG_DCM_CON, 3);
    v = Rd(P, MT_R_MFGTOP, MFG_DCM_CON);
    return Step(P, MT_STEP_MFGTOP_DCM, (v & 3) == 3 ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR, v, 0, 0, 0);
}

/* __gpufreq_init_acp ("disable acp"), which the stock module runs once, right
 * after its first power-on: the register is INFRACFG_AO's and keeps it.
 * Looked at after every power-on, written when it is not so. */
static NTSTATUS AcpOff(MT_POWER *P)
{
    ULONG was, now;
    NTSTATUS st = STATUS_SUCCESS;

    P->IoErr = STATUS_SUCCESS;
    was = now = Rd(P, MT_R_INFRA, INFRA_MFG2ACP);
    if (!(was & ACP_DISABLE)) {
        Wr(P, MT_R_INFRA, INFRA_MFG2ACP, was | ACP_DISABLE);
        now = Rd(P, MT_R_INFRA, INFRA_MFG2ACP);
    }
    if (NT_SUCCESS(P->IoErr) && !(now & ACP_DISABLE))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    return Step(P, MT_STEP_ACP_OFF, st, was, now, 0, 0);
}

/* The stock power-off's first writes: the GPU's bus to idle, acknowledged
 * in 0x178 bit 2 (the stock module waits without a limit). */
static NTSTATUS BusIdle(MT_POWER *P)
{
    NTSTATUS st;

    Begin(P, MT_STEP_BUS_IDLE);
    Wr(P, MT_R_MFGTOP, 0x0B4, 1);
    Wr(P, MT_R_MFGTOP, 0x170, 3);
    st = Wait(P, MT_R_MFGTOP, 0x178, 4, 4, SPM_POLLS);
    return Step(P, MT_STEP_BUS_IDLE, st, 1, Rd(P, MT_R_MFGTOP, 0x178), 0, 0);
}

static NTSTATUS Bg3dOff(MT_POWER *P)
{
    ULONG cg;

    P->IoErr = STATUS_SUCCESS;
    Wr(P, MT_R_MFGTOP, MFG_CG_SET, 1);
    cg = Rd(P, MT_R_MFGTOP, MFG_CG_CON);
    return Step(P, MT_STEP_BG3D_OFF, (cg & 1) ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR, cg, 0, 0, 0);
}

/* ---- the sequences ---- */

static void Keep(NTSTATUS *First, NTSTATUS St)
{
    if (NT_SUCCESS(*First) && !NT_SUCCESS(St))
        *First = St;
}

NTSTATUS MtPowerOff(MT_POWER *P, BOOLEAN KeepRails)
{
    /* Only rails this driver knows: put, or taken over, at row Opp. */
    BOOLEAN keep = KeepRails && P->On && !P->OppFault;
    NTSTATUS first = STATUS_SUCCESS, st;
    SURVEY s;
    ULONG n;

    P->On = P->Rails = FALSE;
    P->FwUv[0] = P->FwUv[1] = 0;
    P->Hz = 0;
    P->FailStep = 0;
    if (P->Uncertain)
        return STATUS_INVALID_DEVICE_STATE;

    P->IoErr = STATUS_SUCCESS;
    s.Sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    s.Sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    for (n = 0; n < 4; n++)
        s.Con[n] = Rd(P, MT_R_SPM, SPM_PWR_CON(n));
    s.Clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    s.Pll0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    s.Pll3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    if (!NT_SUCCESS(P->IoErr)) {
        /* Not even the state can be read: nothing may be touched. */
        P->Uncertain = TRUE;
        return Step(P, MT_STEP_OFF_DONE, P->IoErr, s.Sta, s.Sta2, s.Clk, s.Pll0);
    }
    if (AllOn(&s)) {
        st = BusIdle(P);
        if (!NT_SUCCESS(st)) {
            P->Uncertain = TRUE;
            return st;
        }
        Keep(&first, Bg3dOff(P));
    }
    Keep(&first, MuxRef(P));
    Keep(&first, PllOff(P));
    for (n = 4; n-- > 0;) {
        st = DomainOff(P, n);
        if (!NT_SUCCESS(st)) {
            P->Uncertain = TRUE;
            return st;
        }
        if (n == 2)
            Keep(&first, RefOff(P));
    }
    if (keep && NT_SUCCESS(first)) {
        P->Rails = TRUE;
        P->RailsRow = P->Opp;
    } else {
        st = RailOff(P, 1);
        Keep(&first, st);
        if (NT_SUCCESS(st))
            Keep(&first, RailOff(P, 0));    /* never VGPU off under a VSRAM_GPU still on */
    }
    P->IoErr = STATUS_SUCCESS;
    Rec(P, MT_STEP_OFF_DONE, first, Rd(P, MT_R_SPM, SPM_PWR_STATUS), Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG),
        Rd(P, MT_R_APMIXED, MFGPLL_CON0), P->FailStep);
    return first;
}

NTSTATUS MtPowerOn(MT_POWER *P)
{
    /* The row of the last change, as the stock driver comes back at the
     * last row it committed; MT_OPP_FIXED when none was made or one
     * failed. */
    ULONG row = P->OppKept && !P->OppFault && P->Opp < MT_OPP_COUNT ? P->Opp : MT_OPP_FIXED;
    const MT_OPP *o = &MtOpp[row];
    ULONG sel[2], con1 = MtPllCon1(o->Khz, o->Posdiv), failed;
    BOOLEAN kept = P->Rails && P->RailsRow == row, on = FALSE;
    SURVEY s;
    NTSTATUS st;

    if (P->On)
        return STATUS_SUCCESS;
    P->FailStep = 0;
    if (P->Uncertain)
        return STATUS_INVALID_DEVICE_STATE;
    P->Opp = row;
    if (!MtRailSel(o->VgpuUv, &sel[0]) || !MtRailSel(o->VsramUv, &sel[1]) ||
        !MtRailPairInTable(o->VgpuUv, o->VsramUv) || con1 == 0)
        return STATUS_INTERNAL_ERROR;

    st = Survey(P, &s);
    if (!NT_SUCCESS(st))
        return st;
    if (!kept) {
        st = SurveyRails(P, &s);
        on = TakeOver(P, &s, o, con1, sel, st);
        if (!on && !NT_SUCCESS(st))
            return st;
    }
    if (!on && AnyOn(&s)) {
        Rec(P, MT_STEP_CLEAR | MT_STEP_BEGIN, STATUS_PENDING, 0, 0, 0, 0);
        st = MtPowerOff(P, FALSE);
        Rec(P, MT_STEP_CLEAR, st, P->FailStep, P->Uncertain, 0, 0);
        if (!NT_SUCCESS(st))
            return st;
        kept = FALSE;
    }

    st = STATUS_SUCCESS;
    if (!on && !kept) {
        st = RailSelect(P, sel);
        if (NT_SUCCESS(st))
            st = RailOn(P, 0, sel[0]);
        if (NT_SUCCESS(st))
            st = RailOn(P, 1, sel[1]);
    }
    if (!on) {
        if (NT_SUCCESS(st))
            st = DomainOn(P, 0);
        if (NT_SUCCESS(st))
            st = DomainOn(P, 1);
        if (NT_SUCCESS(st))
            st = RefOn(P);
        if (NT_SUCCESS(st))
            st = DomainOn(P, 2);
        if (NT_SUCCESS(st))
            st = DomainOn(P, 3);
        if (NT_SUCCESS(st))
            st = PllProgram(P, con1);
        if (NT_SUCCESS(st))
            st = PllOn(P, con1);
        if (NT_SUCCESS(st))
            st = MuxPll(P);
    }
    if (NT_SUCCESS(st))
        st = Bg3dOn(P);
    if (NT_SUCCESS(st))
        st = MfgTopConfig(P);
    if (NT_SUCCESS(st))
        st = MfgTopDcm(P);
    if (NT_SUCCESS(st))
        st = AcpOff(P);
    if (NT_SUCCESS(st)) {
        P->On = TRUE;
        P->Rails = FALSE;
        P->Hz = MtPllHz(con1);
        P->IoErr = STATUS_SUCCESS;
        Rec(P, MT_STEP_ON_DONE, STATUS_SUCCESS, Rd(P, MT_R_SPM, SPM_PWR_STATUS),
            Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG), Rd(P, MT_R_APMIXED, MFGPLL_CON1), P->Hz);
        return STATUS_SUCCESS;
    }

    failed = P->FailStep;
    Rec(P, MT_STEP_UNWIND | MT_STEP_BEGIN, STATUS_PENDING, failed, 0, 0, 0);
    {
        NTSTATUS off = MtPowerOff(P, FALSE);
        Rec(P, MT_STEP_UNWIND, off, failed, P->FailStep, P->Uncertain, 0);
    }
    P->FailStep = failed;
    /* Not at another row again before a start has shown it works. */
    P->OppKept = FALSE;
    P->Opp = MT_OPP_FIXED;
    return st;
}

/* ---- the operating point ---- */

typedef struct {
    ULONG From, To;
    ULONG Rails;                /* the row whose voltages the rails hold */
    ULONG Clock;                /* the row whose rate MFGPLL runs at */
    ULONG Steps, Part, WaitedUs, Con1;
    USHORT Sel[2];              /* the selector registers, bits above [6:0] included */
    USHORT Da[2];               /* the rails' readback, [6:0] */
} OPP_RUN;

static void OppRec(MT_POWER *P, NTSTATUS St, const OPP_RUN *R)
{
    if (NT_SUCCESS(St) && P->OppQuiet)
        return;
    Rec(P, MT_STEP_OPP, St, R->From | R->To << 8 | (R->Steps & 0x7Fu) << 16 | R->Part << 24, R->Con1,
        R->Da[0] | (ULONG)R->Da[1] << 8 | R->Rails << 16 | R->Clock << 24, R->WaitedUs);
}

static void OppRefused(MT_POWER *P, NTSTATUS St, ULONG Target, ULONG Top)
{
    Rec(P, MT_STEP_OPP_REFUSED, St, P->Opp | Target << 8, Top,
        (ULONG)P->On | (ULONG)P->Uncertain << 1 | (ULONG)P->OppFault << 2 | (ULONG)(P->Io.Hop != NULL) << 3, 0);
}

/* One springboard step of both rails, row R->Rails to row To: up
 * VSRAM_GPU then VGPU, down VGPU then VSRAM_GPU, the longer settle time,
 * then each rail written read back until it says so. A rail whose
 * selector does not change is not written. */
static NTSTATUS OppVolt(MT_POWER *P, OPP_RUN *R, ULONG To)
{
    const MT_OPP *a = &MtOpp[R->Rails], *b = &MtOpp[To];
    BOOLEAN up = b->VgpuUv > a->VgpuUv;
    ULONG want[2], us, moved = 0;

    R->Part = MT_OPP_PART_VOLT;
    if (!MtRailSel(b->VgpuUv, &want[0]) || !MtRailSel(b->VsramUv, &want[1]))
        return STATUS_INTERNAL_ERROR;
    P->IoErr = STATUS_SUCCESS;
    for (ULONG k = 0; k < 2; k++) {
        ULONG r = up ? 1u - k : k;
        USHORT v = (USHORT)((R->Sel[r] & ~0x7Fu) | want[r]);
        if (v == R->Sel[r])
            continue;
        PWr(P, Rail[r].Sel, v);
        if (!NT_SUCCESS(P->IoErr))
            return P->IoErr;
        R->Sel[r] = v;
        moved |= 1u << r;
    }
    us = MtSettleUs(0, a->VgpuUv, b->VgpuUv);
    if (MtSettleUs(1, a->VsramUv, b->VsramUv) > us)
        us = MtSettleUs(1, a->VsramUv, b->VsramUv);
    Delay(P, us);
    R->WaitedUs += us;
    for (ULONG r = 0; r < 2; r++) {
        if (!(moved & (1u << r)))
            continue;
        for (ULONG i = 0;; i++) {
            R->Da[r] = (USHORT)((PRd(P, Rail[r].Da) >> Rail[r].DaShift) & 0x7Fu);
            if (!NT_SUCCESS(P->IoErr))
                return P->IoErr;
            if (R->Da[r] == want[r])
                break;
            if (i == DA_POLLS)
                return STATUS_IO_TIMEOUT;
            Delay(P, 10);
            R->WaitedUs += 10;
        }
    }
    R->Rails = To;
    R->Steps++;
    return STATUS_SUCCESS;
}

/* MFGPLL's post-divider, as the module writes it: CON1 read, [26:24]
 * replaced, the rest (the PCW, the change bit) written back as read; then
 * the PLL's 20 us. */
static NTSTATUS OppPosdiv(MT_POWER *P, OPP_RUN *R, ULONG Posdiv)
{
    ULONG c;

    R->Part = MT_OPP_PART_POSDIV;
    P->IoErr = STATUS_SUCCESS;
    c = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    if (!NT_SUCCESS(P->IoErr))
        return P->IoErr;
    Wr(P, MT_R_APMIXED, MFGPLL_CON1, (c & 0xF8FFFFFFu) | Posdiv << 24);
    Delay(P, 20);
    R->WaitedUs += 20;
    return P->IoErr;
}

/* The frequency, row From to row To, the rails already holding what the
 * faster of the two needs. */
static NTSTATUS OppFreq(MT_POWER *P, OPP_RUN *R, ULONG From, ULONG To)
{
    const MT_OPP *a = &MtOpp[From], *b = &MtOpp[To];
    ULONG con1 = MtPllCon1(b->Khz, b->Posdiv), c;
    BOOLEAN up = b->Khz > a->Khz, posdiv = a->Posdiv != b->Posdiv;
    NTSTATUS st;

    if (con1 == 0)
        return STATUS_INTERNAL_ERROR;
    if (posdiv && !up) {
        st = OppPosdiv(P, R, b->Posdiv);
        if (!NT_SUCCESS(st))
            return st;
    }
    R->Part = MT_OPP_PART_HOP;
    st = P->Io.Hop(P->Io.Ctx, con1 & 0x3FFFFFu);
    if (!NT_SUCCESS(st))
        return st;
    if (posdiv && up) {
        st = OppPosdiv(P, R, b->Posdiv);
        if (!NT_SUCCESS(st))
            return st;
    }
    R->Part = MT_OPP_PART_RATE;
    P->IoErr = STATUS_SUCCESS;
    c = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    if (!NT_SUCCESS(P->IoErr))
        return P->IoErr;
    R->Con1 = c;
    if ((c & PLL_FIELDS) != con1)
        return STATUS_DEVICE_HARDWARE_ERROR;
    R->Clock = To;
    return STATUS_SUCCESS;
}

static NTSTATUS OppRails(MT_POWER *P, OPP_RUN *R, ULONG Target, ULONG Top, BOOLEAN Up)
{
    while (MtOpp[R->Rails].VgpuUv != MtOpp[Target].VgpuUv) {
        ULONG sb, next;
        NTSTATUS st;

        if (Up) {
            sb = MtOppSpringUp(R->Rails, Top);
            next = Target > sb ? Target : sb;
        } else {
            sb = MtOppSpringDown(R->Rails, Top);
            next = Target < sb ? Target : sb;
        }
        if (next == R->Rails)
            return STATUS_INTERNAL_ERROR;   /* no step the rules allow */
        st = OppVolt(P, R, next);
        if (!NT_SUCCESS(st))
            return st;
    }
    R->Rails = Target;
    return STATUS_SUCCESS;
}

NTSTATUS MtPowerSetOpp(MT_POWER *P, ULONG Target, ULONG Top)
{
    OPP_RUN r;
    ULONG sel[2], c;
    NTSTATUS st;

    if (Top > MT_OPP_FIXED || Target < Top || Target > MT_OPP_FIXED || P->Opp > MT_OPP_FIXED) {
        OppRefused(P, STATUS_INVALID_PARAMETER, Target, Top);
        return STATUS_INVALID_PARAMETER;
    }
    if (P->Uncertain || P->OppFault) {
        OppRefused(P, STATUS_INVALID_DEVICE_STATE, Target, Top);
        return STATUS_INVALID_DEVICE_STATE;
    }
    if (!P->On) {
        P->Opp = Target;
        P->OppKept = TRUE;
        return STATUS_SUCCESS;
    }
    if (P->Io.Hop == NULL) {
        OppRefused(P, STATUS_NOT_SUPPORTED, Target, Top);
        return STATUS_NOT_SUPPORTED;
    }
    if (Target == P->Opp)
        return STATUS_SUCCESS;

    RtlZeroMemory(&r, sizeof(r));
    r.From = r.Rails = r.Clock = P->Opp;
    r.To = Target;
    (void)MtRailSel(MtOpp[r.From].VgpuUv, &sel[0]);
    (void)MtRailSel(MtOpp[r.From].VsramUv, &sel[1]);

    /* Where the hardware is: the row this driver last set, or nothing. */
    r.Part = MT_OPP_PART_STATE;
    P->IoErr = STATUS_SUCCESS;
    c = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    r.Sel[0] = PRd(P, Rail[0].Sel);
    r.Sel[1] = PRd(P, Rail[1].Sel);
    r.Con1 = c;
    r.Da[0] = (USHORT)(r.Sel[0] & 0x7Fu);
    r.Da[1] = (USHORT)(r.Sel[1] & 0x7Fu);
    st = P->IoErr;
    if (NT_SUCCESS(st) && ((c & PLL_FIELDS) != MtPllCon1(MtOpp[r.From].Khz, MtOpp[r.From].Posdiv) ||
                           r.Da[0] != sel[0] || r.Da[1] != sel[1]))
        st = STATUS_DEVICE_HARDWARE_ERROR;

    if (NT_SUCCESS(st)) {
        if (MtOpp[Target].Khz > MtOpp[r.From].Khz) {
            st = OppRails(P, &r, Target, Top, TRUE);
            if (NT_SUCCESS(st))
                st = OppFreq(P, &r, r.From, Target);
        } else {
            st = OppFreq(P, &r, r.From, Target);
            if (NT_SUCCESS(st))
                st = OppRails(P, &r, Target, Top, FALSE);
        }
    }
    if (NT_SUCCESS(st)) {
        r.Part = MT_OPP_PART_NONE;
        P->Opp = Target;
        P->OppKept = TRUE;
        P->Hz = MtPllHz(r.Con1);
        P->OppChanges++;
        OppRec(P, st, &r);
        return st;
    }

    /* Stopped where it was: what the record needs to say where. */
    P->OppFault = TRUE;
    P->OppKept = FALSE;
    P->OppPart = r.Part;
    P->Opp = r.Clock;
    P->IoErr = STATUS_SUCCESS;
    c = Rd(P, MT_R_APMIXED, MFGPLL_CON1);
    if (NT_SUCCESS(P->IoErr)) {
        r.Con1 = c;
        P->Hz = MtPllHz(c);
    }
    for (ULONG k = 0; k < 2; k++) {
        USHORT v = PRd(P, Rail[k].Da);
        if (NT_SUCCESS(P->IoErr))
            r.Da[k] = (USHORT)((v >> Rail[k].DaShift) & 0x7Fu);
    }
    OppRec(P, st, &r);
    return st;
}

/* ---- DVFS ---- */

void MtDvfsStart(MT_DVFS *D, MT_POWER *P, ULONG Asked, ULONG Top, ULONG Source, NTSTATUS Why)
{
    BOOLEAN table = MtOppTableValid(), hop = P->Io.Hop != NULL;

    RtlZeroMemory(D, sizeof(*D));
    D->Asked = Asked;
    D->Top = Top <= MT_OPP_FIXED ? Top : MT_OPP_TOP;
    D->Cap = D->Top;
    D->CapPercent = 100;
    D->Shadow = MT_OPP_FIXED;
    if (!P->On && !P->OppKept)
        P->Opp = MT_OPP_FIXED;
    if (!table)
        D->Mode = MT_DVFS_OFF;
    else if (Asked == MT_DVFS_ON)
        D->Mode = hop ? MT_DVFS_ON : MT_DVFS_SHADOW;
    else if (Asked == MT_DVFS_SHADOW)
        D->Mode = MT_DVFS_SHADOW;
    else
        D->Mode = MT_DVFS_OFF;
    Rec(P, MT_STEP_DVFS_START, table ? STATUS_SUCCESS : STATUS_INTERNAL_ERROR,
        Asked | D->Mode << 8 | (ULONG)hop << 16 | (ULONG)table << 17, D->Top, Source, (ULONG)Why);
}

static void DvfsRefused(MT_DVFS *D, MT_POWER *P, NTSTATUS St, ULONG Level)
{
    D->Refused++;
    if (D->Refused <= MT_DVFS_REFUSED_FIRST)
        Rec(P, MT_STEP_OPP_REFUSED, St, P->Opp | Level << 8, D->Top | D->Cap << 8 | D->Mode << 16,
            (ULONG)P->On | (ULONG)P->Uncertain << 1 | (ULONG)P->OppFault << 2 | (ULONG)(P->Io.Hop != NULL) << 3,
            D->Refused);
}

static void DvfsCount(MT_DVFS *D, ULONG From, ULONG To)
{
    if (D->PeriodChanges == 0)
        D->PeriodFast = D->PeriodSlow = From;
    if (To < D->PeriodFast)
        D->PeriodFast = To;
    if (To > D->PeriodSlow)
        D->PeriodSlow = To;
    D->PeriodChanges++;
    D->Changes++;
}

NTSTATUS MtDvfsSetOpp(MT_DVFS *D, MT_POWER *P, ULONG Level)
{
    ULONG from;
    BOOLEAN quiet;
    NTSTATUS st;

    if (D->Mode == MT_DVFS_OFF) {
        DvfsRefused(D, P, STATUS_NOT_SUPPORTED, Level);
        return STATUS_NOT_SUPPORTED;
    }
    if (Level < D->Top || Level > MT_OPP_FIXED) {
        DvfsRefused(D, P, STATUS_INVALID_PARAMETER, Level);
        return STATUS_INVALID_PARAMETER;
    }
    if (Level < D->Cap)
        Level = D->Cap;
    quiet = D->Written >= MT_DVFS_REC_FIRST;
    if (D->Mode == MT_DVFS_SHADOW) {
        from = D->Shadow;
        if (Level == from)
            return STATUS_SUCCESS;
        D->Shadow = Level;
        DvfsCount(D, from, Level);
        if (!quiet) {
            D->Written++;
            Rec(P, MT_STEP_OPP, STATUS_SUCCESS, from | Level << 8 | 1u << 23, 0, 0, 0);
        }
        return STATUS_SUCCESS;
    }
    if (P->Uncertain || P->OppFault) {
        DvfsRefused(D, P, STATUS_INVALID_DEVICE_STATE, Level);
        return STATUS_INVALID_DEVICE_STATE;
    }
    from = P->Opp;
    if (Level == from)
        return STATUS_SUCCESS;
    P->OppQuiet = quiet;
    st = MtPowerSetOpp(P, Level, D->Top);
    P->OppQuiet = FALSE;
    if (!NT_SUCCESS(st)) {
        D->Failed++;
        D->Mode = MT_DVFS_OFF;
        return st;
    }
    DvfsCount(D, from, Level);
    if (P->On && !quiet)
        D->Written++;
    return st;
}

ULONG MtDvfsCurrent(const MT_DVFS *D, const MT_POWER *P)
{
    UNREFERENCED_PARAMETER(D);
    return P->Opp;
}

NTSTATUS MtDvfsCap(MT_DVFS *D, MT_POWER *P, ULONG Percent)
{
    ULONG pct = Percent > 100 ? 100u : Percent, was = D->Cap, cur;

    D->CapPercent = pct;
    D->Cap = MtOppCapPercent(pct, D->Top);
    if (D->Cap != was) {
        D->Caps++;
        if (D->CapsWritten < MT_DVFS_REC_FIRST) {
            D->CapsWritten++;
            Rec(P, MT_STEP_OPP_CAP, STATUS_SUCCESS, pct, D->Cap | was << 8, MtOppCapMw(pct, D->Top),
                P->Opp | D->Shadow << 8 | D->Mode << 16);
        }
    }
    if (D->Mode == MT_DVFS_OFF)
        return STATUS_SUCCESS;
    cur = D->Mode == MT_DVFS_SHADOW ? D->Shadow : P->Opp;
    return cur < D->Cap ? MtDvfsSetOpp(D, P, D->Cap) : STATUS_SUCCESS;
}

ULONG MtDvfsTick(MT_DVFS *D, ULONG Cur, ULONG64 BusyUs, ULONG64 SpanUs)
{
    ULONG load = 0, next;

    if (D->Mode == MT_DVFS_OFF)
        return Cur;
    MtGovSample(&D->Gov, BusyUs, SpanUs);
    next = MtGovDecide(&D->Gov, Cur, D->Cap > D->Top ? D->Cap : D->Top, MT_OPP_FIXED, &load);
    if (D->Samples < 0x1000000) {
        InterlockedExchangeAdd(&D->LoadSum, (LONG)load);
        InterlockedIncrement(&D->Samples);
    }
    return next;
}

void MtDvfsSummary(MT_DVFS *D, MT_POWER *P, ULONG NowMs, BOOLEAN Force)
{
    LONG n, sum;

    if (!D->PeriodOpen) {
        D->PeriodOpen = TRUE;
        D->PeriodStartMs = NowMs;
        if (!Force)
            return;
    }
    if (!Force && NowMs - D->PeriodStartMs < MT_DVFS_SUMMARY_MS)
        return;
    n = InterlockedExchange(&D->Samples, 0);
    sum = InterlockedExchange(&D->LoadSum, 0);
    if (D->PeriodChanges != 0 || (Force && n != 0))
        Rec(P, MT_STEP_OPP_SUMMARY, STATUS_SUCCESS, D->PeriodChanges,
            D->PeriodFast | D->PeriodSlow << 8 | (D->Mode == MT_DVFS_SHADOW ? D->Shadow : P->Opp) << 16 | D->Cap << 24,
            (ULONG)(n > 0 ? sum / n : 0) | D->Mode << 8 | (ULONG)(n > 0xFFFF ? 0xFFFF : n) << 16,
            NowMs - D->PeriodStartMs);
    D->PeriodChanges = 0;
    D->PeriodStartMs = NowMs;
}

void MtDvfsStop(MT_DVFS *D, MT_POWER *P)
{
    Rec(P, MT_STEP_DVFS_STOP, STATUS_SUCCESS, D->Changes, D->Refused | D->Failed << 16,
        P->Opp | D->Cap << 8 | D->Mode << 16 | D->Shadow << 24, D->Changes - D->Written);
}
