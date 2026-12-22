/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The MT6789's panel for maliwddm: the cyx,cv101wu_lh1038b 2240x1400 panel
 * behind a GSV1173 DSI-to-eDP bridge, lit through DISP_PWM0. The stock
 * brightness curve, DISP_PWM0's register values, and the panel's off and on
 * sequences against the PNL_IO functions. No WDK call is made here, so
 * tests/panel-host runs all of it on a model of the panel; panel_mt6789.c is
 * the Windows side. docs/MT6789-PANEL.md gives the source of every value.
 *
 *   brightness   Windows level (percent) -> stock brightness 0..255 ->
 *                leds-mtk level 0..2047 (cap, minimum, curve) -> duty in ns
 *                (leds-mtk-pwm) -> DISP_PWM0 high width (pwm-mtk-disp).
 *   off          the backlight (PWM, edp_en, bl_power), then the DSI link
 *                (video stopped, lanes in ULPS), then the rails, as the
 *                stock panel driver's unprepare orders them.
 *   on           the reverse, as its prepare and enable order them.
 *
 * A sequence that fails part way goes back to where it started, so the
 * panel is never left half on: an off that fails turns on again what it
 * had turned off, an on that fails turns off again what it had turned on.
 */
#pragma once
#include "mt6789.h"

/* ---- DISP_PWM0 (pwm-mtk-disp.c, mt6799_pwm_data, which mt6789 uses) ---- */

#define PNL_PWM_EN              0x00u   /* bit 0 */
#define PNL_PWM_COMMIT          0x0Cu   /* bit 0: set, then cleared */
#define PNL_PWM_CON0            0x18u   /* CLKDIV [25:16] */
#define PNL_PWM_CON1            0x1Cu   /* PERIOD [11:0], HIGH_WIDTH [28:16] */
#define PNL_PWM_BYTES           0x20u
#define PNL_CLKDIV(con0)        (((con0) >> 16) & 0x3FFu)
#define PNL_CLKDIV_MASK         0x03FF0000u
#define PNL_PERIOD(con1)        ((con1) & 0xFFFu)
#define PNL_PERIOD_MASK         0x00000FFFu
#define PNL_HIGH(con1)          (((con1) >> 16) & 0x1FFFu)
#define PNL_HIGH_MASK           0x1FFF0000u

/* /mtk-leds/backlight: pwms = <&disp_pwm0 0 39385>, max-brightness 255,
 * max-hw-brightness 2047, no min-hw-brightness (leds-mtk.c then uses 1). */
#define PNL_PERIOD_NS           39385u
#define PNL_MAX_BRIGHTNESS      255u
#define PNL_MAX_HW              2047u
#define PNL_MIN_HW_LEVEL        1u

/* Where the divider and period in use come from. disp_pwm_sel's parents
 * (clk-mt6789.c), in mux order: each gives the stock 39385 ns its own
 * (divider, period), so the pair the firmware left names the clock. */
#define PNL_SRC_UNSET           0u      /* not read yet */
#define PNL_SRC_PARENTS         5u      /* 1..5: parent 0..4 of disp_pwm_sel */
#define PNL_SRC_RATIO           6u      /* programmed, by no parent: the period kept, duty by ratio */
#define PNL_SRC_SET             7u      /* not programmed: the driver sets the 26 MHz pair */
extern const ULONG PnlPwmParentHz[PNL_SRC_PARENTS];

typedef struct _PNL_PWM {
    ULONG En, Con0, Con1;       /* as the firmware left them */
    ULONG Div, Period;          /* in use */
    ULONG Hz;                   /* the clock, 0 with PNL_SRC_RATIO */
    ULONG Source;               /* PNL_SRC_* */
    BOOLEAN Con0Written;        /* CON0 and the period, written once */
    BOOLEAN RestoreDiv;         /* saved divider after loss of PWM timing */
} PNL_PWM;

/* The stock (divider, period) for 39385 ns at Hz (pwm-mtk-disp.c apply). */
void PnlPwmPair(ULONG Hz, ULONG *Div, ULONG *Period);
/* Fills P from the registers the firmware left. */
void PnlPwmIdentify(PNL_PWM *P, ULONG En, ULONG Con0, ULONG Con1);
/* Keep the last known divider and period if D0 finds a reset PWM. */
BOOLEAN PnlPwmResume(PNL_PWM *P, ULONG En, ULONG Con0, ULONG Con1);

/* Windows' level, 0..100, as the stock brightness 1..255: never 0, which
 * is off in the stock driver and visible in Windows' lowest level. */
ULONG PnlBrightness(ULONG Percent);
/* leds-mtk.c: brightness_maptolevel, then mtk_set_hw_brightness under a
 * cap of CapPercent (set_max_brightness's limit). 0 stays 0. */
ULONG PnlHwLevel(ULONG Brightness, ULONG CapPercent);
/* leds-mtk-pwm.c led_pwm_set: the duty in ns for a hw level. */
ULONG PnlDutyNs(ULONG Hw);
/* pwm-mtk-disp.c: the high width for a duty, with P's divider and period. */
ULONG PnlHigh(const PNL_PWM *P, ULONG DutyNs);
/* All of it: Windows level and cap to the high width. */
ULONG PnlHighFor(const PNL_PWM *P, ULONG Percent, ULONG CapPercent);
/* The lowest Windows level whose high width reaches High (the level the
 * firmware's brightness is closest above), 0..100. */
ULONG PnlPercentOf(const PNL_PWM *P, ULONG High);

/* Register access for DISP_PWM0 and DSI0, by offset in the block. */
typedef struct _PNL_REGS {
    void *Ctx;
    ULONG (*Rd)(void *Ctx, ULONG Off);
    void (*Wr)(void *Ctx, ULONG Off, ULONG Value);
} PNL_REGS;

/* DISP_PWM0 to High, as pwm-mtk-disp.c applies a state: 0 clears EN and
 * nothing else; otherwise CON0's divider and CON1's period once if the
 * driver owns them (PNL_SRC_SET), CON1's high width, the commit pulse, EN.
 * Returns CON1 as read back. */
ULONG PnlPwmWrite(const PNL_REGS *R, PNL_PWM *P, ULONG High);

/* ---- the panel's GPIOs (panel1@0 under dsi@14013000 in the stock DT) ---- */

#define PNL_EDP_EN              0u      /* GPIO37  edp_en-gpios */
#define PNL_EDP_RST             1u      /* GPIO43  edp_rst-gpios */
#define PNL_BL_POWER            2u      /* GPIO15  bl_power-gpios */
#define PNL_AVDD                3u      /* GPIO3   avdd-gpios */
#define PNL_VDD18               4u      /* GPIO155 vdd18-gpios */
#define PNL_VDD33               5u      /* GPIO49  vdd33-gpios */
#define PNL_AVEE                6u      /* GPIO153 avee-gpios */
#define PNL_VDD12               7u      /* GPIO36  vdd12-gpios */
#define PNL_ROLES               8u
#define PNL_ROLE(r)             (1u << (r))
#define PNL_BL_ROLES            (PNL_ROLE(PNL_EDP_EN) | PNL_ROLE(PNL_BL_POWER))
#define PNL_ALL_ROLES           ((1u << PNL_ROLES) - 1u)
extern const UCHAR PnlPin[PNL_ROLES];

/* Which role each of GPU0's GpioIo connections is, from the pin numbers
 * PNLG lists in the same order: Role[i] for connection i, PNL_ROLES if the
 * pin is none of the panel's or is listed twice (and then
 * STATUS_DEVICE_CONFIGURATION_ERROR). *Have: the roles found. */
NTSTATUS PnlMatchPins(const UCHAR *Pins, ULONG Count, UCHAR *Role, ULONG *Have);

/* ---- DSI0 (mtk_dsi.c; the LK display driver's operations 3, 4, 5, 7, 8) ---- */

#define PNL_DSI_START           0x000u  /* bit 0 VM start, bit 2 SLEEPOUT_START */
#define PNL_DSI_INTSTA          0x00Cu  /* bit 31 DSI_BUSY; read only here */
#define PNL_DSI_CON_CTRL        0x010u  /* bit 0 DSI_RESET */
#define PNL_DSI_MODE_CTRL       0x014u  /* [1:0] mode (0 command), bit 20 SLEEP_MODE */
#define PNL_DSI_TIME_CON0       0x0A0u  /* [15:0] ULPS wake-up period */
#define PNL_DSI_PHY_LCCON       0x104u  /* bit 0 LC_HS_TX_EN, bit 1 LC_ULPM_EN */
#define PNL_DSI_PHY_LD0CON      0x108u  /* bit 0 L0_HS_TX_EN, bit 1 L0_ULPM_EN */
#define PNL_DSI_BYTES           0x120u
#define PNL_TIMINGS             13u
#define PNL_DSI_BUSY            0x80000000u
#define PNL_DSI_SLEEP_MODE      0x00100000u
#define PNL_DSI_SLEEPOUT_START  0x4u
/* mtk_dsi_exit_ulps: data_rate * 1000 / (1024 * 8) + 1, at 1466 Mbps */
#define PNL_DSI_WAKEUP_PRD      179u
#define PNL_DSI_BUSY_POLLS      50u     /* 1 ms apart: three frames */

/* ---- the sequences ---- */

#define PNL_LIT                 0u      /* lit: as the firmware left it, or on again */
#define PNL_DARK                1u      /* the backlight off (Depth says how far) */
#define PNL_OFF                 2u      /* and the DSI link stopped and the rails off */
#define PNL_BROKEN              3u      /* a sequence and its way back both failed */

/* How far an off goes: the setting PanelOffLevel, limited by what GPU0
 * gives (panel_mt6789.c). */
#define PNL_DEPTH_PWM           0u      /* DISP_PWM0 only */
#define PNL_DEPTH_BACKLIGHT     1u      /* and edp_en, bl_power */
#define PNL_DEPTH_PANEL         2u      /* and the DSI link and the rails */

/* POWER_ACTION (wdm.h), as far as PnlPower tells them apart. */
#define PNL_ACTION_NONE         0u
#define PNL_ACTION_HIBERNATE    3u

/* Stock delays, in ms (panel-along_cyx_cv101wu_lh1038b.c). */
#define PNL_MS_EDP_EN_OFF       50u     /* edp_en 0 -> bl_power 0 */
#define PNL_MS_BL_OFF           10u     /* bl_power 0 -> edp_rst 0 */
#define PNL_MS_AVEE_OFF         10u     /* avee 0 -> vdd33 0 */
#define PNL_MS_VDD33_OFF        5u      /* vdd33 0 -> vdd18 0 */
#define PNL_MS_VDD18_OFF        10u     /* vdd18 0 -> avdd 0 */
#define PNL_MS_RAILS_OFF        510u    /* avdd 0 -> the next prepare */
#define PNL_MS_RST_ON           2u      /* edp_rst 1 -> avdd 1 */
#define PNL_MS_ENABLE           500u    /* jdi_enable's delayed work: -> edp_en 1 */

typedef struct _PNL_IO {
    void *Ctx;
    PNL_REGS Dsi;                       /* Rd NULL: GPU0 has no DSI0 */
    /* DISP_PWM0 to the level Windows set, or off. */
    void (*Backlight)(void *Ctx, BOOLEAN On);
    /* DISP_PWM0 read again after a system transition, and what it holds
     * taken over. FALSE while it cannot be: its clock does not run. */
    BOOLEAN (*PwmBack)(void *Ctx);
    /* The connections of Roles that are not open yet, in role order up to
     * the first that fails. *Opened: every role open after it. */
    NTSTATUS (*GpioOpen)(void *Ctx, ULONG Roles, ULONG *Opened);
    NTSTATUS (*GpioWr)(void *Ctx, ULONG Role, ULONG Level);
    void (*SleepMs)(void *Ctx, ULONG Ms);
    ULONG (*NowMs)(void *Ctx);
    /* One entry of the record. May be NULL. */
    void (*Rec)(void *Ctx, ULONG Step, NTSTATUS Status, ULONG A, ULONG B, ULONG C, ULONG D);
} PNL_IO;

typedef struct _PNL {
    PNL_IO Io;
    ULONG Depth;                /* PNL_DEPTH_* an off goes to */
    ULONG Have;                 /* roles GPU0 has a connection for */
    ULONG Open;                 /* roles whose connection is open */
    ULONG State;                /* PNL_LIT .. PNL_BROKEN */
    ULONG DarkDepth;            /* with PNL_DARK: the depth it went to */
    ULONG Mode;                 /* DSI_MODE_CTRL [1:0] while streaming */
    ULONG Lccon, Ld0con;        /* DSI_PHY_LCCON, LD0CON while streaming */
    ULONG OffAt;                /* NowMs when the rails went off */
    ULONG Timing[PNL_TIMINGS];  /* static video and PHY timing at takeover */
    BOOLEAN OffAtValid, AdapterOff, ChildOff;
    BOOLEAN AdapterResume;     /* after a system transition: nothing touched until PwmBack, in D0 */
    ULONG Offs, Ons, Unwinds;
} PNL;

/* The DSI link as the firmware left it: what PnlOn restarts it with.
 * Returns TRUE if it is streaming video. */
BOOLEAN PnlDsiFound(PNL *P);
/* PASSIVE_LEVEL, both. STATUS_SUCCESS when State is what was asked;
 * otherwise the failure, with State what the way back reached. */
NTSTATUS PnlOff(PNL *P);
NTSTATUS PnlOn(PNL *P);
/* Serialized by the owner. Adapter and child power can arrive in either
 * order. Action (PNL_ACTION_*) is the adapter's, for its off: idle and
 * hibernation leave the panel as it is. STATUS_DEVICE_NOT_READY: back in D0
 * without PwmBack; what was asked is kept, and the next call tries again. */
NTSTATUS PnlPower(PNL *P, BOOLEAN Adapter, BOOLEAN On, ULONG Action);
/* The bugcheck screen's light (DxgkDdiSystemDisplayEnable), any IRQL: TRUE
 * if the panel is lit, or if DISP_PWM0 (R, Pwm) alone was off and takes High.
 * Dark: DISP_PWM0 was turned off, also by a sequence still under way. */
BOOLEAN PnlBugcheck(const PNL *P, BOOLEAN Dark, const PNL_REGS *R, PNL_PWM *Pwm, ULONG High);
