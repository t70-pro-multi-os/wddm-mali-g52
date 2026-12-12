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
 *   - the operating point: the module's table, row MT_OPP_FIXED.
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

    P->IoErr = STATUS_SUCCESS;
    S->Sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    S->Sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    for (ULONG n = 0; n < 4; n++)
        S->Con[n] = Rd(P, MT_R_SPM, SPM_PWR_CON(n));
    st = Step(P, MT_STEP_SURVEY_SPM, STATUS_SUCCESS, S->Sta, S->Sta2, S->Con[0] | S->Con[1] << 16,
              S->Con[2] | S->Con[3] << 16);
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
    st = Step(P, MT_STEP_SURVEY_CLK, STATUS_SUCCESS, S->Clk, S->Pll0, S->Pll1, S->Pll3);
    if (!NT_SUCCESS(st))
        return st;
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

NTSTATUS MtPowerOff(MT_POWER *P)
{
    NTSTATUS first = STATUS_SUCCESS, st;
    ULONG sta, sta2, con[4], clk, c0, c3, n;
    BOOLEAN top;

    P->On = FALSE;
    P->Hz = 0;
    P->FailStep = 0;
    if (P->Uncertain)
        return STATUS_INVALID_DEVICE_STATE;

    /* MFG_TOP answers only with everything under it on. */
    P->IoErr = STATUS_SUCCESS;
    sta = Rd(P, MT_R_SPM, SPM_PWR_STATUS);
    sta2 = Rd(P, MT_R_SPM, SPM_PWR_STATUS_2ND);
    for (n = 0; n < 4; n++)
        con[n] = Rd(P, MT_R_SPM, SPM_PWR_CON(n));
    clk = Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG);
    c0 = Rd(P, MT_R_APMIXED, MFGPLL_CON0);
    c3 = Rd(P, MT_R_APMIXED, MFGPLL_CON3);
    if (!NT_SUCCESS(P->IoErr)) {
        /* Not even the state can be read: nothing may be touched. */
        P->Uncertain = TRUE;
        return Step(P, MT_STEP_OFF_DONE, P->IoErr, sta, sta2, clk, c0);
    }
    top = (sta & sta2 & MFG_ALL) == MFG_ALL && !(clk & MFG_REF_PDN) && (clk & MFG_PLL_SEL) && (c0 & 1) &&
          (c3 & 3) == 1;
    for (n = 0; n < 4; n++)
        if ((con[n] & (PWR_CON_BITS | PWR_SRAM_PDN_ACK)) != PWR_CON_ON)
            top = FALSE;

    if (top) {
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
    st = RailOff(P, 1);
    Keep(&first, st);
    if (NT_SUCCESS(st))
        Keep(&first, RailOff(P, 0));    /* never VGPU off under a VSRAM_GPU still on */
    P->IoErr = STATUS_SUCCESS;
    (void)Step(P, MT_STEP_OFF_DONE, first, Rd(P, MT_R_SPM, SPM_PWR_STATUS), Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG),
               Rd(P, MT_R_APMIXED, MFGPLL_CON0), P->FailStep);
    return first;
}

NTSTATUS MtPowerOn(MT_POWER *P)
{
    const MT_OPP *o = &MtOpp[MT_OPP_FIXED];
    ULONG sel[2], con1 = MtPllCon1(o->Khz, o->Posdiv), failed;
    SURVEY s;
    NTSTATUS st;

    if (P->On)
        return STATUS_SUCCESS;
    P->FailStep = 0;
    if (P->Uncertain)
        return STATUS_INVALID_DEVICE_STATE;
    if (!MtRailSel(o->VgpuUv, &sel[0]) || !MtRailSel(o->VsramUv, &sel[1]) ||
        !MtRailPairInTable(o->VgpuUv, o->VsramUv) || con1 == 0)
        return STATUS_INTERNAL_ERROR;

    st = Survey(P, &s);
    if (!NT_SUCCESS(st))
        return st;
    if (AnyOn(&s)) {
        Rec(P, MT_STEP_CLEAR | MT_STEP_BEGIN, STATUS_PENDING, 0, 0, 0, 0);
        st = MtPowerOff(P);
        Rec(P, MT_STEP_CLEAR, st, P->FailStep, P->Uncertain, 0, 0);
        if (!NT_SUCCESS(st))
            return st;
    }

    st = RailSelect(P, sel);
    if (NT_SUCCESS(st))
        st = RailOn(P, 0, sel[0]);
    if (NT_SUCCESS(st))
        st = RailOn(P, 1, sel[1]);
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
    if (NT_SUCCESS(st))
        st = Bg3dOn(P);
    if (NT_SUCCESS(st))
        st = MfgTopConfig(P);
    if (NT_SUCCESS(st))
        st = MfgTopDcm(P);
    if (NT_SUCCESS(st)) {
        P->On = TRUE;
        P->Hz = MtPllHz(con1);
        P->IoErr = STATUS_SUCCESS;
        Rec(P, MT_STEP_ON_DONE, STATUS_SUCCESS, Rd(P, MT_R_SPM, SPM_PWR_STATUS),
            Rd(P, MT_R_TOPCKGEN, TOP_CLK_CFG), Rd(P, MT_R_APMIXED, MFGPLL_CON1), P->Hz);
        return STATUS_SUCCESS;
    }

    failed = P->FailStep;
    Rec(P, MT_STEP_UNWIND | MT_STEP_BEGIN, STATUS_PENDING, failed, 0, 0, 0);
    {
        NTSTATUS off = MtPowerOff(P);
        Rec(P, MT_STEP_UNWIND, off, failed, P->FailStep, P->Uncertain, 0);
    }
    P->FailStep = failed;
    return st;
}
