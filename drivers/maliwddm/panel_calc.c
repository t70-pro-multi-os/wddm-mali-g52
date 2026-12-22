// SPDX-License-Identifier: GPL-2.0
/*
 * The MT6789 panel's brightness curve, DISP_PWM0 values and power
 * sequences (panel_calc.h). Each value names the stock code it reproduces;
 * docs/MT6789-PANEL.md has the files and commits.
 */
#define MT6789_NO_HOST
#include "panel_calc.h"

/* ---- brightness ---- */

/* disp_pwm_sel: clk26m, univpll_d6_d4, osc_d2, osc_d4, osc_d16 (ulposc is
 * 260 MHz). */
const ULONG PnlPwmParentHz[PNL_SRC_PARENTS] = { 26000000u, 104000000u, 130000000u, 65000000u, 16250000u };

#define NSEC_PER_SEC 1000000000ull

/* pwm-mtk-disp.c mtk_disp_pwm_apply: clk_div from the period in cycles
 * over 12 bits, then the period in divided cycles, less one. */
void PnlPwmPair(ULONG Hz, ULONG *Div, ULONG *Period)
{
    ULONG64 cycles = (ULONG64)PNL_PERIOD_NS * Hz / NSEC_PER_SEC;
    ULONG div = (ULONG)(cycles >> 12);
    ULONG64 per = (ULONG64)PNL_PERIOD_NS * Hz / (NSEC_PER_SEC * (div + 1));

    if (per > 0)
        per--;
    *Div = div;
    *Period = (ULONG)per;
}

void PnlPwmIdentify(PNL_PWM *P, ULONG En, ULONG Con0, ULONG Con1)
{
    ULONG div = PNL_CLKDIV(Con0), per = PNL_PERIOD(Con1);

    RtlZeroMemory(P, sizeof(*P));
    P->En = En;
    P->Con0 = Con0;
    P->Con1 = Con1;
    if (per == 0) {
        /* Never programmed: the stock values for clk26m, the mux's reset
         * parent, for which the DT's 39385 ns is 1024 cycles. Whatever the
         * parent, the duty is the same fraction of the period. */
        P->Source = PNL_SRC_SET;
        P->Hz = PnlPwmParentHz[0];
        PnlPwmPair(P->Hz, &P->Div, &P->Period);
        return;
    }
    P->Div = div;
    P->Period = per;
    for (ULONG i = 0; i < PNL_SRC_PARENTS; i++) {
        ULONG d, p;
        PnlPwmPair(PnlPwmParentHz[i], &d, &p);
        if (d == div && p == per) {
            P->Source = 1 + i;
            P->Hz = PnlPwmParentHz[i];
            return;
        }
    }
    P->Source = PNL_SRC_RATIO;
}

BOOLEAN PnlPwmResume(PNL_PWM *P, ULONG En, ULONG Con0, ULONG Con1)
{
    if (En == ~0u || Con0 == ~0u || Con1 == ~0u)
        return FALSE;
    if (!PNL_PERIOD(Con1) && P->Period) {
        /* Restore the divider with the duty, after the link is ready. */
        P->RestoreDiv = TRUE;
        P->Con0Written = FALSE;
    } else {
        PnlPwmIdentify(P, En, Con0, Con1);
    }
    return TRUE;
}

ULONG PnlBrightness(ULONG Percent)
{
    ULONG b;

    if (Percent > 100)
        Percent = 100;
    b = (Percent * PNL_MAX_BRIGHTNESS + 50) / 100;
    return b == 0 ? 1 : b;
}

ULONG PnlHwLevel(ULONG Brightness, ULONG CapPercent)
{
    /* brightness_maptolevel */
    ULONG l = (PNL_MAX_HW * Brightness + PNL_MAX_BRIGHTNESS / 2) / PNL_MAX_BRIGHTNESS;
    ULONG limit;

    if (l == 0)
        return 0;
    /* set_max_brightness: limit_hw_brightness = percent * max / 100 */
    if (CapPercent > 100)
        CapPercent = 100;
    limit = CapPercent * PNL_MAX_HW / 100;
    /* mtk_set_hw_brightness */
    if (l > limit)
        l = limit;
    if (l < PNL_MIN_HW_LEVEL)
        l = PNL_MIN_HW_LEVEL;
    return PNL_MAX_HW / 15 + (l * 79 + 50) / 100;
}

ULONG PnlDutyNs(ULONG Hw)
{
    return (ULONG)((ULONG64)PNL_PERIOD_NS * Hw / PNL_MAX_HW);
}

ULONG PnlHigh(const PNL_PWM *P, ULONG DutyNs)
{
    ULONG64 high;

    if (P->Source == PNL_SRC_RATIO)
        high = (ULONG64)DutyNs * (P->Period + 1) / PNL_PERIOD_NS;
    else
        high = (ULONG64)DutyNs * P->Hz / (NSEC_PER_SEC * (P->Div + 1));
    return high > 0x1FFF ? 0x1FFF : (ULONG)high;
}

ULONG PnlHighFor(const PNL_PWM *P, ULONG Percent, ULONG CapPercent)
{
    return PnlHigh(P, PnlDutyNs(PnlHwLevel(PnlBrightness(Percent), CapPercent)));
}

ULONG PnlPercentOf(const PNL_PWM *P, ULONG High)
{
    if (High == 0)
        return 0;
    for (ULONG p = 0; p <= 100; p++)
        if (PnlHighFor(P, p, 100) >= High)
            return p;
    return 100;
}

ULONG PnlPwmWrite(const PNL_REGS *R, PNL_PWM *P, ULONG High)
{
    ULONG v;

    if (High == 0) {
        R->Wr(R->Ctx, PNL_PWM_EN, R->Rd(R->Ctx, PNL_PWM_EN) & ~1u);
        return R->Rd(R->Ctx, PNL_PWM_CON1);
    }
    if ((P->Source == PNL_SRC_SET || P->RestoreDiv) && !P->Con0Written) {
        v = R->Rd(R->Ctx, PNL_PWM_CON0);
        R->Wr(R->Ctx, PNL_PWM_CON0, (v & ~PNL_CLKDIV_MASK) | (P->Div << 16));
        P->Con0Written = TRUE;
        P->RestoreDiv = FALSE;
    }
    v = R->Rd(R->Ctx, PNL_PWM_CON1);
    R->Wr(R->Ctx, PNL_PWM_CON1, (v & ~(PNL_PERIOD_MASK | PNL_HIGH_MASK)) | P->Period | (High << 16));
    v = R->Rd(R->Ctx, PNL_PWM_COMMIT);
    R->Wr(R->Ctx, PNL_PWM_COMMIT, v | 1u);
    R->Wr(R->Ctx, PNL_PWM_COMMIT, v & ~1u);
    R->Wr(R->Ctx, PNL_PWM_EN, R->Rd(R->Ctx, PNL_PWM_EN) | 1u);
    return R->Rd(R->Ctx, PNL_PWM_CON1);
}

/* ---- the GPIOs ---- */

const UCHAR PnlPin[PNL_ROLES] = { 37, 43, 15, 3, 155, 49, 153, 36 };

NTSTATUS PnlMatchPins(const UCHAR *Pins, ULONG Count, UCHAR *Role, ULONG *Have)
{
    NTSTATUS st = STATUS_SUCCESS;

    *Have = 0;
    for (ULONG i = 0; i < Count; i++) {
        ULONG r = 0;
        while (r < PNL_ROLES && PnlPin[r] != Pins[i])
            r++;
        if (r == PNL_ROLES || (*Have & PNL_ROLE(r)) != 0) {
            Role[i] = (UCHAR)PNL_ROLES;
            st = STATUS_DEVICE_CONFIGURATION_ERROR;
            continue;
        }
        Role[i] = (UCHAR)r;
        *Have |= PNL_ROLE(r);
    }
    return st;
}

/* ---- the sequences ---- */

static void Rec(PNL *P, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    if (P->Io.Rec != NULL)
        P->Io.Rec(P->Io.Ctx, Step, St, A, B, C, D);
}

static ULONG Elapsed(PNL *P, ULONG Since)
{
    return P->Io.NowMs(P->Io.Ctx) - Since;
}

typedef struct _PNL_PIN_STEP {
    UCHAR Role, Level;
    USHORT SleepMs;             /* after the write */
} PNL_PIN_STEP;

/* jdi_unprepare: edp_en and bl_power, then lcm_power_ctrl(0). The 510 ms
 * at its end is kept as a gap before the next prepare (PnlOn) instead. */
static const PNL_PIN_STEP BlOff[] = {
    { PNL_EDP_EN, 0, PNL_MS_EDP_EN_OFF }, { PNL_BL_POWER, 0, PNL_MS_BL_OFF },
};
static const PNL_PIN_STEP RailsOff[] = {
    { PNL_EDP_RST, 0, 0 }, { PNL_VDD12, 0, 0 }, { PNL_AVEE, 0, PNL_MS_AVEE_OFF },
    { PNL_VDD33, 0, PNL_MS_VDD33_OFF }, { PNL_VDD18, 0, PNL_MS_VDD18_OFF }, { PNL_AVDD, 0, 0 },
};
/* jdi_prepare: lcm_power_ctrl(1), then bl_power (RailsOn's last entry, left
 * out when going back to dark). */
static const PNL_PIN_STEP RailsOn[] = {
    { PNL_EDP_RST, 1, PNL_MS_RST_ON }, { PNL_AVDD, 1, 0 }, { PNL_VDD18, 1, 0 }, { PNL_VDD33, 1, 0 },
    { PNL_AVEE, 1, 0 }, { PNL_VDD12, 1, 0 }, { PNL_EDP_RST, 0, 0 }, { PNL_BL_POWER, 1, 0 },
};

/* The writes of Steps in order; the first that fails is recorded and ends
 * them. *Done: the roles written. */
static NTSTATUS RunPins(PNL *P, const PNL_PIN_STEP *Steps, ULONG Count, ULONG *Done)
{
    *Done = 0;
    for (ULONG i = 0; i < Count; i++) {
        NTSTATUS st = P->Io.GpioWr(P->Io.Ctx, Steps[i].Role, Steps[i].Level);
        if (!NT_SUCCESS(st)) {
            Rec(P, MT_STEP_PANEL_GPIO, st, Steps[i].Role, PnlPin[Steps[i].Role], Steps[i].Level, i);
            return st;
        }
        *Done |= PNL_ROLE(Steps[i].Role);
        if (Steps[i].SleepMs != 0)
            P->Io.SleepMs(P->Io.Ctx, Steps[i].SleepMs);
    }
    return STATUS_SUCCESS;
}

/* The connections of Roles, recorded when one fails or one more opened. */
static NTSTATUS Open(PNL *P, ULONG Roles)
{
    ULONG opened = P->Open;
    NTSTATUS st = P->Io.GpioOpen(P->Io.Ctx, Roles, &opened);

    if (!NT_SUCCESS(st) || opened != P->Open)
        Rec(P, MT_STEP_PANEL_GPIO_OPEN, st, Roles, opened, P->Open, 0);
    P->Open = opened;
    return st;
}

static ULONG DsiRd(PNL *P, ULONG Off)
{
    return P->Io.Dsi.Rd(P->Io.Dsi.Ctx, Off);
}

static void DsiWr(PNL *P, ULONG Off, ULONG V)
{
    P->Io.Dsi.Wr(P->Io.Dsi.Ctx, Off, V);
}

static void DsiMask(PNL *P, ULONG Off, ULONG Clear, ULONG Set)
{
    DsiWr(P, Off, (DsiRd(P, Off) & ~Clear) | Set);
}

/* mtk_dsi.c: TXRX_CTRL, PSCTRL, VSA/VBP/VFP/VACT_NL, HSA/HBP/HFP_WC,
 * PHY_TIMECON0..3. Only the static configuration, never IRQ or command state. */
static const ULONG TimingOffsets[] = {
    0x018, 0x01C, 0x020, 0x024, 0x028, 0x02C, 0x050, 0x054, 0x058, 0x110, 0x114, 0x118, 0x11C
};
C_ASSERT(ARRAYSIZE(TimingOffsets) == PNL_TIMINGS);

static BOOLEAN DsiStreaming(PNL *P)
{
    ULONG mode, start;
    if (P->Io.Dsi.Rd == NULL)
        return FALSE;
    mode = DsiRd(P, PNL_DSI_MODE_CTRL);
    start = DsiRd(P, PNL_DSI_START);
    return mode != ~0u && start != ~0u && (mode & 3u) != 0 && (start & 1u) != 0;
}

static ULONG DsiChanges(PNL *P)
{
    ULONG changed = 0, seen = 0;
    for (ULONG i = 0; i < PNL_TIMINGS; ++i) {
        ULONG v = DsiRd(P, TimingOffsets[i]);
        if (v == ~0u)
            return ~0u;
        seen |= v;
        if (v != P->Timing[i])
            changed |= 1u << i;
    }
    /* With no readable timing at all, the clock/domain or PHY may be
     * down. That is not something the panel owner can bring back. */
    return seen ? changed : ~0u;
}

static BOOLEAN DsiReadable(PNL *P)
{
    return P->Io.Dsi.Rd && DsiRd(P, PNL_DSI_MODE_CTRL) != ~0u && DsiRd(P, PNL_DSI_START) != ~0u &&
        DsiRd(P, PNL_DSI_PHY_LCCON) != ~0u && DsiRd(P, PNL_DSI_PHY_LD0CON) != ~0u &&
        DsiRd(P, PNL_DSI_CON_CTRL) != ~0u && DsiRd(P, PNL_DSI_TIME_CON0) != ~0u &&
        DsiRd(P, PNL_DSI_INTSTA) != ~0u && DsiChanges(P) != ~0u;
}

BOOLEAN PnlDsiFound(PNL *P)
{
    ULONG lc, ld;
    if (!DsiStreaming(P))
        return FALSE;
    lc = DsiRd(P, PNL_DSI_PHY_LCCON);
    ld = DsiRd(P, PNL_DSI_PHY_LD0CON);
    if ((lc | ld) & 2u)
        return FALSE;
    for (ULONG i = 0; i < PNL_TIMINGS; ++i) {
        P->Timing[i] = DsiRd(P, TimingOffsets[i]);
        if (P->Timing[i] == ~0u)
            return FALSE;
    }
    if (!(P->Timing[5] & 0x7fffu))
        return FALSE;
    P->Mode = DsiRd(P, PNL_DSI_MODE_CTRL) & 3u;
    P->Lccon = lc;
    P->Ld0con = ld;
    return TRUE;
}

/* Stop video and leave the lanes at LP-11 until the rails are down. */
static NTSTATUS DsiStop(PNL *P)
{
    ULONG mode = DsiRd(P, PNL_DSI_MODE_CTRL), polls, sta = 0;
    NTSTATUS st = STATUS_SUCCESS;

    if (!DsiReadable(P) || (mode & 3u) == 0) {
        st = STATUS_INVALID_DEVICE_STATE;
        goto out;
    }
    DsiWr(P, PNL_DSI_MODE_CTRL, mode & ~3u);
    for (polls = 0; polls < PNL_DSI_BUSY_POLLS; polls++) {
        sta = DsiRd(P, PNL_DSI_INTSTA);
        if ((sta & PNL_DSI_BUSY) == 0)
            break;
        P->Io.SleepMs(P->Io.Ctx, 1);
    }
    if (polls == PNL_DSI_BUSY_POLLS) {
        DsiWr(P, PNL_DSI_MODE_CTRL, mode);
        st = STATUS_IO_TIMEOUT;
        Rec(P, MT_STEP_PANEL_OFF_DSI, st, mode, polls, sta, 0);
        return st;
    }
    if (DsiRd(P, PNL_DSI_MODE_CTRL) & 3u) {
        st = STATUS_DEVICE_HARDWARE_ERROR;
        goto out;
    }
    DsiMask(P, PNL_DSI_START, 1u, 0);
    DsiMask(P, PNL_DSI_PHY_LCCON, 1u, 0);
    DsiMask(P, PNL_DSI_PHY_LD0CON, 1u, 0);
    P->Io.SleepMs(P->Io.Ctx, 1);
    if ((DsiRd(P, PNL_DSI_MODE_CTRL) & 3u) || (DsiRd(P, PNL_DSI_START) & 1u))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    Rec(P, MT_STEP_PANEL_OFF_DSI, st, mode, polls, sta,
        DsiRd(P, PNL_DSI_PHY_LCCON) | DsiRd(P, PNL_DSI_PHY_LD0CON) << 8);
    return st;
out:
    Rec(P, MT_STEP_PANEL_OFF_DSI, st, mode, 0, DsiRd(P, PNL_DSI_INTSTA), 0);
    return st;
}

/* LK operation 8, after unprepare. The MIPI TX PHY remains powered. */
static NTSTATUS DsiSleep(PNL *P)
{
    ULONG lc, ld;
    NTSTATUS st;
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_ULPS, STATUS_PENDING, 0, 0, 0, 0);
    DsiMask(P, PNL_DSI_PHY_LD0CON, 3u, 0);
    DsiMask(P, PNL_DSI_PHY_LD0CON, 0, 2u);
    DsiMask(P, PNL_DSI_PHY_LCCON, 3u, 0);
    DsiMask(P, PNL_DSI_PHY_LCCON, 0, 2u);
    P->Io.SleepMs(P->Io.Ctx, 1);
    lc = DsiRd(P, PNL_DSI_PHY_LCCON);
    ld = DsiRd(P, PNL_DSI_PHY_LD0CON);
    st = (lc & 3u) == 2u && (ld & 3u) == 2u ? STATUS_SUCCESS : STATUS_DEVICE_HARDWARE_ERROR;
    Rec(P, MT_STEP_PANEL_ULPS, st, lc, ld, 0, 0);
    return st;
}

/* Restore only lost settings on an idle controller. Leave video stopped
 * and both lanes at LP-11 before the bridge comes out of reset. */
static NTSTATUS DsiPrepare(PNL *P)
{
    ULONG changed, left, lc, ld;
    NTSTATUS st = STATUS_SUCCESS;
    if (P->Io.Dsi.Rd == NULL || !P->Mode)
        return STATUS_INVALID_DEVICE_STATE;
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_PREPARE, STATUS_PENDING, P->Mode, 0, 0, 0);
    changed = DsiChanges(P);
    if (changed == ~0u || !DsiReadable(P) || (DsiRd(P, PNL_DSI_INTSTA) & PNL_DSI_BUSY)) {
        Rec(P, MT_STEP_PANEL_PREPARE, STATUS_DEVICE_NOT_READY, changed, 0, 0, 0);
        return STATUS_DEVICE_NOT_READY;
    }
    DsiMask(P, PNL_DSI_START, 1u, 0);
    DsiMask(P, PNL_DSI_MODE_CTRL, 3u, 0);
    for (ULONG i = 0; i < PNL_TIMINGS; ++i)
        if (changed & (1u << i))
            DsiWr(P, TimingOffsets[i], P->Timing[i]);
    left = DsiChanges(P);
    if (changed || left)
        Rec(P, MT_STEP_PANEL_TIMING, left ? STATUS_DEVICE_HARDWARE_ERROR : STATUS_SUCCESS,
            changed, left, P->Timing[5], DsiRd(P, TimingOffsets[5]));
    if (left) {
        Rec(P, MT_STEP_PANEL_PREPARE, STATUS_DEVICE_HARDWARE_ERROR, changed, left, 0, 0);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    DsiMask(P, PNL_DSI_MODE_CTRL, 0, PNL_DSI_SLEEP_MODE);
    DsiMask(P, PNL_DSI_TIME_CON0, 0xFFFFu, PNL_DSI_WAKEUP_PRD);
    DsiMask(P, PNL_DSI_START, PNL_DSI_SLEEPOUT_START, 0);
    DsiMask(P, PNL_DSI_START, 0, PNL_DSI_SLEEPOUT_START);
    P->Io.SleepMs(P->Io.Ctx, 1);
    DsiMask(P, PNL_DSI_START, PNL_DSI_SLEEPOUT_START, 0);
    DsiMask(P, PNL_DSI_MODE_CTRL, PNL_DSI_SLEEP_MODE, 0);
    DsiWr(P, PNL_DSI_PHY_LD0CON, P->Ld0con & ~1u);
    DsiWr(P, PNL_DSI_PHY_LCCON, P->Lccon & ~1u);
    DsiMask(P, PNL_DSI_CON_CTRL, 0, 1u);
    DsiMask(P, PNL_DSI_CON_CTRL, 1u, 0);
    lc = DsiRd(P, PNL_DSI_PHY_LCCON);
    ld = DsiRd(P, PNL_DSI_PHY_LD0CON);
    if (((lc | ld) & 3u) != 0 || (DsiRd(P, PNL_DSI_MODE_CTRL) & 3u) || (DsiRd(P, PNL_DSI_START) & 1u))
        st = STATUS_DEVICE_HARDWARE_ERROR;
    Rec(P, MT_STEP_PANEL_PREPARE, st, changed, left, lc, ld);
    return st;
}

static NTSTATUS DsiStart(PNL *P)
{
    NTSTATUS st = STATUS_SUCCESS;
    ULONG mode, start;
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_ON_DSI, STATUS_PENDING, 0, 0, 0, 0);
    DsiMask(P, PNL_DSI_MODE_CTRL, 3u, P->Mode);
    DsiMask(P, PNL_DSI_PHY_LD0CON, 0, P->Ld0con & 1u);
    DsiMask(P, PNL_DSI_PHY_LCCON, 0, P->Lccon & 1u);
    DsiMask(P, PNL_DSI_START, 1u, 0);
    DsiMask(P, PNL_DSI_START, 0, 1u);
    mode = DsiRd(P, PNL_DSI_MODE_CTRL);
    start = DsiRd(P, PNL_DSI_START);
    if ((mode & 3u) != P->Mode || !DsiStreaming(P) || DsiChanges(P) ||
        DsiRd(P, PNL_DSI_PHY_LCCON) != P->Lccon || DsiRd(P, PNL_DSI_PHY_LD0CON) != P->Ld0con)
        st = STATUS_DEVICE_HARDWARE_ERROR;
    Rec(P, MT_STEP_PANEL_ON_DSI, st, mode, start,
        DsiRd(P, PNL_DSI_PHY_LCCON) | DsiRd(P, PNL_DSI_PHY_LD0CON) << 8, DsiRd(P, PNL_DSI_INTSTA));
    return st;
}

/* The 510 ms between the rails going off and the next prepare. Returns
 * the ms waited. */
static ULONG RailsGap(PNL *P)
{
    ULONG gone, wait = 0;

    if (P->OffAtValid) {
        gone = Elapsed(P, P->OffAt);
        if (gone < PNL_MS_RAILS_OFF) {
            wait = PNL_MS_RAILS_OFF - gone;
            P->Io.SleepMs(P->Io.Ctx, wait);
        }
        P->OffAtValid = FALSE;
    }
    return wait;
}

static NTSTATUS RailsDown(PNL *P, ULONG *Done)
{
    NTSTATUS st = RunPins(P, RailsOff, ARRAYSIZE(RailsOff), Done);

    /* From the last write, whether or not all went: what may be off is
     * given its 510 ms before it is powered again. */
    P->OffAt = P->Io.NowMs(P->Io.Ctx);
    P->OffAtValid = TRUE;
    return st;
}

static NTSTATUS RailsUp(PNL *P, BOOLEAN BlPower, ULONG *Done)
{
    return RunPins(P, RailsOn, ARRAYSIZE(RailsOn) - (BlPower ? 0 : 1), Done);
}

/* jdi_enable's delayed work: edp_en 500 ms after the link starts; bl_power
 * first when only the backlight was off. */
static NTSTATUS BacklightUp(PNL *P, BOOLEAN BlPower, ULONG *Done)
{
    static const PNL_PIN_STEP bl = { PNL_BL_POWER, 1, 0 }, en = { PNL_EDP_EN, 1, 0 };
    ULONG d = 0;
    NTSTATUS st = STATUS_SUCCESS;

    *Done = 0;
    if (BlPower)
        st = RunPins(P, &bl, 1, Done);
    if (NT_SUCCESS(st)) {
        P->Io.SleepMs(P->Io.Ctx, PNL_MS_ENABLE);
        st = RunPins(P, &en, 1, &d);
        *Done |= d;
    }
    return st;
}

/* Back to dark with the rails off from anything (a failed on, a failed
 * off's way back): the backlight pins, the link if it streams, the rails.
 * Every step is tried; the first failure is returned. */
static NTSTATUS DownToOff(PNL *P)
{
    NTSTATUS st, first;
    ULONG done;

    P->Io.Backlight(P->Io.Ctx, FALSE);
    first = RunPins(P, BlOff, ARRAYSIZE(BlOff), &done);
    if (!DsiReadable(P))
        return NT_SUCCESS(first) ? STATUS_DEVICE_NOT_READY : first;
    if (DsiStreaming(P)) {
        st = DsiStop(P);
        if (!NT_SUCCESS(st))
            return NT_SUCCESS(first) ? st : first;
    }
    st = RailsDown(P, &done);
    if (NT_SUCCESS(st))
        st = DsiSleep(P);
    return NT_SUCCESS(first) ? st : first;
}

NTSTATUS PnlOff(PNL *P)
{
    ULONG t0 = P->Io.NowMs(P->Io.Ctx), from = P->State, depth = P->Depth, done = 0;
    NTSTATUS st = STATUS_SUCCESS, back;

    if (from == PNL_DARK || from == PNL_OFF)
        return STATUS_SUCCESS;
    P->Offs++;
    if (from == PNL_BROKEN) {
        /* Nothing is known: every step, from wherever the pins are. */
        Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_OFF_BL, STATUS_PENDING, depth, from, 0, 0);
        if (depth >= PNL_DEPTH_BACKLIGHT) {
            st = Open(P, depth == PNL_DEPTH_PANEL ? PNL_ALL_ROLES : PNL_BL_ROLES);
            if (!NT_SUCCESS(st)) {
                P->Io.Backlight(P->Io.Ctx, FALSE);
                Rec(P, MT_STEP_PANEL_OFF, st, depth, P->State, Elapsed(P, t0), P->Offs);
                return st;
            }
        }
        if (depth == PNL_DEPTH_PANEL) {
            st = DownToOff(P);
            P->State = NT_SUCCESS(st) ? PNL_OFF : PNL_BROKEN;
        } else {
            P->Io.Backlight(P->Io.Ctx, FALSE);
            if (depth == PNL_DEPTH_BACKLIGHT)
                st = RunPins(P, BlOff, ARRAYSIZE(BlOff), &done);
            P->State = NT_SUCCESS(st) ? PNL_DARK : PNL_BROKEN;
            P->DarkDepth = depth;
        }
        Rec(P, MT_STEP_PANEL_OFF, st, depth, P->State, Elapsed(P, t0), P->Offs);
        return st;
    }

    /* The backlight: DISP_PWM0, then edp_en and bl_power. */
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_OFF_BL, STATUS_PENDING, depth, from, 0, 0);
    P->Io.Backlight(P->Io.Ctx, FALSE);
    if (depth >= PNL_DEPTH_BACKLIGHT) {
        st = Open(P, PNL_BL_ROLES);
        if (!NT_SUCCESS(st)) {
            /* Dark by the PWM alone; the pins are tried again next time. */
            depth = PNL_DEPTH_PWM;
        } else {
            st = RunPins(P, BlOff, ARRAYSIZE(BlOff), &done);
        }
    }
    Rec(P, MT_STEP_PANEL_OFF_BL, (NT_SUCCESS(st) || depth == PNL_DEPTH_PWM) ? STATUS_SUCCESS : st, depth, done,
        Elapsed(P, t0), 0);
    if (depth == PNL_DEPTH_PWM) {
        /* A failed open is returned, with the panel dark. */
        P->State = PNL_DARK;
        P->DarkDepth = PNL_DEPTH_PWM;
        goto done;
    }
    if (!NT_SUCCESS(st)) {
        /* Lit again: bl_power, edp_en, the PWM. */
        back = BacklightUp(P, TRUE, &done);
        if (NT_SUCCESS(back) && !P->AdapterOff && !P->ChildOff)
            P->Io.Backlight(P->Io.Ctx, TRUE);
        P->State = NT_SUCCESS(back) ? PNL_LIT : PNL_BROKEN;
        P->Unwinds++;
        Rec(P, MT_STEP_PANEL_UNWIND, back, MT_STEP_PANEL_OFF_BL, P->State, done, 0);
        goto done;
    }
    P->State = PNL_DARK;
    P->DarkDepth = PNL_DEPTH_BACKLIGHT;
    if (depth < PNL_DEPTH_PANEL)
        goto done;

    /* The link, once every rail's connection is open. */
    st = Open(P, PNL_ALL_ROLES);
    if (!NT_SUCCESS(st))
        goto done;              /* dark with the backlight off */
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_OFF_DSI, STATUS_PENDING, 0, 0, 0, 0);
    st = DsiStop(P);
    if (!NT_SUCCESS(st))
        goto done;              /* still streaming: dark with the backlight off */

    /* The rails. */
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_OFF_RAILS, STATUS_PENDING, 0, 0, 0, 0);
    st = RailsDown(P, &done);
    Rec(P, MT_STEP_PANEL_OFF_RAILS, st, done, 0, Elapsed(P, t0), 0);
    if (!NT_SUCCESS(st)) {
        /* Back to streaming with the backlight off. */
        ULONG waited = RailsGap(P);
        back = RailsUp(P, FALSE, &done);
        if (NT_SUCCESS(back))
            back = DsiStart(P);
        P->State = NT_SUCCESS(back) ? PNL_DARK : PNL_BROKEN;
        P->Unwinds++;
        Rec(P, MT_STEP_PANEL_UNWIND, back, MT_STEP_PANEL_OFF_RAILS, P->State, done, waited);
        goto done;
    }
    st = DsiSleep(P);
    P->State = NT_SUCCESS(st) ? PNL_OFF : PNL_BROKEN;
done:
    Rec(P, MT_STEP_PANEL_OFF, st, P->State == PNL_OFF ? PNL_DEPTH_PANEL : P->DarkDepth, P->State,
        Elapsed(P, t0), P->Offs);
    return st;
}

NTSTATUS PnlOn(PNL *P)
{
    ULONG t0 = P->Io.NowMs(P->Io.Ctx), from = P->State, depth, done = 0, waited = 0;
    NTSTATUS st = STATUS_SUCCESS, back;
    ULONG failed = 0;

    if (from == PNL_LIT)
        return STATUS_SUCCESS;
    P->Ons++;
    depth = from == PNL_DARK ? P->DarkDepth : from == PNL_OFF ? PNL_DEPTH_PANEL : P->Depth;

    if (P->Mode && !DsiReadable(P)) {
        st = STATUS_DEVICE_NOT_READY;
        Rec(P, MT_STEP_PANEL_PREPARE, st, ~0u, ~0u, 0, 0);
        goto out;
    }

    /* Never start a sequence without all the connections it needs. */
    if (depth >= PNL_DEPTH_BACKLIGHT) {
        st = Open(P, depth == PNL_DEPTH_PANEL ? PNL_ALL_ROLES : PNL_BL_ROLES);
        if (!NT_SUCCESS(st))
            goto out;
    }

    /* Even a shallow off may find the video engine stopped. Do not
     * cycle the rails to recover a link when this off left them up. */
    if (depth == PNL_DEPTH_PANEL || (P->Mode &&
        (!DsiStreaming(P) || (DsiRd(P, PNL_DSI_MODE_CTRL) & 3u) != P->Mode ||
         DsiRd(P, PNL_DSI_PHY_LCCON) != P->Lccon || DsiRd(P, PNL_DSI_PHY_LD0CON) != P->Ld0con ||
         DsiChanges(P)))) {
        if (DsiStreaming(P)) {
            Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_OFF_DSI, STATUS_PENDING, 0, 0, 0, 0);
            st = DsiStop(P);
            if (!NT_SUCCESS(st))
                goto out;
        }
        waited = RailsGap(P);
        st = DsiPrepare(P);
        if (!NT_SUCCESS(st)) {
            /* No rail has been raised. Do not write to an unresponsive
             * controller, and allow the next D0 to retry. */
            if (depth == PNL_DEPTH_PANEL)
                P->State = PNL_BROKEN;
            goto out;
        }
        if (depth == PNL_DEPTH_PANEL) {
            Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_ON_RAILS, STATUS_PENDING, from, 0, 0, 0);
            st = RailsUp(P, TRUE, &done);
            Rec(P, MT_STEP_PANEL_ON_RAILS, st, done, waited, Elapsed(P, t0), 0);
            if (!NT_SUCCESS(st)) {
                failed = MT_STEP_PANEL_ON_RAILS;
                goto back;
            }
        }
        st = DsiStart(P);
        if (!NT_SUCCESS(st)) {
            failed = MT_STEP_PANEL_ON_DSI;
            if (depth == PNL_DEPTH_PANEL)
                goto back;
            goto out;
        }
    }

    /* The backlight: edp_en 500 ms after the link, then the PWM. */
    Rec(P, MT_STEP_BEGIN | MT_STEP_PANEL_ON_BL, STATUS_PENDING, depth, 0, 0, 0);
    if (depth >= PNL_DEPTH_BACKLIGHT)
        st = BacklightUp(P, depth == PNL_DEPTH_BACKLIGHT, &done);
    if (NT_SUCCESS(st))
        P->Io.Backlight(P->Io.Ctx, TRUE);
    Rec(P, MT_STEP_PANEL_ON_BL, st, depth, done, Elapsed(P, t0), 0);
    if (!NT_SUCCESS(st)) {
        failed = MT_STEP_PANEL_ON_BL;
        goto back;
    }
    P->State = PNL_LIT;
    goto out;

back:
    /* Dark again, as far as this on had come from. */
    if (depth == PNL_DEPTH_PANEL) {
        back = DownToOff(P);
        P->State = NT_SUCCESS(back) ? PNL_OFF : PNL_BROKEN;
    } else {
        P->Io.Backlight(P->Io.Ctx, FALSE);
        back = RunPins(P, BlOff, ARRAYSIZE(BlOff), &done);
        P->State = NT_SUCCESS(back) ? PNL_DARK : PNL_BROKEN;
        P->DarkDepth = depth;
    }
    P->Unwinds++;
    Rec(P, MT_STEP_PANEL_UNWIND, back, failed, P->State, done, 0);
out:
    Rec(P, MT_STEP_PANEL_ON, st, depth, P->State, Elapsed(P, t0), P->Ons);
    return st;
}

/* Child changes while the adapter is away update intent only. The panel
 * stays as it is during adapter-only idle, and for a hibernation, whose
 * progress the power manager shows after the adapter was told ("it should
 * not power down the display adapter", DxgkDdiSetPowerState). Any other
 * system transition prepares it for sleep. After either it is rechecked in
 * D0, and left alone until DISP_PWM0 can be read. */
NTSTATUS PnlPower(PNL *P, BOOLEAN Adapter, BOOLEAN On, ULONG Action)
{
    NTSTATUS st = STATUS_SUCCESS;
    ULONG was = P->State;
    BOOLEAN away = P->AdapterOff || P->AdapterResume;
    ULONG request = (Adapter ? 1u : 0u) | (On ? 2u : 0u);

    if (Adapter) {
        P->AdapterOff = !On;
        if (!On && Action != PNL_ACTION_NONE)
            P->AdapterResume = TRUE;
        if (!On && (Action == PNL_ACTION_NONE || Action == PNL_ACTION_HIBERNATE))
            goto out;
    } else {
        P->ChildOff = !On;
    }
    if (away && P->AdapterOff)
        goto out;

    if (P->AdapterResume && !P->AdapterOff) {
        ULONG mode = 0, start = 0;
        if (!P->Io.PwmBack(P->Io.Ctx)) {
            st = STATUS_DEVICE_NOT_READY;
            goto out;
        }
        P->AdapterResume = FALSE;
        if (P->Io.Dsi.Rd != NULL) {
            mode = DsiRd(P, PNL_DSI_MODE_CTRL);
            start = DsiRd(P, PNL_DSI_START);
        }
        /* Even a newly lit firmware display must remain dark until the
         * child and adapter agree. */
        P->Io.Backlight(P->Io.Ctx, FALSE);
        if (P->State == PNL_LIT ||
            (P->State == PNL_OFF && DsiStreaming(P)))
            P->State = PNL_BROKEN;
        Rec(P, MT_STEP_PANEL_FOUND, P->Mode && !DsiReadable(P) ?
            STATUS_DEVICE_NOT_READY : STATUS_SUCCESS, was, P->State, mode, (start & 0xffu) | P->Open << 8);
    }

    if (P->AdapterOff || P->ChildOff) {
        st = PnlOff(P);
        if (!NT_SUCCESS(st) && P->State == PNL_LIT) {
            /* Pin rollback restored a lit panel. Keep at least PWM off. */
            P->Io.Backlight(P->Io.Ctx, FALSE);
            P->State = PNL_DARK;
            P->DarkDepth = PNL_DEPTH_PWM;
        }
    } else {
        st = PnlOn(P);
    }
out:
    Rec(P, MT_STEP_PANEL_POWER, st, request, Action, (P->AdapterOff ? 1u : 0u) | (P->ChildOff ? 2u : 0u),
        was | (P->State << 8));
    return st;
}

/* The pins and the link need what a stopped system has not: the GPIO
 * driver, and time. */
BOOLEAN PnlBugcheck(const PNL *P, BOOLEAN Dark, const PNL_REGS *R, PNL_PWM *Pwm, ULONG High)
{
    if (P->State == PNL_LIT && !Dark)
        return TRUE;
    return P->State == PNL_DARK && P->DarkDepth == PNL_DEPTH_PWM && !P->AdapterOff && !P->AdapterResume &&
           R->Rd != NULL && PNL_HIGH(PnlPwmWrite(R, Pwm, High)) == High;
}
