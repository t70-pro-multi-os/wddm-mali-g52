// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/panel_calc.c on the host: the brightness curve against
 * values worked from the stock drivers' arithmetic, DISP_PWM0's register
 * writes, the pin list's checks, and the panel's off and on sequences
 * against a model of the pins, DSI0 and the clock, with a failure put in at
 * every step. After every sequence the model's pins, link and backlight
 * must agree with the state the sequence reports: nothing is left half
 * done.
 */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MT6789_NO_HOST
#include "panel_calc.h"

static int fails, checks;

#define CHECK(c, ...)                                                                                              \
    do {                                                                                                           \
        checks++;                                                                                                  \
        if (!(c)) {                                                                                                \
            fails++;                                                                                               \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                            \
            printf(__VA_ARGS__);                                                                                   \
            printf("\n");                                                                                          \
        }                                                                                                          \
    } while (0)

static const char *const RoleName[PNL_ROLES] = { "edp_en", "edp_rst", "bl_power", "avdd",
                                                 "vdd18",  "vdd33",   "avee",     "vdd12" };

/* ---- the brightness curve ---- */

/* From the stock arithmetic (leds-mtk.c, leds-mtk-pwm.c, pwm-mtk-disp.c),
 * worked separately: Windows level, cap, high width at each parent. */
typedef struct {
    ULONG Percent, Cap, Hw, Duty, High[PNL_SRC_PARENTS];
} GOLDEN;

static const GOLDEN Golden[] = {
    { 100, 100, 1753, 33728, { 876, 1753, 2192, 2192, 548 } },
    { 50, 100, 948, 18239, { 474, 948, 1185, 1185, 296 } },
    { 0, 100, 142, 2732, { 71, 142, 177, 177, 44 } },
    { 1, 100, 155, 2982, { 77, 155, 193, 193, 48 } },
    { 100, 50, 944, 18162, { 472, 944, 1180, 1180, 295 } },
    { 100, 0, 137, 2635, { 68, 137, 171, 171, 42 } },
    { 75, 30, 621, 11948, { 310, 621, 776, 776, 194 } },
};

/* disp_pwm_sel's parents: the stock (divider, period) for 39385 ns. */
static const ULONG PairDiv[PNL_SRC_PARENTS] = { 0, 1, 1, 0, 0 };
static const ULONG PairPeriod[PNL_SRC_PARENTS] = { 1023, 2047, 2559, 2559, 639 };

static void Programmed(PNL_PWM *P, ULONG Div, ULONG Period, ULONG High)
{
    PnlPwmIdentify(P, 1, Div << 16, Period | High << 16);
}

static void TestCurve(void)
{
    PNL_PWM pwm;

    for (ULONG i = 0; i < PNL_SRC_PARENTS; i++) {
        ULONG d, p;
        PnlPwmPair(PnlPwmParentHz[i], &d, &p);
        CHECK(d == PairDiv[i] && p == PairPeriod[i], "parent %u: pair %u/%u", i, d, p);
    }

    for (ULONG g = 0; g < ARRAYSIZE(Golden); g++) {
        const GOLDEN *x = &Golden[g];
        ULONG hw = PnlHwLevel(PnlBrightness(x->Percent), x->Cap);
        CHECK(hw == x->Hw, "level %u cap %u: hw %u, want %u", x->Percent, x->Cap, hw, x->Hw);
        CHECK(PnlDutyNs(hw) == x->Duty, "hw %u: duty %u, want %u", hw, PnlDutyNs(hw), x->Duty);
        for (ULONG i = 0; i < PNL_SRC_PARENTS; i++) {
            Programmed(&pwm, PairDiv[i], PairPeriod[i], 100);
            CHECK(pwm.Source == 1 + i && pwm.Hz == PnlPwmParentHz[i], "parent %u: source %u", i, pwm.Source);
            ULONG h = PnlHighFor(&pwm, x->Percent, x->Cap);
            CHECK(h == x->High[i], "level %u cap %u parent %u: high %u, want %u", x->Percent, x->Cap, i, h,
                  x->High[i]);
        }
    }

    /* The stock maximum at 26 MHz, as CON1 holds it. */
    Programmed(&pwm, 0, 1023, 0);
    CHECK((pwm.Period | PnlHighFor(&pwm, 100, 100) << 16) == 0x036C03FFu, "CON1 at 100%%");

    /* Brightness: never 0, 255 at the top. */
    CHECK(PnlBrightness(0) == 1 && PnlBrightness(100) == 255 && PnlBrightness(200) == 255, "PnlBrightness ends");
    CHECK(PnlHwLevel(0, 100) == 0, "brightness 0 stays 0");

    /* At every clock and cap: rising with the level, falling with the cap,
     * never dark, and PnlPercentOf the inverse. */
    for (ULONG i = 0; i <= PNL_SRC_PARENTS; i++) {
        if (i < PNL_SRC_PARENTS)
            Programmed(&pwm, PairDiv[i], PairPeriod[i], 1);
        else
            Programmed(&pwm, 0, 999, 1);    /* no known clock */
        for (ULONG cap = 0; cap <= 100; cap += 5) {
            ULONG prev = 0;
            for (ULONG l = 0; l <= 100; l++) {
                ULONG h = PnlHighFor(&pwm, l, cap);
                CHECK(h >= prev, "source %u cap %u level %u: %u below %u", pwm.Source, cap, l, h, prev);
                CHECK(h > 0, "source %u cap %u level %u: dark", pwm.Source, cap, l);
                CHECK(h <= PnlHighFor(&pwm, l, cap + 5 > 100 ? 100 : cap + 5), "cap %u raises level %u", cap, l);
                CHECK(h <= pwm.Period + 1, "source %u: high %u past the period %u", pwm.Source, h, pwm.Period);
                prev = h;
            }
        }
        for (ULONG l = 0; l <= 100; l++) {
            ULONG h = PnlHighFor(&pwm, l, 100), back = PnlPercentOf(&pwm, h);
            CHECK(back <= l && PnlHighFor(&pwm, back, 100) == h, "source %u level %u: back %u", pwm.Source, l,
                  back);
        }
    }

    /* Identified from what the firmware left. */
    Programmed(&pwm, 0, 999, 500);
    CHECK(pwm.Source == PNL_SRC_RATIO && pwm.Hz == 0 && pwm.Period == 999, "ratio: source %u", pwm.Source);
    CHECK(PnlHighFor(&pwm, 100, 100) == 33728ull * 1000 / 39385, "ratio at 100%%: %u", PnlHighFor(&pwm, 100, 100));
    PnlPwmIdentify(&pwm, 0, 0x12340000u, 0);
    CHECK(pwm.Source == PNL_SRC_SET && pwm.Div == 0 && pwm.Period == 1023 && pwm.Hz == 26000000u,
          "unset: source %u div %u period %u", pwm.Source, pwm.Div, pwm.Period);
    CHECK(PnlPercentOf(&pwm, 0) == 0 && PnlPercentOf(&pwm, 0x1FFF) == 100, "PnlPercentOf ends");
}

/* ---- DISP_PWM0's writes ---- */

typedef struct {
    ULONG Reg[8];
    char Log[32][40];
    int N;
} PWM_MODEL;

static ULONG PwmRd(void *Ctx, ULONG Off)
{
    return ((PWM_MODEL *)Ctx)->Reg[Off / 4];
}

static void PwmWr(void *Ctx, ULONG Off, ULONG V)
{
    PWM_MODEL *m = (PWM_MODEL *)Ctx;
    m->Reg[Off / 4] = V;
    if (m->N < 32)
        snprintf(m->Log[m->N++], sizeof(m->Log[0]), "%02X=%08X", Off, V);
}

static int PwmLogIs(PWM_MODEL *M, int N, ...)
{
    va_list ap;
    int ok = M->N == N;
    va_start(ap, N);
    for (int i = 0; i < N; i++) {
        const char *want = va_arg(ap, const char *);
        if (ok && strcmp(M->Log[i], want) != 0) {
            printf("  write %d: %s, want %s\n", i, M->Log[i], want);
            ok = 0;
        }
    }
    va_end(ap);
    if (!ok)
        for (int i = 0; i < M->N; i++)
            printf("  %s\n", M->Log[i]);
    return ok;
}

static void TestPwmWrite(void)
{
    PWM_MODEL m;
    PNL_REGS r = { &m, PwmRd, PwmWr };
    PNL_PWM pwm;
    ULONG con1;

    /* Programmed by the firmware at 104 MHz: CON0 left alone, the period
     * kept, the bits outside the fields kept. */
    memset(&m, 0, sizeof(m));
    m.Reg[PNL_PWM_EN / 4] = 1;
    m.Reg[PNL_PWM_CON0 / 4] = 0x00010003u;
    m.Reg[PNL_PWM_CON1 / 4] = 0x8000F7FFu | 100u << 16;
    m.Reg[PNL_PWM_COMMIT / 4] = 0x00000100u;
    PnlPwmIdentify(&pwm, m.Reg[0], m.Reg[PNL_PWM_CON0 / 4], m.Reg[PNL_PWM_CON1 / 4]);
    CHECK(pwm.Source == 2, "104 MHz: source %u", pwm.Source);
    con1 = PnlPwmWrite(&r, &pwm, 1753);
    CHECK(PwmLogIs(&m, 4, "1C=86D9F7FF", "0C=00000101", "0C=00000100", "00=00000001"), "write at 104 MHz");
    CHECK(con1 == 0x86D9F7FFu, "CON1 read back %08X", con1);

    /* Off: EN only. */
    m.N = 0;
    con1 = PnlPwmWrite(&r, &pwm, 0);
    CHECK(PwmLogIs(&m, 1, "00=00000000"), "off");
    CHECK(PNL_HIGH(con1) == 1753, "off keeps CON1");

    /* D0 after loss of PWM configuration. Reuse the known 104 MHz pair
     * and keep it across an unreadable sample and a repeated off. */
    memset(&m, 0, sizeof(m));
    CHECK(!PnlPwmResume(&pwm, ~0u, 0, 0) && pwm.Source == 2, "bad PWM sample");
    CHECK(PnlPwmResume(&pwm, 0, 0, 0) && pwm.Period == 2047 && pwm.Div == 1, "PWM timing saved");
    PnlPwmWrite(&r, &pwm, 0);
    CHECK(m.N == 1 && !m.Reg[PNL_PWM_CON0/4], "divider waits for on");
    m.N = 0;
    PnlPwmWrite(&r, &pwm, 1753);
    CHECK(PwmLogIs(&m, 5, "18=00010000", "1C=06D907FF", "0C=00000001", "0C=00000000", "00=00000001"),
          "D0 restores divider and period before enable");
    CHECK(PnlPwmResume(&pwm, 1, 0, 1023) && pwm.Source == 1 && !pwm.RestoreDiv, "new valid pair");

    /* Never programmed: the 26 MHz pair, CON0 once. */
    memset(&m, 0, sizeof(m));
    m.Reg[PNL_PWM_CON0 / 4] = 0x00000001u;
    PnlPwmIdentify(&pwm, 0, m.Reg[PNL_PWM_CON0 / 4], 0);
    PnlPwmWrite(&r, &pwm, 876);
    CHECK(PwmLogIs(&m, 5, "18=00000001", "1C=036C03FF", "0C=00000001", "0C=00000000", "00=00000001"), "first write");
    m.N = 0;
    PnlPwmWrite(&r, &pwm, 71);
    CHECK(PwmLogIs(&m, 4, "1C=004703FF", "0C=00000001", "0C=00000000", "00=00000001"), "second write");
    CHECK(pwm.Con0Written, "CON0 written once");
}

/* ---- the pin list ---- */

static void TestPins(void)
{
    UCHAR role[16];
    ULONG have;
    static const UCHAR all[] = { 36, 153, 49, 155, 3, 15, 43, 37 };
    static const UCHAR bl[] = { 15, 37 };
    static const UCHAR dup[] = { 37, 43, 37 };
    static const UCHAR other[] = { 37, 12 };

    CHECK(PnlMatchPins(all, 8, role, &have) == STATUS_SUCCESS && have == PNL_ALL_ROLES, "all eight");
    CHECK(role[0] == PNL_VDD12 && role[1] == PNL_AVEE && role[5] == PNL_BL_POWER && role[7] == PNL_EDP_EN,
          "roles in PNLG's order");
    CHECK(PnlMatchPins(bl, 2, role, &have) == STATUS_SUCCESS && have == PNL_BL_ROLES, "the backlight's two");
    CHECK(PnlMatchPins(dup, 3, role, &have) == STATUS_DEVICE_CONFIGURATION_ERROR && role[2] == PNL_ROLES,
          "a pin twice");
    CHECK(PnlMatchPins(other, 2, role, &have) == STATUS_DEVICE_CONFIGURATION_ERROR && role[1] == PNL_ROLES &&
              have == PNL_ROLE(PNL_EDP_EN),
          "a pin not the panel's");
}

/* ---- the panel ---- */

#define LOG_MAX 256
#define REC_MAX 256

typedef struct {
    ULONG Step;
    NTSTATUS St;
    ULONG V[4];
} REC;

typedef struct {
    ULONG Dsi[PNL_DSI_BYTES / 4];
    int BusyReads;              /* INTSTA reads that say busy */
    int BusyForever;
    int DsiWrites;
    int TimingStuck;
    int ModeStuck;              /* DSI_MODE_CTRL ignores writes */
    int Ulps, Link;
    int Pin[PNL_ROLES];
    ULONG Open, OpenFails;      /* roles open; roles whose open fails */
    int FailAt;                 /* the GPIO write that fails, counted from 0; -1 none */
    ULONG FailRoles;            /* roles whose writes fail */
    int Writes;
    ULONG Now;
    int Light;
    int PwmGone;                /* DISP_PWM0 has no clock */
    char Log[LOG_MAX][24];
    int N;
    REC Rec[REC_MAX];
    int NRec;
} MODEL;

static void Log(MODEL *M, const char *Fmt, ...)
{
    va_list ap;
    if (M->N >= LOG_MAX)
        return;
    va_start(ap, Fmt);
    vsnprintf(M->Log[M->N++], sizeof(M->Log[0]), Fmt, ap);
    va_end(ap);
}

#define DSI(m, off) ((m)->Dsi[(off) / 4])

static void LinkUpdate(MODEL *M)
{
    int link = (DSI(M, PNL_DSI_MODE_CTRL) & 3u) != 0 && (DSI(M, PNL_DSI_START) & 1u) != 0 && !M->Ulps;
    if (link != M->Link)
        Log(M, link ? "link up" : "link down");
    M->Link = link;
}

static ULONG DsiRd(void *Ctx, ULONG Off)
{
    MODEL *m = (MODEL *)Ctx;
    if (Off == PNL_DSI_INTSTA) {
        /* The drain interval starts at the switch out of video mode. */
        if (m->Link)
            return PNL_DSI_BUSY;
        if (m->BusyForever || m->BusyReads > 0) {
            if (m->BusyReads > 0)
                m->BusyReads--;
            return PNL_DSI_BUSY;
        }
        return 0;
    }
    return DSI(m, Off);
}

static void DsiWr(void *Ctx, ULONG Off, ULONG V)
{
    MODEL *m = (MODEL *)Ctx;
    ULONG was = DSI(m, Off);
    ++m->DsiWrites;

    if ((Off == PNL_DSI_MODE_CTRL && m->ModeStuck) || (Off == 0x02C && m->TimingStuck))
        return;
    DSI(m, Off) = V;
    /* Into ULPS: the clock lane's ULPM after the data lane's, HS off. */
    if (Off == PNL_DSI_PHY_LCCON && (V & 2u) && !(was & 2u) && (DSI(m, PNL_DSI_PHY_LD0CON) & 2u) &&
        !(V & 1u) && !(DSI(m, PNL_DSI_PHY_LD0CON) & 1u) && !m->Ulps) {
        m->Ulps = 1;
        Log(m, "ulps in");
    }
    /* Out: a SLEEPOUT_START edge in SLEEP_MODE. */
    if (Off == PNL_DSI_START && (V & PNL_DSI_SLEEPOUT_START) && !(was & PNL_DSI_SLEEPOUT_START) &&
        (DSI(m, PNL_DSI_MODE_CTRL) & PNL_DSI_SLEEP_MODE) && m->Ulps) {
        m->Ulps = 0;
        Log(m, "ulps out");
    }
    LinkUpdate(m);
}

static void Backlight(void *Ctx, BOOLEAN On)
{
    MODEL *m = (MODEL *)Ctx;
    CHECK(!m->PwmGone, "DISP_PWM0 written without its clock");
    m->Light = On;
    Log(m, On ? "pwm on" : "pwm off");
}

static BOOLEAN PwmBack(void *Ctx)
{
    return !((MODEL *)Ctx)->PwmGone;
}

static NTSTATUS GpioOpen(void *Ctx, ULONG Roles, ULONG *Opened)
{
    MODEL *m = (MODEL *)Ctx;
    NTSTATUS st = STATUS_SUCCESS;

    Log(m, "open %02X", Roles);
    for (ULONG r = 0; r < PNL_ROLES && NT_SUCCESS(st); r++) {
        if (!(Roles & PNL_ROLE(r)) || (m->Open & PNL_ROLE(r)))
            continue;
        if (m->OpenFails & PNL_ROLE(r))
            st = STATUS_DEVICE_NOT_READY;
        else
            m->Open |= PNL_ROLE(r);
    }
    *Opened = m->Open;
    return st;
}

static NTSTATUS GpioWr(void *Ctx, ULONG Role, ULONG Level)
{
    MODEL *m = (MODEL *)Ctx;
    int n = m->Writes++;

    CHECK(m->Open & PNL_ROLE(Role), "%s written before it was opened", RoleName[Role]);
    if (n == m->FailAt || (m->FailRoles & PNL_ROLE(Role))) {
        Log(m, "gpio %s fails", RoleName[Role]);
        return STATUS_IO_TIMEOUT;
    }
    m->Pin[Role] = (int)Level;
    Log(m, "gpio %s=%u", RoleName[Role], Level);
    return STATUS_SUCCESS;
}

static void SleepMs(void *Ctx, ULONG Ms)
{
    MODEL *m = (MODEL *)Ctx;
    m->Now += Ms;
    Log(m, "sleep %u", Ms);
}

static ULONG NowMs(void *Ctx)
{
    return ((MODEL *)Ctx)->Now;
}

static void RecFn(void *Ctx, ULONG Step, NTSTATUS St, ULONG A, ULONG B, ULONG C, ULONG D)
{
    MODEL *m = (MODEL *)Ctx;
    if (m->NRec < REC_MAX)
        m->Rec[m->NRec++] = (REC){ Step, St, { A, B, C, D } };
}

/* The panel as the firmware leaves it: lit, the link streaming. */
static void Lit(MODEL *M, PNL *P, ULONG Depth)
{
    memset(M, 0, sizeof(*M));
    memset(P, 0, sizeof(*P));
    M->FailAt = -1;
    for (ULONG r = 0; r < PNL_ROLES; r++)
        M->Pin[r] = r != PNL_EDP_RST;
    DSI(M, PNL_DSI_MODE_CTRL) = 0x00000002u;
    DSI(M, PNL_DSI_START) = 0x00000001u;
    DSI(M, PNL_DSI_PHY_LCCON) = 0x00000011u;
    DSI(M, PNL_DSI_PHY_LD0CON) = 0x00000020u;
    DSI(M, PNL_DSI_TIME_CON0) = 0x00AA0000u;
    DSI(M, 0x02C) = 1400;
    DSI(M, 0x024) = 32;
    DSI(M, 0x110) = 0x2345u;
    M->Link = 1;
    M->Light = 1;
    M->Now = 1000;
    P->Io = (PNL_IO){ M, { M, DsiRd, DsiWr }, Backlight, PwmBack, GpioOpen, GpioWr, SleepMs, NowMs, RecFn };
    P->Have = PNL_ALL_ROLES;
    P->Depth = Depth;
    P->State = PNL_LIT;
    CHECK(PnlDsiFound(P), "the link found streaming");
}

static void Clear(MODEL *M)
{
    M->N = 0;
    M->NRec = 0;
}

/* The pins, the link and the backlight are what State says. */
static int Agrees(MODEL *M, PNL *P)
{
    int railsOn = M->Pin[PNL_AVDD] && M->Pin[PNL_VDD18] && M->Pin[PNL_VDD33] && M->Pin[PNL_AVEE] &&
                  M->Pin[PNL_VDD12] && !M->Pin[PNL_EDP_RST];
    int railsOff = !M->Pin[PNL_AVDD] && !M->Pin[PNL_VDD18] && !M->Pin[PNL_VDD33] && !M->Pin[PNL_AVEE] &&
                   !M->Pin[PNL_VDD12] && !M->Pin[PNL_EDP_RST];
    int blOn = M->Pin[PNL_EDP_EN] && M->Pin[PNL_BL_POWER], blOff = !M->Pin[PNL_EDP_EN] && !M->Pin[PNL_BL_POWER];
    int linkSame = DSI(M, PNL_DSI_MODE_CTRL) == 0x00000002u && DSI(M, PNL_DSI_PHY_LCCON) == 0x00000011u &&
                   DSI(M, PNL_DSI_PHY_LD0CON) == 0x00000020u;

    switch (P->State) {
    case PNL_LIT:
        return railsOn && blOn && M->Link && linkSame && M->Light;
    case PNL_DARK:
        if (!railsOn || !M->Link || !linkSame || M->Light)
            return 0;
        return P->DarkDepth == PNL_DEPTH_PWM ? blOn : P->DarkDepth == PNL_DEPTH_BACKLIGHT ? blOff : 0;
    case PNL_OFF:
        return railsOff && blOff && !M->Link && M->Ulps && !M->Light;
    default:
        return 0;
    }
}

static void Dump(MODEL *M)
{
    for (int i = 0; i < M->N; i++)
        printf("    %s\n", M->Log[i]);
}

static int LogIs(MODEL *M, const char *const *Want, int N)
{
    int ok = M->N == N;
    for (int i = 0; ok && i < N; i++)
        ok = strcmp(M->Log[i], Want[i]) == 0;
    if (!ok) {
        printf("  got:\n");
        Dump(M);
    }
    return ok;
}

static const char *const OffPanel[] = {
    "pwm off",          "open 05",         "gpio edp_en=0", "sleep 50",      "gpio bl_power=0",
    "sleep 10",         "open FF",         "link down",     "sleep 1",
    "gpio edp_rst=0",   "gpio vdd12=0",    "gpio avee=0",   "sleep 10",
    "gpio vdd33=0",     "sleep 5",         "gpio vdd18=0",  "sleep 10",      "gpio avdd=0",
    "ulps in",          "sleep 1",
};

static const char *const OnPanel[] = {
    "open FF",          "sleep 509",       "ulps out",      "sleep 1",
    "gpio edp_rst=1",   "sleep 2",         "gpio avdd=1",
    "gpio vdd18=1",     "gpio vdd33=1",    "gpio avee=1",    "gpio vdd12=1", "gpio edp_rst=0",
    "gpio bl_power=1",  "link up",         "sleep 500",
    "gpio edp_en=1",    "pwm on",
};

static const ULONG OffSteps[] = {
    MT_STEP_BEGIN | MT_STEP_PANEL_OFF_BL,  MT_STEP_PANEL_GPIO_OPEN,   MT_STEP_PANEL_OFF_BL,
    MT_STEP_PANEL_GPIO_OPEN,               MT_STEP_BEGIN | MT_STEP_PANEL_OFF_DSI, MT_STEP_PANEL_OFF_DSI,
    MT_STEP_BEGIN | MT_STEP_PANEL_OFF_RAILS, MT_STEP_PANEL_OFF_RAILS,
    MT_STEP_BEGIN | MT_STEP_PANEL_ULPS, MT_STEP_PANEL_ULPS, MT_STEP_PANEL_OFF,
};

static const ULONG OnSteps[] = {
    MT_STEP_BEGIN | MT_STEP_PANEL_PREPARE, MT_STEP_PANEL_PREPARE,
    MT_STEP_BEGIN | MT_STEP_PANEL_ON_RAILS, MT_STEP_PANEL_ON_RAILS, MT_STEP_BEGIN | MT_STEP_PANEL_ON_DSI,
    MT_STEP_PANEL_ON_DSI,                   MT_STEP_BEGIN | MT_STEP_PANEL_ON_BL, MT_STEP_PANEL_ON_BL,
    MT_STEP_PANEL_ON,
};

static int StepsAre(MODEL *M, const ULONG *Want, int N)
{
    int ok = M->NRec == N;
    for (int i = 0; ok && i < N; i++)
        ok = M->Rec[i].Step == Want[i];
    for (int i = 0; i < M->NRec; i++)
        if ((M->Rec[i].Step & MT_STEP_BEGIN) && M->Rec[i].St != STATUS_PENDING)
            ok = 0;
    if (!ok)
        for (int i = 0; i < M->NRec; i++)
            printf("    rec %04X %08X %X %X %X %X\n", M->Rec[i].Step, (ULONG)M->Rec[i].St, M->Rec[i].V[0],
                   M->Rec[i].V[1], M->Rec[i].V[2], M->Rec[i].V[3]);
    return ok;
}

static const REC *Last(MODEL *M, ULONG Step)
{
    for (int i = M->NRec - 1; i >= 0; i--)
        if (M->Rec[i].Step == Step)
            return &M->Rec[i];
    return NULL;
}

static void TestOrder(void)
{
    MODEL m;
    PNL p;
    const REC *r;

    /* The whole panel off, as jdi_disable and jdi_unprepare, then on. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_OFF, "off: state %u", p.State);
    CHECK(LogIs(&m, OffPanel, ARRAYSIZE(OffPanel)), "off order");
    CHECK(StepsAre(&m, OffSteps, ARRAYSIZE(OffSteps)), "off record");
    CHECK(Agrees(&m, &p), "off agrees");
    r = Last(&m, MT_STEP_PANEL_OFF);
    CHECK(r && r->V[0] == PNL_DEPTH_PANEL && r->V[1] == PNL_OFF && r->V[2] == 87 && r->V[3] == 1,
          "off summary");
    r = Last(&m, MT_STEP_PANEL_OFF_DSI);
    CHECK(r && r->V[0] == 2 && r->V[1] == 0 && r->V[3] == (0x10u | 0x20u << 8), "OFF_DSI: lanes %X", r ? r->V[3] : 0);
    CHECK(PnlOff(&p) == STATUS_SUCCESS && m.N == (int)ARRAYSIZE(OffPanel), "a second off does nothing");

    Clear(&m);
    CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT, "on: state %u", p.State);
    CHECK(LogIs(&m, OnPanel, ARRAYSIZE(OnPanel)), "on order");
    CHECK(StepsAre(&m, OnSteps, ARRAYSIZE(OnSteps)), "on record");
    CHECK(Agrees(&m, &p), "on agrees");
    CHECK(DSI(&m, PNL_DSI_TIME_CON0) == (0x00AA0000u | PNL_DSI_WAKEUP_PRD), "wake-up period");
    CHECK(!(DSI(&m, PNL_DSI_MODE_CTRL) & PNL_DSI_SLEEP_MODE) && !(DSI(&m, PNL_DSI_START) & PNL_DSI_SLEEPOUT_START),
          "SLEEP_MODE and SLEEPOUT_START cleared");
    r = Last(&m, MT_STEP_PANEL_ON_RAILS);
    CHECK(r && r->V[1] == 509, "waited %u", r ? r->V[1] : 0);
    CHECK(PnlOn(&p) == STATUS_SUCCESS && m.N == (int)ARRAYSIZE(OnPanel), "a second on does nothing");

    /* The 510 ms counts from the rails going off. */
    Clear(&m);
    PnlOff(&p);
    m.Now += 300;
    Clear(&m);
    PnlOn(&p);
    CHECK(strcmp(m.Log[1], "sleep 209") == 0, "gap after 300 ms: %s", m.Log[1]);
    PnlOff(&p);
    m.Now += 600;
    Clear(&m);
    PnlOn(&p);
    CHECK(strcmp(m.Log[1], "ulps out") == 0, "no gap after 600 ms: %s", m.Log[1]);
    CHECK(Agrees(&m, &p), "agrees");

    /* The backlight only. */
    {
        static const char *const off[] = { "pwm off", "open 05", "gpio edp_en=0", "sleep 50", "gpio bl_power=0",
                                           "sleep 10" };
        static const char *const on[] = { "open 05", "gpio bl_power=1", "sleep 500", "gpio edp_en=1", "pwm on" };
        Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
        CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_DARK && p.DarkDepth == PNL_DEPTH_BACKLIGHT,
              "backlight off");
        CHECK(LogIs(&m, off, ARRAYSIZE(off)) && Agrees(&m, &p), "backlight off order");
        Clear(&m);
        CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT, "backlight on");
        CHECK(LogIs(&m, on, ARRAYSIZE(on)) && Agrees(&m, &p), "backlight on order");
    }

    /* The PWM only. */
    {
        static const char *const off[] = { "pwm off" };
        static const char *const on[] = { "pwm on" };
        Lit(&m, &p, PNL_DEPTH_PWM);
        CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_DARK, "PWM off");
        CHECK(LogIs(&m, off, 1) && Agrees(&m, &p), "PWM off order");
        Clear(&m);
        CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT, "PWM on");
        CHECK(LogIs(&m, on, 1) && Agrees(&m, &p), "PWM on order");
    }
}

/* A write that fails once, at every write of an off and of an on: the
 * sequence goes back to where it started, and the next one works. */
static void TestTransient(void)
{
    MODEL m;
    PNL p;
    int offWrites = 8, onWrites = 9;

    for (int k = 0; k < offWrites; k++) {
        Lit(&m, &p, PNL_DEPTH_PANEL);
        m.FailAt = k;
        NTSTATUS st = PnlOff(&p);
        CHECK(!NT_SUCCESS(st), "off, write %d: %08X", k, (ULONG)st);
        CHECK(p.State == (k < 2 ? PNL_LIT : PNL_DARK), "off, write %d: state %u", k, p.State);
        CHECK(Agrees(&m, &p), "off, write %d: pins, link and backlight agree with %u", k, p.State);
        CHECK(Last(&m, MT_STEP_PANEL_UNWIND) != NULL && Last(&m, MT_STEP_PANEL_GPIO) != NULL,
              "off, write %d: recorded", k);
        if (!Agrees(&m, &p))
            Dump(&m);
        m.FailAt = -1;
        CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "off, write %d: on again", k);
        CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_OFF && Agrees(&m, &p), "off, write %d: off again", k);
    }

    for (int k = 0; k < onWrites; k++) {
        Lit(&m, &p, PNL_DEPTH_PANEL);
        PnlOff(&p);
        m.Writes = 0;
        m.FailAt = k;
        NTSTATUS st = PnlOn(&p);
        CHECK(!NT_SUCCESS(st), "on, write %d: %08X", k, (ULONG)st);
        CHECK(p.State == PNL_OFF && Agrees(&m, &p), "on, write %d: state %u", k, p.State);
        if (!Agrees(&m, &p))
            Dump(&m);
        CHECK(Last(&m, MT_STEP_PANEL_UNWIND) != NULL, "on, write %d: recorded", k);
        m.FailAt = -1;
        CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "on, write %d: on again", k);
    }

    for (int k = 0; k < 4; k++) {
        Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
        if (k < 2) {
            m.FailAt = k;
            CHECK(!NT_SUCCESS(PnlOff(&p)) && p.State == PNL_LIT && Agrees(&m, &p), "backlight off, write %d", k);
        } else {
            PnlOff(&p);
            m.Writes = 0;
            m.FailAt = k - 2;
            CHECK(!NT_SUCCESS(PnlOn(&p)) && p.State == PNL_DARK && Agrees(&m, &p), "backlight on, write %d", k - 2);
        }
        m.FailAt = -1;
        PnlOn(&p);
        CHECK(p.State == PNL_LIT && Agrees(&m, &p), "backlight, case %d: on again", k);
    }
}

/* A pin that keeps failing: the way back fails too and the state says
 * so; once the pin works, an off and an on put everything right. */
static void TestPersistent(void)
{
    MODEL m;
    PNL p;

    for (ULONG r = 0; r < PNL_ROLES; r++) {
        for (int on = 0; on < 2; on++) {
            Lit(&m, &p, PNL_DEPTH_PANEL);
            if (on)
                PnlOff(&p);
            m.FailRoles = PNL_ROLE(r);
            NTSTATUS st = on ? PnlOn(&p) : PnlOff(&p);
            CHECK(!NT_SUCCESS(st), "%s %s: %08X", on ? "on" : "off", RoleName[r], (ULONG)st);
            CHECK(p.State == PNL_BROKEN || Agrees(&m, &p), "%s %s: state %u", on ? "on" : "off", RoleName[r],
                  p.State);
            m.FailRoles = 0;
            PnlOff(&p);
            CHECK((p.State == PNL_OFF || p.State == PNL_DARK) && Agrees(&m, &p), "%s %s: off after, state %u",
                  on ? "on" : "off", RoleName[r], p.State);
            CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "%s %s: on after",
                  on ? "on" : "off", RoleName[r]);
            CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_OFF && Agrees(&m, &p), "%s %s: off again",
                  on ? "on" : "off", RoleName[r]);
        }
    }
}

static void TestDsi(void)
{
    MODEL m;
    PNL p;
    const REC *r;

    /* Busy a little: waited out. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    m.BusyReads = 3;
    CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_OFF && Agrees(&m, &p), "busy for 3 ms");
    r = Last(&m, MT_STEP_PANEL_OFF_DSI);
    CHECK(r && r->V[1] == 3, "polls %u", r ? r->V[1] : 0);

    /* Never idle: video back on, the rails left, dark. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    m.BusyForever = 1;
    CHECK(PnlOff(&p) == STATUS_IO_TIMEOUT, "busy: timeout");
    CHECK(p.State == PNL_DARK && p.DarkDepth == PNL_DEPTH_BACKLIGHT && Agrees(&m, &p), "busy: dark, state %u",
          p.State);
    r = Last(&m, MT_STEP_PANEL_OFF_DSI);
    CHECK(r && r->St == STATUS_IO_TIMEOUT && r->V[1] == PNL_DSI_BUSY_POLLS, "busy: recorded");
    m.BusyForever = 0;
    CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "busy: on again");

    /* The link does not come back: off again. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    PnlOff(&p);
    m.ModeStuck = 1;
    CHECK(PnlOn(&p) == STATUS_DEVICE_HARDWARE_ERROR, "link stuck: error");
    CHECK(p.State == PNL_OFF && Agrees(&m, &p), "link stuck: off, state %u", p.State);
    r = Last(&m, MT_STEP_PANEL_UNWIND);
    CHECK(r && r->V[0] == MT_STEP_PANEL_ON_DSI && r->V[1] == PNL_OFF, "link stuck: unwind recorded");
    m.ModeStuck = 0;
    CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "link stuck: on again");
}

static void TestOpen(void)
{
    MODEL m;
    PNL p;

    /* The backlight's pins will not open: dark by the PWM. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    m.OpenFails = PNL_ROLE(PNL_BL_POWER);
    CHECK(!NT_SUCCESS(PnlOff(&p)) && p.State == PNL_DARK && p.DarkDepth == PNL_DEPTH_PWM && Agrees(&m, &p),
          "backlight pins: state %u depth %u", p.State, p.DarkDepth);
    CHECK(Last(&m, MT_STEP_PANEL_GPIO_OPEN) && Last(&m, MT_STEP_PANEL_GPIO_OPEN)->St == STATUS_DEVICE_NOT_READY,
          "backlight pins: recorded");
    CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "backlight pins: on");
    m.OpenFails = 0;
    CHECK(PnlOff(&p) == STATUS_SUCCESS && p.State == PNL_OFF && Agrees(&m, &p), "backlight pins: tried again");

    /* A rail's will not open: dark with the backlight off. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    m.OpenFails = PNL_ROLE(PNL_AVEE);
    CHECK(!NT_SUCCESS(PnlOff(&p)) && p.State == PNL_DARK && p.DarkDepth == PNL_DEPTH_BACKLIGHT && Agrees(&m, &p),
          "rail pin: state %u depth %u", p.State, p.DarkDepth);
    CHECK(m.Link, "rail pin: link left streaming");
    CHECK(PnlOn(&p) == STATUS_SUCCESS && p.State == PNL_LIT && Agrees(&m, &p), "rail pin: on");
}

#define SLEEP       2u              /* PowerActionSleep */
#define HIBERNATE   PNL_ACTION_HIBERNATE
#define SHUTDOWN    4u              /* PowerActionShutdown */

/* The panel as the firmware's next start leaves it. */
static void FirmwareLit(MODEL *M)
{
    for (ULONG i = 0; i < PNL_ROLES; i++)
        M->Pin[i] = i != PNL_EDP_RST;
    M->Ulps = 0;
    DSI(M, PNL_DSI_MODE_CTRL) = 2;
    DSI(M, PNL_DSI_START) = 1;
    DSI(M, PNL_DSI_PHY_LCCON) = 0x11;
    DSI(M, PNL_DSI_PHY_LD0CON) = 0x20;
    M->Link = M->Light = 1;
}

static void TestSystemSleep(void)
{
    MODEL m;
    PNL p;

    const REC *r;

    /* A transition that did not happen is still the same off. Preserve the
     * gap and defer all output while either device is powered down. */
    for (ULONG depth = PNL_DEPTH_PWM; depth <= PNL_DEPTH_PANEL; ++depth) {
        for (int first = 0; first < 2; ++first) {
            for (int last = 0; last < 2; ++last) {
                ULONG offAt;
                Lit(&m, &p, depth);
                CHECK(NT_SUCCESS(PnlPower(&p, first, FALSE, SLEEP)) && !m.Light, "first off");
                CHECK(NT_SUCCESS(PnlPower(&p, !first, FALSE, SLEEP)) && !m.Light, "second off");
                offAt = p.OffAt;
                CHECK(p.Offs == 1 && Agrees(&m, &p), "one off per cycle");
                Clear(&m);
                CHECK(NT_SUCCESS(PnlPower(&p, !last, TRUE, 0)) && !m.Light && !p.Ons, "first D0");
                if (last)
                    CHECK(!m.N, "child D0 while adapter off never accesses the panel");
                if (depth == PNL_DEPTH_PANEL)
                    CHECK(p.OffAtValid && offAt == p.OffAt, "a failed sleep keeps the gap");
                CHECK(NT_SUCCESS(PnlPower(&p, last, TRUE, 0)) && p.Ons == 1 && Agrees(&m, &p), "last D0");
                if (depth == PNL_DEPTH_PANEL) {
                    r = Last(&m, MT_STEP_PANEL_ON_RAILS);
                    CHECK(r && r->V[1] == 509, "gap across a failed sleep");
                }
                CHECK(Last(&m, MT_STEP_PANEL_FOUND) && Last(&m, MT_STEP_PANEL_POWER), "D0 record");
                Clear(&m);
                CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) &&
                    !m.N && p.Ons == 1, "repeat D0");
            }
        }
    }

    /* Adapter-only power and a missing link at the normal shallow depth. */
    Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, SHUTDOWN)) && !m.Light, "adapter D3");
    DSI(&m, PNL_DSI_START) = 0;
    DSI(&m, 0x02C) = DSI(&m, 0x110) = 0;
    LinkUpdate(&m);
    Clear(&m);
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && Agrees(&m, &p), "recover video on adapter D0");
    r = Last(&m, MT_STEP_PANEL_TIMING);
    CHECK(r && r->V[0] == ((1u << 5) | (1u << 9)) && !r->V[1] &&
          DSI(&m, 0x02C) == 1400 && DSI(&m, 0x110) == 0x2345, "lost timings only");
    CHECK(!Last(&m, MT_STEP_PANEL_ON_RAILS), "no power cycle at shallow depth");

    /* A failed timing readback cannot turn on the light. Retry later. */
    CHECK(NT_SUCCESS(PnlPower(&p, FALSE, FALSE, 0)), "monitor off");
    DSI(&m, 0x02C) = 0;
    m.TimingStuck = 1;
    CHECK(PnlPower(&p, FALSE, TRUE, 0) == STATUS_DEVICE_HARDWARE_ERROR && !m.Light, "lost timing");
    r = Last(&m, MT_STEP_PANEL_TIMING);
    CHECK(r && r->V[1] == (1u << 5) && !NT_SUCCESS(r->St), "failed timing recorded");
    m.TimingStuck = 0;
    CHECK(NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) && Agrees(&m, &p), "timing retry");

    /* Invalid register reads, an entirely unpowered bank and one without
     * its clock (panel_mt6789.c DsiRd) must not trigger a speculative
     * restore or a backlight flash. */
    for (int bad = 0; bad < 4; ++bad) {
        Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
        PnlPower(&p, FALSE, FALSE, 0);
        if (!bad) DSI(&m, 0x02C) = ~0u;
        else if (bad == 1) DSI(&m, PNL_DSI_PHY_LD0CON) = ~0u;
        else memset(m.Dsi, bad == 2 ? 0 : 0xFF, sizeof(m.Dsi));
        CHECK(PnlPower(&p, FALSE, TRUE, 0) == STATUS_DEVICE_NOT_READY && !m.Light &&
            !m.DsiWrites && !NT_SUCCESS(Last(&m, MT_STEP_PANEL_POWER)->St), "unreadable DSI %d", bad);
    }

    /* The same bank at the start, and at a whole off: no link to stop, and
     * no rail goes while it may stream. */
    Lit(&m, &p, PNL_DEPTH_PANEL);
    memset(m.Dsi, 0xFF, sizeof(m.Dsi));
    CHECK(!PnlDsiFound(&p), "no link without a clock");
    CHECK(!NT_SUCCESS(PnlOff(&p)) && p.State == PNL_DARK && p.DarkDepth == PNL_DEPTH_BACKLIGHT && !m.Light &&
          !m.DsiWrites && m.Pin[PNL_AVDD], "dark with the link and the rails left alone");

    /* No DSI assigned at all is distinct from a link that stopped. */
    Lit(&m, &p, PNL_DEPTH_PWM);
    p.Mode = 0;
    p.Io.Dsi.Rd = NULL;
    p.Io.Dsi.Wr = NULL;
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, SLEEP)) && !m.Light, "PWM D3");
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && m.Light && !m.DsiWrites, "PWM D0");

    /* Firmware re-lit the link meanwhile (a fast startup's shutdown, or a
     * hibernation, for which nothing was turned off). Do not assume pin
     * levels or release bridge reset while streaming. */
    for (int hib = 0; hib < 2; ++hib) {
        Lit(&m, &p, PNL_DEPTH_PANEL);
        PnlPower(&p, TRUE, FALSE, hib ? HIBERNATE : SHUTDOWN);
        FirmwareLit(&m);
        Clear(&m);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && Agrees(&m, &p), "firmware resumed");
        CHECK(!strcmp(m.Log[0], "pwm off") && !strcmp(m.Log[2], "link down") &&
              !strcmp(m.Log[m.N-1], "pwm on"), "dark before reset, light last");
        CHECK(Last(&m, MT_STEP_PANEL_PREPARE) && Last(&m, MT_STEP_PANEL_ON_RAILS), "re-sequenced");
    }
}

/* DxgkDdiSetPowerState: "a request to put the VGA-enabled display adapter
 * into hibernation ... should not power down the display adapter", whose
 * progress the power manager shows. The monitor's own off is one. */
static void TestHibernate(void)
{
    MODEL m;
    PNL p;

    for (ULONG depth = PNL_DEPTH_PWM; depth <= PNL_DEPTH_PANEL; ++depth) {
        /* The adapter first: lit until the power goes, whatever the monitor
         * is told after it. The firmware starts again. */
        for (int child = 0; child < 2; ++child) {
            Lit(&m, &p, depth);
            Clear(&m);
            CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, HIBERNATE)) && p.State == PNL_LIT && !m.N && Agrees(&m, &p),
                  "depth %u: lit through a hibernation", depth);
            if (child)
                CHECK(NT_SUCCESS(PnlPower(&p, FALSE, FALSE, HIBERNATE)) && !m.N && Agrees(&m, &p),
                      "depth %u: the monitor's off waits", depth);
            FirmwareLit(&m);
            CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && Last(&m, MT_STEP_PANEL_FOUND) && m.Light == !child &&
                  p.State != PNL_BROKEN, "depth %u: found again, light %d, state %u", depth, m.Light, p.State);
            CHECK(NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) && p.State == PNL_LIT && Agrees(&m, &p),
                  "depth %u: lit after a hibernation", depth);
        }

        /* The monitor first: off, and the adapter's changes nothing. */
        Lit(&m, &p, depth);
        CHECK(NT_SUCCESS(PnlPower(&p, FALSE, FALSE, HIBERNATE)) && !m.Light && p.Offs == 1 && Agrees(&m, &p),
              "depth %u: the monitor's own off", depth);
        Clear(&m);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, HIBERNATE)) && !m.N && Agrees(&m, &p),
              "depth %u: nothing more with the adapter", depth);
        FirmwareLit(&m);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && !m.Light, "depth %u: dark until the monitor is on", depth);
        CHECK(NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) && p.State == PNL_LIT && Agrees(&m, &p),
              "depth %u: lit with the monitor", depth);
    }
}

/* DISP_PWM0 does not answer at the adapter's D0: the panel is left alone,
 * what was asked is kept, and the first call that finds it does it. */
static void TestPwmLate(void)
{
    static const ULONG action[] = { SLEEP, HIBERNATE, SHUTDOWN };
    MODEL m;
    PNL p;

    for (ULONG a = 0; a < ARRAYSIZE(action); ++a) {
        for (ULONG depth = PNL_DEPTH_PWM; depth <= PNL_DEPTH_PANEL; ++depth) {
            for (int child = 0; child < 2; ++child) {
                ULONG state;
                Lit(&m, &p, depth);
                if (child)
                    PnlPower(&p, FALSE, FALSE, action[a]);
                PnlPower(&p, TRUE, FALSE, action[a]);
                state = p.State;
                m.PwmGone = 1;
                Clear(&m);
                CHECK(PnlPower(&p, TRUE, TRUE, 0) == STATUS_DEVICE_NOT_READY && !p.AdapterOff && p.State == state,
                      "D0 without the PWM");
                CHECK(Last(&m, MT_STEP_PANEL_POWER) &&
                      Last(&m, MT_STEP_PANEL_POWER)->St == STATUS_DEVICE_NOT_READY, "recorded");
                CHECK(PnlPower(&p, FALSE, TRUE, 0) == STATUS_DEVICE_NOT_READY && !p.ChildOff, "monitor on, not yet");
                CHECK(PnlPower(&p, FALSE, FALSE, 0) == STATUS_DEVICE_NOT_READY && p.ChildOff, "monitor off, not yet");
                CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, action[a])) && p.AdapterOff, "away again");
                CHECK(PnlPower(&p, TRUE, TRUE, 0) == STATUS_DEVICE_NOT_READY && !p.AdapterOff, "back, not yet");
                CHECK(!m.N && p.State == state, "nothing touched meanwhile: %d", m.N);
                m.PwmGone = 0;
                CHECK(NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) && p.State == PNL_LIT && Agrees(&m, &p) &&
                      Last(&m, MT_STEP_PANEL_FOUND), "lit once it answers: state %u", p.State);
            }
        }
    }
}

static ULONG PwmGoneRd(void *Ctx, ULONG Off)
{
    (void)Ctx;
    (void)Off;
    return ~0u;
}

/* The bugcheck screen: lit, or lit by one write, or an honest no with
 * nothing touched. */
static void TestBugcheck(void)
{
    MODEL m;
    PNL p;
    PWM_MODEL w;
    PNL_REGS r = { &w, PwmRd, PwmWr }, gone = { &w, PwmGoneRd, PwmWr }, none = { &w, NULL, PwmWr };
    PNL_PWM pwm;

    memset(&w, 0, sizeof(w));
    Programmed(&pwm, 0, 1023, 876);
    w.Reg[PNL_PWM_CON1 / 4] = 1023u | 876u << 16;

    Lit(&m, &p, PNL_DEPTH_PWM);
    CHECK(PnlBugcheck(&p, FALSE, &r, &pwm, 474) && PnlBugcheck(&p, FALSE, &none, &pwm, 474) && !w.N, "lit");
    CHECK(!PnlBugcheck(&p, TRUE, &r, &pwm, 474) && !w.N, "an off under way");

    PnlOff(&p);
    CHECK(PnlBugcheck(&p, TRUE, &r, &pwm, 474), "the PWM alone was off");
    CHECK(PwmLogIs(&w, 4, "1C=01DA03FF", "0C=00000001", "0C=00000000", "00=00000001"), "one write of the level");
    w.N = 0;
    CHECK(!PnlBugcheck(&p, TRUE, &none, &pwm, 474), "no PWM");
    CHECK(!PnlBugcheck(&p, TRUE, &gone, &pwm, 474), "a PWM that takes nothing");
    w.N = 0;

    PnlPower(&p, TRUE, FALSE, PNL_ACTION_NONE);
    CHECK(!PnlBugcheck(&p, TRUE, &r, &pwm, 474) && !w.N, "the adapter away");
    PnlPower(&p, TRUE, FALSE, SLEEP);
    m.PwmGone = 1;
    PnlPower(&p, TRUE, TRUE, 0);
    CHECK(!PnlBugcheck(&p, TRUE, &r, &pwm, 474) && !w.N, "the PWM not back");

    for (ULONG depth = PNL_DEPTH_BACKLIGHT; depth <= PNL_DEPTH_PANEL; ++depth) {
        Lit(&m, &p, depth);
        PnlOff(&p);
        CHECK(!PnlBugcheck(&p, TRUE, &r, &pwm, 474) && !w.N, "depth %u: needs the pins", depth);
    }
    p.State = PNL_BROKEN;
    CHECK(!PnlBugcheck(&p, FALSE, &r, &pwm, 474) && !w.N, "broken");
}

static void TestAdapterIdle(void)
{
    MODEL m;
    PNL p;
    BOOLEAN stayedLit = TRUE;

    Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
    for (unsigned i = 0; i < 87; ++i) {
        Clear(&m);
        if (!NT_SUCCESS(PnlPower(&p, TRUE, FALSE, 0)) ||
            !p.AdapterOff || !m.Light || m.N)
            stayedLit = FALSE;
        if (!NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) ||
            p.AdapterOff || !m.Light || m.N)
            stayedLit = FALSE;
    }
    CHECK(stayedLit && !p.Offs && !p.Ons, "adapter-only D3/D0 leaves a lit panel untouched");

    /* A monitor notification still controls the panel, even when it
     * arrives while the adapter is away and must be applied on D0. */
    Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, 0)) && m.Light, "idle ahead of monitor off");
    Clear(&m);
    CHECK(NT_SUCCESS(PnlPower(&p, FALSE, FALSE, 0)) && m.Light && !m.N && p.ChildOff,
          "monitor off waits for adapter D0");
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && !m.Light && p.Offs == 1,
          "pending monitor off is applied on adapter D0");
    Clear(&m);
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, 0)) && !m.Light && !m.N,
          "adapter idle while the monitor is off");
    CHECK(NT_SUCCESS(PnlPower(&p, FALSE, TRUE, 0)) && !m.Light && !m.N && !p.ChildOff,
          "monitor on waits for adapter D0");
    CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && m.Light && p.Ons == 1,
          "pending monitor on is applied on adapter D0");

    /* A system transition can follow an idle D3. It must not touch
     * the gated registers, but the next D0 must check the link. */
    for (ULONG action = SLEEP; action <= SHUTDOWN; ++action) {
        Lit(&m, &p, PNL_DEPTH_BACKLIGHT);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, 0)), "idle ahead of action %u", action);
        Clear(&m);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, FALSE, action)) && m.Light && !m.N,
              "action %u while already in idle D3 does no panel writes", action);
        CHECK(NT_SUCCESS(PnlPower(&p, TRUE, TRUE, 0)) && m.Light &&
              Last(&m, MT_STEP_PANEL_FOUND), "action %u: the wake still rechecks the link", action);
    }
}

int main(void)
{
    TestCurve();
    TestPwmWrite();
    TestPins();
    TestOrder();
    TestTransient();
    TestPersistent();
    TestDsi();
    TestOpen();
    TestSystemSleep();
    TestHibernate();
    TestPwmLate();
    TestAdapterIdle();
    TestBugcheck();
    printf("panel-host: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
